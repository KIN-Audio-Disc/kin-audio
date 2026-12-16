//
// SpectrogramView.swift
// CassettePlayer
//
// The spectrogram CONTAINER: the Metal canvas plus the axes that make the
// picture readable, plus the CANVAS OVERLAY that makes the active tool and
// the live loop region visible.
//
// WHAT THIS FIXES (the app looked broken without them)
//   • A frequency axis with real labels (the scale is logarithmic by
//     default — a linear 0…Nyquist axis buries a 440 Hz tone in the bottom
//     2 % of the panel).
//   • A time ruler in m:ss, with the playhead and the loop region marked.
//   • A dB legend showing the colour ramp's scale (−100…0 dB), so the
//     colours mean something.
//
// LAYOUT (Auto Layout — the alignment is EXACT, not eyeballed)
//   ┌────────────┬──────────────────────────────────────────┐
//   │ frequency  │                                          │
//   │ axis       │            Metal canvas                 │
//   │ (gutter)   │       + canvas overlay (badge,          │
//   ├────────────┼──────────────────────────────────────────┤  loop band)
//   │ dB legend  │                                          │
//   ├────────────┴──────────────────────────────────────────┤
//   │                  time ruler                          │
//   └───────────────────────────────────────────────────────┘
//   The gutter's top/bottom ARE the canvas' top/bottom, and the ruler's
//   leading/trailing ARE the canvas' leading/trailing — so an axis tick
//   always lands on the pixel it describes.
//
// TOOL SEMANTICS (the canvas ALWAYS shows which one is in force)
// --------------------------------------------------------------
//   SCRUB — click or drag anywhere to move the playhead. The playhead
//           tracks the pointer continuously while dragging.
//   LOOP  — drag out a region. The region is drawn LIVE (a filled band plus
//           two edges) WHILE the drag is in flight, with its extent shown
//           as "0:12.400 → 0:19.900". A click with no drag clears it.
//   PAN   — drag moves the TIME window only. The frequency axis does NOT
//           move with the pan tool (that is a separate axis and moving it
//           by accident is what made the tool feel broken); frequency
//           panning belongs to the ⌥-drag modifier, which still works.
//
//   MODIFIER OVERRIDES (temporary, for the duration of ONE drag):
//     ⌘-drag               → LOOP  (drag out a region)
//     ⌥-drag / right-drag  → PAN   (time AND frequency)
//   The overlay shows the override as a badge ("⌘ LOOP", "⌥ PAN"), so the
//   mode is never invisible — the strip is not the only place it shows up.
//
//   A plain drag behaves IDENTICALLY in the waveform lane and here.
//
// GESTURES (see the README for the full table)
//   1. A modifier drag TEMPORARILY overrides the active tool for the duration
//      of that drag only: ⌘-drag = loop region, ⌥-drag / right-drag = pan.
//      When the drag ends, the strip's active tool resumes.
//   2. Without modifiers, the strip's tool decides what a plain drag does.
//   3. Scroll wheel / pinch always zoom: plain scroll = time zoom at the
//      cursor, ⌥-scroll = frequency zoom, ⌘-scroll / pinch = both axes.
//      The zoom is CONTINUOUS (a small factor per event, anchored at the
//      pointer) and a single event never changes the visible span by more
//      than a factor of two.
//   4. Double-click always toggles play/pause; ⌘-double-click resets the view.
//
//   The events arrive on the inner Metal canvas and are forwarded to this
//   container, which owns the gesture state. The axis views and the canvas
//   overlay are pure decoration: they never take a mouse or scroll event,
//   so the spectrum keeps every gesture it had.

import AppKit
import MetalKit
import QuartzCore

final class SpectrogramView: NSView {
    let renderer: SpectrogramRenderer
    let timeline: TimelineModel

    var onScrub: ((Double) -> Void)?
    /// The scrub drag ENDED (the mouse was released). The controller uses
    /// it to hand the playhead back to the engine and to flush the final
    /// seek, so the playhead STAYS where it was released.
    var onScrubEnded: (() -> Void)?
    /// Loop region in absolute input frames.
    var onLoopRegion: ((Double, Double) -> Void)?
    var onLoopRegionCleared: (() -> Void)?
    var onTogglePlay: (() -> Void)?
    var onResetView: (() -> Void)?
    /// LIVE pointer readout: the absolute frame under the pointer, or nil
    /// when the pointer is not over the canvas. Fired on every mouse-moved
    /// event (not only while dragging); duplicate frames are skipped.
    var onHover: ((Double?) -> Void)?

    // MARK: - Subviews

    /// The Metal canvas (the spectrogram picture itself).
    private let canvas: SpectrogramCanvas
    /// The frequency-axis gutter on the left of the canvas.
    private let frequencyAxis: FrequencyAxisView
    /// The time ruler under the canvas.
    private let timeRuler: TimeRulerView
    /// The dB colour legend between the canvas and the time ruler.
    private let legend: DBLegendView
    /// The faint grid drawn OVER the canvas (it never takes an event).
    private let gridOverlay: SpectrumGridOverlay
    /// The tool badge / live loop band / pointer line, drawn OVER the
    /// canvas (it never takes an event either).
    private let canvasOverlay: SpectrogramCanvasOverlay

    // MARK: - Gesture state

    private enum DragMode {
        case none
        case scrub
        case loop
        case pan
    }

    private var dragMode: DragMode = .none
    private var loopDragStart: Double?
    /// The region being dragged out RIGHT NOW (drawn live, before the
    /// model catches up).
    private var pendingLoopRegion: (start: Double, end: Double)?
    private var lastPanPoint = NSPoint.zero
    /// TRUE when the pan also moves the FREQUENCY axis — that is the ⌥ /
    /// right-drag modifier only. The PAN TOOL moves TIME alone.
    private var panMovesFrequency = false
    /// The last pointer column processed — the throttle that keeps a drag
    /// from re-entering the expensive path on every single mouse-moved
    /// event that did not cross into a new column.
    private var lastPointerColumn: Int = -1
    /// The last hover frame emitted (duplicate frames are not re-emitted).
    private var lastHoverFrame: Double?
    /// The last magnification value (for the incremental pinch).
    private var lastMagnification: CGFloat = 0

    // MARK: - Init

    init(frame frameRect: NSRect, timeline: TimelineModel) {
        self.timeline = timeline
        let renderer = SpectrogramRenderer(timeline: timeline)
        self.renderer = renderer
        self.canvas = SpectrogramCanvas(frame: .zero, device: renderer.device)
        self.frequencyAxis = FrequencyAxisView(renderer: renderer)
        self.timeRuler = TimeRulerView(renderer: renderer, timeline: timeline)
        self.legend = DBLegendView(renderer: renderer)
        self.gridOverlay = SpectrumGridOverlay(renderer: renderer, timeline: timeline)
        self.canvasOverlay = SpectrogramCanvasOverlay(frame: .zero)
        super.init(frame: frameRect)

        wantsLayer = true

        // The renderer is the MTKView delegate and needs a WEAK, non-owning
        // way to mark the view dirty: enableSetNeedsDisplay makes drawing
        // demand-driven, so without this the spectrogram would never repaint
        // after async tile uploads or timeline changes. The view owns the
        // renderer, so the back-reference must stay weak to avoid a cycle.
        renderer.redrawRequester = canvas
        canvas.owner = self
        canvas.delegate = renderer
        canvas.colorPixelFormat = .bgra8Unorm
        canvas.clearColor = MTLClearColor(red: 0.055, green: 0.058, blue: 0.072, alpha: 1)
        canvas.preferredFramesPerSecond = 60
        canvas.isPaused = false
        canvas.enableSetNeedsDisplay = true

        // The overlay draws the tool badge / loop band; it needs the model.
        canvasOverlay.owner = self

        // The axis views read the renderer's state; when it changes they
        // have to repaint too.
        renderer.onViewStateChange = { [weak self] in
            self?.invalidateAxes()
            self?.syncSampleRate()
        }

        buildLayout()
    }

    @available(*, unavailable)
    required init(coder: NSCoder) { fatalError("init(coder:) is not available") }

    override var acceptsFirstResponder: Bool { true }

    // MARK: - Layout

    private func buildLayout() {
        for v in [canvas, frequencyAxis, legend, timeRuler, gridOverlay, canvasOverlay] as [NSView] {
            v.translatesAutoresizingMaskIntoConstraints = false
            addSubview(v)
        }
        // The grid overlay must ride ON TOP of the canvas (it is added last)
        // and the legend is the strip between the canvas and the ruler.
        NSLayoutConstraint.activate([
            // The canvas: right of the frequency gutter, above the legend.
            canvas.topAnchor.constraint(equalTo: topAnchor),
            canvas.leadingAnchor.constraint(equalTo: leadingAnchor,
                                            constant: DeckTheme.Metric.freqAxisWidth),
            canvas.trailingAnchor.constraint(equalTo: trailingAnchor),
            canvas.bottomAnchor.constraint(equalTo: legend.topAnchor),

            // The frequency gutter: EXACTLY the canvas' vertical extent.
            frequencyAxis.topAnchor.constraint(equalTo: topAnchor),
            frequencyAxis.leadingAnchor.constraint(equalTo: leadingAnchor),
            frequencyAxis.widthAnchor.constraint(equalToConstant: DeckTheme.Metric.freqAxisWidth),
            frequencyAxis.bottomAnchor.constraint(equalTo: legend.topAnchor),

            // The dB legend: a slim strip between the canvas and the ruler.
            legend.leadingAnchor.constraint(equalTo: leadingAnchor),
            legend.trailingAnchor.constraint(equalTo: trailingAnchor),
            legend.bottomAnchor.constraint(equalTo: timeRuler.topAnchor),
            legend.heightAnchor.constraint(equalToConstant: DeckTheme.Metric.timeRulerHeight),

            // The time ruler: EXACTLY the canvas' horizontal extent.
            timeRuler.leadingAnchor.constraint(equalTo: canvas.leadingAnchor),
            timeRuler.trailingAnchor.constraint(equalTo: canvas.trailingAnchor),
            timeRuler.bottomAnchor.constraint(equalTo: bottomAnchor),
            timeRuler.heightAnchor.constraint(equalToConstant: DeckTheme.Metric.timeRulerHeight),

            // The grid overlay rides exactly on the canvas.
            gridOverlay.topAnchor.constraint(equalTo: canvas.topAnchor),
            gridOverlay.leadingAnchor.constraint(equalTo: canvas.leadingAnchor),
            gridOverlay.trailingAnchor.constraint(equalTo: canvas.trailingAnchor),
            gridOverlay.bottomAnchor.constraint(equalTo: canvas.bottomAnchor),

            // The canvas overlay (tool badge / loop band / pointer line)
            // rides exactly on the canvas, ON TOP of the grid.
            canvasOverlay.topAnchor.constraint(equalTo: canvas.topAnchor),
            canvasOverlay.leadingAnchor.constraint(equalTo: canvas.leadingAnchor),
            canvasOverlay.trailingAnchor.constraint(equalTo: canvas.trailingAnchor),
            canvasOverlay.bottomAnchor.constraint(equalTo: canvas.bottomAnchor),
        ])
    }

    override func layout() {
        super.layout()
        // The renderer's gesture math is in the CANVAS' points, not the
        // container's (the gutter shifts everything by its width).
        renderer.setViewSize(canvas.bounds.size)
        // The stepped zoom lands on the engine's rungs using the canvas'
        // pixel width: one engine column per pixel at that rung.
        let pixels = canvas.drawableSize.width > 0 ? canvas.drawableSize.width : canvas.bounds.width
        timeline.setColumnTarget(Double(max(1, pixels)))
        syncSampleRate()
        // Demand-driven redraws: layout/resize must mark the view dirty or
        // the spectrogram freezes at its old size.
        needsDisplay = true
    }

    /// The renderer's provider knows the stream's sample rate; the timeline
    /// needs it to turn frames into the loop region's timecode.
    private func syncSampleRate() {
        let rate = renderer.sampleRate
        if rate > 0 { timeline.setSampleRate(Double(rate)) }
    }

    override func viewDidMoveToWindow() {
        super.viewDidMoveToWindow()
        // Mouse-moved events are only delivered when the window accepts
        // them — the hover readout depends on it.
        window?.acceptsMouseMovedEvents = true
    }

    // MARK: - Redraw plumbing

    /// The controller marks the spectrogram dirty with
    /// `spectrogramView.needsDisplay = true`. This view is a CONTAINER, so
    /// the flag has to be forwarded to the Metal canvas — otherwise the
    /// spectrogram FREEZES (the demand-driven MTKView would never repaint).
    ///
    /// NOTE: AppKit's `setNeedsDisplay(_:)` cannot be overridden from Swift
    /// (the SDK does not expose it as an overridable method), so the
    /// `needsDisplay` PROPERTY is overridden instead — that is exactly what
    /// `view.needsDisplay = true` calls, and it is what the controller uses.
    override var needsDisplay: Bool {
        get { super.needsDisplay }
        set {
            super.needsDisplay = newValue
            canvas.needsDisplay = newValue
            invalidateAxes()
        }
    }

    private func invalidateAxes() {
        frequencyAxis.needsDisplay = true
        timeRuler.needsDisplay = true
        legend.needsDisplay = true
        gridOverlay.needsDisplay = true
        canvasOverlay.needsDisplay = true
    }

    override func draw(_ dirtyRect: NSRect) {
        DeckTheme.Color.background.setFill()
        NSBezierPath(rect: bounds).fill()
    }

    // MARK: - The canvas overlay (tool badge, live loop band, pointer line)

    /// Drawn by the overlay view; it never takes an event.
    fileprivate func drawCanvasOverlay() {
        let w = canvasOverlay.bounds.width
        let h = canvasOverlay.bounds.height
        guard w > 2, h > 2 else { return }

        // ── the LIVE loop region: a filled band + two edges ────────────
        // While the drag is in flight the PENDING region is drawn (so the
        // band appears the instant the drag starts, not at mouse-up).
        let region = pendingLoopRegion ?? timeline.loopRegion
        if let region, region.end > region.start {
            let x0 = timeline.xPosition(forFrame: region.start, viewWidth: w)
            let x1 = timeline.xPosition(forFrame: region.end, viewWidth: w)
            if x1 > x0 {
                DeckTheme.Color.loop.withAlphaComponent(0.14).setFill()
                NSBezierPath(rect: NSRect(x: x0, y: 0, width: x1 - x0, height: h)).fill()
            }
            DeckTheme.Color.loop.setFill()
            NSBezierPath(rect: NSRect(x: x0 - 0.5, y: 0, width: 1, height: h)).fill()
            NSBezierPath(rect: NSRect(x: x1 - 0.5, y: 0, width: 1, height: h)).fill()

            // The region's extent, in time — "0:12.400 → 0:19.900".
            let label = timeline.loopRegionLabel
                ?? "\(timeline.timecode(forFrame: region.start)) → \(timeline.timecode(forFrame: region.end))"
            drawChip(label,
                     at: NSPoint(x: min(max(x0, 4), max(4, w - 4)), y: h - 22),
                     fill: DeckTheme.Color.panelSunken,
                     textColor: DeckTheme.Color.loop)
        }

        // ── the pointer line (the hover position) ──────────────────────
        if let hover = timeline.hoverFrame {
            let hx = timeline.xPosition(forFrame: hover, viewWidth: w)
            if hx >= 0, hx <= w {
                DeckTheme.Color.textSecondary.withAlphaComponent(0.40).setStroke()
                let line = NSBezierPath()
                line.move(to: NSPoint(x: hx, y: 0))
                line.line(to: NSPoint(x: hx, y: h))
                line.lineWidth = DeckTheme.Metric.hairline
                line.stroke()
            }
        }

        // ── the tool badge: the active mode, ALWAYS on the canvas ──────
        let tool = timeline.effectiveTool
        var badgeX: CGFloat = 8
        badgeX += drawChip(tool.badgeText,
                           at: NSPoint(x: badgeX, y: h - 22),
                           fill: badgeColor(for: tool),
                           textColor: DeckTheme.Color.onAccent) + 5
        // The modifier override, when one is in force.
        if let over = timeline.toolOverride {
            let prefix = (over == .loopSelect) ? "⌘" : "⌥"
            _ = drawChip("\(prefix) \(over.badgeText)",
                         at: NSPoint(x: badgeX, y: h - 22),
                         fill: DeckTheme.Color.panelSunken,
                         textColor: DeckTheme.Color.textPrimary)
        }
    }

    /// The badge colour for a tool (scrub = amber, loop = blue, pan = grey).
    private func badgeColor(for tool: TimelineTool) -> NSColor {
        switch tool {
        case .scrub: return DeckTheme.Color.accent
        case .loopSelect: return DeckTheme.Color.loop
        case .pan: return DeckTheme.Color.textSecondary
        }
    }

    /// A small labelled plate; returns its width so the caller can lay the
    /// badges out side by side.
    @discardableResult
    private func drawChip(_ text: String, at origin: NSPoint,
                          fill: NSColor, textColor: NSColor) -> CGFloat {
        let font = DeckTheme.Font.monoText(9.5, weight: .semibold)
        let attributes: [NSAttributedString.Key: Any] = [
            .font: font,
            .foregroundColor: textColor,
        ]
        let attributed = NSAttributedString(string: text, attributes: attributes)
        let size = attributed.size()
        let rect = NSRect(x: origin.x, y: origin.y,
                          width: ceil(size.width) + 12, height: ceil(size.height) + 5)
        let plate = NSBezierPath(roundedRect: rect, xRadius: 4, yRadius: 4)
        fill.setFill()
        plate.fill()
        DeckTheme.Color.separator.setStroke()
        plate.lineWidth = DeckTheme.Metric.hairline
        plate.stroke()
        attributed.draw(at: NSPoint(x: rect.minX + 6, y: rect.minY + 2.5))
        return rect.width
    }

    // MARK: - Events (forwarded from the Metal canvas)

    fileprivate func handleMouseDown(_ event: NSEvent) {
        window?.makeFirstResponder(self)
        let p = canvas.convert(event.locationInWindow, from: nil)
        let w = canvas.bounds.width
        let mods = event.modifierFlags.intersection([.command, .option, .shift, .control])

        if event.clickCount == 2 {
            if mods.contains(.command) {
                onResetView?()
            } else {
                onTogglePlay?()
            }
            return
        }

        // The modifier decides the mode for THIS drag; the strip's tool
        // resumes when the drag ends.
        let override: TimelineTool? = mods.contains(.command) ? .loopSelect
            : (mods.contains(.option) ? .pan : nil)
        timeline.setToolOverride(override)

        switch override ?? timeline.activeTool {
        case .scrub:
            dragMode = .scrub
            panMovesFrequency = false
        case .loopSelect:
            dragMode = .loop
            panMovesFrequency = false
            loopDragStart = timeline.frame(atX: p.x, viewWidth: w)
            pendingLoopRegion = nil
        case .pan:
            dragMode = .pan
            // The PAN TOOL moves TIME only; the ⌥ override moves the
            // frequency axis as well.
            panMovesFrequency = (override != nil)
            lastPanPoint = p
        }
        lastPointerColumn = -1

        // A click with the SCRUB tool seeks straight away.
        if dragMode == .scrub {
            emitScrub(atX: p.x, viewWidth: w, force: true)
        }
        canvasOverlay.needsDisplay = true
    }

    fileprivate func handleMouseDragged(_ event: NSEvent) {
        let p = canvas.convert(event.locationInWindow, from: nil)
        let w = canvas.bounds.width
        switch dragMode {
        case .none:
            break
        case .scrub:
            emitScrub(atX: p.x, viewWidth: w)
        case .loop:
            updateLoopDrag(atX: p.x, viewWidth: w)
        case .pan:
            timeline.pan(byPixels: p.x - lastPanPoint.x, viewWidth: w)
            if panMovesFrequency {
                renderer.panFreq(byDY: p.y - lastPanPoint.y)
            }
            lastPanPoint = p
        }
        // The pointer readout follows the pointer (except while panning,
        // where the content moves with the pointer and the readout would
        // fight the drag).
        if dragMode != .pan {
            emitHover(atX: p.x, viewWidth: w)
        }
    }

    fileprivate func handleMouseUp(_ event: NSEvent) {
        let p = canvas.convert(event.locationInWindow, from: nil)
        let w = canvas.bounds.width
        if dragMode == .loop, let start = loopDragStart {
            let end = timeline.frame(atX: p.x, viewWidth: w)
            let minDrag = timeline.framesPerPoint(viewWidth: w) * 4
            if abs(end - start) < minDrag {
                // A click with (almost) no drag clears the region.
                pendingLoopRegion = nil
                onLoopRegionCleared?()
            } else {
                let region = (min(start, end), max(start, end))
                pendingLoopRegion = region
                onLoopRegion?(region.0, region.1)
            }
        }
        loopDragStart = nil
        pendingLoopRegion = nil
        if dragMode == .scrub {
            // The scrub drag is over: the playhead keeps the position it
            // was released at, and the engine is told about it.
            onScrubEnded?()
        }
        dragMode = .none
        panMovesFrequency = false
        timeline.setToolOverride(nil)
        canvasOverlay.needsDisplay = true
    }

    fileprivate func handleRightMouseDown(_ event: NSEvent) {
        dragMode = .pan
        panMovesFrequency = true
        lastPanPoint = canvas.convert(event.locationInWindow, from: nil)
        timeline.setToolOverride(.pan)
        lastPointerColumn = -1
    }

    fileprivate func handleRightMouseDragged(_ event: NSEvent) {
        guard dragMode == .pan else { return }
        let p = canvas.convert(event.locationInWindow, from: nil)
        let w = canvas.bounds.width
        timeline.pan(byPixels: p.x - lastPanPoint.x, viewWidth: w)
        renderer.panFreq(byDY: p.y - lastPanPoint.y)
        lastPanPoint = p
    }

    fileprivate func handleRightMouseUp(_ event: NSEvent) {
        dragMode = .none
        panMovesFrequency = false
        timeline.setToolOverride(nil)
    }

    fileprivate func handleMouseMoved(_ event: NSEvent) {
        let p = canvas.convert(event.locationInWindow, from: nil)
        emitHover(atX: p.x, viewWidth: canvas.bounds.width)
    }

    fileprivate func handleMouseExited() {
        guard lastHoverFrame != nil else { return }
        lastHoverFrame = nil
        timeline.setHoverFrame(nil)
        onHover?(nil)
        canvasOverlay.needsDisplay = true
    }

    // MARK: - Throttled pointer work

    /// The pointer's column — the throttle unit. The expensive work (the
    /// scrub, the live region update) is only redone when the pointer
    /// crosses into a NEW column.
    private func pointerColumn(atX x: CGFloat) -> Int { Int(floor(x)) }

    private func emitScrub(atX x: CGFloat, viewWidth: CGFloat, force: Bool = false) {
        let column = pointerColumn(atX: x)
        if !force, column == lastPointerColumn { return }
        lastPointerColumn = column
        onScrub?(timeline.frame(atX: x, viewWidth: viewWidth))
    }

    private func updateLoopDrag(atX x: CGFloat, viewWidth: CGFloat) {
        guard let start = loopDragStart else { return }
        let end = timeline.frame(atX: x, viewWidth: viewWidth)
        let region = (start: min(start, end), end: max(start, end))
        // The band is drawn from the PENDING region straight away — the
        // region appears while the drag is in flight, not at mouse-up.
        pendingLoopRegion = region
        let column = pointerColumn(atX: x)
        if column != lastPointerColumn {
            lastPointerColumn = column
            onLoopRegion?(region.start, region.end)
        }
        canvasOverlay.needsDisplay = true
    }

    /// The live pointer readout. The frame is emitted on every mouse-moved
    /// event; an unchanged frame is not re-emitted (no duplicate work).
    private func emitHover(atX x: CGFloat, viewWidth: CGFloat) {
        let frame = timeline.frame(atX: x, viewWidth: viewWidth)
        guard frame != lastHoverFrame else { return }
        lastHoverFrame = frame
        timeline.setHoverFrame(frame)
        onHover?(frame)
        canvasOverlay.needsDisplay = true
    }

    // MARK: - Repaint during a drag
    //
    // There is NO per-view display link here: the controller runs a 60 Hz
    // common-mode timer that marks the views dirty through the shared
    // timeline, so the playhead and the live loop band follow the pointer
    // at display rate. The view only has to say "I changed" — see
    // `emitHover` / `updateLoopDrag`, which mark the overlay dirty.

    // MARK: - Zoom

    fileprivate func handleScrollWheel(_ event: NSEvent) {
        let p = canvas.convert(event.locationInWindow, from: nil)
        let fx = Double(p.x) / Double(max(1, canvas.bounds.width))
        let fy = Double(p.y) / Double(max(1, canvas.bounds.height))
        // A SMALL continuous factor per event: a trackpad sends many small
        // deltas, a mouse wheel one notch at a time — both feel the same.
        let base = event.hasPreciseScrollingDeltas ? 0.010 : 0.08
        let factor = exp(-Double(event.scrollingDeltaY) * base)
        let mods = event.modifierFlags.intersection([.command, .option, .shift, .control])
        if !mods.contains(.option) {
            timeline.zoom(byFactor: factor, atXFraction: fx)   // time zoom
        }
        if mods.contains(.option) || mods.contains(.command) {
            renderer.zoomFreq(atYFraction: fy, factor: factor) // frequency zoom
        }
    }

    fileprivate func handleMagnify(_ event: NSEvent) {
        let p = canvas.convert(event.locationInWindow, from: nil)
        let fx = Double(p.x) / Double(max(1, canvas.bounds.width))
        let fy = Double(p.y) / Double(max(1, canvas.bounds.height))
        // The pinch is CONTINUOUS: the magnification event carries the
        // change since the last event, so the zoom tracks the gesture
        // instead of jumping to a quantised level.
        let raw = Double(event.magnification)
        let delta: Double
        if abs(raw) > 0.35 {
            // Cumulative interpretation (some sources): use the change
            // since the last event.
            delta = raw - Double(lastMagnification)
        } else {
            delta = raw
        }
        lastMagnification = CGFloat(raw)
        guard delta != 0 else { return }
        // A full 1× pinch (sum of the deltas) ≈ one octave of zoom.
        let factor = exp(-delta * 0.693)
        timeline.zoom(byFactor: factor, atXFraction: fx)
        renderer.zoomFreq(atYFraction: fy, factor: factor)
    }
}

// MARK: - The Metal canvas

/// The Metal canvas. It holds NO gesture logic: every event is forwarded to
/// the container, which owns the gesture semantics. The canvas is the ONLY
/// view that takes mouse events — the axis views and the canvas overlay are
/// decoration.
private final class SpectrogramCanvas: MTKView {
    weak var owner: SpectrogramView?

    override func mouseDown(with event: NSEvent) {
        super.mouseDown(with: event)
        owner?.handleMouseDown(event)
    }

    override func mouseDragged(with event: NSEvent) {
        super.mouseDragged(with: event)
        owner?.handleMouseDragged(event)
    }

    override func mouseUp(with event: NSEvent) {
        super.mouseUp(with: event)
        owner?.handleMouseUp(event)
    }

    override func rightMouseDown(with event: NSEvent) {
        super.rightMouseDown(with: event)
        owner?.handleRightMouseDown(event)
    }

    override func rightMouseDragged(with event: NSEvent) {
        super.rightMouseDragged(with: event)
        owner?.handleRightMouseDragged(event)
    }

    override func rightMouseUp(with event: NSEvent) {
        super.rightMouseUp(with: event)
        owner?.handleRightMouseUp(event)
    }

    override func scrollWheel(with event: NSEvent) {
        super.scrollWheel(with: event)
        owner?.handleScrollWheel(event)
    }

    override func magnify(with event: NSEvent) {
        super.magnify(with: event)
        owner?.handleMagnify(event)
    }

    // MARK: - Hover tracking

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        for area in trackingAreas { removeTrackingArea(area) }
        addTrackingArea(NSTrackingArea(rect: .zero,
                                        options: [.inVisibleRect, .mouseMoved,
                                                  .mouseEnteredAndExited, .activeAlways],
                                        owner: self,
                                        userInfo: nil))
    }

    override func mouseMoved(with event: NSEvent) {
        super.mouseMoved(with: event)
        owner?.handleMouseMoved(event)
    }

    override func mouseExited(with event: NSEvent) {
        super.mouseExited(with: event)
        owner?.handleMouseExited()
    }
}

// MARK: - The canvas overlay

/// Draws the tool badge, the live loop band and the pointer line OVER the
/// Metal canvas. It NEVER takes an event (hitTest → nil) and never blocks
/// the canvas' gestures.
private final class SpectrogramCanvasOverlay: NSView {
    weak var owner: SpectrogramView?

    override func hitTest(_ point: NSPoint) -> NSView? { nil }

    override func draw(_ dirtyRect: NSRect) {
        owner?.drawCanvasOverlay()
    }
}

