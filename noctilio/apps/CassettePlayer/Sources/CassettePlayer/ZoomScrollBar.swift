//
// ZoomScrollBar.swift
// CassettePlayer
//
// The thin full-width zoom/scroll bar along the bottom — the single biggest
// usability fix in the redesign. It always reflects the TimelineModel:
//
//   • the whole bar = the whole file,
//   • the amber window = exactly the visible range (startFrame…endFrame),
//   • dragging inside the window scrolls,
//   • dragging the window's edges resizes it (zooms),
//   • clicking outside the window centres the view there,
//   • a cream tick marks the playhead.
//
// The view is 16pt tall but the mouse hit area uses the FULL view height, so
// it stays comfortably grabbable; only the painted bar is small (~6pt) —
// Edison's thin-strip look without the fiddly hit target.
//
// The frame ⇄ bar-coordinate mapping is pure and static so the selftest can
// verify the round-trip headlessly.

import AppKit

final class ZoomScrollBar: NSView {
    let timeline: TimelineModel

    private enum DragMode { case none, scroll, resizeLeft, resizeRight }
    private var dragMode: DragMode = .none
    private var dragStartX: CGFloat = 0
    private var windowStartAtDrag: Double = 0
    private var windowVisibleAtDrag: Double = 0
    private var windowEndAtDrag: Double = 0

    init(timeline: TimelineModel) {
        self.timeline = timeline
        super.init(frame: .zero)
        toolTip = "Whole-file navigator: drag the amber window to scroll, drag its "
            + "edges to zoom, click outside it to jump there. The spectrogram and "
            + "waveform do the same with scroll / ⌘-drag / ⌥-drag."
        // The painted bar must not be clipped by the view's bounds.
        layer?.masksToBounds = false
    }
    @available(*, unavailable)
    required init(coder: NSCoder) { fatalError("init(coder:) is not available") }

    // MARK: - Pure bar mapping (verified by --selftest)

    /// Bar x for an absolute frame (linear over the whole file).
    static func barX(forFrame frame: Double, totalFrames: Double, barWidth: CGFloat) -> CGFloat {
        guard totalFrames > 0, barWidth > 0 else { return 0 }
        return CGFloat(frame / totalFrames) * barWidth
    }

    /// Absolute frame for a bar x.
    static func frame(atBarX x: CGFloat, totalFrames: Double, barWidth: CGFloat) -> Double {
        guard totalFrames > 0, barWidth > 0 else { return 0 }
        return Double(x / barWidth) * totalFrames
    }

    // MARK: - Mouse

    override func mouseDown(with event: NSEvent) {
        super.mouseDown(with: event)
        window?.makeFirstResponder(self)
        let p = convert(event.locationInWindow, from: nil)
        guard timeline.totalFrames > 0 else { return }
        let w = bounds.width
        guard w > 0 else { return }
        let total = Double(timeline.totalFrames)
        let s = ZoomScrollBar.barX(forFrame: timeline.startFrame, totalFrames: total, barWidth: w)
        let e = ZoomScrollBar.barX(forFrame: timeline.endFrame, totalFrames: total, barWidth: w)
        let handle: CGFloat = 6
        dragStartX = p.x
        windowStartAtDrag = timeline.startFrame
        windowVisibleAtDrag = timeline.visibleFrames
        windowEndAtDrag = timeline.endFrame

        let onWindow = p.x >= s - handle && p.x <= e + handle
        if onWindow {
            let wideEnough = e - s > handle * 2
            if wideEnough && p.x <= s + handle {
                dragMode = .resizeLeft
            } else if wideEnough && p.x >= e - handle {
                dragMode = .resizeRight
            } else {
                dragMode = .scroll
            }
        } else {
            // Click outside the window: centre the view there.
            dragMode = .none
            timeline.center(onFrame: ZoomScrollBar.frame(atBarX: p.x, totalFrames: total, barWidth: w))
        }
    }

    override func mouseDragged(with event: NSEvent) {
        guard timeline.totalFrames > 0, dragMode != .none else { return }
        let p = convert(event.locationInWindow, from: nil)
        let w = bounds.width
        let total = Double(timeline.totalFrames)
        switch dragMode {
        case .none:
            break
        case .scroll:
            let frac = Double((p.x - dragStartX) / max(1, w))
            timeline.scroll(byFrameDelta: frac * windowVisibleAtDrag)
        case .resizeLeft:
            // Keep the right edge fixed; drag the left edge.
            var s = ZoomScrollBar.frame(atBarX: p.x, totalFrames: total, barWidth: w)
            let minVisible = min(TimelineModel.minVisibleFrames, total)
            s = min(max(0, s), windowEndAtDrag - minVisible)
            timeline.setWindow(start: s, end: windowEndAtDrag)
        case .resizeRight:
            // Keep the left edge fixed; drag the right edge.
            var e = ZoomScrollBar.frame(atBarX: p.x, totalFrames: total, barWidth: w)
            let minVisible = min(TimelineModel.minVisibleFrames, total)
            e = min(max(windowStartAtDrag + minVisible, e), total)
            timeline.setWindow(start: windowStartAtDrag, end: e)
        }
    }

    override func mouseUp(with event: NSEvent) {
        dragMode = .none
    }

    // MARK: - Drawing

    override func draw(_ dirtyRect: NSRect) {
        let w = bounds.width
        let h = bounds.height
        // The painted bar is taller than the old 6pt sliver: at 6pt on a
        // near-black background the whole navigator read as a single hairline
        // and the visible-window affordance was impossible to see.
        let trackHeight: CGFloat = 8
        let trackY = (h - trackHeight) / 2

        // Track — a recessed groove, clearly lighter than the window.
        let track = NSBezierPath(roundedRect: NSRect(x: 0, y: trackY, width: w, height: trackHeight),
                                 xRadius: trackHeight / 2, yRadius: trackHeight / 2)
        DeckTheme.Color.panelSunken.setFill()
        track.fill()
        DeckTheme.Color.separator.setStroke()
        track.lineWidth = 1
        track.stroke()

        guard timeline.totalFrames > 0 else {
            // No tape: say so instead of drawing an empty groove.
            let attrs: [NSAttributedString.Key: Any] = [
                .font: DeckTheme.Font.monoText(9, weight: .semibold),
                .foregroundColor: DeckTheme.Color.textTertiary,
            ]
            (("NO TAPE") as NSString).draw(at: NSPoint(x: 8, y: (h - 12) / 2),
                                            withAttributes: attrs)
            return
        }

        let total = Double(timeline.totalFrames)
        let s = ZoomScrollBar.barX(forFrame: timeline.startFrame, totalFrames: total, barWidth: w)
        let e = ZoomScrollBar.barX(forFrame: timeline.endFrame, totalFrames: total, barWidth: w)
        guard e > s else { return }

        // Visible window.
        let window = NSBezierPath(roundedRect: NSRect(x: s, y: trackY, width: max(1, e - s), height: trackHeight),
                                  xRadius: trackHeight / 2, yRadius: trackHeight / 2)
        DeckTheme.Color.accent.setFill()
        window.fill()

        // Edge handles: bright inlays so the resize affordance reads.
        if e - s > 8 {
            DeckTheme.Color.textPrimary.setFill()
            NSBezierPath(roundedRect: NSRect(x: s, y: trackY, width: 3, height: trackHeight),
                         xRadius: 1.5, yRadius: 1.5).fill()
            NSBezierPath(roundedRect: NSRect(x: e - 3, y: trackY, width: 3, height: trackHeight),
                         xRadius: 1.5, yRadius: 1.5).fill()
        }

        // Playhead tick (from the shared timeline).
        let px = ZoomScrollBar.barX(forFrame: timeline.playheadFrame, totalFrames: total, barWidth: w)
        if px >= s - 0.5, px <= e + 0.5 {
            let tick = NSBezierPath()
            tick.move(to: NSPoint(x: px, y: trackY - 3))
            tick.line(to: NSPoint(x: px, y: trackY + trackHeight + 3))
            DeckTheme.Color.playhead.setStroke()
            tick.lineWidth = 1.5
            tick.stroke()
        }

        // Elapsed / total readout is drawn by the control strip; this bar is
        // purely the navigator.
    }
}