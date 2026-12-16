//
// SpectrogramRenderer.swift
// CassettePlayer
//
// The zoomable Metal spectrogram — the crux of the design.
//
// VALUES-NOT-BITMAP:
//   • The GPU texture is r8Unorm and holds the raw u8 dB VALUES (0 = dbFloor,
//     255 = dbCeil, linear in dB) — never colours.
//   • The colormap is a 256-entry RGBA LUT applied in the FRAGMENT SHADER
//     AFTER sampling the value texture. Because zoom transforms values and
//     the colour ramp is applied last, zooming can never resample
//     already-coloured pixels — that is precisely what eliminates
//     zoom/unzoom artifacts.
//   • Tile values (row-major values[bin * 128 + frame], from the C layout)
//     are uploaded into texture regions with x = frame (time) and
//     y = bin (frequency) — no transpose.
//
// WORLD COORDINATES:
//   x = absolute input frame (time), y = WORLD u — the view coordinate of
//   the frequency axis, 0 = the bottom of the panel, 1 = the top.
//   The FREQUENCY state (centerFreq / freqSpan) is stored in u, so the
//   axis can be logarithmic or linear (FrequencyScale) without touching the
//   drawing code: only the conversion from a tile's LINEAR bin to u goes
//   through the scale.
//
//   TILE ROWS ARE LINEAR IN HZ. A tile row is a range of FFT bins, and a
//   bin's frequency is linear in Hz — so the world coordinate of a row is
//   scale.worldU(linearFraction:), NEVER the raw bin fraction. In log mode
//   the tile is drawn as a set of quads whose vertical span is computed
//   from the scale (the mapping is curved), so the picture stays honest.
//
// PYRAMID / LEVEL SELECTION:
//   On every zoom change (and per frame) the visible span is given to
//   provider.pickLevel(pixelsW:pixelsH:spanSeconds:fmaxHz:), which mirrors
//   noctilio_spectro_pick_level. The picked tier and the tier just below it
//   are demand-paged (ensureTiles) and drawn coarse-first, so moving from
//   overview to close-up repaints progressively with real spectral values at
//   each tier — never fabricated data. When the request needs more detail
//   than the pyramid holds, the finest available tier is shown and
//   `detailLimited` is surfaced to the UI.
//
// The MSL shader is compiled at runtime from a source string via
// device.makeLibrary(source:options:) — no .metallib build phase is needed
// and `swift build` stays self-sufficient.

import Metal
import MetalKit
import QuartzCore

// MARK: - Shader source (compiled at runtime; no .metallib build phase)

enum SpectrogramShaders {
    static let source = """
    #include <metal_stdlib>
    using namespace metal;

    struct VIn {
        float2 pos [[attribute(0)]];
        float2 uv  [[attribute(1)]];
    };
    struct VOut {
        float4 pos [[position]];
        float2 uv;
    };

    vertex VOut vs_main(VIn in [[stage_in]]) {
        VOut out;
        out.pos = float4(in.pos, 0.0, 1.0);
        out.uv = in.uv;
        return out;
    }

    // Values-not-bitmap: the r8Unorm atlas holds raw u8 dB values; the
    // colormap LUT is applied HERE, after sampling, so zoom can never
    // resample already-coloured pixels.
    constexpr sampler atlasSampler(mag_filter::linear,
                                   min_filter::linear,
                                   address::clamp_to_edge);
    constexpr sampler lutSampler(mag_filter::linear,
                                 min_filter::linear,
                                 address::clamp_to_edge);

    // THE FREQUENCY MAPPING — done in the FRAGMENT shader.
    //
    // WHY IT LIVES HERE: the panel's vertical axis is LOGARITHMIC by
    // default, and a tile row is a LINEAR range of FFT bins, so a band is
    // NOT a straight quad on screen. Doing that on the CPU meant cutting
    // every band into dozens of 2 %-tall pieces and issuing a draw call
    // for each — hundreds of draw calls per frame, which is what made the
    // app feel slow. The mapping is a pure function of the vertical
    // coordinate, so the GPU can do it: the vertex stage interpolates the
    // world-u linearly across the band (world-u IS linear in screen space),
    // and the fragment stage converts world-u → linear frequency → bin →
    // atlas row. One draw call per band, and exact (no piecewise error).
    struct MapParams {
        float mode;    // 0 = linear, 1 = logarithmic
        float fmin;    // the log floor as a fraction of Nyquist
        float fLo;     // linear fraction at the band's lower edge
        float fHi;     // linear fraction at the band's upper edge
        float v0;      // atlas texture coordinate at the band's lower edge
        float v1;      // atlas texture coordinate at the band's upper edge
    };

    fragment float4 fs_spectrogram(VOut in [[stage_in]],
                                   texture2d<float> atlas [[texture(0)]],
                                   texture2d<float> lut [[texture(1)]],
                                   constant MapParams &m [[buffer(0)]]) {
        // in.uv = (atlas column coordinate, world-u).
        float u = clamp(in.uv.y, 0.0, 1.0);
        float f = (m.mode < 0.5) ? u : (m.fmin * pow(1.0 / m.fmin, u));
        float t = (m.fHi > m.fLo) ? clamp((f - m.fLo) / (m.fHi - m.fLo), 0.0, 1.0) : 0.0;
        float v = mix(m.v0, m.v1, t);
        float value = atlas.sample(atlasSampler, float2(in.uv.x, v)).r; // u8 dB value, [0,1]
        float4 color = lut.sample(lutSampler, float2(value, 0.5));
        return float4(color.rgb, 1.0);
    }

    // Solid-colour pass for the playhead and loop-region overlays.
    fragment float4 fs_solid(VOut in [[stage_in]],
                             constant float4 &color [[buffer(1)]]) {
        return color;
    }
    """
}

// MARK: - Colormap (viridis-like perceptual ramp, restrained, Apple-flavoured)

enum Colormap {
    /// 256 RGBA8 entries. Dark navy → blue → teal → green → amber → cream.
    static func makeRGBALUT(stops: [(t: Float, rgb: (r: Float, g: Float, b: Float))]) -> [UInt8] {
        var lut = [UInt8]()
        lut.reserveCapacity(256 * 4)
        for i in 0..<256 {
            let t = Float(i) / 255.0
            var lo = stops[0]
            var hi = stops[stops.count - 1]
            for s in stops {
                if s.t <= t { lo = s }
                if s.t >= t { hi = s; break }
            }
            let span = max(1e-6, hi.t - lo.t)
            let f = min(1, max(0, (t - lo.t) / span))
            let r = lo.rgb.r + (hi.rgb.r - lo.rgb.r) * f
            let g = lo.rgb.g + (hi.rgb.g - lo.rgb.g) * f
            let b = lo.rgb.b + (hi.rgb.b - lo.rgb.b) * f
            lut.append(UInt8((r * 255).rounded()))
            lut.append(UInt8((g * 255).rounded()))
            lut.append(UInt8((b * 255).rounded()))
            lut.append(255)
        }
        return lut
    }

    static let defaultLUT: [UInt8] = makeRGBALUT(stops: [
        (0.00, (0.086, 0.086, 0.145)),   // deep navy-black
        (0.18, (0.106, 0.231, 0.412)),   // blue
        (0.42, (0.153, 0.478, 0.502)),   // teal
        (0.66, (0.416, 0.722, 0.415)),   // green
        (0.86, (0.857, 0.843, 0.302)),   // amber
        (1.00, (0.988, 0.962, 0.878)),   // cream
    ])

    /// The warm "inferno" ramp: black → violet → magenta → orange → yellow.
    static let infernoLUT: [UInt8] = makeRGBALUT(stops: [
        (0.00, (0.001, 0.000, 0.014)),   // near-black
        (0.14, (0.106, 0.043, 0.216)),   // deep violet
        (0.32, (0.310, 0.070, 0.325)),   // purple
        (0.50, (0.510, 0.140, 0.290)),   // magenta
        (0.68, (0.722, 0.212, 0.180)),   // red-orange
        (0.85, (0.886, 0.353, 0.106)),   // orange
        (1.00, (0.988, 0.996, 0.647)),   // yellow
    ])

    /// The selectable ramps. The LUT is applied in the fragment shader, so
    /// switching ramps never touches the values in the atlas.
    enum Kind: String, CaseIterable {
        case viridis
        case inferno

        var displayName: String {
            switch self {
            case .viridis: return "Viridis"
            case .inferno: return "Inferno"
            }
        }

        /// The 256×4 RGBA8 ramp for this kind.
        var lut: [UInt8] {
            switch self {
            case .viridis: return Colormap.defaultLUT
            case .inferno: return Colormap.infernoLUT
            }
        }
    }
}

// MARK: - Renderer

final class SpectrogramRenderer: NSObject, MTKViewDelegate {

    weak var provider: TileProvider?

    /// The shared timeline. The renderer reads the visible TIME range, the
    /// playhead and the loop region from here; the waveform lane and the
    /// zoom/scroll bar read and mutate the SAME object, so the three can
    /// never disagree about what is on screen.
    let timeline: TimelineModel

    // View state (world coordinates). The TIME axis lives in TimelineModel
    // (startFrame/visibleFrames); the renderer owns only the spectrogram's
    // FREQUENCY axis, which has no counterpart in the other views.
    //
    // centerFreq / freqSpan are in WORLD u (0 = the bottom of the panel,
    // 1 = the top), NOT in linear frequency: that is what lets the axis be
    // logarithmic or linear. Their NAMES are kept for the view controller.
    private(set) var centerFreq: Double = 0.5
    private(set) var freqSpan: Double = 1.0

    /// The frequency axis scale. Logarithmic by default — a linear
    /// 0…Nyquist axis buries a 440 Hz tone in the bottom 2 % of the panel.
    private(set) var scale: FrequencyScale = .logarithmic

    /// The active colormap (the ramp is applied in the fragment shader).
    private(set) var colormap: Colormap.Kind = .viridis

    private(set) var pickedLevel: Int = 0
    private(set) var detailLimited = false

    // Viewport (points for gestures, pixels for level selection).
    private var viewSizeInPoints = CGSize(width: 1, height: 1)
    private var drawableSizePx = CGSize(width: 1, height: 1)

    // Metal.
    private let metalDevice: MTLDevice
    private let metalCommandQueue: MTLCommandQueue
    private var pipelineSpectrogram: MTLRenderPipelineState
    private var pipelineSolid: MTLRenderPipelineState
    private let lutTexture: MTLTexture

    // Tile chunks → atlas textures (see ChunkState below).
    private struct Band: Equatable {
        var colFirst: Int, colLast: Int   // tile columns, inclusive
        var rowFirst: Int, rowLast: Int   // tile rows, inclusive
    }
    private final class ChunkState {
        var atlas: MTLTexture?
        var bands: [Band] = []
        var lastAccess = 0
    }
    private struct ChunkKey: Hashable {
        let level: Int
        let chunk: Int
    }
    private struct EnsureKey: Hashable {
        let level: Int
        let chunk: Int
        let rows: String   // canonical "r0-r1"
    }
    private var chunks: [ChunkKey: ChunkState] = [:]
    private var pendingEnsures: Set<EnsureKey> = []
    private var accessCounter = 0
    private let maxChunks = 32

    // MARK: - Native zoom (the engine's refine path)

    /// The published native-zoom layer: a re-analysis of a time range at a
    /// resolution the pyramid does not have.
    ///
    /// WHY: the pyramid is a fixed ladder (hop 4096 → 128 frames per
    /// column). Zoom in past its finest tier and the picture is a STRETCHED
    /// copy of coarser data — which reads as "the zoom stopped working" long
    /// before the tape runs out of frames. The engine's refine path
    /// re-analyses the visible range at the resolution the display actually
    /// needs, so the zoom is a continuum instead of a few rungs.
    private final class RefineLayer {
        var t0 = 0
        var t1 = 0
        var hop = 0
        var fftSize = 0
        var bins = 0
        var rows = 0
        var cols = 0
        var atlas: MTLTexture?
    }

    /// The layer currently on screen.
    private var refineLayer: RefineLayer?
    /// A refine is running (it blocks its thread, so only one at a time).
    private var refineInFlight = false
    /// Bumped for every new request: a result that arrives after the view
    /// moved on is discarded instead of overwriting the newer layer.
    private var refineGeneration = 0
    /// The queue the (blocking) refine runs on.
    private let refineQueue = DispatchQueue(label: "noctilio.spectro.refine", qos: .userInitiated)
    /// The number of native-zoom layers published (surfaced for --selftest).
    private(set) var refineLayerCount = 0
    /// The hop of the published native-zoom layer (0 when there is none).
    var refineHop: Int { refineLayer?.hop ?? 0 }

    /// 16 tile-columns per chunk (2048 texture columns).
    static let colTilesPerChunk = 16

    /// A tile row counts as "signal" when its u8 value is above this
    /// threshold: 48/255 ≈ −81 dB — far above the engine's −100 dB floor,
    /// so only real content is framed.
    static let signalThreshold: UInt8 = 48

    /// The Metal device (the hosting MTKView must be created with it).
    var device: MTLDevice { metalDevice }

    /// The stream's sample rate (0 when no provider is attached yet).
    var sampleRate: Int { provider?.sampleRate ?? 0 }

    /// The Nyquist used by the frequency mapping — the stream's own when a
    /// provider is attached, else the nominal 44.1 kHz. EVERY axis view
    /// reads this, so the labels and the picture cannot disagree.
    var mappingNyquist: Double {
        let sr = Double(provider?.sampleRate ?? 0)
        return sr > 0 ? sr / 2 : FrequencyScale.nominalNyquist
    }

    /// The visible frequency window in world-u coordinates (the shared
    /// mapping used by the renderer AND by the axis views).
    var frequencyWindow: FrequencyWindow {
        FrequencyWindow(centerU: centerFreq, spanU: freqSpan)
    }

    /// The engine's dB range (the legend's scale).
    var dbFloor: Float { provider?.dbFloor ?? NoctilioTiles.dbFloor }
    var dbCeil: Float { provider?.dbCeil ?? NoctilioTiles.dbCeil }

    /// The 256×4 RGBA8 ramp currently in use (the legend draws it).
    var colormapLUT: [UInt8] { colormap.lut }

    /// Called whenever the renderer's VIEW STATE changes (frequency window,
    /// scale, auto-fit) so the container can repaint the axis views. The
    /// container installs this; it is not part of the drawing path.
    var onViewStateChange: (() -> Void)?

    /// Called on the main thread: the hosting view has to be marked dirty.
    func setViewSize(_ size: CGSize) {
        viewSizeInPoints = size
    }

    // MARK: - Init

    init(timeline: TimelineModel) {
        self.timeline = timeline
        guard let dev = MTLCreateSystemDefaultDevice() else {
            fatalError("Metal is not available on this Mac")
        }
        metalDevice = dev
        metalCommandQueue = dev.makeCommandQueue()!

        let lib = try! dev.makeLibrary(source: SpectrogramShaders.source, options: nil)
        let vs = lib.makeFunction(name: "vs_main")!
        let fsSpec = lib.makeFunction(name: "fs_spectrogram")!
        let fsSolid = lib.makeFunction(name: "fs_solid")!

        let vd = MTLVertexDescriptor()
        vd.attributes[0].format = .float2
        vd.attributes[0].bufferIndex = 0
        vd.attributes[0].offset = 0
        vd.attributes[1].format = .float2
        vd.attributes[1].bufferIndex = 0
        vd.attributes[1].offset = 8
        vd.layouts[0].stride = 16
        vd.layouts[0].stepFunction = .perVertex

        func makePipeline(fragment: MTLFunction) throws -> MTLRenderPipelineState {
            let d = MTLRenderPipelineDescriptor()
            d.vertexFunction = vs
            d.fragmentFunction = fragment
            d.vertexDescriptor = vd
            d.colorAttachments[0].pixelFormat = .bgra8Unorm
            d.colorAttachments[0].isBlendingEnabled = true
            d.colorAttachments[0].rgbBlendOperation = .add
            d.colorAttachments[0].alphaBlendOperation = .add
            d.colorAttachments[0].sourceRGBBlendFactor = .sourceAlpha
            d.colorAttachments[0].sourceAlphaBlendFactor = .sourceAlpha
            d.colorAttachments[0].destinationRGBBlendFactor = .oneMinusSourceAlpha
            d.colorAttachments[0].destinationAlphaBlendFactor = .oneMinusSourceAlpha
            return try dev.makeRenderPipelineState(descriptor: d)
        }
        pipelineSpectrogram = try! makePipeline(fragment: fsSpec)
        pipelineSolid = try! makePipeline(fragment: fsSolid)

        /// 256×1 RGBA8 colormap LUT (rgba8Unorm). Built with locals so the
        /// upload closure never captures `self` before init is finished.
        let lutDesc = MTLTextureDescriptor.texture2DDescriptor(
            pixelFormat: .rgba8Unorm, width: 256, height: 1, mipmapped: false)
        let lut = dev.makeTexture(descriptor: lutDesc)!
        Colormap.defaultLUT.withUnsafeBytes { raw in
            lut.replace(
                region: MTLRegionMake2D(0, 0, 256, 1),
                mipmapLevel: 0,
                withBytes: raw.baseAddress!,
                bytesPerRow: 256 * 4)
        }
        lutTexture = lut
        super.init()
    }

    // MARK: - View state (frequency axis only; time lives in TimelineModel)

    /// Reset the frequency axis to the full range (called when a tape loads;
    /// the time axis resets through timeline.configure(totalFrames:)).
    func resetFrequency() {
        centerFreq = 0.5
        freqSpan = 1.0
        chunks.removeAll()
        pendingEnsures.removeAll()
        pickedLevel = 0
        detailLimited = false
        requestRedraw()   // provider/level change: the image must repaint
        notifyViewStateChange()
    }

    /// Switch the frequency axis scale (logarithmic ⇄ linear). The window
    /// (centre/span in world u) is kept and re-clamped: u is the VIEW
    /// coordinate, so the same window means "the same part of the panel"
    /// under either scale.
    func setScale(_ s: FrequencyScale) {
        guard s != scale else { return }
        scale = s
        clampFreqCenter()
        requestRedraw()
        notifyViewStateChange()
    }

    /// Select the colormap ramp (applied in the fragment shader; the atlas
    /// keeps holding the raw u8 values).
    func setColormap(_ kind: Colormap.Kind) {
        guard kind != colormap else { return }
        colormap = kind
        uploadLUT(kind.lut)
        requestRedraw()
    }

    private func uploadLUT(_ lut: [UInt8]) {
        lut.withUnsafeBytes { raw in
            guard let base = raw.baseAddress else { return }
            lutTexture.replace(
                region: MTLRegionMake2D(0, 0, 256, 1),
                mipmapLevel: 0,
                withBytes: base,
                bytesPerRow: 256 * 4)
        }
    }

    /// Zoom the frequency axis only: `factor` < 1 zooms in, keeping the world
    /// frequency under the cursor's vertical fraction (0 = bottom, 1 = top)
    /// fixed. The view pairs this with TimelineModel.zoom for the time axis.
    func zoomFreq(atYFraction fy: Double, factor: Double) {
        let anchored = centerFreq + (fy - 0.5) * freqSpan
        let newSpan = clampf(freqSpan * factor)
        centerFreq = anchored + (centerFreq - anchored) * (newSpan / freqSpan)
        freqSpan = newSpan
        clampFreqCenter()
        requestRedraw()   // frequency zoom alters the image
        notifyViewStateChange()
    }

    /// Pan the frequency axis by view-point deltas (the time axis pans
    /// through TimelineModel.pan(byPixels:viewWidth:)).
    func panFreq(byDY dy: CGFloat) {
        let h = Double(max(1, Int(viewSizeInPoints.height)))
        centerFreq -= Double(dy) * freqSpan / h
        clampFreqCenter()
        requestRedraw()   // frequency pan alters the image
        notifyViewStateChange()
    }

    private func clampf(_ v: Double) -> Double {
        min(max(v, 0.005), 2.0)
    }

    /// Clamp the frequency window to the axis. In world u the axis is
    /// [0,1]: the window may not leave it, and a full-range window is
    /// centred.
    private func clampFreqCenter() {
        if freqSpan >= 1.0 {
            freqSpan = 1.0
            centerFreq = 0.5
        } else {
            let half = freqSpan / 2.0
            centerFreq = min(max(centerFreq, half), 1.0 - half)
        }
    }

    /// World u at a view point (frequency only; time via timeline.frame(atX:)).
    func worldFreq(at point: CGPoint) -> Double {
        let h = Double(max(1, Int(viewSizeInPoints.height)))
        return centerFreq + (Double(point.y) / h - 0.5) * freqSpan
    }

    private func notifyViewStateChange() {
        onViewStateChange?()
    }

    // MARK: - Auto-fit to the signal (the "the spectrogram looks empty" fix)

    /// Scan the engine's own tiles for the band that actually carries the
    /// signal and frame the frequency axis around it.
    ///
    /// The scan starts at the COARSEST pyramid level that has at least one
    /// tile (level 0 is the coarsest per the engine contract) and uses the
    /// engine's own u8 dB values: a bin counts as "signal" when its peak
    /// value is above 48/255 (≈ −81 dB — far above the −100 dB floor).
    ///
    /// A purely absolute threshold is not enough: a strong tone's STFT
    /// leakage skirt sits 40…70 dB below the peak and would drag the frame
    /// over the whole spectrum (measured: 20 Hz…4 kHz for a 440 Hz tone).
    /// The band is therefore also cut relative to the PEAK bin — the
    /// standard "spectral band" rule — while the absolute floor stays the
    /// gate: a bin below 48/255 is NEVER part of the band.
    ///
    /// NOTHING is invented: if no level has tiles, or no bin passes the
    /// threshold, the axis is left exactly as it was.
    ///
    /// - Parameters:
    ///   - paddingOctaves: headroom above and below the measured band.
    ///   - relativeRangeDb: how far below the peak a bin may sit and still
    ///     count as part of the band.
    func autoFitFrequency(provider: TileProvider, paddingOctaves: Double = 1.0,
                          relativeRangeDb: Double = 24.0) {
        let nyquist = Double(provider.sampleRate) / 2.0
        guard nyquist > 0 else { return }

        var found: (minBin: Int, maxBin: Int, bins: Double)?
        for level in 0..<max(1, provider.numLevels) {
            let tilesX = provider.tilesX(at: level)
            let tilesY = provider.tilesY(at: level)
            guard tilesX > 0, tilesY > 0 else { continue }
            let bins = Double(provider.levelInfo(level).bins)
            // The strongest bin of this level, and the bins above the floor.
            var binValues: [Int: UInt8] = [:]
            var scanned = 0
            let maxTiles = 96
            scan: for row in 0..<tilesY {
                for col in 0..<min(tilesX, 32) {
                    guard scanned < maxTiles else { break scan }
                    guard let fetch = provider.tile(level: level, tileX: col, tileY: row) else { continue }
                    scanned += 1
                    let used = min(fetch.meta.binsUsed, NoctilioTiles.binsPerTile)
                    for b in 0..<used {
                        var rowMax: UInt8 = 0
                        for f in 0..<NoctilioTiles.framesPerTile {
                            rowMax = max(rowMax, fetch.values[b * NoctilioTiles.framesPerTile + f])
                        }
                        guard rowMax > Self.signalThreshold else { continue }
                        let globalBin = row * NoctilioTiles.binsPerTile + b
                        if rowMax > (binValues[globalBin] ?? 0) { binValues[globalBin] = rowMax }
                    }
                }
            }
            guard let peak = binValues.values.max() else { continue }
            // The value encoding is LINEAR IN dB, so a dB range is a fixed
            // number of value steps.
            let dbSpan = Double(provider.dbCeil - provider.dbFloor)
            let steps = dbSpan > 0 ? (relativeRangeDb / dbSpan) * 255.0 : 0
            let threshold = max(Double(Self.signalThreshold), Double(peak) - steps)
            let kept = binValues.filter { Double($0.value) >= threshold }.keys
            guard let minKept = kept.min(), let maxKept = kept.max() else { continue }
            found = (minKept, maxKept, bins)
            break
        }
        guard let found else { return }

        // Bins → linear fraction of Nyquist → Hz → padded → back to u.
        let fLo = Double(found.minBin) / max(1, found.bins - 1)
        let fHi = Double(found.maxBin) / max(1, found.bins - 1)
        let pad = pow(2.0, max(0, paddingOctaves))
        let hzLo = max(0, fLo * nyquist / pad)
        let hzHi = min(nyquist, fHi * nyquist * pad)
        let uLo = scale.worldU(linearFraction: hzLo / nyquist, nyquist: nyquist)
        let uHi = scale.worldU(linearFraction: hzHi / nyquist, nyquist: nyquist)
        guard uHi > uLo else { return }
        centerFreq = (uLo + uHi) / 2
        freqSpan = uHi - uLo
        clampFreqCenter()
        requestRedraw()
        notifyViewStateChange()
    }

    // MARK: - MTKViewDelegate

    func mtkView(_ view: MTKView, drawableSizeWillChange size: CGSize) {
        viewSizeInPoints = view.bounds.size
        updateDrawableSize(size)
    }

    /// Apply a new drawable size. mtkView routes here; the headless
    /// --selftest offscreen render calls it directly (no view needed).
    func updateDrawableSize(_ size: CGSize) {
        drawableSizePx = size
        requestRedraw()   // resize alters the image
    }

    func draw(in view: MTKView) {
        guard let provider, provider.isAvailable,
              provider.positionFrames > 0,
              timeline.totalFrames > 0,
              let pass = view.currentRenderPassDescriptor,
              let drawable = view.currentDrawable,
              let cmdBuf = metalCommandQueue.makeCommandBuffer() else {
            return
        }

        pageVisibleTiles(provider: provider,
                         pixelsW: Float(max(1, drawableSizePx.width)),
                         pixelsH: Float(max(1, drawableSizePx.height)))
        let frameStartDrawCalls = drawCallCount
        let frameStartLegacy = legacyPiecewiseDrawCallCount

        viewSizeInPoints = view.bounds.size   // follow layout

        pass.colorAttachments[0].clearColor = MTLClearColor(red: 0.055, green: 0.058, blue: 0.072, alpha: 1)
        let enc = cmdBuf.makeRenderCommandEncoder(descriptor: pass)!

        drawTileData(enc: enc, provider: provider)
        drawRefineLayer(enc: enc)
        drawOverlays(enc: enc, provider: provider)

        enc.endEncoding()
        cmdBuf.present(drawable)
        cmdBuf.commit()
        lastFrameDrawCallCount = drawCallCount - frameStartDrawCalls
        lastFrameLegacyDrawCallCount = legacyPiecewiseDrawCallCount - frameStartLegacy
    }

    // MARK: - Headless render seam (the same code path, offscreen)

    /// Render ONE frame into an offscreen texture and return it.
    ///
    /// This is the ON-SCREEN code path, verbatim: the same pipelines, the
    /// same shaders, the same tile paging. It exists so --selftest can
    /// assert that the spectrogram really produces pixels (the shader
    /// compiles, the tiles land in the atlas, the frequency mapping puts
    /// the signal where the axis says it is) and that a frame costs a
    /// BOUNDED number of draw calls — the logarithmic frequency mapping
    /// happens in the fragment shader, so a band is one draw call.
    func renderOffscreen(width: Int, height: Int, provider: TileProvider) -> MTLTexture? {
        guard provider.isAvailable else { return nil }
        let desc = MTLTextureDescriptor.texture2DDescriptor(
            pixelFormat: .bgra8Unorm, width: max(1, width), height: max(1, height),
            mipmapped: false)
        desc.usage = [.renderTarget]
        guard let texture = metalDevice.makeTexture(descriptor: desc),
              let cmdBuf = metalCommandQueue.makeCommandBuffer() else { return nil }
        let pass = MTLRenderPassDescriptor()
        pass.colorAttachments[0].texture = texture
        pass.colorAttachments[0].loadAction = .clear
        pass.colorAttachments[0].storeAction = .store
        pass.colorAttachments[0].clearColor = MTLClearColor(red: 0.055, green: 0.058, blue: 0.072, alpha: 1)

        updateDrawableSize(CGSize(width: width, height: height))
        pageVisibleTiles(provider: provider, pixelsW: Float(width), pixelsH: Float(height))
        let frameStart = drawCallCount
        let frameStartLegacy = legacyPiecewiseDrawCallCount

        let enc = cmdBuf.makeRenderCommandEncoder(descriptor: pass)!
        drawTileData(enc: enc, provider: provider)
        enc.endEncoding()
        cmdBuf.commit()
        cmdBuf.waitUntilCompleted()
        lastFrameDrawCallCount = drawCallCount - frameStart
        lastFrameLegacyDrawCallCount = legacyPiecewiseDrawCallCount - frameStartLegacy
        return texture
    }

    // MARK: - Headless test seam + redraw plumbing

    /// The hosting MTKView, held WEAKLY so the view→renderer ownership stays
    /// one-way (the view owns the renderer; the renderer never owns the view).
    /// With `enableSetNeedsDisplay = true` the view is demand-driven and only
    /// repaints when marked dirty — requestRedraw() is how the renderer asks
    /// for the next paint.
    weak var redrawRequester: MTKView?

    /// Redraw requests issued (counted so --selftest can assert that async
    /// tile uploads actually ask for a repaint).
    private(set) var redrawRequestCount = 0

    /// Draw calls issued for the tile data in the LAST frame. The
    /// logarithmic frequency mapping is done in the fragment shader, so a
    /// band is ONE draw call (it used to be dozens — one per 2 % slice).
    /// Surfaced for --selftest so the cost is measured, not assumed.
    private(set) var lastFrameDrawCallCount = 0
    /// What the SAME frame would have cost with the CPU-side piecewise
    /// mapping (one draw call per 2 %-tall slice of every band). Kept as a
    /// live A/B measurement: the number is computed while drawing, so it
    /// describes the frame that was actually rendered.
    private(set) var legacyPiecewiseDrawCallCount = 0
    /// The same A/B number for the LAST frame.
    private(set) var lastFrameLegacyDrawCallCount = 0
    /// Total tile draw calls since the last resetDrawCallCount().
    private(set) var drawCallCount = 0
    /// Zero the draw-call counter (used by the headless perf check).
    func resetDrawCallCount() { drawCallCount = 0; legacyPiecewiseDrawCallCount = 0 }

    /// Request a repaint of the hosting view. Call on the main thread only.
    /// Each event that changes the image must call this; the band-coverage
    /// checks in ensureChunk prevent any per-frame tight loop.
    func requestRedraw() {
        redrawRequestCount += 1
        redrawRequester?.needsDisplay = true
    }

    /// Paging cycles still in flight (surfaced for --selftest).
    var pendingEnsureCount: Int { pendingEnsures.count }
    /// Bands published across all atlas chunks (surfaced for --selftest).
    var publishedBandCount: Int { chunks.values.reduce(0) { $0 + $1.bands.count } }
    /// Chunk atlases with a live texture (surfaced for --selftest).
    var atlasCount: Int { chunks.values.filter { $0.atlas != nil }.count }

    /// The demand-paging core of draw(in:), factored out so the headless
    /// --selftest drives the SAME fetch/upload path (ensureTiles → uploadChunk)
    /// without needing a drawable. The on-screen path calls this verbatim.
    func pageVisibleTiles(provider: TileProvider, pixelsW: Float, pixelsH: Float) {
        refreshLevels(provider: provider, pixelsW: pixelsW, pixelsH: pixelsH)
        requestMissingChunks(provider: provider)
        uploadAvailableChunks(provider: provider)
        updateRefine(provider: provider)
    }

    // MARK: - Native zoom: asking the engine to re-analyse the visible range

    /// The finest hop the native-zoom path will ask for (frames per column).
    /// Below this the re-analysis cost per visible second starts to show.
    private static let minRefineHop = 16

    /// Decide whether the visible window needs a native-zoom re-analysis,
    /// and start one if it does.
    ///
    /// The pyramid's finest tier is a fixed hop (128 frames per column
    /// here). When the display asks for FEWER frames per pixel than that,
    /// the pyramid can only stretch its finest tier, so the engine's refine
    /// path re-analyses the visible range at the matching resolution. The
    /// refine continues the ladder downwards: hop 64 with a 4096-point FFT,
    /// hop 32 with 2048, hop 16 with 1024 — the same fft/hop ratio the
    /// pyramid uses (64), so the picture looks the same, only sharper.
    private func updateRefine(provider: TileProvider) {
        guard provider.isAvailable, timeline.totalFrames > 0 else { return }
        // The resolution is measured in PIXELS, the same unit the level
        // picker uses (the drawable), so the two always agree.
        let viewWidth = Double(drawableSizePx.width > 1 ? drawableSizePx.width
                                                        : max(1, viewSizeInPoints.width))
        guard viewWidth > 1 else { return }
        let finestHop = max(1, provider.levelInfo(max(0, provider.numLevels - 1)).hop)
        let framesPerPixel = timeline.visibleFrames / viewWidth

        guard framesPerPixel < Double(finestHop) else {
            // The pyramid is enough at this zoom — drop the native-zoom
            // layer (it would be a coarser picture of the same data).
            if refineLayer != nil {
                refineLayer = nil
                requestRedraw()
            }
            return
        }

        // The hop: the largest power of two that still gives at least one
        // column per pixel.
        var hop = 1
        while Double(hop) * 2.0 <= framesPerPixel, hop < finestHop {
            hop *= 2
        }
        hop = max(Self.minRefineHop, min(hop, finestHop / 2))
        // The same fft/hop ratio the pyramid uses (64), clamped to what the
        // engine accepts (32…8192).
        let fft = min(8192, max(256, hop * 64))

        // The range: the visible window, snapped to the tile grid and padded
        // so a small scroll does not throw the layer away.
        let tileFrames = Double(NoctilioTiles.framesPerTile * hop)
        let margin = timeline.visibleFrames * 0.15
        let rawStart = timeline.startFrame - margin
        let rawEnd = timeline.endFrame + margin
        let t0 = max(0, Int(floor(rawStart / tileFrames)) * Int(tileFrames))
        let t1 = min(Int(timeline.totalFrames),
                     Int(ceil(rawEnd / tileFrames)) * Int(tileFrames))
        guard t1 > t0 else { return }

        // The current layer already covers this window at this resolution.
        if let layer = refineLayer, layer.hop == hop, layer.fftSize == fft,
           layer.t0 <= t0, layer.t1 >= t1 {
            return
        }
        guard !refineInFlight else { return }

        refineInFlight = true
        refineGeneration += 1
        let generation = refineGeneration
        refineQueue.async { [weak self] in
            guard let self else { return }
            var tiles: [RefinedTile] = []
            // The provider's answer is used: a refused refine must NOT
            // publish anything, and the in-flight flag has to be cleared
            // either way (otherwise the zoom would never try again).
            let accepted = provider.refine(t0: t0, t1: t1, fftSize: fft, hop: hop) { tile in
                tiles.append(tile)
            }
            DispatchQueue.main.async { [weak self] in
                guard let self, self.refineGeneration == generation else { return }
                self.refineInFlight = false
                guard accepted else { return }
                self.publishRefine(t0: t0, t1: t1, fft: fft, hop: hop, tiles: tiles)
            }
        }
    }

    /// Publish a finished native-zoom re-analysis: build its atlas and make
    /// it the layer on screen.
    private func publishRefine(t0: Int, t1: Int, fft: Int, hop: Int, tiles: [RefinedTile]) {
        guard !tiles.isEmpty else { return }
        let cols = (tiles.map { $0.tileX }.max() ?? 0) + 1
        let rows = (tiles.map { $0.tileY }.max() ?? 0) + 1
        let bins = fft / 2 + 1
        let atlasW = cols * NoctilioTiles.framesPerTile
        let atlasH = rows * NoctilioTiles.binsPerTile
        guard atlasW > 0, atlasH > 0 else { return }
        let desc = MTLTextureDescriptor.texture2DDescriptor(
            pixelFormat: .r8Unorm, width: atlasW, height: atlasH, mipmapped: false)
        desc.usage = [.shaderRead]
        guard let tex = metalDevice.makeTexture(descriptor: desc) else { return }

        // Upload every tile into the atlas. The tile layout is the same as
        // the pyramid's (x = time column, y = bin row, 128 bytes per row).
        for tile in tiles {
            let x = tile.tileX * NoctilioTiles.framesPerTile
            let y = tile.tileY * NoctilioTiles.binsPerTile
            let rowsToCopy = min(tile.binsUsed, NoctilioTiles.binsPerTile)
            guard x >= 0, y >= 0, rowsToCopy > 0,
                  x + NoctilioTiles.framesPerTile <= atlasW,
                  y + rowsToCopy <= atlasH else { continue }
            tile.values.withUnsafeBytes { raw in
                guard let base = raw.baseAddress else { return }
                tex.replace(region: MTLRegionMake2D(x, y, NoctilioTiles.framesPerTile, rowsToCopy),
                            mipmapLevel: 0,
                            withBytes: base,
                            bytesPerRow: NoctilioTiles.framesPerTile)
            }
        }

        let layer = RefineLayer()
        // The engine's own first tile frame is the truth (the analysis
        // window may start half an FFT before the requested range).
        layer.t0 = tiles.map { $0.t0Frame }.min() ?? t0
        layer.t1 = t1
        layer.hop = hop
        layer.fftSize = fft
        layer.bins = bins
        layer.rows = rows
        layer.cols = cols
        layer.atlas = tex
        refineLayer = layer
        refineLayerCount += 1
        requestRedraw()
    }

    /// Draw the native-zoom layer over the pyramid picture.
    ///
    /// It is drawn LAST: the re-analysis is the sharpest data available for
    /// that range, so it covers the stretched pyramid tier underneath.
    private func drawRefineLayer(enc: MTLRenderCommandEncoder) {
        guard let layer = refineLayer, let atlas = layer.atlas,
              layer.cols > 0, layer.rows > 0 else { return }
        let frame0 = Double(layer.t0)
        let frame1 = Double(layer.t0 + layer.cols * NoctilioTiles.framesPerTile * layer.hop)
        guard frame1 > frame0 else { return }
        let visStart = max(frame0, timeline.startFrame)
        let visEnd = min(frame1, timeline.endFrame)
        guard visEnd > visStart else { return }
        let u0 = Float((visStart - frame0) / (frame1 - frame0))
        let u1 = Float((visEnd - frame0) / (frame1 - frame0))

        let bins = Double(layer.bins)
        let bandBinLo = 0.0
        let bandBinHi = Double(layer.rows * NoctilioTiles.binsPerTile) - 1
        let bandU0 = scale.worldU(linearFraction: bandBinLo / (bins - 1), nyquist: mappingNyquist)
        let bandU1 = scale.worldU(linearFraction: bandBinHi / (bins - 1), nyquist: mappingNyquist)
        let uLo = max(bandU0, centerFreq - freqSpan / 2.0)
        let uHi = min(bandU1, centerFreq + freqSpan / 2.0)
        guard uHi > uLo else { return }

        let fLo = scale.linearFraction(worldU: uLo, nyquist: mappingNyquist)
        let fHi = scale.linearFraction(worldU: uHi, nyquist: mappingNyquist)
        let b0 = max(bandBinLo, min(bandBinHi, fLo * (bins - 1)))
        let b1 = max(b0, min(bandBinHi, fHi * (bins - 1)))
        let fmin = FrequencyScale.logFloorFraction(nyquist: mappingNyquist)
        var params = MapParams(
            mode: (scale == .linear || fmin <= 0) ? 0 : 1,
            fmin: Float(fmin),
            fLo: Float(fLo),
            fHi: Float(fHi),
            v0: Float(b0 / Double(atlas.height)),
            v1: Float((b1 + 1) / Double(atlas.height)))

        let (nx0, ny0) = ndc(frame: visStart, freq: uLo)
        let (nx1, ny1) = ndc(frame: visEnd, freq: uHi)
        let verts: [Vertex] = [
            Vertex(x: nx0, y: ny0, u: u0, v: Float(uLo)),
            Vertex(x: nx1, y: ny0, u: u1, v: Float(uLo)),
            Vertex(x: nx0, y: ny1, u: u0, v: Float(uHi)),
            Vertex(x: nx1, y: ny1, u: u1, v: Float(uHi)),
        ]
        enc.setRenderPipelineState(pipelineSpectrogram)
        enc.setFragmentTexture(atlas, index: 0)
        enc.setFragmentTexture(lutTexture, index: 1)
        withUnsafeBytes(of: &params) { raw in
            enc.setFragmentBytes(raw.baseAddress!, length: raw.count, index: 0)
        }
        verts.withUnsafeBytes { raw in
            enc.setVertexBytes(raw.baseAddress!, length: raw.count, index: 0)
        }
        enc.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4)
        drawCallCount += 1
    }

    /// Upload and publish any tiles the provider already has for the visible
    /// ranges (regions requested earlier but computed asynchronously). A
    /// partially-finished paging request therefore displays incrementally
    /// instead of waiting for the whole range. Idempotent: already-published
    /// bands are skipped, so a redraw that finds no NEW tiles requests no
    /// further redraws (no tight loop).
    func uploadAvailableChunks(provider: TileProvider) {
        let levels = [pickedLevel, pickedLevel - 1].filter { $0 >= 0 }
        for level in levels {
            guard Self.tileCount(provider: provider, level: level) > 0 else { continue }
            guard let (cols, rows) = visibleTileRange(provider: provider, level: level) else { continue }
            let chunkFirst = cols.lowerBound / Self.colTilesPerChunk
            let chunkLast = cols.upperBound / Self.colTilesPerChunk
            for chunk in chunkFirst...chunkLast {
                uploadChunk(provider: provider, level: level, chunk: chunk,
                            colRange: cols, rowRange: rows)
            }
        }
    }

    // MARK: - Level selection (mirrors noctilio_spectro_pick_level)

    private func refreshLevels(provider: TileProvider, pixelsW: Float, pixelsH: Float) {
        let sr = Double(provider.sampleRate)
        guard sr > 0 else { return }
        let nyquist = sr / 2.0
        let spanSeconds = Float(timeline.visibleFrames / sr)
        // The TOP of the view, in real Hz — the scale turns the world-u
        // window back into a frequency before it is handed to the engine.
        let fmax = Float(scale.hz(worldU: centerFreq + freqSpan / 2.0, nyquist: mappingNyquist))
        pickedLevel = provider.pickLevel(
            pixelsW: pixelsW,
            pixelsH: pixelsH,
            spanSeconds: spanSeconds,
            fmaxHz: fmax)
        pickedLevel = min(max(0, pickedLevel), provider.numLevels - 1)
        // Never point the primary paging level at a tier with ZERO complete
        // tiles (short files have none at coarse levels — that is the C
        // contract, not an error): walk finer until real data exists.
        while Self.tileCount(provider: provider, level: pickedLevel) == 0,
              pickedLevel < provider.numLevels - 1 {
            pickedLevel += 1
        }

        // "The request needs more detail than the pyramid holds": the finest
        // tier can no longer supply one value per pixel.
        let finest = provider.levelInfo(provider.numLevels - 1)
        let visibleCols = spanSeconds * Float(provider.sampleRate) / Float(finest.hop)
        let visibleBins = Float(finest.bins) * min(1.0, max(0.001, fmax / Float(nyquist)))
        detailLimited = (pickedLevel == provider.numLevels - 1)
            && (visibleCols < Float(max(1, drawableSizePx.width))
                || visibleBins < Float(max(1, drawableSizePx.height)))
    }

    // MARK: - Tile ⇄ column arithmetic (unit-safe; verified by --selftest)

    /// Time COLUMNS at a level: one column per hop-sized STFT window, 128
    /// columns to a tile. Derived from the stream geometry (positionFrames +
    /// levelInfo) — never from a tile count, so the two units cannot be
    /// confused again.
    static func totalColumns(provider: TileProvider, level: Int) -> Int {
        let info = provider.levelInfo(level)
        guard provider.positionFrames >= info.fftSize else { return 0 }
        return (provider.positionFrames - info.fftSize) / info.hop + 1
    }

    /// Tiles along the time axis at a level: floor(columns / 128), mirroring
    /// noctilio_spectro_tiles_x — only COMPLETE 128-column tiles exist, so a
    /// coarse level of a short file legitimately has zero tiles.
    static func tileCount(provider: TileProvider, level: Int) -> Int {
        Self.totalColumns(provider: provider, level: level) / NoctilioTiles.framesPerTile
    }

    /// Column width of a published tile: ALWAYS 128 — the C engine only
    /// publishes tiles exactly NOCTILIO_TILE_FRAMES wide. 0 outside the
    /// level's tile range.
    static func tileColumns(ofTile tileX: Int, provider: TileProvider, level: Int) -> Int {
        guard tileX >= 0, tileX < Self.tileCount(provider: provider, level: level) else { return 0 }
        return NoctilioTiles.framesPerTile
    }

    /// The tile indices one chunk covers (TILE units). nil when the chunk is
    /// entirely past the end of the level.
    static func chunkTileRange(provider: TileProvider, level: Int, chunk: Int) -> ClosedRange<Int>? {
        let c0 = chunk * Self.colTilesPerChunk
        let last = Self.tileCount(provider: provider, level: level) - 1
        guard last >= c0 else { return nil }
        return c0...min(last, c0 + Self.colTilesPerChunk - 1)
    }

    /// Atlas width in COLUMNS for a chunk: every tile in the chunk is exactly
    /// framesPerTile wide, so this is (tiles in chunk) × 128 — a pixel
    /// dimension, never a tile count.
    static func atlasWidthColumns(provider: TileProvider, level: Int, chunk: Int) -> Int {
        guard let range = Self.chunkTileRange(provider: provider, level: level, chunk: chunk) else { return 0 }
        let c0 = chunk * Self.colTilesPerChunk
        return (range.upperBound - c0 + 1) * NoctilioTiles.framesPerTile
    }

    // MARK: - Demand paging

    private func requestMissingChunks(provider: TileProvider) {
        accessCounter += 1
        let levels = [pickedLevel, pickedLevel - 1].filter { $0 >= 0 }
        for level in levels {
            guard Self.tileCount(provider: provider, level: level) > 0 else { continue }
            guard let (cols, rows) = visibleTileRange(provider: provider, level: level) else { continue }
            let chunkFirst = cols.lowerBound / Self.colTilesPerChunk
            let chunkLast = cols.upperBound / Self.colTilesPerChunk
            for chunk in chunkFirst...chunkLast {
                ensureChunk(provider: provider, level: level, chunk: chunk, visibleCols: cols, visibleRows: rows)
            }
        }
    }

    private func ensureChunk(provider: TileProvider, level: Int, chunk: Int,
                             visibleCols: ClosedRange<Int>, visibleRows: ClosedRange<Int>) {
        let key = ChunkKey(level: level, chunk: chunk)
        let state = chunks[key] ?? {
            let s = ChunkState()
            chunks[key] = s
            return s
        }()
        state.lastAccess = accessCounter

        // Tiles of this chunk (TILE indices, never columns).
        let c0 = chunk * Self.colTilesPerChunk
        guard let chunkRange = Self.chunkTileRange(provider: provider, level: level, chunk: chunk),
              visibleCols.lowerBound <= chunkRange.upperBound,
              visibleCols.upperBound >= chunkRange.lowerBound else { return }
        let c1 = chunkRange.upperBound
        let needCols = max(visibleCols.lowerBound, c0)...min(visibleCols.upperBound, c1)
        let needRows = visibleRows   // intersect rows of the request with the level's

        // Already fully covered by a band?
        for band in state.bands {
            if band.colFirst <= needCols.lowerBound, band.colLast >= needCols.upperBound,
               band.rowFirst <= needRows.lowerBound, band.rowLast >= needRows.upperBound {
                return
            }
        }

        let rowKey = "\(needRows.lowerBound)-\(needRows.upperBound)"
        let eKey = EnsureKey(level: level, chunk: chunk, rows: rowKey)
        guard !pendingEnsures.contains(eKey) else { return }
        pendingEnsures.insert(eKey)

        provider.ensureTiles(level: level, tileCols: needCols, tileRows: needRows) { [weak self] in
            guard let self else { return }
            self.pendingEnsures.remove(eKey)
            self.uploadChunk(provider: provider, level: level, chunk: chunk,
                             colRange: needCols, rowRange: needRows)
        }
    }

    private func uploadChunk(provider: TileProvider, level: Int, chunk: Int,
                             colRange: ClosedRange<Int>, rowRange: ClosedRange<Int>) {
        let key = ChunkKey(level: level, chunk: chunk)
        let state = chunks[key]
        guard let state else { return }
        state.lastAccess = accessCounter

        // ALREADY COVERED: the bands published for this chunk already span
        // the requested range, so there is nothing to upload.
        //
        // This early-out matters: uploadChunk runs for every visible chunk on
        // EVERY frame, and without it the scan below walked every tile of
        // every visible row (thousands of C calls per frame) only to
        // rediscover that the data was already there.
        let wantColLo = max(colRange.lowerBound, chunk * Self.colTilesPerChunk)
        let wantColHi = min(colRange.upperBound, chunk * Self.colTilesPerChunk + Self.colTilesPerChunk - 1)
        if wantColLo <= wantColHi {
            // A band covers ONE tile row, so the range is covered when every
            // requested row already has a band spanning the requested
            // columns.
            var covered = true
            for row in rowRange {
                let rowCovered = state.bands.contains { band in
                    band.rowFirst == row && band.rowLast == row
                        && band.colFirst <= wantColLo && band.colLast >= wantColHi
                }
                if !rowCovered { covered = false; break }
            }
            if covered { return }
        }

        let totalRows = provider.tilesY(at: level)
        let c0 = chunk * Self.colTilesPerChunk
        // Atlas width is a COLUMN (pixel) count: every tile in the chunk is
        // exactly 128 columns wide. Never derived from a tile count.
        let atlasWidthCols = max(1, Self.atlasWidthColumns(provider: provider, level: level, chunk: chunk))

        if state.atlas == nil {
            let desc = MTLTextureDescriptor.texture2DDescriptor(
                pixelFormat: .r8Unorm,
                width: atlasWidthCols,
                height: max(1, totalRows * NoctilioTiles.binsPerTile),
                mipmapped: false)
            desc.usage = [.shaderRead]
            guard let tex = device.makeTexture(descriptor: desc) else { return }
            state.atlas = tex
        }
        guard let atlas = state.atlas else { return }

        // Publish per AVAILABLE region (Bug 4): a band is committed for each
        // contiguous run of tiles that actually exist in a tile-row. What HAS
        // been computed is drawn immediately; still-missing tiles simply stay
        // clear — "not yet computed", never fabricated silence. The old
        // all-or-nothing `uploaded == expected` left the screen blank until
        // an entire chunk finished.
        let colLo = max(colRange.lowerBound, c0)
        let colHi = min(colRange.upperBound, c0 + Self.colTilesPerChunk - 1)
        for row in rowRange {
            var col = colLo
            while col <= colHi {
                guard provider.tile(level: level, tileX: col, tileY: row) != nil else {
                    col += 1
                    continue
                }
                var runEnd = col
                while runEnd < colHi,
                      provider.tile(level: level, tileX: runEnd + 1, tileY: row) != nil {
                    runEnd += 1
                }
                let band = Band(colFirst: col, colLast: runEnd, rowFirst: row, rowLast: row)
                if state.bands.contains(band) {
                    col = runEnd + 1
                    continue
                }
                // Upload the run (a contiguous region in the atlas).
                for tx in col...runEnd {
                    guard let fetch = provider.tile(level: level, tileX: tx, tileY: row) else { continue }
                    let colPx = (tx - c0) * NoctilioTiles.framesPerTile
                    let rowPx = row * NoctilioTiles.binsPerTile
                    fetch.values.withUnsafeBytes { raw in
                        atlas.replace(
                            region: MTLRegionMake2D(colPx, rowPx,
                                                    Self.tileColumns(ofTile: tx, provider: provider, level: level),
                                                    fetch.meta.binsUsed),
                            mipmapLevel: 0,
                            withBytes: raw.baseAddress!,
                            bytesPerRow: NoctilioTiles.framesPerTile)   // row stride 128 — the C layout
                    }
                }
                state.bands.append(band)
                state.bands.sort { ($0.rowFirst, $0.colFirst) < ($1.rowFirst, $1.colFirst) }
                // Fresh pixels are on screen: with enableSetNeedsDisplay the
                // MTKView only repaints when marked dirty, so the async upload
                // path must request the next draw (Bug 1).
                requestRedraw()
                col = runEnd + 1
            }
        }

        // LRU eviction of atlas chunks (values stay in the provider's cache).
        if chunks.count > maxChunks {
            let oldest = chunks.min { $0.value.lastAccess < $1.value.lastAccess }
            if let oldest, oldest.value !== state {
                chunks.removeValue(forKey: oldest.key)
            }
        }
    }

    // MARK: - The visible tile range (computed in world-u, then in bins)

    /// The BIN range of the visible window at a level. The window lives in
    /// world u; the engine's tiles live in linear bins, so the window is
    /// converted BACK to bins through the scale's inverse mapping (which is
    /// monotone for both scales).
    func visibleBinRange(bins: Double) -> (lower: Double, upper: Double) {
        let uLo = centerFreq - freqSpan / 2.0
        let uHi = centerFreq + freqSpan / 2.0
        let fLo = scale.linearFraction(worldU: uLo, nyquist: mappingNyquist)
        let fHi = scale.linearFraction(worldU: uHi, nyquist: mappingNyquist)
        let lo = max(0, min(bins - 1, fLo * (bins - 1)))
        let hi = max(0, min(bins - 1, fHi * (bins - 1)))
        return (min(lo, hi), max(lo, hi))
    }

    /// Tiles (inclusive ranges) intersecting the current view at `level`.
    func visibleTileRange(provider: TileProvider, level: Int) -> (ClosedRange<Int>, ClosedRange<Int>)? {
        let info = provider.levelInfo(level)
        // The TIME axis here is in TILE units (each tile = 128 columns), so
        // the clamp bound is the level's TILE count, never its column count.
        // Clamping tile indices against the column count made every level
        // appear 128× wider than it is and broke band publication.
        let tileCountX = Self.tileCount(provider: provider, level: level)
        let totalRows = provider.tilesY(at: level)
        guard tileCountX > 0, totalRows > 0 else { return nil }

        let x0 = timeline.startFrame
        let x1 = timeline.endFrame
        let c0f = (x0 - Double(info.fftSize) / 2.0) / Double(info.hop)
        let c1f = (x1 - Double(info.fftSize) / 2.0) / Double(info.hop)
        let t0 = Int(floor(c0f / 128.0))
        let t1 = Int(floor(c1f / 128.0))
        guard t1 >= 0 else { return nil }
        let tc0 = max(0, min(t0, tileCountX - 1))
        let tc1 = max(0, min(t1, tileCountX - 1))
        guard tc0 <= tc1 else { return nil }

        // The FREQUENCY axis: world u → linear bins (never the raw u).
        let bins = Double(info.bins)
        let visible = visibleBinRange(bins: bins)
        let b0 = Int(floor(visible.lower))
        let b1 = Int(ceil(visible.upper))
        let r0 = max(0, min(b0 / 128, totalRows - 1))
        let r1 = max(0, min(b1 / 128, totalRows - 1))
        guard r0 <= r1 else { return nil }
        return (tc0...tc1, r0...r1)
    }

    // MARK: - Drawing

    private struct Vertex {
        var x: Float, y: Float, u: Float, v: Float
    }

    /// The fragment-shader mapping parameters — the Swift mirror of
    /// `MapParams` in the Metal source. Six floats, 24 bytes, matching the
    /// Metal struct's layout exactly.
    private struct MapParams {
        var mode: Float
        var fmin: Float
        var fLo: Float
        var fHi: Float
        var v0: Float
        var v1: Float
    }

    /// NDC transform for a world point (time axis from the shared timeline,
    /// frequency in world u).
    func ndc(frame: Double, freq: Double) -> (Float, Float) {
        let center = timeline.startFrame + timeline.visibleFrames / 2.0
        let nx = (frame - center) / timeline.visibleFrames * 2.0
        let ny = frequencyWindow.ndcY(forU: freq)
        return (Float(nx), Float(ny))
    }

    /// Split the visible world-u range into pieces small enough that the
    /// bin→u mapping is linear enough for a straight quad. In linear mode
    /// one piece is exact; in log mode the mapping is curved, so the range
    /// is cut into pieces of at most 2 % of the panel height.
    ///
    /// HISTORICAL: this was how the curved mapping was done — on the CPU,
    /// with one draw call per piece (hundreds per frame). The mapping is
    /// now done in the FRAGMENT shader (see SpectrogramShaders.MapParams),
    /// so a band is ONE draw call. The helper is kept only as the reference
    /// implementation of the mapping the shader reproduces.
    @available(*, unavailable, message: "The fragment shader does the mapping now")
    private func uPieces(uLo: Double, uHi: Double) -> [(Double, Double)] {
        guard uHi > uLo else { return [(uLo, uHi)] }
        guard scale != .linear else { return [(uLo, uHi)] }
        let steps = max(1, Int(ceil((uHi - uLo) / 0.02)))
        var out: [(Double, Double)] = []
        out.reserveCapacity(steps)
        for i in 0..<steps {
            let a = uLo + (uHi - uLo) * Double(i) / Double(steps)
            let b = uLo + (uHi - uLo) * Double(i + 1) / Double(steps)
            out.append((a, b))
        }
        return out
    }

    func drawTileData(enc: MTLRenderCommandEncoder, provider: TileProvider) {
        guard provider.isAvailable else { return }
        enc.setRenderPipelineState(pipelineSpectrogram)
        enc.setFragmentTexture(lutTexture, index: 1)

        // Draw coarser fallback first, finer tiers over it: progressive
        // refinement with real values at every tier.
        let levels = [pickedLevel - 1, pickedLevel].filter { $0 >= 0 }
        for level in levels {
            guard let (cols, rows) = visibleTileRange(provider: provider, level: level) else { continue }
            let info = provider.levelInfo(level)
            let bins = Double(info.bins)
            let chunkFirst = cols.lowerBound / Self.colTilesPerChunk
            let chunkLast = cols.upperBound / Self.colTilesPerChunk
            for chunk in chunkFirst...chunkLast {
                guard let state = chunks[ChunkKey(level: level, chunk: chunk)],
                      let atlas = state.atlas else { continue }
                state.lastAccess = accessCounter
                let c0 = chunk * Self.colTilesPerChunk
                for band in state.bands where band.colLast >= cols.lowerBound && band.colFirst <= cols.upperBound {
                    enc.setFragmentTexture(atlas, index: 0)
                    let colStart = max(band.colFirst, cols.lowerBound, c0)
                    let colEnd = min(band.colLast, cols.upperBound, c0 + Self.colTilesPerChunk - 1)
                    let rowStart = max(band.rowFirst, rows.lowerBound)
                    let rowEnd = min(band.rowLast, rows.upperBound)
                    guard colStart <= colEnd, rowStart <= rowEnd else { continue }

                    // World rect of the visible part of this band (time).
                    let frame0 = Double(colStart * NoctilioTiles.framesPerTile) * Double(info.hop)
                    let frame1 = Double((colEnd + 1) * NoctilioTiles.framesPerTile) * Double(info.hop)

                    // UV within the atlas (x = time, y = bin).
                    let atlasW = Double(atlas.width)
                    let atlasH = Double(atlas.height)
                    let u0 = Double((colStart - c0) * NoctilioTiles.framesPerTile) / atlasW
                    let u1 = Double((colEnd + 1 - c0) * NoctilioTiles.framesPerTile) / atlasW

                    // The vertical (frequency) mapping goes through the
                    // scale: a tile row is linear in Hz, the panel is not.
                    // The band's world-u range is cut into pieces and each
                    // piece samples exactly the bins it covers.
                    let bandBinLo = Double(rowStart * NoctilioTiles.binsPerTile)
                    let bandBinHi = Double((rowEnd + 1) * NoctilioTiles.binsPerTile) - 1
                    let bandU0 = scale.worldU(linearFraction: bandBinLo / (bins - 1), nyquist: mappingNyquist)
                    let bandU1 = scale.worldU(linearFraction: bandBinHi / (bins - 1), nyquist: mappingNyquist)
                    let uLo = max(bandU0, centerFreq - freqSpan / 2.0)
                    let uHi = min(bandU1, centerFreq + freqSpan / 2.0)
                    guard uHi > uLo else { continue }

                    // ONE draw call per band: the FRAGMENT shader applies the
                    // logarithmic world-u → bin mapping (see
                    // SpectrogramShaders.MapParams). The vertex stage carries
                    // the world-u (which is linear in screen space) and the
                    // fragment stage turns it into the atlas row.
                    //
                    // This replaced a CPU-side split of the band into dozens
                    // of 2 %-tall pieces — one draw call each, hundreds per
                    // frame, which is what made the app feel slow.
                    let fLo = scale.linearFraction(worldU: uLo, nyquist: mappingNyquist)
                    let fHi = scale.linearFraction(worldU: uHi, nyquist: mappingNyquist)
                    let b0 = max(bandBinLo, min(bandBinHi, fLo * (bins - 1)))
                    let b1 = max(b0, min(bandBinHi, fHi * (bins - 1)))
                    let fmin = FrequencyScale.logFloorFraction(nyquist: mappingNyquist)
                    // The A/B number: what this band would have cost with
                    // the old CPU-side piecewise mapping.
                    if scale != .linear {
                        legacyPiecewiseDrawCallCount += max(1, Int(ceil((uHi - uLo) / 0.02)))
                    } else {
                        legacyPiecewiseDrawCallCount += 1
                    }
                    var params = MapParams(
                        mode: (scale == .linear || fmin <= 0) ? 0 : 1,
                        fmin: Float(fmin),
                        fLo: Float(fLo),
                        fHi: Float(fHi),
                        v0: Float(b0 / atlasH),
                        v1: Float((b1 + 1) / atlasH))

                    let (nx0, ny0) = ndc(frame: frame0, freq: uLo)
                    let (nx1, ny1) = ndc(frame: frame1, freq: uHi)
                    let verts: [Vertex] = [
                        Vertex(x: nx0, y: ny0, u: Float(u0), v: Float(uLo)),
                        Vertex(x: nx1, y: ny0, u: Float(u1), v: Float(uLo)),
                        Vertex(x: nx0, y: ny1, u: Float(u0), v: Float(uHi)),
                        Vertex(x: nx1, y: ny1, u: Float(u1), v: Float(uHi)),
                    ]
                    withUnsafeBytes(of: &params) { raw in
                        enc.setFragmentBytes(raw.baseAddress!, length: raw.count, index: 0)
                    }
                    verts.withUnsafeBytes { raw in
                        enc.setVertexBytes(raw.baseAddress!, length: raw.count, index: 0)
                    }
                    enc.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4)
                    drawCallCount += 1

                }
            }
        }
    }

    private func quadVerts(f0: Double, f1: Double, fr0: Double, fr1: Double) -> [Vertex] {
        let (nx0, ny0) = ndc(frame: f0, freq: fr0)
        let (nx1, ny1) = ndc(frame: f1, freq: fr1)
        return [
            Vertex(x: nx0, y: ny0, u: 0, v: 0),
            Vertex(x: nx1, y: ny0, u: 0, v: 0),
            Vertex(x: nx0, y: ny1, u: 0, v: 0),
            Vertex(x: nx1, y: ny1, u: 0, v: 0),
        ]
    }

    private func drawOverlays(enc: MTLRenderCommandEncoder, provider: TileProvider) {
        enc.setRenderPipelineState(pipelineSolid)

        // Loop region highlight (from the shared timeline).
        if let loop = timeline.loopRegion, loop.end > loop.start, provider.positionFrames > 0 {
            let start = loop.start
            let end = loop.end
            // Translucent fill over the full height.
            var color = SIMD4<Float>(0.25, 0.62, 0.92, 0.10)
            let fill = quadVerts(f0: start, f1: end, fr0: 0, fr1: 1)
            drawQuad(enc: enc, verts: fill, color: &color)

            // Edges.
            color = SIMD4<Float>(0.25, 0.62, 0.92, 0.55)
            drawQuad(enc: enc, verts: quadVerts(f0: start - 0.3, f1: start + 0.3, fr0: 0, fr1: 1), color: &color)
            drawQuad(enc: enc, verts: quadVerts(f0: end - 0.3, f1: end + 0.3, fr0: 0, fr1: 1), color: &color)
        }

        // Playhead (from the shared timeline).
        let frame = timeline.playheadFrame
        if frame >= 0, provider.positionFrames > 0 {
            let ptsPerFrame = viewSizeInPoints.width > 0 ? timeline.visibleFrames / Double(viewSizeInPoints.width) : 1
            let half = max(0.5, ptsPerFrame * 0.6)
            var color = SIMD4<Float>(0.96, 0.94, 0.88, 0.8)
            drawQuad(enc: enc, verts: quadVerts(f0: frame - half, f1: frame + half, fr0: 0, fr1: 1), color: &color)
        }
    }

    private func drawQuad(enc: MTLRenderCommandEncoder, verts: [Vertex], color: inout SIMD4<Float>) {
        verts.withUnsafeBytes { raw in
            enc.setVertexBytes(raw.baseAddress!, length: raw.count, index: 0)
        }
        withUnsafeBytes(of: &color) { raw in
            enc.setFragmentBytes(raw.baseAddress!, length: raw.count, index: 1)
        }
        enc.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4)
        drawCallCount += 1
    }
}
