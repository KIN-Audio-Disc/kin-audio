//
// WaveformView.swift
// CassettePlayer
//
// The waveform lane. It shares the TimelineModel with the spectrogram and
// the zoom/scroll bar, so it is ALWAYS time-aligned with them: the same
// startFrame/visibleFrames/playhead/loopRegion are drawn here and there by
// reading the same object.
//
// The envelope is a THIN ADAPTER over the C engine's per-level peak
// accumulator (WaveformEnvelope pages noctilio_spectro_peaks with the same
// tile_x math the spectrogram uses, so alignment comes for free). Tiles the
// engine has not produced yet draw as BLANK (unknown) — never as silence.
//
// HOW IT IS DRAWN (and why)
//   The old lane drew the engine's tile-granular min/max as SEPARATE 1 px
//   vertical strokes: at the finest pyramid level one tile spans 16 384
//   frames, so an 8-second tape showed ~21 fat blocks — a grey bar chart,
//   not a waveform. The lane now draws:
//     • a FILLED min/max envelope (the polygon between the min line and the
//       max line) in DeckTheme.Color.waveform,
//     • an RMS CORE inside it (the engine reports the RMS per tile:
//       noctilio_spectro_peaks → p.rms) in DeckTheme.Color.waveformRMS,
//     • a clear zero/centre line in DeckTheme.Color.gridStrong,
//     • a faint dBFS grid (0, −6, −12, −20 dB) behind everything.
//
//   The lane also uses the raw PCM at deeper zoom levels (see
//   WaveformEnvelope), so the envelope is sample-exact where the eye can
//   tell.
//
// PERFORMANCE (the "10×" ask)
//   The per-column envelope is CACHED: it is recomputed only when the
//   visible range, the lane's width or the engine's progress actually
//   changed. A playhead tick therefore repaints the lane without touching
//   the (expensive) per-column work at all, and the redraw cost stays
//   proportional to the number of DRAWN COLUMNS, never to the number of
//   samples in the file. The draw path itself allocates nothing per pixel.
//
// TOOL SEMANTICS (identical to the spectrogram — a plain drag behaves the
// same in both lanes)
//   SCRUB — click or drag anywhere to move the playhead (seek); the
//           playhead tracks the pointer continuously.
//   LOOP  — drag out a region; the region is drawn LIVE while dragging and
//           a click with no drag clears it.
//   PAN   — drag moves the TIME window only (this lane has no frequency
//           axis at all, so nothing else can move).
//   ⌘-drag → LOOP, ⌥-drag / right-drag → PAN, for the duration of that
//   drag only. The active mode is shown as a badge in the lane's corner.
//
//   Scroll wheel → continuous time zoom at the cursor (a small factor per
//   event; a single event never changes the visible span by more than 2×).

import AppKit
import QuartzCore

final class WaveformView: NSView {
    let timeline: TimelineModel
    var envelope: WaveformEnvelope? {
        didSet {
            columnCache = nil
            needsDisplay = true
        }
    }

    var onScrub: ((Double) -> Void)?
    /// The scrub drag ENDED (the mouse was released). The controller uses
    /// it to hand the playhead back to the engine and to flush the final
    /// seek, so the playhead STAYS where it was released.
    var onScrubEnded: (() -> Void)?
    var onLoopRegion: ((Double, Double) -> Void)?
    var onLoopRegionCleared: (() -> Void)?
    /// LIVE pointer readout: the absolute frame under the pointer, or nil
    /// when the pointer is not over the lane. Fired on every mouse-moved
    /// event; duplicate frames are skipped.
    var onHover: ((Double?) -> Void)?

    // MARK: - Gesture state

    private enum DragMode {
        case none
        case scrub
        case loop
        case pan
    }

    private var dragMode: DragMode = .none
    private var loopDragStart: Double?
    /// The region being dragged out RIGHT NOW (drawn live).
    private var pendingLoopRegion: (start: Double, end: Double)?
    private var lastPanPoint = NSPoint.zero
    /// The last pointer column processed — the throttle that keeps a drag
    /// from re-entering the expensive path on every single mouse-moved
    /// event that did not cross into a new column.
    private var lastPointerColumn: Int = -1
    /// The last hover frame emitted (duplicate frames are not re-emitted).
    private var lastHoverFrame: Double?

    // MARK: - The cached per-column envelope

    /// The last computed columns plus the window they were computed for.
    /// The window is WIDER than the view (a margin on each side) so that
    /// panning does not have to recompute anything: the visible columns are
    /// a slice of the cached ones.
    private struct ColumnCache {
        let startFrame: Double
        let visibleFrames: Double
        let width: Int
        let columns: [WaveformEnvelope.Column]
    }
    private var columnCache: ColumnCache?

    /// The columns the current view draws, plus where they start inside the
    /// cached window.
    private struct ColumnWindow {
        let columns: [WaveformEnvelope.Column]
        let offset: Int
        let count: Int
        var isEmpty: Bool { count <= 0 }
    }

    /// The lane is demand-driven (like the spectrogram), but the engine
    /// publishes its peak tiles ASYNCHRONOUSLY — a lane that is only
    /// repainted on a timeline change stays blank until the playhead moves.
    /// This timer notices the engine's progress and repaints exactly when
    /// new data has arrived (and never otherwise).
    private var engineTimer: Timer?
    private var lastEnginePosition = -1

    init(frame frameRect: NSRect, timeline: TimelineModel) {
        self.timeline = timeline
        super.init(frame: frameRect)
    }
    @available(*, unavailable)
    required init(coder: NSCoder) { fatalError("init(coder:) is not available") }

    deinit {
        engineTimer?.invalidate()
    }

    override var acceptsFirstResponder: Bool { true }

    // MARK: - Engine progress

    override func viewDidMoveToWindow() {
        super.viewDidMoveToWindow()
        // Mouse-moved events are only delivered when the window accepts
        // them — the hover readout depends on it.
        window?.acceptsMouseMovedEvents = true
        engineTimer?.invalidate()
        engineTimer = nil
        guard window != nil else { return }
        let timer = Timer(timeInterval: 0.2, repeats: true) { [weak self] _ in
            self?.engineDidAdvance()
        }
        RunLoop.main.add(timer, forMode: .common)
        engineTimer = timer
    }

    /// Repaint only when the engine has consumed more of the stream (i.e.
    /// when new peak tiles can exist).
    private func engineDidAdvance() {
        guard let envelope else { return }
        let position = envelope.enginePositionFrames
        guard position != lastEnginePosition else { return }
        lastEnginePosition = position
        // New tiles may exist now: the cached columns are stale.
        columnCache = nil
        needsDisplay = true
    }

    // MARK: - Mouse (same precedence rule as the spectrogram)

    override func mouseDown(with event: NSEvent) {
        super.mouseDown(with: event)
        window?.makeFirstResponder(self)
        let p = convert(event.locationInWindow, from: nil)
        let w = bounds.width
        let mods = event.modifierFlags.intersection([.command, .option, .shift, .control])

        // The modifier decides the mode for THIS drag; the strip's tool
        // resumes when the drag ends.
        let override: TimelineTool? = mods.contains(.command) ? .loopSelect
            : (mods.contains(.option) ? .pan : nil)
        timeline.setToolOverride(override)

        switch override ?? timeline.activeTool {
        case .scrub:
            dragMode = .scrub
        case .loopSelect:
            dragMode = .loop
            loopDragStart = timeline.frame(atX: p.x, viewWidth: w)
            pendingLoopRegion = nil
        case .pan:
            dragMode = .pan
            lastPanPoint = p
        }
        lastPointerColumn = -1

        // A click with the SCRUB tool seeks straight away.
        if dragMode == .scrub {
            emitScrub(atX: p.x, viewWidth: w, force: true)
        }
        needsDisplay = true
    }

    override func mouseDragged(with event: NSEvent) {
        let p = convert(event.locationInWindow, from: nil)
        let w = bounds.width
        switch dragMode {
        case .none:
            break
        case .scrub:
            emitScrub(atX: p.x, viewWidth: w)
        case .loop:
            updateLoopDrag(atX: p.x, viewWidth: w)
        case .pan:
            timeline.pan(byPixels: p.x - lastPanPoint.x, viewWidth: w)
            lastPanPoint = p
        }
        // The pointer readout follows the pointer (except while panning,
        // where the content moves with the pointer).
        if dragMode != .pan {
            emitHover(atX: p.x, viewWidth: w)
        }
    }

    override func mouseUp(with event: NSEvent) {
        let p = convert(event.locationInWindow, from: nil)
        let w = bounds.width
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
        timeline.setToolOverride(nil)
        needsDisplay = true
    }

    override func rightMouseDown(with event: NSEvent) {
        dragMode = .pan
        lastPanPoint = convert(event.locationInWindow, from: nil)
        timeline.setToolOverride(.pan)
        lastPointerColumn = -1
    }
    override func rightMouseDragged(with event: NSEvent) {
        guard dragMode == .pan else { return }
        let p = convert(event.locationInWindow, from: nil)
        timeline.pan(byPixels: p.x - lastPanPoint.x, viewWidth: bounds.width)
        lastPanPoint = p
    }
    override func rightMouseUp(with event: NSEvent) {
        dragMode = .none
        timeline.setToolOverride(nil)
    }

    // MARK: - Hover (the live pointer readout)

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
        let p = convert(event.locationInWindow, from: nil)
        emitHover(atX: p.x, viewWidth: bounds.width)
    }

    override func mouseExited(with event: NSEvent) {
        super.mouseExited(with: event)
        guard lastHoverFrame != nil else { return }
        lastHoverFrame = nil
        timeline.setHoverFrame(nil)
        onHover?(nil)
        needsDisplay = true
    }

    // MARK: - Throttled pointer work

    /// The pointer's column — the throttle unit.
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
        pendingLoopRegion = region
        let column = pointerColumn(atX: x)
        if column != lastPointerColumn {
            lastPointerColumn = column
            onLoopRegion?(region.start, region.end)
        }
        needsDisplay = true
    }

    private func emitHover(atX x: CGFloat, viewWidth: CGFloat) {
        let frame = timeline.frame(atX: x, viewWidth: viewWidth)
        guard frame != lastHoverFrame else { return }
        lastHoverFrame = frame
        timeline.setHoverFrame(frame)
        onHover?(frame)
        needsDisplay = true
    }

    // MARK: - Repaint during a drag
    //
    // There is NO per-view display link here: the controller runs a 60 Hz
    // common-mode timer that marks the views dirty through the shared
    // timeline, so the playhead follows the pointer at display rate. The
    // view only has to say "I changed" — see `emitHover` /
    // `updateLoopDrag`.

    // MARK: - Zoom

    override func scrollWheel(with event: NSEvent) {
        let p = convert(event.locationInWindow, from: nil)
        // A SMALL continuous factor per event: a trackpad sends many small
        // deltas, a mouse wheel one notch at a time — both feel the same.
        let base = event.hasPreciseScrollingDeltas ? 0.010 : 0.08
        let factor = exp(-Double(event.scrollingDeltaY) * base)
        let fx = Double(p.x) / Double(max(1, bounds.width))
        timeline.zoom(byFactor: factor, atXFraction: fx)
    }

    // MARK: - Drawing

    /// The amplitude of a full-scale (±1.0) sample, in points. The lane
    /// keeps a little headroom (the 0 dBFS rule sits inside the lane) but
    /// fills far more of its height than the old 42 % half-scale.
    private var amplitudeScale: CGFloat {
        (bounds.height / 2) * 0.92
    }

    override func draw(_ dirtyRect: NSRect) {
        // Same clear colour family as the spectrogram so the lane reads as a
        // contiguous canvas, not a floating panel.
        DeckTheme.Color.panelSunken.setFill()
        NSBezierPath(rect: bounds).fill()

        let midY = bounds.midY
        let amp = amplitudeScale

        // Faint dBFS grid behind the envelope: 0, −6, −12, −20 dB.
        drawDbGrid(midY: midY, amp: amp)

        // Zero / centre line — the reference the envelope is drawn around.
        let zero = NSBezierPath()
        zero.move(to: NSPoint(x: 0, y: midY))
        zero.line(to: NSPoint(x: bounds.width, y: midY))
        DeckTheme.Color.gridStrong.setStroke()
        zero.lineWidth = DeckTheme.Metric.hairline
        zero.stroke()

        let columns = resolveColumnWindow()
        if !columns.isEmpty {
            // Peak envelope: a FILLED polygon between the min line and the
            // max line of every KNOWN pixel column. Unknown columns (engine
            // NOT_FOUND: not yet produced or evicted) are left BLANK — the
            // background and the zero line show through — never drawn as a
            // zero-amplitude line (unknown is not silence).
            drawEnvelope(window: columns, midY: midY, amp: amp)

            // RMS core: the engine's own RMS per tile (noctilio_spectro_peaks
            // → p.rms), drawn inside the envelope. A column whose min/max is
            // known but whose RMS is not gets NO core — never a fabricated
            // one.
            drawRMSCore(window: columns, midY: midY, amp: amp)
        }

        // Loop region (from the shared timeline) — drawn LIVE while it is
        // being dragged out.
        let region = pendingLoopRegion ?? timeline.loopRegion
        if let region, region.end > region.start {
            let x0 = timeline.xPosition(forFrame: region.start, viewWidth: bounds.width)
            let x1 = timeline.xPosition(forFrame: region.end, viewWidth: bounds.width)
            DeckTheme.Color.loop.withAlphaComponent(0.16).setFill()
            NSBezierPath(rect: NSRect(x: x0, y: 0, width: max(0, x1 - x0), height: bounds.height)).fill()
            DeckTheme.Color.loop.withAlphaComponent(0.75).setFill()
            if x0 >= -0.5 {
                NSBezierPath(rect: NSRect(x: x0 - 0.5, y: 0, width: 1, height: bounds.height)).fill()
            }
            if x1 <= bounds.width + 0.5 {
                NSBezierPath(rect: NSRect(x: x1 - 0.5, y: 0, width: 1, height: bounds.height)).fill()
            }
        }

        // Playhead (from the shared timeline).
        let px = timeline.xPosition(forFrame: timeline.playheadFrame, viewWidth: bounds.width)
        if px >= 0, px <= bounds.width {
            let play = NSBezierPath()
            play.move(to: NSPoint(x: px, y: 0))
            play.line(to: NSPoint(x: px, y: bounds.height))
            DeckTheme.Color.playhead.setStroke()
            play.lineWidth = DeckTheme.Metric.hairline
            play.stroke()
        }

        // The pointer line (the live hover position).
        if let hover = timeline.hoverFrame {
            let hx = timeline.xPosition(forFrame: hover, viewWidth: bounds.width)
            if hx >= 0, hx <= bounds.width {
                DeckTheme.Color.textSecondary.withAlphaComponent(0.35).setStroke()
                let line = NSBezierPath()
                line.move(to: NSPoint(x: hx, y: 0))
                line.line(to: NSPoint(x: hx, y: bounds.height))
                line.lineWidth = DeckTheme.Metric.hairline
                line.stroke()
            }
        }

        // The tool badge — the active mode is visible IN the lane, not only
        // in the strip.
        drawToolBadge()
    }

    // MARK: - Drawing helpers

    /// The per-column envelope, CACHED.
    ///
    /// The expensive per-column work (the envelope adapter walks the raw
    /// samples of the visible range) runs ONLY when the visible range, the
    /// zoom, the lane's width or the engine's progress changed — a playhead
    /// tick repaints without touching it at all.
    ///
    /// The cache holds a window WIDER than the view (a margin on each side),
    /// so a PAN is served by slicing the cached columns: the redraw work is
    /// proportional to the number of DRAWN COLUMNS, never to the number of
    /// samples in the file.
    private func resolveColumnWindow() -> ColumnWindow {
        guard let envelope, timeline.totalFrames > 0, bounds.width > 2 else {
            return ColumnWindow(columns: [], offset: 0, count: 0)
        }
        let viewWidth = max(2, Int(bounds.width))
        let framesPerColumn = timeline.visibleFrames / Double(viewWidth)

        // The cached window still covers the view at the same pixel
        // resolution → slice it (a pan costs nothing).
        if let cache = columnCache,
           cache.width > 0,
           abs(cache.visibleFrames / Double(cache.width) - framesPerColumn) < 1e-9 {
            let delta = timeline.startFrame - cache.startFrame
            let offset = Int((delta / framesPerColumn).rounded())
            if offset >= 0, offset + viewWidth <= cache.width {
                return ColumnWindow(columns: cache.columns, offset: offset, count: viewWidth)
            }
        }

        // Recompute — over a window with a margin on each side, so the next
        // pan is free. The margin is a whole number of columns, so the
        // cached columns are EXACTLY the columns a direct call would give.
        let margin = max(16, viewWidth / 4)
        let cacheWidth = viewWidth + 2 * margin
        let cacheVisible = timeline.visibleFrames * (Double(cacheWidth) / Double(viewWidth))
        let cacheStart = timeline.startFrame - Double(margin) * framesPerColumn
        let columns = envelope.columns(startFrame: cacheStart, visibleFrames: cacheVisible,
                                       width: cacheWidth)
        columnCache = ColumnCache(startFrame: cacheStart, visibleFrames: cacheVisible,
                                  width: cacheWidth, columns: columns)
        return ColumnWindow(columns: columns, offset: margin, count: viewWidth)
    }

    /// The dBFS grid (0, −6, −12, −20 dB) with tiny labels on the right.
    private func drawDbGrid(midY: CGFloat, amp: CGFloat) {
        let levels: [Double] = [0, -6, -12, -20]
        let attrs: [NSAttributedString.Key: Any] = [
            .font: DeckTheme.Font.mono(8),
            .foregroundColor: DeckTheme.Color.textTertiary,
        ]
        // One path for every grid line — the draw path allocates nothing
        // per pixel.
        let grid = NSBezierPath()
        for db in levels {
            let a = CGFloat(pow(10.0, db / 20.0))
            let dy = a * amp
            for sign in [CGFloat(1), CGFloat(-1)] {
                let y = midY + sign * dy
                guard y >= 0, y <= bounds.height else { continue }
                grid.move(to: NSPoint(x: 0, y: y))
                grid.line(to: NSPoint(x: bounds.width, y: y))
            }
            if db == 0 { continue }   // 0 dBFS is the top rule; the label would sit on the edge
            let label = String(format: "%.0f dB", db)
            let size = (label as NSString).size(withAttributes: attrs)
            (label as NSString).draw(at: NSPoint(x: max(2, bounds.width - size.width - 3),
                                                y: midY - a * amp - size.height - 1),
                                     withAttributes: attrs)
        }
        DeckTheme.Color.grid.setStroke()
        grid.lineWidth = DeckTheme.Metric.hairline
        grid.stroke()
    }

    /// The filled min/max envelope, one polygon per run of known columns.
    private func drawEnvelope(window: ColumnWindow, midY: CGFloat, amp: CGFloat) {
        let path = NSBezierPath()
        let columns = window.columns
        let base = window.offset
        var runStart = -1
        for x in 0...window.count {
            let known = x < window.count && columns[base + x].isKnown
            if known && runStart < 0 { runStart = x }
            if !known && runStart >= 0 {
                appendRun(path: path, columns: columns, base: base, from: runStart, to: x - 1,
                          midY: midY, amp: amp)
                runStart = -1
            }
        }
        DeckTheme.Color.waveform.setFill()
        path.fill()
    }

    /// The RMS core, one polygon per run of known columns.
    private func drawRMSCore(window: ColumnWindow, midY: CGFloat, amp: CGFloat) {
        let path = NSBezierPath()
        let columns = window.columns
        let base = window.offset
        var runStart = -1
        for x in 0...window.count {
            let known = x < window.count && columns[base + x].isKnown && columns[base + x].isRMSKnown
            if known && runStart < 0 { runStart = x }
            if !known && runStart >= 0 {
                appendRun(path: path, columns: columns, base: base, from: runStart, to: x - 1,
                          midY: midY, amp: amp, rmsOnly: true)
                runStart = -1
            }
        }
        DeckTheme.Color.waveformRMS.setFill()
        path.fill()
    }

    /// Appends one closed polygon (the band between the two edges) for the
    /// visible columns [from...to] (offsets into the cached window).
    private func appendRun(path: NSBezierPath, columns: [WaveformEnvelope.Column],
                           base: Int, from: Int, to: Int, midY: CGFloat, amp: CGFloat,
                           rmsOnly: Bool = false) {
        guard from <= to, from >= 0, base + to < columns.count else { return }
        // Upper edge, left → right.
        var started = false
        for x in from...to {
            let c = columns[base + x]
            let top = rmsOnly ? CGFloat(c.rmsValue) * amp : CGFloat(c.maxValue) * amp
            let point = NSPoint(x: CGFloat(x), y: midY + top)
            if !started {
                path.move(to: point)
                started = true
            } else {
                path.line(to: point)
            }
        }
        guard started else { return }
        // Lower edge, right → left.
        for x in stride(from: to, through: from, by: -1) {
            let c = columns[base + x]
            let bottom = rmsOnly ? -CGFloat(c.rmsValue) * amp : CGFloat(c.minValue) * amp
            path.line(to: NSPoint(x: CGFloat(x), y: midY + bottom))
        }
        path.close()
    }

    /// The tool badge in the lane's top-left corner: the active mode, plus
    /// the modifier override when one is in force.
    private func drawToolBadge() {
        let h = bounds.height
        guard h > 20 else { return }
        let tool = timeline.effectiveTool
        var x: CGFloat = 6
        x += drawChip(tool.badgeText,
                      at: NSPoint(x: x, y: h - 20),
                      fill: badgeColor(for: tool),
                      textColor: DeckTheme.Color.onAccent) + 4
        if let over = timeline.toolOverride {
            let prefix = (over == .loopSelect) ? "⌘" : "⌥"
            _ = drawChip("\(prefix) \(over.badgeText)",
                         at: NSPoint(x: x, y: h - 20),
                         fill: DeckTheme.Color.panel,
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

    /// A small labelled plate; returns its width.
    @discardableResult
    private func drawChip(_ text: String, at origin: NSPoint,
                          fill: NSColor, textColor: NSColor) -> CGFloat {
        let font = DeckTheme.Font.monoText(9, weight: .semibold)
        let attributes: [NSAttributedString.Key: Any] = [
            .font: font,
            .foregroundColor: textColor,
        ]
        let attributed = NSAttributedString(string: text, attributes: attributes)
        let size = attributed.size()
        let rect = NSRect(x: origin.x, y: origin.y,
                          width: ceil(size.width) + 10, height: ceil(size.height) + 4)
        let plate = NSBezierPath(roundedRect: rect, xRadius: 4, yRadius: 4)
        fill.setFill()
        plate.fill()
        DeckTheme.Color.separator.setStroke()
        plate.lineWidth = DeckTheme.Metric.hairline
        plate.stroke()
        attributed.draw(at: NSPoint(x: rect.minX + 5, y: rect.minY + 2))
        return rect.width
    }
}
