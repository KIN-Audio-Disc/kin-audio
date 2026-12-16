//
// TimelineModel.swift
// CassettePlayer
//
// The shared timeline — the single source of truth for everything on the
// TIME axis. The waveform lane, the spectrogram, the playhead and the
// zoom/scroll bar ALL read and mutate this one model, so they can never
// disagree about what is on screen:
//
//   • the visible TIME range (startFrame + visibleFrames — zoom/scroll)
//   • the playhead position (in absolute input frames)
//   • the loop region (or none)
//   • the active tool mode (scrub / loop-select / pan) and the modifier
//     override that is in force for the duration of a drag
//   • the pointer's hover frame (what the readout shows)
//
// The spectrogram's FREQUENCY axis is deliberately NOT here: it has no
// counterpart in the waveform lane or the zoom bar, so it stays with the
// renderer. The shared axis is time, and this model owns it.
//
// Frame ⇄ view-point mapping helpers also live here so every consumer
// converts with the same arithmetic.
//
// TOOL SEMANTICS (the three explicit tools — one sentence each)
// -------------------------------------------------------------
//   SCRUB — click or drag anywhere to move the playhead (seek). While
//           dragging, the playhead tracks the pointer continuously.
//   LOOP  — drag out a region; the region is drawn LIVE (a filled band plus
//           two edges) WHILE dragging, and its extent is shown as
//           "0:12.400 → 0:19.900". A click with no drag clears the region.
//   PAN   — drag moves the TIME window only. The frequency axis NEVER moves
//           with the pan tool (that is a separate axis); frequency panning
//           belongs to the ⌥-drag modifier, which still works.
//
//   MODIFIER OVERRIDES (temporary, for the duration of one drag only):
//     ⌘-drag           → LOOP  (drag out a region)
//     ⌥-drag / right-drag → PAN (time AND frequency in the spectrogram)
//   The canvas shows the override as a badge ("⌘ LOOP", "⌥ PAN") so the
//   user is never guessing which mode a drag is in.
//
// ZOOM MODEL
// ----------
//   • CONTINUOUS zoom (scroll wheel / trackpad scroll / pinch) is a small
//     multiplicative factor per event, anchored at the pointer: the frame
//     under the pointer never moves. A single event can never change the
//     visible span by more than 2× (see `maxZoomStepFactor`).
//   • STEPPED zoom is a separate, explicit affordance: `zoomStep(_:)` walks
//     the engine's own resolution ladder — 4096 / 2048 / 1024 / 512 / 256 /
//     128 frames per hop — because each rung is a REAL change in the
//     picture (the engine picks its spectrogram tier from the visible span).
//     A step lands exactly on a rung and changes the span by 1.25…2×.
//
// Frame ⇄ view-point mapping helpers also live here so every consumer
// converts with the same arithmetic.

import CoreGraphics
import Foundation

/// The explicit editing tools. Modifier drags temporarily override the
/// active tool for the duration of the drag and then return to it — see the
/// README for the full precedence rule.
enum TimelineTool: Int, CaseIterable {
    case scrub = 0
    case loopSelect = 1
    case pan = 2

    var displayName: String {
        switch self {
        case .scrub: return "Scrub"
        case .loopSelect: return "Loop"
        case .pan: return "Pan"
        }
    }

    /// The badge drawn in the corner of the canvas (upper case, short).
    var badgeText: String {
        switch self {
        case .scrub: return "SCRUB"
        case .loopSelect: return "LOOP"
        case .pan: return "PAN"
        }
    }

    /// ONE sentence: what the tool does. Used for the strip's tooltips and
    /// for the help panel.
    var tooltip: String {
        switch self {
        case .scrub:
            return "Scrub: click or drag anywhere to move the playhead (seek)."
        case .loopSelect:
            return "Loop: drag out a region to loop it — a click with no drag clears the region."
        case .pan:
            return "Pan: drag to move the time window; the frequency axis stays where it is."
        }
    }
}

final class TimelineModel {
    /// Smallest zoom window, in frames (matches the renderer's old time
    /// floor so deep zooms behave identically to before).
    static let minVisibleFrames: Double = 16

    /// The engine's resolution ladder — frames per hop, one entry per
    /// spectrogram tier, coarsest first: 4096 → 128. A stepped zoom lands
    /// on these rungs because each rung is a real change in the picture.
    static let zoomHopLadder: [Double] = [4096, 2048, 1024, 512, 256, 128]

    /// The largest span change ONE zoom event may cause (a factor of 2).
    static let maxZoomStepFactor: Double = 2.0

    /// The smallest span change a stepped zoom may cause — a step that
    /// changed less than this would look like "nothing happened".
    static let minZoomStepFactor: Double = 1.25

    private(set) var totalFrames: Int = 0
    /// First visible frame, in absolute input frames.
    private(set) var startFrame: Double = 0
    /// Number of frames visible across the current view width.
    private(set) var visibleFrames: Double = 0
    /// Playhead, in absolute input frames.
    private(set) var playheadFrame: Double = 0
    /// Dragged-out loop region (absolute frames), or nil.
    private(set) var loopRegion: (start: Double, end: Double)?
    /// The active editing tool chosen in the tool strip.
    var activeTool: TimelineTool = .scrub {
        didSet {
            guard activeTool != oldValue else { return }
            notify()
        }
    }
    /// The tool a MODIFIER forced for the duration of the current drag
    /// (nil when no modifier drag is in flight). The canvas shows it as a
    /// badge so the override is never invisible.
    private(set) var toolOverride: TimelineTool? {
        didSet {
            guard toolOverride != oldValue else { return }
            notify()
        }
    }
    /// The absolute frame under the pointer, or nil when the pointer is not
    /// over the canvas. Set by the views; read by the controller's readout.
    private(set) var hoverFrame: Double?
    /// The stream's sample rate (0 until a tape is loaded). Needed to turn
    /// frames into a timecode for the loop-region readout.
    private(set) var sampleRate: Double = 0
    /// How many pixel columns the canvas is wide. The stepped zoom uses it
    /// to put the span exactly on an engine rung (one engine column per
    /// pixel at that rung).
    private(set) var columnTarget: Double = 1024
    /// Which rung of `zoomHopLadder` the current span corresponds to
    /// (0 = coarsest 4096 frames/hop … 5 = finest 128 frames/hop).
    private(set) var zoomRungIndex: Int = 0

    /// Fired after every mutation so the views that draw from this model can
    /// repaint (waveform lane, zoom/scroll bar, time readout).
    var onDidChange: (() -> Void)?

    /// First frame past the visible window.
    var endFrame: Double { startFrame + visibleFrames }

    /// The tool that is actually in force right now: the modifier override
    /// while a modifier drag is in flight, otherwise the strip's tool.
    var effectiveTool: TimelineTool { toolOverride ?? activeTool }

    /// The rung's hop size in frames (the engine's per-hop resolution).
    var zoomRungHop: Double { Self.zoomHopLadder[max(0, min(Self.zoomHopLadder.count - 1, zoomRungIndex))] }

    // MARK: - Configuration

    /// Load a tape (or clear it). Resets the view to the whole file.
    func configure(totalFrames: Int) {
        let t = max(0, totalFrames)
        self.totalFrames = t
        startFrame = 0
        visibleFrames = Double(t)
        playheadFrame = 0
        loopRegion = nil
        hoverFrame = nil
        updateZoomRung()
        notify()
    }

    /// Load a tape AND its sample rate (the rate is what turns frames into
    /// a timecode for the loop-region readout). `configure(totalFrames:)`
    /// keeps working exactly as before.
    func configure(totalFrames: Int, sampleRate: Double) {
        self.sampleRate = sampleRate > 0 ? sampleRate : 0
        configure(totalFrames: totalFrames)
    }

    /// The stream's sample rate (0 when unknown).
    func setSampleRate(_ rate: Double) {
        guard rate > 0, rate != sampleRate else { return }
        sampleRate = rate
    }

    /// How many pixel columns the canvas has (the views keep this current).
    func setColumnTarget(_ columns: Double) {
        guard columns > 0, columns != columnTarget else { return }
        columnTarget = columns
        updateZoomRung()
    }

    /// Jump back to seeing the whole file.
    func resetView() {
        guard totalFrames > 0 else { return }
        startFrame = 0
        visibleFrames = Double(totalFrames)
        updateZoomRung()
        notify()
    }

    // MARK: - Playhead

    func setPlayhead(_ frame: Double) {
        let clamped = clampFrame(frame)
        if clamped != playheadFrame {
            playheadFrame = clamped
            notify()
        }
    }

    private func clampFrame(_ f: Double) -> Double {
        guard totalFrames > 0 else { return 0 }
        return min(max(0, f), Double(totalFrames))
    }

    // MARK: - Hover (the pointer readout)

    /// The pointer's frame under the canvas. Set by the views on every
    /// mouse-moved event; nil when the pointer leaves. This does NOT
    /// notify: the hover is not a picture change, and a repaint per mouse
    /// move is exactly the cost the hover readout must not pay.
    func setHoverFrame(_ frame: Double?) {
        hoverFrame = frame
    }

    // MARK: - Tool override

    /// Force a tool for the duration of a drag (⌘ → loop, ⌥ → pan). Pass
    /// nil when the drag ends: the strip's tool resumes.
    func setToolOverride(_ tool: TimelineTool?) {
        toolOverride = tool
    }

    // MARK: - Frame ⇄ view-point mapping

    /// Frames per view point at the current zoom for the given view width.
    func framesPerPoint(viewWidth: CGFloat) -> Double {
        visibleFrames / Double(max(1, viewWidth))
    }

    /// View x (points) for an absolute frame.
    func xPosition(forFrame frame: Double, viewWidth: CGFloat) -> CGFloat {
        guard visibleFrames > 0 else { return 0 }
        return CGFloat((frame - startFrame) / visibleFrames) * viewWidth
    }

    /// Absolute frame under a view x (points).
    func frame(atX x: CGFloat, viewWidth: CGFloat) -> Double {
        guard totalFrames > 0, viewWidth > 0 else { return 0 }
        return startFrame + Double(x / viewWidth) * visibleFrames
    }

    // MARK: - Scroll / pan

    /// Scroll the visible window by a frame delta (absolute input frames).
    func scroll(byFrameDelta delta: Double) {
        guard totalFrames > 0 else { return }
        startFrame += delta
        clampStart()
        notify()
    }

    /// Pan by a view-point delta (drag delta in points) — the content follows
    /// the cursor, matching the renderer's original pan behaviour.
    func pan(byPixels dx: CGFloat, viewWidth: CGFloat) {
        scroll(byFrameDelta: -Double(dx) * framesPerPoint(viewWidth: viewWidth))
    }

    /// Centre the visible window on an absolute frame (zoom-bar click).
    func center(onFrame frame: Double) {
        guard totalFrames > 0 else { return }
        startFrame = frame - visibleFrames / 2.0
        clampStart()
        notify()
    }

    // MARK: - Zoom

    /// Multiply the visible span by `factor` (< 1 zooms in), keeping the
    /// frame under the cursor's horizontal fraction (`fx`, 0...1) fixed.
    ///
    /// The factor is CLAMPED so one event can never change the visible span
    /// by more than a factor of two — that is what makes the zoom feel
    /// continuous instead of abrupt. Bigger jumps are made with
    /// `zoomStep(_:atXFraction:)`, one ladder rung at a time.
    func zoom(byFactor factor: Double, atXFraction fx: Double) {
        guard totalFrames > 0 else { return }
        let clampedFactor = min(max(factor, 1.0 / Self.maxZoomStepFactor),
                                Self.maxZoomStepFactor)
        let newVisible = clampVisible(visibleFrames * clampedFactor)
        guard newVisible != visibleFrames else { return }
        let fxClamped = min(max(0, fx), 1)
        let cursorFrame = startFrame + fxClamped * visibleFrames
        startFrame = cursorFrame - fxClamped * newVisible
        visibleFrames = newVisible
        clampStart()
        updateZoomRung()
        notify()
    }

    /// ONE discrete zoom step along the engine's resolution ladder.
    ///
    ///   direction > 0 → finer (the visible span shrinks)
    ///   direction < 0 → coarser (the visible span grows)
    ///
    /// The target span is the rung's NATIVE span — `hop × columnTarget`,
    /// i.e. exactly one engine column per pixel at that tier — so a step
    /// lands on a rung and therefore on a genuinely different picture. The
    /// step is bounded to 1.25…2× so it is never abrupt and never a
    /// no-op, and the frame under `fx` stays where it is.
    func zoomStep(_ direction: Int, atXFraction fx: Double) {
        guard totalFrames > 0 else { return }
        let targets = Self.zoomHopLadder.map { $0 * max(1, columnTarget) }
        var target: Double?
        var targetRung = zoomRungIndex

        if direction > 0 {
            // Finer: the FINEST rung whose span is at least
            // minZoomStepFactor smaller than the current one.
            for (rung, span) in targets.enumerated()
            where span <= visibleFrames / Self.minZoomStepFactor {
                if target == nil || span > target! {
                    target = span
                    targetRung = rung
                }
            }
        } else {
            // Coarser: the COARSEST rung whose span is at least
            // minZoomStepFactor larger than the current one.
            for (rung, span) in targets.enumerated()
            where span >= visibleFrames * Self.minZoomStepFactor {
                if target == nil || span < target! {
                    target = span
                    targetRung = rung
                }
            }
        }
        guard let newSpan = target else { return }
        let fxClamped = min(max(0, fx), 1)
        let cursorFrame = startFrame + fxClamped * visibleFrames
        let clampedSpan = clampVisible(newSpan)
        guard clampedSpan != visibleFrames else { return }
        visibleFrames = clampedSpan
        startFrame = cursorFrame - fxClamped * visibleFrames
        clampStart()
        zoomRungIndex = targetRung
        notify()
    }

    /// Recompute which engine rung the current span sits on (the closest
    /// rung in log space — the ladder is geometric).
    private func updateZoomRung() {
        guard columnTarget > 0, visibleFrames > 0 else { return }
        let framesPerColumn = visibleFrames / columnTarget
        var best = 0
        var bestDistance = Double.greatestFiniteMagnitude
        for (index, hop) in Self.zoomHopLadder.enumerated() {
            let distance = abs(log2(hop / framesPerColumn))
            if distance < bestDistance {
                bestDistance = distance
                best = index
            }
        }
        zoomRungIndex = best
    }

    // MARK: - Window (zoom/scroll bar)

    /// Set the visible window directly (zoom-bar edge drags). Clamps to the
    /// file and enforces the minimum visible width.
    func setWindow(start newStart: Double, end newEnd: Double) {
        guard totalFrames > 0 else { return }
        let minVisible = min(Self.minVisibleFrames, Double(totalFrames))
        let maxStart = Double(totalFrames) - minVisible
        var s = min(max(0, newStart), maxStart)
        let e = min(max(s + minVisible, newEnd), Double(totalFrames))
        s = min(s, e - minVisible)
        startFrame = s
        visibleFrames = e - s
        clampStart()
        updateZoomRung()
        notify()
    }

    // MARK: - Loop region

    func setLoopRegion(start: Double, end: Double) {
        guard end > start else { return }
        loopRegion = (start, end)
        notify()
    }

    func clearLoopRegion() {
        guard loopRegion != nil else { return }
        loopRegion = nil
        notify()
    }

    // MARK: - Timecodes (frames → "0:12.400")

    /// The loop region's extent as a timecode pair, e.g. "0:12.400 →
    /// 0:19.900" (nil when there is no region). With no sample rate known
    /// the frames are shown instead — never a made-up time.
    var loopRegionLabel: String? {
        guard let loop = loopRegion, loop.end > loop.start else { return nil }
        return "\(timecode(forFrame: loop.start)) → \(timecode(forFrame: loop.end))"
    }

    /// A timecode for an absolute frame: "m:ss.mmm" (or "h:mm:ss.mmm").
    func timecode(forFrame frame: Double) -> String {
        guard sampleRate > 0 else { return String(format: "%.0f fr", frame) }
        return Self.formatTimecode(frame / sampleRate)
    }

    /// m:ss.mmm (or h:mm:ss.mmm) — the precise one-line readout.
    static func formatTimecode(_ seconds: Double) -> String {
        guard seconds.isFinite, seconds >= 0 else { return "0:00.000" }
        let totalMillis = Int((seconds * 1000).rounded())
        let millis = totalMillis % 1000
        let wholeSeconds = totalMillis / 1000
        let minutes = (wholeSeconds / 60) % 60
        let hours = wholeSeconds / 3600
        if hours > 0 {
            return String(format: "%d:%02d:%02d.%03d", hours, minutes, wholeSeconds % 60, millis)
        }
        return String(format: "%d:%02d.%03d", minutes, wholeSeconds % 60, millis)
    }

    // MARK: - Scrub ownership (who owns the playhead)

    /// How long the POINTER keeps the playhead after the last scrub event.
    ///
    /// The controller's tick runs at 60 Hz and normally drives the playhead
    /// from the engine's own cursor. During a scrub drag that is wrong: the
    /// engine seek is throttled (40 ms) and the engine has not seeked yet,
    /// so the tick would drag the playhead back to the engine's OLD
    /// position on every tick — the "the cursor snaps back to 0 and it is
    /// glitchy" bug. While a drag is in flight the POINTER owns the
    /// playhead and the engine catches up behind the scenes.
    static let scrubGrace: CFTimeInterval = 0.12

    /// The frame under the pointer while a scrub is in flight (nil when the
    /// engine owns the playhead).
    private(set) var scrubFrame: Double?
    /// When the last scrub event arrived.
    private var lastScrubAt: CFTimeInterval = 0

    /// A scrub event: the pointer now owns the playhead.
    func noteScrub(atFrame frame: Double, time: CFTimeInterval) {
        scrubFrame = frame
        lastScrubAt = time
    }

    /// The scrub drag ENDED: the engine owns the playhead again, and the
    /// playhead stays where the pointer was released (the engine has just
    /// been seeked there).
    func endScrub() {
        scrubFrame = nil
    }

    /// The frame the playhead should show RIGHT NOW.
    ///
    /// While a scrub is in flight this is the POINTER's frame. Once the
    /// scrub has been quiet for `scrubGrace`, the engine owns the playhead
    /// again (it has seeked by then).
    func resolvedPlayhead(engineFrame: Double, now: CFTimeInterval) -> Double {
        if let scrub = scrubFrame {
            if now - lastScrubAt <= Self.scrubGrace {
                return scrub
            }
            scrubFrame = nil
        }
        return engineFrame
    }

    // MARK: - Clamping

    private func clampVisible(_ frames: Double) -> Double {
        let minVisible = min(Self.minVisibleFrames, Double(totalFrames))
        return min(max(frames, minVisible), Double(totalFrames))
    }

    private func clampStart() {
        if totalFrames <= 0 {
            startFrame = 0
            visibleFrames = 0
            return
        }
        if visibleFrames >= Double(totalFrames) {
            visibleFrames = Double(totalFrames)
            startFrame = 0
        } else {
            startFrame = min(max(0, startFrame), Double(totalFrames) - visibleFrames)
        }
    }

    private func notify() {
        onDidChange?()
    }
}
