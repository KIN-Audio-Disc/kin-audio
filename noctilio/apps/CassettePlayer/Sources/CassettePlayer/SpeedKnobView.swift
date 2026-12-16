//
// SpeedKnobView.swift
// CassettePlayer
//
// REDESIGNED: the old knob-over-caption stack (56pt tall, which made the
// transport row tall and pushed the canvas down) is replaced by a
// single-height COMPACT speed control — a small slider with a live value
// label side by side — so the control strip stays one uniform row and
// the canvas gets the height instead.
//
// Behaviour is unchanged under the hood: varispeed 0.5×–2.0×; pitch follows
// speed (a real tape, driven by AVAudioPlayerNode.rate — see TapeTransport).
// The class is renamed SpeedControlView; the file keeps its historical name
// so the layout story is traceable.
//
// LEGIBILITY: the stock `NSSlider` cannot be tinted — AppKit exposes
// `contentTintColor` only on NSButton and NSImageView, so a stock slider
// draws a BLACK knob in the light appearance (black on the dark strip).
// The slider is therefore drawn here: an accent-filled track and a light
// knob, both with EXPLICIT DeckTheme colours, so the control is legible in
// BOTH appearances. Every colour and metric comes from DeckTheme; nothing
// is hard-coded.

import AppKit

// MARK: - SpeedSlider

/// A compact, custom-drawn varispeed slider: a sunken groove with an
/// accent-filled portion and a light knob. Explicit colours only, so it
/// stays legible on the dark strip in either appearance.
final class SpeedSlider: NSControl {

    /// The range of the slider (NSControl has no min/max of its own).
    var minimumValue: Double = 0.5
    var maximumValue: Double = 2.0

    /// `doubleValue` comes from NSControl; only the repaint behaviour is
    /// added here.
    override var doubleValue: Double {
        didSet { if doubleValue != oldValue { needsDisplay = true } }
    }

    private let knobWidth: CGFloat = 9
    private let trackHeight: CGFloat = 3
    private var isDragging = false

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = false
    }

    @available(*, unavailable)
    required init(coder: NSCoder) { fatalError("init(coder:) is not available") }

    override var intrinsicContentSize: NSSize { NSSize(width: 90, height: 18) }

    // MARK: Value mapping

    private var span: Double { max(0.0001, maximumValue - minimumValue) }
    private var fraction: Double {
        min(max((doubleValue - minimumValue) / span, 0), 1)
    }
    private var usableWidth: CGFloat { max(1, bounds.width - knobWidth) }

    private func value(forX x: CGFloat) -> Double {
        let f = min(max((x - knobWidth / 2) / usableWidth, 0), 1)
        return minimumValue + f * span
    }

    // MARK: Interaction

    override func mouseDown(with event: NSEvent) {
        isDragging = true
        update(to: event)
    }

    override func mouseDragged(with event: NSEvent) {
        update(to: event)
    }

    override func mouseUp(with event: NSEvent) {
        isDragging = false
    }

    private func update(to event: NSEvent) {
        let point = convert(event.locationInWindow, from: nil)
        let value = value(forX: point.x)
        guard abs(value - doubleValue) > 0.0001 else { return }
        doubleValue = value
        if let action { sendAction(action, to: target) }
    }

    // MARK: Drawing

    override func draw(_ dirtyRect: NSRect) {
        let midY = bounds.midY
        let left = knobWidth / 2
        let right = bounds.width - knobWidth / 2
        let trackRect = NSRect(x: left, y: midY - trackHeight / 2,
                               width: max(1, right - left), height: trackHeight)

        // The groove (sunken).
        DeckTheme.Color.panelSunken.setFill()
        NSBezierPath(roundedRect: trackRect, xRadius: trackHeight / 2,
                     yRadius: trackHeight / 2).fill()

        // The filled portion, up to the knob, in the deck accent.
        let filledWidth = trackRect.width * CGFloat(fraction)
        if filledWidth > 0 {
            DeckTheme.Color.accent.setFill()
            NSBezierPath(roundedRect: NSRect(x: trackRect.minX, y: trackRect.minY,
                                             width: filledWidth, height: trackRect.height),
                         xRadius: trackHeight / 2, yRadius: trackHeight / 2).fill()
        }

        // The knob — a light lozenge, always visible on the dark strip.
        let knobX = left + usableWidth * CGFloat(fraction) - knobWidth / 2
        let knobHeight: CGFloat = 14
        let knobRect = NSRect(x: knobX, y: midY - knobHeight / 2,
                              width: knobWidth, height: knobHeight)
        DeckTheme.Color.textPrimary.setFill()
        NSBezierPath(roundedRect: knobRect, xRadius: 2.5, yRadius: 2.5).fill()
        DeckTheme.Color.background.setStroke()
        let outline = NSBezierPath(roundedRect: knobRect, xRadius: 2.5, yRadius: 2.5)
        outline.lineWidth = DeckTheme.Metric.hairline
        outline.stroke()
    }
}

// MARK: - SpeedControlView

/// Single-height compact varispeed control: small slider + monospaced value
/// label, side by side. Intrinsic height 22pt — fits the control strip.
final class SpeedControlView: NSView {
    var onValueChange: ((Float) -> Void)?
    let minimum: Float = 0.5
    let maximum: Float = 2.0

    private let slider = SpeedSlider()
    private let label = NSTextField(labelWithString: "1.00×")

    var value: Float {
        get { Float(slider.doubleValue) }
        set {
            slider.doubleValue = Double(min(max(newValue, minimum), maximum))
            refreshLabel()
        }
    }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)

        slider.minimumValue = Double(minimum)
        slider.maximumValue = Double(maximum)
        slider.doubleValue = 1.0
        slider.controlSize = .small
        slider.target = self
        slider.action = #selector(changed(_:))
        slider.translatesAutoresizingMaskIntoConstraints = false
        slider.widthAnchor.constraint(equalToConstant: 90).isActive = true

        // The value readout: accent on the panel colour — legible in both
        // appearances because both colours are explicit.
        label.font = DeckTheme.Font.monoText(11, weight: .semibold)
        label.textColor = DeckTheme.Color.accent
        label.drawsBackground = true
        label.backgroundColor = DeckTheme.Color.panel
        label.alignment = .center
        label.setContentHuggingPriority(.required, for: .horizontal)
        label.setContentCompressionResistancePriority(.required, for: .horizontal)
        label.translatesAutoresizingMaskIntoConstraints = false

        let stack = NSStackView(views: [slider, label])
        stack.orientation = .horizontal
        stack.alignment = .centerY
        stack.spacing = 6
        stack.translatesAutoresizingMaskIntoConstraints = false
        addSubview(stack)
        NSLayoutConstraint.activate([
            stack.leadingAnchor.constraint(equalTo: leadingAnchor),
            stack.trailingAnchor.constraint(equalTo: trailingAnchor),
            stack.centerYAnchor.constraint(equalTo: centerYAnchor),
            stack.heightAnchor.constraint(lessThanOrEqualTo: heightAnchor),
        ])

        toolTip = "Varispeed 0.5×–2.0× — pitch follows speed, like a tape deck"
            + " (a real varispeed, not pitch-corrected time-stretch)."
        refreshLabel()
    }

    @available(*, unavailable)
    required init(coder: NSCoder) { fatalError("init(coder:) is not available") }

    override var intrinsicContentSize: NSSize { NSSize(width: 136, height: 22) }

    @objc private func changed(_ sender: Any?) {
        refreshLabel()
        onValueChange?(Float(slider.doubleValue))
    }

    private func refreshLabel() {
        label.stringValue = String(format: "%.2f×", slider.doubleValue)
    }
}
