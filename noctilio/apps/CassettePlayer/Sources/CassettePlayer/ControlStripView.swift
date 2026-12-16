//
// ControlStripView.swift
// CassettePlayer
//
// The single thin control strip across the top (DeckTheme.Metric.stripHeight
// — everything in it is ONE uniform row; nothing is taller than the strip).
// Edison-style: dense, grouped by function, near-zero padding.
//
//   transport group:  Open… / Play–Pause (primary) / Stop / Loop
//   separator:        a 1px rule between the transport group and the rest
//   tool group:       Scrub | Loop | Pan — a radio-style segmented control;
//                     the ACTIVE mode is always visibly indicated, so the
//                     old hidden-modifier-key problem is gone. Each segment
//                     carries its OWN tooltip: one sentence saying what the
//                     tool does. The canvas shows the active mode too (a
//                     badge), so the strip is never the only place it shows.
//   zoom group:       − / + — the DISCRETE zoom steps, which walk the
//                     engine's resolution ladder (4096/2048/1024/512/256/
//                     128 frames per hop). The small readout names the tier
//                     the picture is on, so "only two levels" is visible.
//   time:             monospaced current/total ("0:42.1 / 3:24.7")
//   speed:            a single-height compact slider + value label (the old
//                     knob-over-caption stack, which made the row tall, is
//                     gone)
//   tape label:       the filename — it TRUNCATES rather than pushing the
//                     provider badge off-screen
//   provider badge:   a small unobtrusive indicator; the honest detail lives
//                     in its tooltip
//   ENGINE button:    opens the Noctilio engine inspector
//
// TOOL SEMANTICS (one sentence each — also the segments' tooltips)
//   SCRUB — click or drag anywhere to move the playhead (seek).
//   LOOP  — drag out a region to loop it; a click with no drag clears it.
//   PAN   — drag to move the TIME window; the frequency axis never moves
//           with the pan tool (⌥-drag pans frequency as well).
//   ⌘-drag → LOOP, ⌥-drag / right-drag → PAN, for that drag only.
//
// WHY THE TOOL CONTROL IS CUSTOM-DRAWN
// ------------------------------------
// `NSSegmentedControl` cannot colour its segment labels: in the light
// appearance it drew BLACK labels on the dark strip (the other half of the
// "dark grey background and buttons with black text" bug — the "Open…"
// title, the stop glyph and the loop glyph were black too, because the
// stock controls had no appearance and no explicit foreground).
//
// The fix has two halves and BOTH are mandatory:
//   1. every control here carries an EXPLICIT foreground taken from
//      DeckTheme (contentTintColor / textColor), so it is legible in BOTH
//      appearances; and
//   2. the tool selector is a custom-drawn control (ToolSegmentControl)
//      because the stock one offers no per-label colour API.
//
// Rule for all future work: never hard-code a colour or a metric here —
// use DeckTheme.Color.* / DeckTheme.Metric.* / DeckTheme.Font.*.

import AppKit

// MARK: - ToolSegmentControl

/// A custom-drawn, radio-style segmented control (Scrub | Loop | Pan).
///
/// It replaces `NSSegmentedControl`, which cannot colour its labels: the
/// stock control drew black segment titles on the dark strip. The active
/// segment is filled with the deck accent and its label is drawn in the
/// on-accent colour; inactive segments use the primary text colour. A
/// 1px separator rule sits between segments and the segment under the
/// pointer is highlighted.
///
/// It keeps a source-compatible surface with `NSSegmentedControl`:
/// `segmentCount`, `setLabel(_:forSegment:)`, `label(forSegment:)`,
/// `selectedSegment`, `trackingMode`, `controlSize`, `target`, `action`
/// and `toolTip`.
///
/// PER-SEGMENT TOOLTIPS: `setToolTip(_:forSegment:)` gives every segment
/// its own one-sentence explanation. The control's own tooltip follows the
/// pointer, so hovering "Loop" explains the loop tool and hovering "Pan"
/// explains the pan tool — the stock segmented control can do neither.
final class ToolSegmentControl: NSControl {

    // MARK: Segments

    private var segmentLabels: [String] = []
    private var segmentSizes: [NSSize] = []
    private var segmentToolTips: [String] = []
    private var hoverSegment: Int?
    /// The control-level tooltip, restored when the pointer leaves.
    private var defaultToolTip: String?

    /// Number of segments. Setting it resizes the label list.
    var segmentCount: Int {
        get { segmentLabels.count }
        set {
            let n = max(0, newValue)
            guard n != segmentLabels.count else { return }
            if n < segmentLabels.count {
                segmentLabels.removeLast(segmentLabels.count - n)
            } else {
                while segmentLabels.count < n { segmentLabels.append("") }
            }
            if n < segmentToolTips.count {
                segmentToolTips.removeLast(segmentToolTips.count - n)
            } else {
                while segmentToolTips.count < n { segmentToolTips.append("") }
            }
            if selectedSegment >= n { selectedSegment = max(0, n - 1) }
            recomputeSizes()
            needsDisplay = true
            invalidateIntrinsicContentSize()
        }
    }

    /// The index of the active segment.
    var selectedSegment: Int = 0 {
        didSet { if selectedSegment != oldValue { needsDisplay = true } }
    }

    /// Kept for source compatibility with `NSSegmentedControl` (same Swift
    /// type, so `toolControl.trackingMode = .selectOne` still compiles).
    var trackingMode: NSSegmentedControl.SwitchTracking = .selectOne

    /// The fill colour of the active segment (the deck accent).
    var selectedSegmentTintColor: NSColor = DeckTheme.Color.accent

    func setLabel(_ label: String, forSegment segment: Int) {
        guard segment >= 0 else { return }
        if segment < segmentLabels.count {
            segmentLabels[segment] = label
        } else {
            while segmentLabels.count < segment { segmentLabels.append("") }
            segmentLabels.append(label)
        }
        recomputeSizes()
        needsDisplay = true
        invalidateIntrinsicContentSize()
    }

    func label(forSegment segment: Int) -> String {
        guard segment >= 0, segment < segmentLabels.count else { return "" }
        return segmentLabels[segment]
    }

    /// The tooltip of ONE segment — what that tool does, in one sentence.
    func setToolTip(_ tip: String, forSegment segment: Int) {
        guard segment >= 0 else { return }
        if segment < segmentToolTips.count {
            segmentToolTips[segment] = tip
        } else {
            while segmentToolTips.count < segment { segmentToolTips.append("") }
            segmentToolTips.append(tip)
        }
        // Keep the pointer's tooltip in sync with the segment under it.
        if hoverSegment == segment { super.toolTip = tip }
    }

    /// The tooltip of one segment ("" when it has none).
    func toolTip(forSegment segment: Int) -> String {
        guard segment >= 0, segment < segmentToolTips.count else { return "" }
        return segmentToolTips[segment]
    }

    // MARK: Life cycle

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = false
    }

    /// The control-level tooltip (shown when the pointer is not over a
    /// segment). Setting it also remembers it for the hover restore.
    override var toolTip: String? {
        get { super.toolTip }
        set {
            super.toolTip = newValue
            defaultToolTip = newValue
        }
    }

    @available(*, unavailable)
    required init(coder: NSCoder) { fatalError("init(coder:) is not available") }

    override var intrinsicContentSize: NSSize {
        let width = segmentSizes.reduce(0) { $0 + $1.width }
        return NSSize(width: width, height: ToolSegmentControl.segmentHeight)
    }

    private static let segmentHeight: CGFloat = 22
    private static let segmentPadding: CGFloat = 20
    private static let minSegmentWidth: CGFloat = 44

    private func recomputeSizes() {
        let font = DeckTheme.Font.ui(11)
        segmentSizes = segmentLabels.map { text in
            let w = (text as NSString).size(withAttributes: [.font: font]).width
            return NSSize(width: max(ToolSegmentControl.minSegmentWidth,
                                     ceil(w) + ToolSegmentControl.segmentPadding),
                          height: ToolSegmentControl.segmentHeight)
        }
    }

    // MARK: Hit testing

    private func segmentIndex(at point: NSPoint) -> Int {
        guard !segmentSizes.isEmpty else { return -1 }
        var x = point.x
        for (i, size) in segmentSizes.enumerated() {
            if x < size.width { return i }
            x -= size.width
        }
        return segmentSizes.count - 1
    }

    override func mouseDown(with event: NSEvent) {
        let point = convert(event.locationInWindow, from: nil)
        let index = segmentIndex(at: point)
        guard index >= 0 else { return }
        selectedSegment = index
        fireAction()
    }

    override func mouseDragged(with event: NSEvent) {
        let point = convert(event.locationInWindow, from: nil)
        let index = segmentIndex(at: point)
        guard index >= 0, index != selectedSegment else { return }
        selectedSegment = index
        fireAction()
    }

    private func fireAction() {
        guard let action else { return }
        sendAction(action, to: target)
    }

    // MARK: Hover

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
        let point = convert(event.locationInWindow, from: nil)
        let index = segmentIndex(at: point)
        if index != hoverSegment {
            hoverSegment = index
            needsDisplay = true
        }
        // The tooltip follows the pointer: each segment explains ITSELF.
        if index >= 0 {
            let tip = toolTip(forSegment: index)
            super.toolTip = tip.isEmpty ? defaultToolTip : tip
        } else {
            super.toolTip = defaultToolTip
        }
    }

    override func mouseExited(with event: NSEvent) {
        guard hoverSegment != nil else { return }
        hoverSegment = nil
        super.toolTip = defaultToolTip
        needsDisplay = true
    }

    // MARK: Drawing

    override func draw(_ dirtyRect: NSRect) {
        let panel = NSBezierPath(roundedRect: bounds, xRadius: 5, yRadius: 5)
        DeckTheme.Color.panel.setFill()
        panel.fill()

        NSGraphicsContext.saveGraphicsState()
        panel.addClip()

        var x: CGFloat = 0
        for (index, size) in segmentSizes.enumerated() {
            let rect = NSRect(x: x, y: 0, width: size.width, height: bounds.height)
            let isActive = (index == selectedSegment)

            if isActive {
                selectedSegmentTintColor.setFill()
                NSBezierPath(rect: rect).fill()
            } else if index == hoverSegment {
                NSColor.white.withAlphaComponent(0.07).setFill()
                NSBezierPath(rect: rect).fill()
            }

            // 1px separator between segments.
            if index > 0 {
                DeckTheme.Color.separator.setFill()
                let rule = NSRect(x: x, y: 3,
                                  width: DeckTheme.Metric.hairline,
                                  height: max(0, bounds.height - 6))
                NSBezierPath(rect: rule).fill()
            }

            drawLabel(segmentLabels[index], in: rect, active: isActive)
            x += size.width
        }

        NSGraphicsContext.restoreGraphicsState()

        DeckTheme.Color.separator.setStroke()
        panel.lineWidth = DeckTheme.Metric.hairline
        panel.stroke()
    }

    private func drawLabel(_ text: String, in rect: NSRect, active: Bool) {
        guard !text.isEmpty else { return }
        let font = DeckTheme.Font.ui(11, weight: active ? .semibold : .regular)
        let attributes: [NSAttributedString.Key: Any] = [
            .font: font,
            .foregroundColor: active ? DeckTheme.Color.onAccent : DeckTheme.Color.textPrimary,
        ]
        let attributed = NSAttributedString(string: text, attributes: attributes)
        let size = attributed.size()
        let origin = NSPoint(x: rect.midX - size.width / 2,
                             y: rect.midY - size.height / 2)
        attributed.draw(at: origin)
    }
}

// MARK: - StripSeparatorView

/// A hairline vertical rule used to group the strip's controls.
final class StripSeparatorView: NSView {
    override var intrinsicContentSize: NSSize {
        NSSize(width: DeckTheme.Metric.hairline, height: 18)
    }

    override func draw(_ dirtyRect: NSRect) {
        DeckTheme.Color.separator.setFill()
        let x = bounds.midX - DeckTheme.Metric.hairline / 2
        NSBezierPath(rect: NSRect(x: x, y: 2,
                                  width: DeckTheme.Metric.hairline,
                                  height: max(0, bounds.height - 4))).fill()
    }
}

// MARK: - DeckKeyButton

/// A borderless "deck key": a small dark plate with an EXPLICIT foreground
/// colour.
///
/// WHY: AppKit's stock bezels draw their own title and symbol colours from
/// the current appearance. That is exactly how the "Open…" title, the stop
/// glyph and the loop glyph ended up BLACK on the dark strip. A deck key
/// owns its plate and its content colour, so it is legible in BOTH
/// appearances, and it looks like a piece of tape-deck hardware rather than
/// a piece of office software.
final class DeckKeyButton: NSButton {

    /// A quiet key: no plate, just the (tinted) text.
    private let quiet: Bool
    private var isPressed = false

    init(quiet: Bool = false) {
        self.quiet = quiet
        super.init(frame: .zero)
        isBordered = false
        wantsLayer = true
        layer?.cornerRadius = 5
        layer?.borderWidth = DeckTheme.Metric.hairline
        layer?.borderColor = DeckTheme.Color.separator.cgColor
        refreshPlate()
    }

    @available(*, unavailable)
    required init(coder: NSCoder) { fatalError("init(coder:) is not available") }

    override func mouseDown(with event: NSEvent) {
        isPressed = true
        refreshPlate()
        super.mouseDown(with: event)
        isPressed = false
        refreshPlate()
    }

    private func refreshPlate() {
        guard wantsLayer else { return }
        if quiet {
            layer?.backgroundColor = isPressed ? DeckTheme.Color.separator.cgColor : nil
        } else {
            layer?.backgroundColor = (isPressed ? DeckTheme.Color.background
                                                : DeckTheme.Color.panelSunken).cgColor
        }
    }
}

// MARK: - PrimaryPlayButton

/// The visually primary play/pause control: a filled amber rounded button
/// with a play-triangle / pause-bars glyph. It is custom-drawn so it reads
/// as THE primary control regardless of system bezel styling in dark mode.
final class PrimaryPlayButton: NSView {
    var playing = false {
        didSet { if playing != oldValue { needsDisplay = true } }
    }
    var isEnabled = true {
        didSet { needsDisplay = true }
    }
    var onClick: (() -> Void)?

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        toolTip = "Play / Pause (Space)"
    }
    @available(*, unavailable)
    required init(coder: NSCoder) { fatalError("init(coder:) is not available") }

    override var intrinsicContentSize: NSSize {
        NSSize(width: 38, height: PrimaryPlayButton.buttonHeight)
    }

    /// The button never exceeds the strip (and leaves a 2pt margin).
    private static var buttonHeight: CGFloat { DeckTheme.Metric.stripHeight - 4 }

    override func mouseDown(with event: NSEvent) {
        guard isEnabled else { return }
        onClick?()
    }

    override func draw(_ dirtyRect: NSRect) {
        // Filled rounded button (dimmed while nothing is loaded).
        let fill = isEnabled
            ? DeckTheme.Color.accent
            : DeckTheme.Color.accent.withAlphaComponent(0.35)
        fill.setFill()
        NSBezierPath(roundedRect: bounds.insetBy(dx: 2, dy: 1),
                     xRadius: 7, yRadius: 7).fill()

        // The glyph is always drawn in the on-accent colour, so it stays
        // legible on the amber fill in either appearance.
        DeckTheme.Color.onAccent.setFill()
        let h = bounds.height * 0.46
        if playing {
            // Pause: two bars.
            let bw = bounds.width * 0.11
            let gap = bounds.width * 0.09
            let y = bounds.midY - h / 2
            let x0 = bounds.midX - bw - gap / 2
            NSBezierPath(roundedRect: NSRect(x: x0, y: y, width: bw, height: h),
                         xRadius: 1.5, yRadius: 1.5).fill()
            NSBezierPath(roundedRect: NSRect(x: x0 + bw + gap, y: y, width: bw, height: h),
                         xRadius: 1.5, yRadius: 1.5).fill()
        } else {
            // Play: triangle.
            let tri = NSBezierPath()
            let cx = bounds.midX + bounds.width * 0.02
            tri.move(to: NSPoint(x: cx - h * 0.42, y: bounds.midY - h / 2))
            tri.line(to: NSPoint(x: cx - h * 0.42, y: bounds.midY + h / 2))
            tri.line(to: NSPoint(x: cx + h * 0.5, y: bounds.midY))
            tri.close()
            tri.fill()
        }
    }
}

// MARK: - ControlStripView

final class ControlStripView: NSView {
    // Callbacks (wired by the view controller).
    var onOpen: (() -> Void)?
    var onTogglePlay: (() -> Void)?
    var onStop: (() -> Void)?
    var onToggleLoop: (() -> Void)?
    var onToolChange: ((TimelineTool) -> Void)?
    /// A DISCRETE zoom step: −1 = one rung coarser, +1 = one rung finer.
    /// The rungs are the engine's resolution ladder (4096/2048/1024/512/
    /// 256/128 frames per hop) — each one is a real change in the picture.
    var onZoomStep: ((Int) -> Void)?
    var onSpeedChange: ((Float) -> Void)?
    /// Opens the Noctilio engine inspector (EQ, limiter, meters, crossfade,
    /// engine stats).
    var onShowInspector: (() -> Void)?

    let openButton: NSButton = DeckKeyButton()
    let playButton = PrimaryPlayButton()
    let stopButton: NSButton = DeckKeyButton()
    let loopButton: NSButton = DeckKeyButton()
    let toolControl = ToolSegmentControl()
    let zoomOutButton: NSButton = DeckKeyButton()
    let zoomInButton: NSButton = DeckKeyButton()
    let zoomRungLabel = NSTextField(labelWithString: "")
    let speedControl = SpeedControlView()
    let timeLabel = NSTextField(labelWithString: "0:00.0 / 0:00.0")
    /// The position under the pointer (the hover readout).
    let hoverLabel = NSTextField(labelWithString: "")
    let tapeLabel = NSTextField(labelWithString: "NO TAPE")
    let providerBadge = NSTextField(labelWithString: "")
    let inspectorButton: NSButton = DeckKeyButton(quiet: true)
    let groupSeparator = StripSeparatorView()

    var isLoopOn: Bool { loopButton.state == .on }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        build()
    }
    @available(*, unavailable)
    required init(coder: NSCoder) { fatalError("init(coder:) is not available") }

    // MARK: - Construction

    private func build() {
        // The strip is a themed panel, not a hard-coded near-black hole.
        wantsLayer = true
        layer?.backgroundColor = DeckTheme.Color.panel.cgColor

        // ── transport group ───────────────────────────────────────────────
        // Deck keys: a dark plate plus an EXPLICIT foreground, so the title
        // and the glyphs are legible in BOTH appearances. The stock controls
        // drew BLACK text and BLACK symbols on the dark strip.
        openButton.title = "Open…"
        openButton.contentTintColor = DeckTheme.Color.textPrimary
        openButton.attributedTitle = NSAttributedString(
            string: "Open…",
            attributes: [
                .font: DeckTheme.Font.ui(11),
                .foregroundColor: DeckTheme.Color.textPrimary,
            ])
        openButton.target = self
        openButton.action = #selector(pressedOpen(_:))
        openButton.toolTip = "Open a WAV file (⌘O)"

        playButton.onClick = { [weak self] in self?.onTogglePlay?() }

        stopButton.image = Self.symbolImage("stop.fill", color: DeckTheme.Color.textPrimary)
        stopButton.contentTintColor = DeckTheme.Color.textPrimary
        stopButton.target = self
        stopButton.action = #selector(pressedStop(_:))
        stopButton.toolTip = "Stop and rewind (.)"

        loopButton.image = Self.symbolImage("repeat", color: DeckTheme.Color.textPrimary)
        loopButton.contentTintColor = DeckTheme.Color.textPrimary
        loopButton.setButtonType(.toggle)
        loopButton.target = self
        loopButton.action = #selector(pressedLoop(_:))
        loopButton.toolTip = "Loop the tape: the dragged-out region when one is selected, otherwise the whole tape (L). "

        // ── group rule: transport | tools ────────────────────────────────
        groupSeparator.setContentHuggingPriority(.required, for: .horizontal)
        groupSeparator.setContentCompressionResistancePriority(.required, for: .horizontal)

        // ── tool group: custom-drawn radio-style mode buttons ───────────
        toolControl.segmentCount = 3
        toolControl.setLabel("Scrub", forSegment: TimelineTool.scrub.rawValue)
        toolControl.setLabel("Loop", forSegment: TimelineTool.loopSelect.rawValue)
        toolControl.setLabel("Pan", forSegment: TimelineTool.pan.rawValue)
        toolControl.selectedSegment = TimelineTool.scrub.rawValue
        toolControl.trackingMode = .selectOne
        toolControl.controlSize = .small
        toolControl.target = self
        toolControl.action = #selector(toolChanged(_:))
        toolControl.toolTip = "Active tool for a plain drag. Modifier drags override it "
            + "temporarily: ⌘-drag = loop region, ⌥-drag / right-drag = pan."
        // Every segment explains ITSELF in one sentence (the tooltip
        // follows the pointer).
        toolControl.setToolTip(TimelineTool.scrub.tooltip, forSegment: TimelineTool.scrub.rawValue)
        toolControl.setToolTip(TimelineTool.loopSelect.tooltip, forSegment: TimelineTool.loopSelect.rawValue)
        toolControl.setToolTip(TimelineTool.pan.tooltip, forSegment: TimelineTool.pan.rawValue)

        // ── zoom group: the DISCRETE steps along the engine's ladder ────
        // The continuous zoom (scroll / pinch) is smooth; these keys are
        // the explicit, stepped zoom that lands on a real engine tier.
        zoomOutButton.title = "−"
        zoomOutButton.contentTintColor = DeckTheme.Color.textPrimary
        zoomOutButton.attributedTitle = NSAttributedString(
            string: "−",
            attributes: [
                .font: DeckTheme.Font.ui(12, weight: .semibold),
                .foregroundColor: DeckTheme.Color.textPrimary,
            ])
        zoomOutButton.target = self
        zoomOutButton.action = #selector(pressedZoomOut(_:))
        zoomOutButton.toolTip = "Zoom out one step (⌘−): one rung coarser on the engine's "
            + "resolution ladder (4096 → 2048 → 1024 → 512 → 256 → 128 frames per hop)."

        zoomInButton.title = "+"
        zoomInButton.contentTintColor = DeckTheme.Color.textPrimary
        zoomInButton.attributedTitle = NSAttributedString(
            string: "+",
            attributes: [
                .font: DeckTheme.Font.ui(12, weight: .semibold),
                .foregroundColor: DeckTheme.Color.textPrimary,
            ])
        zoomInButton.target = self
        zoomInButton.action = #selector(pressedZoomIn(_:))
        zoomInButton.toolTip = "Zoom in one step (⌘+): one rung finer on the engine's "
            + "resolution ladder (4096 → 2048 → 1024 → 512 → 256 → 128 frames per hop)."

        zoomRungLabel.font = DeckTheme.Font.monoText(9, weight: .semibold)
        zoomRungLabel.textColor = DeckTheme.Color.textTertiary
        zoomRungLabel.alignment = .center
        zoomRungLabel.toolTip = "The engine's spectrogram tier for the current zoom "
            + "(frames per hop). Each rung is a real change in the picture."
        zoomRungLabel.setContentHuggingPriority(.required, for: .horizontal)

        // ── speed: single-height compact control ─────────────────────────
        speedControl.onValueChange = { [weak self] v in self?.onSpeedChange?(v) }

        // ── time readout ──────────────────────────────────────────────────
        timeLabel.font = DeckTheme.Font.mono(12.5)
        timeLabel.textColor = DeckTheme.Color.textPrimary
        timeLabel.alignment = .center
        timeLabel.toolTip = "Playhead / tape length"
        timeLabel.setContentCompressionResistancePriority(.defaultHigh, for: .horizontal)

        // The hover readout: where the pointer is, to the millisecond. It
        // sits right after the transport time, in the secondary colour, and
        // holds its width so the strip does not reflow while the pointer
        // moves.
        hoverLabel.font = DeckTheme.Font.mono(10.5)
        hoverLabel.textColor = DeckTheme.Color.textSecondary
        hoverLabel.alignment = .left
        hoverLabel.toolTip = "The position under the pointer"
        hoverLabel.setContentHuggingPriority(.defaultHigh, for: .horizontal)
        hoverLabel.setContentCompressionResistancePriority(.defaultHigh, for: .horizontal)
        hoverLabel.widthAnchor.constraint(equalToConstant: 62).isActive = true

        // ── tape label: truncates instead of pushing the badge away ───────
        tapeLabel.font = DeckTheme.Font.monoText(11, weight: .semibold)
        tapeLabel.textColor = DeckTheme.Color.textPrimary
        tapeLabel.lineBreakMode = .byTruncatingMiddle
        tapeLabel.setContentHuggingPriority(.defaultLow, for: .horizontal)
        tapeLabel.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)

        // ── provider badge: small and quiet; detail in the tooltip ────────
        providerBadge.font = DeckTheme.Font.monoText(9.5, weight: .semibold)
        providerBadge.textColor = DeckTheme.Color.textSecondary
        providerBadge.alignment = .center
        providerBadge.setContentHuggingPriority(.required, for: .horizontal)
        providerBadge.setContentCompressionResistancePriority(.required, for: .horizontal)

        // ── ENGINE affordance: opens the Noctilio engine inspector ───────
        inspectorButton.title = "ENGINE"
        inspectorButton.contentTintColor = DeckTheme.Color.accent
        inspectorButton.attributedTitle = NSAttributedString(
            string: "ENGINE",
            attributes: [
                .font: DeckTheme.Font.section(10),
                .foregroundColor: DeckTheme.Color.accent,
            ])
        inspectorButton.target = self
        inspectorButton.action = #selector(pressedInspector(_:))
        inspectorButton.toolTip = "Open the Noctilio engine inspector: EQ, limiter, "
            + "output meters, crossfade and engine statistics."
        inspectorButton.setContentHuggingPriority(.required, for: .horizontal)
        inspectorButton.setContentCompressionResistancePriority(.required, for: .horizontal)

        // The flexible gap collapses FIRST, so the tape name is what gives
        // way when the window gets narrow — the badge and the ENGINE button
        // always stay visible.
        let spacer = NSView()
        spacer.setContentHuggingPriority(.defaultLow, for: .horizontal)
        spacer.setContentCompressionResistancePriority(NSLayoutConstraint.Priority(200), for: .horizontal)

        let stack = NSStackView(views: [openButton, playButton, stopButton, loopButton,
                                        groupSeparator, toolControl,
                                        zoomOutButton, zoomInButton, zoomRungLabel,
                                        speedControl,
                                        timeLabel, hoverLabel, spacer, tapeLabel,
                                        providerBadge, inspectorButton])
        stack.orientation = .horizontal
        stack.alignment = .centerY
        stack.spacing = 8
        stack.translatesAutoresizingMaskIntoConstraints = false
        stack.setCustomSpacing(10, after: loopButton)
        stack.setCustomSpacing(12, after: groupSeparator)
        stack.setCustomSpacing(14, after: toolControl)
        stack.setCustomSpacing(14, after: speedControl)
        stack.setCustomSpacing(10, after: timeLabel)
        stack.setCustomSpacing(10, after: providerBadge)

        addSubview(stack)
        NSLayoutConstraint.activate([
            stack.leadingAnchor.constraint(equalTo: leadingAnchor, constant: 6),
            stack.trailingAnchor.constraint(equalTo: trailingAnchor, constant: -6),
            stack.topAnchor.constraint(equalTo: topAnchor),
            stack.bottomAnchor.constraint(equalTo: bottomAnchor),
            // Everything shares one uniform height; nothing exceeds the strip.
            playButton.heightAnchor.constraint(equalToConstant: DeckTheme.Metric.stripHeight - 4),
            openButton.heightAnchor.constraint(equalToConstant: ControlStripView.keyHeight),
            stopButton.heightAnchor.constraint(equalToConstant: ControlStripView.keyHeight),
            loopButton.heightAnchor.constraint(equalToConstant: ControlStripView.keyHeight),
            inspectorButton.heightAnchor.constraint(equalToConstant: ControlStripView.keyHeight),
            zoomOutButton.heightAnchor.constraint(equalToConstant: ControlStripView.keyHeight),
            zoomInButton.heightAnchor.constraint(equalToConstant: ControlStripView.keyHeight),
            stopButton.widthAnchor.constraint(equalToConstant: ControlStripView.iconKeyWidth),
            loopButton.widthAnchor.constraint(equalToConstant: ControlStripView.iconKeyWidth),
            zoomOutButton.widthAnchor.constraint(equalToConstant: ControlStripView.iconKeyWidth),
            zoomInButton.widthAnchor.constraint(equalToConstant: ControlStripView.iconKeyWidth),
        ])
    }

    /// The deck-key height — always shorter than the strip itself.
    private static var keyHeight: CGFloat { DeckTheme.Metric.stripHeight - 12 }
    /// The square icon keys (stop / loop).
    private static var iconKeyWidth: CGFloat { keyHeight + 4 }

    /// An SF Symbol rendered in an EXPLICIT colour. A palette-coloured
    /// symbol is NOT a template image, so AppKit can never re-tint it black
    /// (which is what made the stop and loop glyphs invisible).
    private static func symbolImage(_ name: String, color: NSColor) -> NSImage? {
        guard let base = NSImage(systemSymbolName: name, accessibilityDescription: nil) else {
            return nil
        }
        return base.withSymbolConfiguration(NSImage.SymbolConfiguration(paletteColors: [color]))
    }

    @objc private func pressedOpen(_ sender: Any?) { onOpen?() }
    @objc private func pressedStop(_ sender: Any?) { onStop?() }
    @objc private func pressedLoop(_ sender: Any?) {
        onToggleLoop?()
        updateLoopStyle()
    }
    @objc private func pressedInspector(_ sender: Any?) { onShowInspector?() }
    @objc private func pressedZoomOut(_ sender: Any?) { onZoomStep?(-1) }
    @objc private func pressedZoomIn(_ sender: Any?) { onZoomStep?(1) }
    @objc private func toolChanged(_ sender: Any?) {
        guard let tool = TimelineTool(rawValue: toolControl.selectedSegment) else { return }
        onToolChange?(tool)
    }

    private func updateLoopStyle() {
        // Off: a quiet but VISIBLE glyph. On: the deck accent.
        let color = isLoopOn ? DeckTheme.Color.accent : DeckTheme.Color.textPrimary
        loopButton.contentTintColor = color
        loopButton.image = Self.symbolImage("repeat", color: color)
    }

    // MARK: - Public updates (called by the view controller)

    func setPlaying(_ playing: Bool) {
        playButton.playing = playing
    }

    func setLoopOn(_ on: Bool) {
        loopButton.state = on ? .on : .off
        updateLoopStyle()
    }

    func setSpeed(_ v: Float) {
        speedControl.value = v
    }
    var speedValue: Float { speedControl.value }

    func setTool(_ tool: TimelineTool) {
        toolControl.selectedSegment = tool.rawValue
    }

    /// The engine tier the picture is on (frames per hop). Shown next to
    /// the zoom keys so the zoom ladder is visible, not a mystery.
    func setZoomRung(hop: Double) {
        zoomRungLabel.stringValue = hop > 0 ? "\(Int(hop))" : ""
    }

    func setTime(current: Double, total: Double) {
        timeLabel.stringValue = "\(Self.formatTimecode(current)) / \(Self.formatTimecode(total))"
    }

    /// The position under the pointer, shown next to the transport time.
    /// nil clears it (the pointer is not over a lane).
    func setHover(timecode: String?) {
        hoverLabel.stringValue = timecode.map { "◂ \($0)" } ?? ""
    }

    /// m:ss.d (or h:mm:ss.d) — the Edison-style one-line readout.
    static func formatTimecode(_ seconds: Double) -> String {
        guard seconds.isFinite, seconds >= 0 else { return "0:00.0" }
        let tenths = Int((seconds * 10).rounded())
        let h = tenths / 36_000
        let m = (tenths / 600) % 60
        let s = (tenths % 600) / 10
        let d = tenths % 10
        if h > 0 {
            return String(format: "%d:%02d:%02d.%d", h, m, s, d)
        }
        return String(format: "%d:%02d.%d", m, s, d)
    }

    func setTape(name: String, detail: String) {
        tapeLabel.stringValue = name
        tapeLabel.toolTip = detail
    }

    func setProviderBadge(text: String, color: NSColor, tooltip: String) {
        providerBadge.stringValue = "● \(text)"
        providerBadge.textColor = color
        providerBadge.toolTip = tooltip
    }

    func setTransportEnabled(_ enabled: Bool) {
        playButton.isEnabled = enabled
        stopButton.isEnabled = enabled
        loopButton.isEnabled = enabled
    }
}
