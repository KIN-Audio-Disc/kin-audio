//
// SpectrumAxisView.swift
// CassettePlayer
//
// The AXES of the spectrogram: the frequency gutter, the time ruler, the dB
// legend and the grid that is drawn over the canvas.
//
// WHY THIS FILE EXISTS
//   The spectrogram was a bare Metal view: a flat navy rectangle with a
//   440 Hz tone in the bottom 2 % of it and NO indication of what the
//   picture meant. These four views give it back its axes — and they read
//   the SAME renderer state (centre/span/scale) and the SAME timeline
//   state (startFrame/visibleFrames) as the picture, using the shared
//   FrequencyWindow mapping, so a tick always lands on the pixel it
//   describes.
//
// NOTHING IS DECORATIVE-ONLY: the legend's ramp is the very LUT the
// fragment shader applies to the tile values, and the frequency scale is the
// very scale the renderer maps the tiles through.
//
// All of these views are PURE DECORATION: they never take a mouse or a
// scroll event (hitTest returns nil), so the spectrum keeps every gesture.

import AppKit

// MARK: - Shared tick arithmetic

/// The tick positions shared by the axis views and the grid overlay — ONE
/// computation, so a grid rule and its label can never disagree.
enum SpectrumAxisTicks {

    /// The musical frequency ladder the axis marks. Octaves plus the 3/5
    /// series (so 50/100/200/500/1k/2k/5k/10k/20k are all in there).
    static let frequencyLadder: [Double] = [
        20, 25, 30, 40, 50, 60, 80, 100, 125, 150, 200, 250, 300, 400, 500,
        600, 800, 1000, 1250, 1500, 2000, 2500, 3000, 4000, 5000, 6000, 8000,
        10000, 12000, 15000, 20000,
    ]

    /// The labelled frequency marks that fall inside the visible window, in
    /// view y (0 = the BOTTOM of the canvas — AppKit views are not flipped).
    static func frequencyMarks(renderer: SpectrogramRenderer, height: CGFloat) -> [(hz: Double, y: CGFloat)] {
        let nyquist = renderer.mappingNyquist
        guard nyquist > 0, height > 0 else { return [] }
        let window = renderer.frequencyWindow
        let scale = renderer.scale
        var out: [(hz: Double, y: CGFloat)] = []
        var lastY = -CGFloat.greatestFiniteMagnitude
        for hz in frequencyLadder {
            guard hz <= nyquist else { continue }
            let u = scale.worldU(linearFraction: hz / nyquist, nyquist: nyquist)
            guard u >= window.bottomU - 1e-9, u <= window.topU + 1e-9 else { continue }
            let y = window.viewY(forU: u, height: height)
            guard y >= 0, y <= height else { continue }
            // Never let two labels collide (the ladder is walked upwards).
            guard y - lastY >= 15 else { continue }
            lastY = y
            out.append((hz: hz, y: y))
        }
        return out
    }

    /// A "nice" tick step (in seconds) for a visible span.
    static func niceStep(seconds: Double, maxTicks: Int = 8) -> Double {
        let candidates: [Double] = [0.01, 0.02, 0.05, 0.1, 0.2, 0.5, 1, 2, 5, 10, 15, 30,
                                    60, 120, 300, 600, 900, 1800, 3600]
        for c in candidates where seconds / c <= Double(maxTicks) {
            return c
        }
        return candidates.last ?? 1
    }

    /// The time marks that fall inside the visible window, in view x.
    static func timeMarks(timeline: TimelineModel, sampleRate: Int, width: CGFloat) -> [(seconds: Double, x: CGFloat)] {
        guard sampleRate > 0, width > 0, timeline.visibleFrames > 0 else { return [] }
        let sr = Double(sampleRate)
        let span = timeline.visibleFrames / sr
        let step = niceStep(seconds: span)
        let startSeconds = timeline.startFrame / sr
        var out: [(seconds: Double, x: CGFloat)] = []
        var t = (startSeconds / step).rounded(.up) * step
        var guardCount = 0
        while t <= startSeconds + span, guardCount < 200 {
            guardCount += 1
            let x = timeline.xPosition(forFrame: t * sr, viewWidth: width)
            if x >= 0, x <= width {
                out.append((seconds: t, x: x))
            }
            t += step
        }
        return out
    }

    /// "m:ss" (or "h:mm:ss" for long tapes).
    static func timeLabel(_ seconds: Double) -> String {
        let total = max(0, Int(seconds.rounded()))
        let h = total / 3600
        let m = (total % 3600) / 60
        let s = total % 60
        if h > 0 { return String(format: "%d:%02d:%02d", h, m, s) }
        return String(format: "%d:%02d", m, s)
    }
}

// MARK: - Decoration base

/// Base class for the axis / legend / overlay views: pure decoration, never
/// an event target (so the spectrum keeps every gesture).
class SpectrumDecorationView: NSView {
    override func hitTest(_ point: NSPoint) -> NSView? { nil }
}

// MARK: - Frequency axis (the left gutter)

/// The frequency-axis gutter: labelled octave/decade marks for the current
/// scale and zoom, drawn in the theme's secondary colour with hairline
/// ticks.
final class FrequencyAxisView: SpectrumDecorationView {
    private let renderer: SpectrogramRenderer

    init(renderer: SpectrogramRenderer) {
        self.renderer = renderer
        super.init(frame: .zero)
    }

    @available(*, unavailable)
    required init(coder: NSCoder) { fatalError("init(coder:) is not available") }

    override func draw(_ dirtyRect: NSRect) {
        DeckTheme.Color.panelSunken.setFill()
        NSBezierPath(rect: bounds).fill()

        // The unit caption, so the numbers are not a mystery. (AppKit views
        // are not flipped: y = 0 is the bottom, so the caption goes at the
        // top of the gutter with y = height − 12.)
        let caption = "Hz"
        let captionAttrs: [NSAttributedString.Key: Any] = [
            .font: DeckTheme.Font.ui(8),
            .foregroundColor: DeckTheme.Color.textTertiary,
        ]
        (caption as NSString).draw(at: NSPoint(x: 4, y: max(0, bounds.height - 12)),
                                   withAttributes: captionAttrs)

        let attrs: [NSAttributedString.Key: Any] = [
            .font: DeckTheme.Font.ui(9),
            .foregroundColor: DeckTheme.Color.textSecondary,
        ]

        for mark in SpectrumAxisTicks.frequencyMarks(renderer: renderer, height: bounds.height) {
            // Hairline tick at the gutter's right edge.
            let tick = NSBezierPath()
            tick.move(to: NSPoint(x: bounds.width - 5, y: mark.y))
            tick.line(to: NSPoint(x: bounds.width, y: mark.y))
            DeckTheme.Color.gridStrong.setStroke()
            tick.lineWidth = DeckTheme.Metric.hairline
            tick.stroke()

            // Right-aligned label, vertically centred on the mark (and kept
            // inside the gutter so the first/last label is never clipped).
            let label = FrequencyScale.formatHz(mark.hz)
            let size = (label as NSString).size(withAttributes: attrs)
            var y = mark.y - size.height / 2
            y = min(max(y, 0), max(0, bounds.height - size.height))
            (label as NSString).draw(at: NSPoint(x: max(2, bounds.width - 8 - size.width), y: y),
                                     withAttributes: attrs)        }

        // The separator between the gutter and the canvas.
        let sep = NSBezierPath()
        sep.move(to: NSPoint(x: bounds.width - DeckTheme.Metric.hairline, y: 0))
        sep.line(to: NSPoint(x: bounds.width - DeckTheme.Metric.hairline, y: bounds.height))
        DeckTheme.Color.separator.setStroke()
        sep.lineWidth = DeckTheme.Metric.hairline
        sep.stroke()
    }
}

// MARK: - Time ruler (under the canvas)

/// The time ruler: the visible span in m:ss, with the playhead and the loop
/// region marked.
final class TimeRulerView: SpectrumDecorationView {
    private let renderer: SpectrogramRenderer
    private let timeline: TimelineModel

    init(renderer: SpectrogramRenderer, timeline: TimelineModel) {
        self.renderer = renderer
        self.timeline = timeline
        super.init(frame: .zero)
    }

    @available(*, unavailable)
    required init(coder: NSCoder) { fatalError("init(coder:) is not available") }

    override func draw(_ dirtyRect: NSRect) {
        DeckTheme.Color.panelSunken.setFill()
        NSBezierPath(rect: bounds).fill()

        // Loop region (from the shared timeline).
        if let loop = timeline.loopRegion, loop.end > loop.start {
            let x0 = timeline.xPosition(forFrame: loop.start, viewWidth: bounds.width)
            let x1 = timeline.xPosition(forFrame: loop.end, viewWidth: bounds.width)
            DeckTheme.Color.loop.withAlphaComponent(0.18).setFill()
            NSBezierPath(rect: NSRect(x: x0, y: 0, width: max(0, x1 - x0), height: bounds.height)).fill()
        }

        let attrs: [NSAttributedString.Key: Any] = [
            .font: DeckTheme.Font.mono(9),
            .foregroundColor: DeckTheme.Color.textSecondary,
        ]

        for mark in SpectrumAxisTicks.timeMarks(timeline: timeline,
                                                sampleRate: renderer.sampleRate,
                                                width: bounds.width) {
            let tick = NSBezierPath()
            tick.move(to: NSPoint(x: mark.x, y: bounds.height - 5))
            tick.line(to: NSPoint(x: mark.x, y: bounds.height))
            DeckTheme.Color.gridStrong.setStroke()
            tick.lineWidth = DeckTheme.Metric.hairline
            tick.stroke()

            let label = SpectrumAxisTicks.timeLabel(mark.seconds)
            let size = (label as NSString).size(withAttributes: attrs)
            (label as NSString).draw(at: NSPoint(x: mark.x + 3, y: (bounds.height - 5 - size.height) / 2),
                                     withAttributes: attrs)
        }

        // Playhead marker.
        let px = timeline.xPosition(forFrame: timeline.playheadFrame, viewWidth: bounds.width)
        if px >= 0, px <= bounds.width {
            let marker = NSBezierPath()
            marker.move(to: NSPoint(x: px - 4, y: bounds.height - 6))
            marker.line(to: NSPoint(x: px + 4, y: bounds.height - 6))
            marker.line(to: NSPoint(x: px, y: bounds.height - 1))
            marker.close()
            DeckTheme.Color.playhead.setFill()
            marker.fill()
        }
    }
}

// MARK: - dB legend (the colour ramp's scale)

/// The dB legend: the very ramp the fragment shader applies to the tile
/// values, with its scale in dB. It lives in its own strip BELOW the
/// canvas, so it never covers the spectrum.
final class DBLegendView: SpectrumDecorationView {
    private let renderer: SpectrogramRenderer
    private var cachedLUT: [UInt8] = []
    private var cachedImage: NSImage?

    init(renderer: SpectrogramRenderer) {
        self.renderer = renderer
        super.init(frame: .zero)
    }

    @available(*, unavailable)
    required init(coder: NSCoder) { fatalError("init(coder:) is not available") }

    /// A 256×1 image of the ramp (rebuilt only when the ramp changes).
    private func rampImage() -> NSImage? {
        let lut = renderer.colormapLUT
        if cachedImage != nil, cachedLUT == lut { return cachedImage }
        guard lut.count == 256 * 4 else { return nil }
        guard let rep = NSBitmapImageRep(bitmapDataPlanes: nil,
                                         pixelsWide: 256, pixelsHigh: 1,
                                         bitsPerSample: 8, samplesPerPixel: 4,
                                         hasAlpha: true, isPlanar: false,
                                         colorSpaceName: .deviceRGB,
                                         bytesPerRow: 256 * 4, bitsPerPixel: 32) else {
            return nil
        }
        if let dst = rep.bitmapData {
            dst.update(from: lut, count: lut.count)
        }
        let image = NSImage(size: NSSize(width: 256, height: 1))
        image.addRepresentation(rep)
        cachedLUT = lut
        cachedImage = image
        return image
    }

    override func draw(_ dirtyRect: NSRect) {
        DeckTheme.Color.panelSunken.setFill()
        NSBezierPath(rect: bounds).fill()

        let pad = CGFloat(4)
        let rampHeight: CGFloat = 8
        let rampRect = NSRect(x: pad, y: bounds.height - rampHeight - 2,
                              width: max(0, bounds.width - pad * 2), height: rampHeight)

        if let image = rampImage() {
            image.draw(in: rampRect,
                       from: NSRect(x: 0, y: 0, width: 256, height: 1),
                       operation: .copy,
                       fraction: 1.0)
        } else {
            DeckTheme.Color.grid.setFill()
            NSBezierPath(rect: rampRect).fill()
        }

        // The scale of the ramp, in dB.
        let lo = Double(renderer.dbFloor)
        let hi = Double(renderer.dbCeil)
        let attrs: [NSAttributedString.Key: Any] = [
            .font: DeckTheme.Font.mono(8),
            .foregroundColor: DeckTheme.Color.textTertiary,
        ]
        let left = String(format: "%.0f", lo)
        let right = String(format: "%.0f", hi)
        let mid = String(format: "%.0f", (lo + hi) / 2)
        (left as NSString).draw(at: NSPoint(x: pad, y: 1), withAttributes: attrs)
        let midSize = (mid as NSString).size(withAttributes: attrs)
        (mid as NSString).draw(at: NSPoint(x: rampRect.midX - midSize.width / 2, y: 1),
                               withAttributes: attrs)
        let rightSize = (right as NSString).size(withAttributes: attrs)
        (right as NSString).draw(at: NSPoint(x: rampRect.maxX - rightSize.width, y: 1),
                                 withAttributes: attrs)
    }
}

// MARK: - Grid overlay (over the canvas)

/// The faint grid drawn OVER the Metal canvas: hairline rules at the
/// labelled frequencies (so the panel reads as a measured graph) and faint
/// vertical rules at the time marks. It is transparent and never takes an
/// event.
final class SpectrumGridOverlay: SpectrumDecorationView {
    private let renderer: SpectrogramRenderer
    private let timeline: TimelineModel

    init(renderer: SpectrogramRenderer, timeline: TimelineModel) {
        self.renderer = renderer
        self.timeline = timeline
        super.init(frame: .zero)
    }

    @available(*, unavailable)
    required init(coder: NSCoder) { fatalError("init(coder:) is not available") }

    override func draw(_ dirtyRect: NSRect) {
        // Frequency rules (the labelled marks) — the emphasised grid.
        DeckTheme.Color.gridStrong.setStroke()
        let path = NSBezierPath()
        path.lineWidth = DeckTheme.Metric.hairline
        for mark in SpectrumAxisTicks.frequencyMarks(renderer: renderer, height: bounds.height) {
            path.move(to: NSPoint(x: 0, y: mark.y))
            path.line(to: NSPoint(x: bounds.width, y: mark.y))
        }
        path.stroke()

        // Time rules — quieter.
        DeckTheme.Color.grid.setStroke()
        let timePath = NSBezierPath()
        timePath.lineWidth = DeckTheme.Metric.hairline
        for mark in SpectrumAxisTicks.timeMarks(timeline: timeline,
                                                sampleRate: renderer.sampleRate,
                                                width: bounds.width) {
            timePath.move(to: NSPoint(x: mark.x, y: 0))
            timePath.line(to: NSPoint(x: mark.x, y: bounds.height))
        }
        timePath.stroke()
    }
}
