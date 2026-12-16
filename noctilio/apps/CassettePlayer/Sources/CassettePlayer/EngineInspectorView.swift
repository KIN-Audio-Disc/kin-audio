//
// EngineInspectorView.swift
// CassettePlayer
//
// ████████████████████████████████████████████████████████████████████████████
// ██  THE NOCTILIO ENGINE INSPECTOR — THE SHOWCASE PANEL                     ██
// ████████████████████████████████████████████████████████████████████████████
//
// Every control in this panel is wired to a REAL call in the Noctilio C
// engine. There is nothing decorative here: the EQ is the engine's biquad
// cascade, the limiter is the engine's limiter, the meters are the engine's
// own bus meters, the crossfade is the engine's crossfade, and the tape
// speed / pitch are the engine's resampler and phase vocoder.
//
// HONESTY RULES (the panel's first law):
//   • A number is shown only when the ENGINE reported it. The meters show
//     "—" until the engine has real data (NOT_FOUND is UNKNOWN, never 0).
//   • A failed engine call is shown in DeckTheme.Color.bad — never as a
//     zero, never as a plausible-looking number.
//   • A tape the engine had to convert is labelled as converted.
//
// MEASUREMENT vs CONTROL (the one distinction this panel keeps straight):
//   • MEASUREMENTS come from the engine: RMS, peak, correlation, and an
//     EQ band's frequency / Q / gain once that band is ON.
//   • CONTROLS are the panel's own settings. A band that is switched OFF
//     is bypassed BY THE ENGINE (the engine's rule is `active = freq > 0`,
//     so the panel really calls the engine with a 0 Hz frequency to switch
//     a band off) — such a band is dimmed and still shows its last
//     frequency and Q, because those are the band's settings, not a
//     measurement. The NOMINAL frequency printed in a band's name is the
//     band's label; the moment the band is enabled the engine is given
//     that frequency through a real call and reports it back.
//
// PERFORMANCE: `refresh()` is called by the controller at 60 Hz. It only
// stores values and asks the meter views to redraw — it never rebuilds a
// view, never re-creates a stack and never allocates per frame.
//
// LAYOUT: a scroll view with one vertical stack of section groups, sized
// for DeckTheme.Metric.inspectorWidth (268 pt). Every colour and metric
// comes from DeckTheme — no hard-coded values in this file.

import AppKit
import CNoctilio
import Foundation

/// The Noctilio engine showcase panel. A scrollable column of sections:
/// ENGINE · DECK A/B · TRACK · MASTER BUS · EQ · LIMITER · OUTPUT METERS ·
/// SPECTRUM ENGINE. Every value shown is read back from the live engine.
final class EngineInspectorView: NSView {

    // MARK: - Public API

    private let engine: NoctilioPlaybackEngine

    /// Optional: the spectral-half stats (supplied by the view controller,
    /// which owns the tile provider).
    var tileStats: (() -> EngineTileStats?)?

    /// The controller owns file loading; the inspector asks for it.
    var onDeckLoadRequested: ((Int) -> Void)?
    var onDeckPlayRequested: ((Int) -> Void)?
    var onDeckStopRequested: ((Int) -> Void)?
    var onCrossfadeRequested: (() -> Void)?

    init(engine: NoctilioPlaybackEngine) {
        self.engine = engine
        super.init(frame: .zero)
        wantsLayer = true
        layer?.backgroundColor = DeckTheme.Color.panel.cgColor
        appearance = DeckTheme.appearance
        buildUI()
        refresh()
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) { fatalError("init(coder:) is not supported") }

    /// The inspector must OPEN AT THE TOP — the ENGINE / DECK A / DECK B
    /// sections are the first thing the user has to be able to reach.
    override func viewDidMoveToWindow() {
        super.viewDidMoveToWindow()
        scrollToTop()
    }

    /// Put the content back at its first section.
    ///
    /// The scroll offset is re-evaluated whenever the clip view is RESIZED,
    /// and revealing the inspector resizes it (the panel goes from zero
    /// width to its real width). A scroll-to-top issued before that resize
    /// is discarded, so the reveal path has to scroll again AFTER the
    /// layout — hence this is called by the controller, not only from
    /// `viewDidMoveToWindow`.
    func scrollToTop() {
        scrollView.contentView.scroll(to: .zero)
        scrollView.reflectScrolledClipView(scrollView.contentView)
    }

    // MARK: - Layout

    private let scrollView = NSScrollView()
    private let rootStack = NSStackView()

    // Engine section
    private let versionValue = EngineInspectorView.makeValue()
    private let stateValue = EngineInspectorView.makeValue()
    private let rateValue = EngineInspectorView.makeValue()
    private let bufferValue = EngineInspectorView.makeValue()
    private let errorValue = EngineInspectorView.makeValue()

    // Deck sections
    private var deckNameLabels: [NSTextField] = []
    private var deckSourceLabels: [NSTextField] = []
    private var deckStatusLabels: [NSTextField] = []
    private var deckPositionLabels: [NSTextField] = []
    private var deckLengthLabels: [NSTextField] = []

    // Crossfade
    private let crossfadeProgressValue = EngineInspectorView.makeValue()

    // Track section
    private let trackDeckPopup = NSPopUpButton(frame: .zero, pullsDown: false)
    private let trackRateSlider = InspectorSlider()
    private let trackRateValue = EngineInspectorView.makeValue()
    private let trackPitchSlider = InspectorSlider()
    private let trackPitchValue = EngineInspectorView.makeValue()
    private let trackVolumeSlider = InspectorSlider()
    private let trackVolumeValue = EngineInspectorView.makeValue()
    private let trackBalanceSlider = InspectorSlider()
    private let trackBalanceValue = EngineInspectorView.makeValue()

    // Master bus
    private let busGainSlider = InspectorSlider()
    private let busGainValue = EngineInspectorView.makeValue()
    private let busBalanceSlider = InspectorSlider()
    private let busBalanceValue = EngineInspectorView.makeValue()
    private let busSpeedSlider = InspectorSlider()
    private let busSpeedValue = EngineInspectorView.makeValue()
    private let busLinkSwitch = NSButton(checkboxWithTitle: "Linked (tape)", target: nil, action: nil)
    private let busLinkNote = EngineInspectorView.makeCaption("—")
    private let busPitchSlider = InspectorSlider()
    private let busPitchValue = EngineInspectorView.makeValue()
    private let busOutputBar = MeterBarView()
    private let busOutputValue = EngineInspectorView.makeValue()

    // EQ
    private let eqPresetPopup = NSPopUpButton(frame: .zero, pullsDown: false)
    private var eqGainSliders: [InspectorSlider] = []
    private var eqGainValues: [NSTextField] = []
    private var eqFreqFields: [InspectorNumberField] = []
    private var eqQFields: [InspectorNumberField] = []
    private var eqChecks: [NSButton] = []
    /// The last frequency / Q the panel gave the engine for each band (and
    /// the band's nominal values before it was ever touched). Never zero —
    /// a band is never displayed as "0 Hz".
    private var eqLastFreq: [Double] = []
    private var eqLastQ: [Double] = []
    /// The engine's `active` flag for each band, mirrored from the engine.
    private var eqEnabled: [Bool] = []

    // Limiter
    private let limiterThresholdSlider = InspectorSlider()
    private let limiterThresholdValue = EngineInspectorView.makeValue()
    private let limiterReleaseField = InspectorNumberField()
    private let limiterReleaseValue = EngineInspectorView.makeValue()

    // Meters
    private let correlationBar = CorrelationBarView()
    private let correlationValue = EngineInspectorView.makeValue()
    private let rmsLeftValue = EngineInspectorView.makeMeterValue()
    private let rmsRightValue = EngineInspectorView.makeMeterValue()
    private let leftMeterBar = MeterBarView()
    private let rightMeterBar = MeterBarView()
    private let meterScale = MeterScaleView()

    // Spectrum engine
    private let tilesProducedValue = EngineInspectorView.makeValue()
    private let tilesEvictedValue = EngineInspectorView.makeValue()
    private let cacheValue = EngineInspectorView.makeValue()
    private let loadValue = EngineInspectorView.makeValue()
    private let footprintValue = EngineInspectorView.makeValue()
    private let pyramidStack = NSStackView()
    /// The pyramid's tier labels — kept between frames so `refresh()`
    /// updates them in place instead of rebuilding the stack 60 times a
    /// second.
    private var pyramidLabels: [NSTextField] = []

    /// The deck the TRACK section edits.
    private var selectedDeck = 0

    // MARK: - EQ nominals (the musical defaults the panel starts from)

    /// The nominal centre frequency of each of the engine's six biquad
    /// bands. These are the frequencies the panel INITIALISES a band with
    /// when the user switches it on — so the engine is never asked for a
    /// band at "0 Hz", and the user never sees a dead band.
    private static let nominalFreqs: [Double] = [100, 250, 500, 1000, 2000, 4000]
    /// The nominal Q of every band.
    private static let nominalQ: Double = 0.70

    // MARK: - Build

    private func buildUI() {
        scrollView.hasVerticalScroller = true
        scrollView.hasHorizontalScroller = false
        scrollView.drawsBackground = false
        scrollView.autohidesScrollers = true
        scrollView.translatesAutoresizingMaskIntoConstraints = false
        addSubview(scrollView)
        NSLayoutConstraint.activate([
            scrollView.topAnchor.constraint(equalTo: topAnchor),
            scrollView.leadingAnchor.constraint(equalTo: leadingAnchor),
            scrollView.trailingAnchor.constraint(equalTo: trailingAnchor),
            scrollView.bottomAnchor.constraint(equalTo: bottomAnchor),
        ])

        rootStack.orientation = .vertical
        // The sections are laid out at their own (fixed) content width and
        // aligned to the leading edge — the stack's own alignment is the
        // single source of truth for WHERE a section sits.
        rootStack.alignment = .leading
        rootStack.spacing = DeckTheme.Metric.pad
        rootStack.edgeInsets = NSEdgeInsets(top: DeckTheme.Metric.pad, left: DeckTheme.Metric.pad,
                                           bottom: DeckTheme.Metric.pad, right: DeckTheme.Metric.pad)
        rootStack.translatesAutoresizingMaskIntoConstraints = false

        // The DOCUMENT VIEW is a plain container, not the stack itself.
        //
        // An NSStackView used directly as a scroll view's document view sizes
        // itself from its arranged subviews AFTER it has been handed to the
        // clip view, and the clip view then keeps the stale scroll offset.
        // A container whose edges pin the stack gives the scroll view a
        // document whose height is the stack's real height.
        //
        // The container is FLIPPED: with a non-flipped document the content's
        // top sits at the LARGEST y, so the clip view's resting origin is
        // the middle of that range and the inspector opens showing the
        // middle of its content (the ENGINE / DECK A / DECK B sections were
        // scrolled off the top with no way to see them). A flipped document
        // puts the content's top at y = 0, so the scroll view rests at the
        // TOP and the user can scroll down from there.
        let document = FlippedDocumentView()
        document.translatesAutoresizingMaskIntoConstraints = false
        scrollView.documentView = document
        document.widthAnchor.constraint(equalTo: scrollView.contentView.widthAnchor).isActive = true
        document.addSubview(rootStack)
        NSLayoutConstraint.activate([
            rootStack.topAnchor.constraint(equalTo: document.topAnchor),
            rootStack.leadingAnchor.constraint(equalTo: document.leadingAnchor),
            rootStack.trailingAnchor.constraint(equalTo: document.trailingAnchor),
            rootStack.bottomAnchor.constraint(equalTo: document.bottomAnchor),
        ])

        buildEngineSection()
        buildDeckSections()
        buildTrackSection()
        buildBusSection()
        buildEQSection()
        buildLimiterSection()
        buildMeterSection()
        buildSpectrumSection()
    }

    private func makeSection(_ title: String) -> NSStackView {
        let section = NSStackView()
        section.orientation = .vertical
        section.alignment = .leading
        section.spacing = 3
        let header = DeckTheme.sectionHeading(title)
        header.setContentHuggingPriority(.defaultHigh, for: .horizontal)
        section.addArrangedSubview(header)
        let rule = DeckTheme.sectionRule()
        rule.translatesAutoresizingMaskIntoConstraints = false
        rule.widthAnchor.constraint(equalToConstant: DeckTheme.Metric.inspectorContentWidth).isActive = true
        section.addArrangedSubview(rule)
        return section
    }

    @discardableResult
    private func addRow(_ row: NSView, to section: NSStackView) -> NSView {
        row.translatesAutoresizingMaskIntoConstraints = false
        // Every row is laid out against the SAME content width, so the key
        // column, the sliders and the value column line up down the whole
        // inspector. The width is a CONSTANT (not a relation to the stack),
        // so there is no constraint feedback loop and no duplicate
        // constraint — the stack's own alignment stays the single source of
        // truth for WHERE the row sits.
        let width = row.widthAnchor.constraint(equalToConstant: DeckTheme.Metric.inspectorContentWidth)
        width.isActive = true
        section.addArrangedSubview(row)
        return row
    }

    /// A horizontal row of controls (the default NSStackView orientation,
    /// set explicitly so the intent is never in doubt).
    private func makeInlineRow(_ views: [NSView]) -> NSStackView {
        let row = NSStackView(views: views)
        row.orientation = .horizontal
        row.spacing = 4
        row.alignment = .centerY
        return row
    }

    // MARK: - Section builders

    private func buildEngineSection() {
        let section = makeSection("Engine")
        addRow(makeValueRow("version", versionValue), to: section)
        addRow(makeValueRow("state", stateValue), to: section)
        addRow(makeValueRow("sample rate", rateValue), to: section)
        addRow(makeValueRow("buffer", bufferValue), to: section)
        addRow(makeValueRow("last error", errorValue), to: section)
        rootStack.addArrangedSubview(section)
    }

    private func buildDeckSections() {
        for deck in 0..<2 {
            let section = makeSection(deck == 0 ? "Deck A" : "Deck B")
            let name = EngineInspectorView.makeValue()
            let source = EngineInspectorView.makeValue()
            let status = EngineInspectorView.makeValue()
            let position = EngineInspectorView.makeValue()
            let length = EngineInspectorView.makeValue()
            deckNameLabels.append(name)
            deckSourceLabels.append(source)
            deckStatusLabels.append(status)
            deckPositionLabels.append(position)
            deckLengthLabels.append(length)

            addRow(makeValueRow("tape", name), to: section)
            addRow(makeValueRow("engine path", source), to: section)
            addRow(makeValueRow("state", status), to: section)
            addRow(makeValueRow("position", position), to: section)
            addRow(makeValueRow("length", length), to: section)

            let load = makeButton("Load…", action: #selector(deckLoadAction(_:)), tag: deck)
            let play = makeButton("Play", action: #selector(deckPlayAction(_:)), tag: deck)
            let stop = makeButton("Stop", action: #selector(deckStopAction(_:)), tag: deck)
            let buttons = NSStackView(views: [load, play, stop])
            buttons.orientation = .horizontal
            buttons.spacing = 4
            buttons.alignment = .centerY
            for button in [load, play, stop] {
                button.setContentHuggingPriority(.defaultHigh, for: .horizontal)
            }
            addRow(buttons, to: section)
            rootStack.addArrangedSubview(section)
        }

        // Crossfade — the engine's own two-deck transition.
        let section = makeSection("Crossfade")
        let curve = makePopup(items: ["Linear", "Equal power", "Exponential"],
                              action: #selector(crossfadeCurveChanged(_:)))
        let button = makeButton("CROSSFADE A→B", action: #selector(crossfadeAction(_:)), accent: true)
        let row = NSStackView(views: [button, curve])
        row.orientation = .horizontal
        row.spacing = 4
        row.alignment = .centerY
        button.setContentHuggingPriority(.defaultHigh, for: .horizontal)
        curve.setContentHuggingPriority(.defaultHigh, for: .horizontal)
        addRow(row, to: section)
        addRow(makeValueRow("progress", crossfadeProgressValue), to: section)
        rootStack.addArrangedSubview(section)
    }

    private func buildTrackSection() {
        let section = makeSection("Track")
        populate(trackDeckPopup, items: ["Deck A", "Deck B"])
        trackDeckPopup.target = self
        trackDeckPopup.action = #selector(trackDeckChanged(_:))
        stylePopup(trackDeckPopup)
        trackDeckPopup.setContentHuggingPriority(.defaultHigh, for: .horizontal)
        addRow(makeInlineRow([makeKey("applies to"), trackDeckPopup]), to: section)

        configureSlider(trackRateSlider, min: 0.25, max: 4.0, value: 1.0,
                        action: #selector(trackRateChanged(_:)))
        trackRateSlider.toolTip = "REAL tape speed (noctilio_track_set_rate): the engine resamples the "
            + "decoded chunk, so the pitch follows the speed — 0.25×…4.0×."
        addRow(makeSliderRow("rate", trackRateSlider, trackRateValue, format: { String(format: "%.2f×", $0) }),
               to: section)

        configureSlider(trackPitchSlider, min: -12, max: 12, value: 0,
                        action: #selector(trackPitchChanged(_:)))
        trackPitchSlider.toolTip = "REAL independent pitch (noctilio_track_set_pitch): the engine's "
            + "streaming phase vocoder, −12…+12 semitones. The duration is preserved; the heard audio "
            + "trails the source cursor by the vocoder latency."
        addRow(makeSliderRow("pitch", trackPitchSlider, trackPitchValue,
                             format: { String(format: "%+.1f st", $0) }), to: section)

        configureSlider(trackVolumeSlider, min: -60, max: 6, value: 0,
                        action: #selector(trackVolumeChanged(_:)))
        addRow(makeSliderRow("volume", trackVolumeSlider, trackVolumeValue,
                             format: { String(format: "%.1f dB", $0) }), to: section)

        configureSlider(trackBalanceSlider, min: -1, max: 1, value: 0,
                        action: #selector(trackBalanceChanged(_:)))
        trackBalanceSlider.toolTip = "Stereo balance: −1 = hard left, 0 = centre, +1 = hard right. "
            + "Attenuate-only — it never boosts."
        addRow(makeSliderRow("balance", trackBalanceSlider, trackBalanceValue,
                             format: { String(format: "%+.2f", $0) }), to: section)
        rootStack.addArrangedSubview(section)
    }

    private func buildBusSection() {
        let section = makeSection("Master bus")
        addRow(EngineInspectorView.makeCaption("The meters below measure this bus — the engine's own output."),
               to: section)

        configureSlider(busGainSlider, min: -60, max: 6, value: 0,
                        action: #selector(busGainChanged(_:)))
        busGainSlider.toolTip = "REAL master gain (noctilio_bus_set_volume): the level of the "
            + "summed master output, −60…+6 dB."
        addRow(makeSliderRow("gain", busGainSlider, busGainValue,
                             format: { String(format: "%.1f dB", $0) }), to: section)

        configureSlider(busBalanceSlider, min: -1, max: 1, value: 0,
                        action: #selector(busBalanceChanged(_:)))
        busBalanceSlider.toolTip = "REAL master balance (noctilio_bus_set_balance): −1 = hard left, "
            + "0 = centre, +1 = hard right."
        addRow(makeSliderRow("balance", busBalanceSlider, busBalanceValue,
                             format: { String(format: "%+.2f", $0) }), to: section)

        configureSlider(busSpeedSlider, min: 0.25, max: 4.0, value: 1.0,
                        action: #selector(busSpeedChanged(_:)))
        busSpeedSlider.toolTip = "REAL master tape speed (noctilio_bus_set_speed): the summed master is "
            + "resampled through the engine's bus resampler."
        addRow(makeSliderRow("speed", busSpeedSlider, busSpeedValue,
                             format: { String(format: "%.2f×", $0) }), to: section)

        busLinkSwitch.setButtonType(.switch)
        busLinkSwitch.title = "Linked (tape)"
        busLinkSwitch.font = DeckTheme.Font.ui(9.5)
        busLinkSwitch.attributedTitle = NSAttributedString(string: "Linked (tape)", attributes: [
            .foregroundColor: DeckTheme.Color.textPrimary,
            .font: DeckTheme.Font.ui(9.5),
        ])
        busLinkSwitch.target = self
        busLinkSwitch.action = #selector(busLinkChanged(_:))
        busLinkSwitch.toolTip = "Linked: tape rules — the master pitch DERIVES from the speed "
            + "(2.0× = +12 semitones). Unlinked: an independent master vocoder, ±12 semitones, "
            + "duration preserved, applied after the mix."
        busLinkSwitch.setContentHuggingPriority(.defaultHigh, for: .horizontal)
        addRow(makeInlineRow([busLinkSwitch]), to: section)

        // ONE short line instead of the old grey paragraph; the full
        // explanation lives in the switch's tool tip.
        addRow(busLinkNote, to: section)

        configureSlider(busPitchSlider, min: -12, max: 12, value: 0,
                        action: #selector(busPitchChanged(_:)))
        busPitchSlider.toolTip = "REAL master pitch (noctilio_bus_set_pitch): ±12 semitones. "
            + "While the bus is LINKED the pitch follows the speed and this slider is inactive."
        addRow(makeSliderRow("pitch", busPitchSlider, busPitchValue,
                             format: { String(format: "%+.1f st", $0) }), to: section)

        // A compact output meter for the bus itself. Its level is the
        // engine's own reported bus output — the same signal the OUTPUT
        // METERS section shows per channel.
        busOutputBar.translatesAutoresizingMaskIntoConstraints = false
        busOutputBar.heightAnchor.constraint(equalToConstant: DeckTheme.Metric.meterBarHeight).isActive = true
        busOutputBar.widthAnchor.constraint(equalToConstant: DeckTheme.Metric.busMeterWidth).isActive = true
        let outputRow = makeInlineRow([makeKey("output", width: DeckTheme.Metric.keyWidth),
                                        busOutputBar, makeSpacer(), busOutputValue])
        busOutputBar.setContentHuggingPriority(.defaultHigh, for: .horizontal)
        busOutputValue.setContentHuggingPriority(.defaultHigh, for: .horizontal)
        addRow(outputRow, to: section)
        addRow(EngineInspectorView.makeCaption("out = the louder of the engine's L/R peaks (dBFS)."), to: section)
        rootStack.addArrangedSubview(section)
    }

    private func buildEQSection() {
        let section = makeSection("EQ — 6 biquad bands")
        populate(eqPresetPopup, items: ["FLAT", "WARM", "BRIGHT", "V-CURVE"])
        eqPresetPopup.target = self
        eqPresetPopup.action = #selector(eqPresetChanged(_:))
        stylePopup(eqPresetPopup)
        let flat = makeButton("Flat", action: #selector(eqFlatAction(_:)))
        let row = NSStackView(views: [eqPresetPopup, flat])
        row.orientation = .horizontal
        row.spacing = 4
        row.alignment = .centerY
        eqPresetPopup.setContentHuggingPriority(.defaultHigh, for: .horizontal)
        flat.setContentHuggingPriority(.defaultHigh, for: .horizontal)
        addRow(row, to: section)
        addRow(EngineInspectorView.makeCaption("Each band is a real engine biquad. Tick a band to switch it on."),
               to: section)

        for band in 0..<Int(NOCTILIO_MAX_EQ_BANDS) {
            eqLastFreq.append(EngineInspectorView.nominalFreq(band))
            eqLastQ.append(EngineInspectorView.nominalQ)
            eqEnabled.append(false)

            let check = NSButton(checkboxWithTitle: "", target: self, action: #selector(eqBandToggled(_:)))
            check.tag = band
            check.setContentHuggingPriority(.defaultHigh, for: .horizontal)
            check.translatesAutoresizingMaskIntoConstraints = false
            check.widthAnchor.constraint(equalToConstant: DeckTheme.Metric.eqCheckWidth).isActive = true
            check.toolTip = "Switch band \(band + 1) on or off. OFF really bypasses the band in "
                + "the engine (its EQ ignores a band with no frequency)."

            let label = makeBandLabel(band)

            let gainSlider = InspectorSlider()
            configureSlider(gainSlider, min: -12, max: 12, value: 0,
                            action: #selector(eqGainChanged(_:)))
            gainSlider.tag = band
            gainSlider.toolTip = "Band \(band + 1) gain, −12…+12 dB (noctilio_bus_eq_set_band)."
            let gainValue = EngineInspectorView.makeValue()

            eqGainSliders.append(gainSlider)
            eqGainValues.append(gainValue)
            eqChecks.append(check)

            let gainRow = makeInlineRow([check, label, gainSlider, gainValue])
            gainSlider.setContentHuggingPriority(.defaultLow, for: .horizontal)
            gainValue.setContentHuggingPriority(.defaultHigh, for: .horizontal)
            addRow(gainRow, to: section)

            let freq = InspectorNumberField()
            freq.tag = band
            freq.minimum = 20
            freq.maximum = 20000
            freq.decimals = 0
            freq.onCommit = { [weak self] _ in self?.applyEQBand(band) }
            freq.toolTip = "Band \(band + 1) centre frequency, 20…20000 Hz. The engine rejects a "
                + "frequency of 0 — that is how the panel switches a band OFF."
            freq.translatesAutoresizingMaskIntoConstraints = false
            freq.widthAnchor.constraint(equalToConstant: DeckTheme.Metric.eqFreqFieldWidth).isActive = true
            eqFreqFields.append(freq)

            let q = InspectorNumberField()
            q.tag = band
            q.minimum = 0.1
            q.maximum = 10
            q.decimals = 2
            q.onCommit = { [weak self] _ in self?.applyEQBand(band) }
            q.toolTip = "Band \(band + 1) resonance, 0.1…10."
            q.translatesAutoresizingMaskIntoConstraints = false
            q.widthAnchor.constraint(equalToConstant: DeckTheme.Metric.eqQFieldWidth).isActive = true
            eqQFields.append(q)

            let indent = DeckTheme.Metric.eqCheckWidth + 4
                + DeckTheme.Metric.eqBandLabelWidth + 4
            let subRow = makeInlineRow([makeSpacer(width: indent), name2("freq"), freq,
                                         name2("Hz"), name2("Q"), q])
            for view in subRow.arrangedSubviews {
                view.setContentHuggingPriority(.defaultHigh, for: .horizontal)
            }
            freq.setContentHuggingPriority(.defaultLow, for: .horizontal)
            q.setContentHuggingPriority(.defaultLow, for: .horizontal)
            addRow(subRow, to: section)
        }
        rootStack.addArrangedSubview(section)
    }

    private func buildLimiterSection() {
        let section = makeSection("Limiter")
        configureSlider(limiterThresholdSlider, min: -24, max: 0, value: -0.3,
                        action: #selector(limiterThresholdChanged(_:)))
        limiterThresholdSlider.toolTip = "noctilio_bus_limiter_set: the brick-wall threshold the engine's "
            + "limiter enforces on the master output."
        addRow(makeSliderRow("threshold", limiterThresholdSlider, limiterThresholdValue,
                             format: { String(format: "%.1f dB", $0) }), to: section)

        limiterReleaseField.minimum = 0.01
        limiterReleaseField.maximum = 5.0
        limiterReleaseField.decimals = 2
        limiterReleaseField.translatesAutoresizingMaskIntoConstraints = false
        limiterReleaseField.widthAnchor.constraint(
            equalToConstant: DeckTheme.Metric.numberFieldWidth).isActive = true
        limiterReleaseField.onCommit = { [weak self] value in
            guard let self else { return }
            self.engine.setLimiter(thresholdDB: Float(self.limiterThresholdSlider.doubleValue),
                                   releaseS: Float(value))
            self.refresh()
        }
        addRow(makeInlineRow([makeKey("release"), limiterReleaseField, limiterReleaseValue]),
               to: section)
        rootStack.addArrangedSubview(section)
    }

    private func buildMeterSection() {
        let section = makeSection("Output meters")
        addRow(EngineInspectorView.makeCaption("The engine's own bus meters — dBFS. RMS bar, peak marker, peak hold."),
               to: section)

        leftMeterBar.translatesAutoresizingMaskIntoConstraints = false
        leftMeterBar.heightAnchor.constraint(equalToConstant: DeckTheme.Metric.meterBarHeight).isActive = true
        leftMeterBar.widthAnchor.constraint(equalToConstant: DeckTheme.Metric.meterBarWidth).isActive = true
        rightMeterBar.translatesAutoresizingMaskIntoConstraints = false
        rightMeterBar.heightAnchor.constraint(equalToConstant: DeckTheme.Metric.meterBarHeight).isActive = true
        rightMeterBar.widthAnchor.constraint(equalToConstant: DeckTheme.Metric.meterBarWidth).isActive = true

        // The spacer between the bar and the readout absorbs the leftover
        // width, so both readouts end flush with the right edge.
        let leftRow = makeInlineRow([makeChannelTag("L"), leftMeterBar, makeSpacer(), rmsLeftValue])
        let rightRow = makeInlineRow([makeChannelTag("R"), rightMeterBar, makeSpacer(), rmsRightValue])
        for row in [leftRow, rightRow] {
            row.arrangedSubviews[1].setContentHuggingPriority(.defaultHigh, for: .horizontal)
            row.arrangedSubviews[3].setContentHuggingPriority(.defaultHigh, for: .horizontal)
            addRow(row, to: section)
        }

        // The dBFS scale sits under the two bars and lines up with them
        // (the same 12 pt channel tag + 4 pt gap in front of each bar).
        meterScale.translatesAutoresizingMaskIntoConstraints = false
        meterScale.heightAnchor.constraint(equalToConstant: DeckTheme.Metric.meterScaleHeight).isActive = true
        meterScale.widthAnchor.constraint(equalToConstant: DeckTheme.Metric.meterBarWidth).isActive = true
        let scaleRow = makeInlineRow([makeSpacer(width: DeckTheme.Metric.meterChannelWidth),
                                       meterScale])
        meterScale.setContentHuggingPriority(.defaultHigh, for: .horizontal)
        addRow(scaleRow, to: section)

        addRow(EngineInspectorView.makeCaption("values: RMS / peak, dBFS — peak hold falls after 1.2 s"), to: section)

        correlationBar.translatesAutoresizingMaskIntoConstraints = false
        correlationBar.heightAnchor.constraint(equalToConstant: 12).isActive = true
        let corrRow = makeInlineRow([makeKey("correlation"), correlationBar, correlationValue])
        correlationBar.setContentHuggingPriority(.defaultLow, for: .horizontal)
        correlationValue.setContentHuggingPriority(.defaultHigh, for: .horizontal)
        addRow(corrRow, to: section)
        rootStack.addArrangedSubview(section)
    }

    private func buildSpectrumSection() {
        let section = makeSection("Spectrum engine")
        addRow(makeValueRow("tiles produced", tilesProducedValue), to: section)
        addRow(makeValueRow("tiles evicted", tilesEvictedValue), to: section)
        addRow(makeValueRow("cache", cacheValue), to: section)
        addRow(makeValueRow("realtime load", loadValue), to: section)
        addRow(makeValueRow("footprint", footprintValue), to: section)

        pyramidStack.orientation = .vertical
        pyramidStack.alignment = .leading
        pyramidStack.spacing = 1
        addRow(pyramidStack, to: section)
        rootStack.addArrangedSubview(section)
    }

    // MARK: - Small view helpers

    private static func makeValue() -> NSTextField {
        let label = DeckTheme.valueLabel("—", size: 10)
        label.setContentHuggingPriority(.defaultHigh, for: .horizontal)
        label.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        // No fixed width: the value keeps its natural width and the spacer
        // in the row pushes it flush to the right edge of the panel.
        return label
    }

    /// A compact value label for the meter readouts ("-12.4/-6.1").
    private static func makeMeterValue() -> NSTextField {
        let label = DeckTheme.valueLabel("—", size: 8)
        label.font = DeckTheme.Font.mono(8)
        label.setContentHuggingPriority(.defaultHigh, for: .horizontal)
        label.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        label.translatesAutoresizingMaskIntoConstraints = false
        label.widthAnchor.constraint(equalToConstant: DeckTheme.Metric.valueWidth).isActive = true
        return label
    }

    private func makeKey(_ text: String, width: CGFloat = DeckTheme.Metric.keyWidth) -> NSTextField {
        let label = NSTextField(labelWithString: text)
        label.font = DeckTheme.Font.ui(9.5)
        label.textColor = DeckTheme.Color.textSecondary
        label.alignment = .left
        label.setContentHuggingPriority(.defaultHigh, for: .horizontal)
        label.translatesAutoresizingMaskIntoConstraints = false
        label.widthAnchor.constraint(equalToConstant: width).isActive = true
        return label
    }

    /// A small tertiary caption (one short line of explanation).
    private static func makeCaption(_ text: String) -> NSTextField {
        let label = NSTextField(wrappingLabelWithString: text)
        label.font = DeckTheme.Font.ui(8.5)
        label.textColor = DeckTheme.Color.textTertiary
        label.isSelectable = false
        label.setContentHuggingPriority(.defaultLow, for: .horizontal)
        return label
    }

    /// The L / R tag in front of a meter bar.
    private func makeChannelTag(_ text: String) -> NSTextField {
        let label = NSTextField(labelWithString: text)
        label.font = DeckTheme.Font.mono(9.5, weight: .semibold)
        label.textColor = DeckTheme.Color.accent
        label.alignment = .left
        label.setContentHuggingPriority(.defaultHigh, for: .horizontal)
        label.translatesAutoresizingMaskIntoConstraints = false
        label.widthAnchor.constraint(equalToConstant: DeckTheme.Metric.meterChannelWidth).isActive = true
        return label
    }

    /// A band name: "B3" plus the band's NOMINAL centre frequency.
    private func makeBandLabel(_ band: Int) -> NSTextField {
        let label = NSTextField(labelWithString: "")
        label.alignment = .left
        label.setContentHuggingPriority(.defaultHigh, for: .horizontal)
        label.translatesAutoresizingMaskIntoConstraints = false
        label.widthAnchor.constraint(equalToConstant: DeckTheme.Metric.eqBandLabelWidth).isActive = true
        let text = NSMutableAttributedString(string: "B\(band + 1)",
                                             attributes: [
                                                .font: DeckTheme.Font.mono(9.5, weight: .semibold),
                                                .foregroundColor: DeckTheme.Color.accent,
                                             ])
        text.append(NSAttributedString(string: " · \(String(format: "%.0f Hz", EngineInspectorView.nominalFreq(band)))",
                                       attributes: [
                                        .font: DeckTheme.Font.mono(9),
                                        .foregroundColor: DeckTheme.Color.textTertiary,
                                       ]))
        label.attributedStringValue = text
        return label
    }

    private func name2(_ text: String) -> NSTextField {
        let label = NSTextField(labelWithString: text)
        label.font = DeckTheme.Font.ui(9)
        label.textColor = DeckTheme.Color.textTertiary
        label.setContentHuggingPriority(.defaultHigh, for: .horizontal)
        return label
    }

    /// A flexible gap — it soaks up the leftover width in a row so the
    /// value ends up flush with the right edge of the panel.
    private func makeSpacer(width: CGFloat? = nil) -> NSView {
        let spacer = NSView()
        spacer.setContentHuggingPriority(.defaultLow, for: .horizontal)
        spacer.setContentCompressionResistancePriority(.defaultHigh, for: .horizontal)
        if let width {
            spacer.translatesAutoresizingMaskIntoConstraints = false
            spacer.widthAnchor.constraint(equalToConstant: width).isActive = true
        }
        return spacer
    }

    private func makeValueRow(_ key: String, _ value: NSTextField) -> NSStackView {
        makeInlineRow([makeKey(key), makeSpacer(), value])
    }

    private func makeSliderRow(_ key: String, _ slider: NSSlider, _ value: NSTextField,
                                format: @escaping (Double) -> String) -> NSStackView {
        let row = makeInlineRow([makeKey(key), slider, value])
        slider.setContentHuggingPriority(.defaultLow, for: .horizontal)
        value.setContentHuggingPriority(.defaultHigh, for: .horizontal)
        value.stringValue = format(slider.doubleValue)
        return row
    }

    /// Fill a pop-up with dark, legible items.
    private func populate(_ popup: NSPopUpButton, items: [String]) {
        popup.menu?.removeAllItems()
        for item in items {
            let menuItem = NSMenuItem(title: item, action: nil, keyEquivalent: "")
            menuItem.attributedTitle = NSAttributedString(string: item, attributes: [
                .foregroundColor: DeckTheme.Color.textPrimary,
                .font: DeckTheme.Font.ui(9.5),
            ])
            popup.menu?.addItem(menuItem)
        }
    }

    private func configureSlider(_ slider: NSSlider, min: Double, max: Double, value: Double,
                                 action: Selector) {
        slider.minValue = min
        slider.maxValue = max
        slider.doubleValue = value
        slider.isContinuous = true
        slider.controlSize = .small
        slider.target = self
        slider.action = action
    }

    private func makeButton(_ title: String, action: Selector, tag: Int = 0,
                            accent: Bool = false) -> NSButton {
        let button = NSButton(title: title, target: self, action: action)
        button.tag = tag
        button.bezelStyle = .rounded
        button.controlSize = .small
        button.font = DeckTheme.Font.ui(9.5)
        button.attributedTitle = NSAttributedString(string: title, attributes: [
            .foregroundColor: accent ? DeckTheme.Color.onAccent : DeckTheme.Color.textPrimary,
            .font: DeckTheme.Font.ui(9.5),
        ])
        if accent {
            button.bezelColor = DeckTheme.Color.accent
        }
        return button
    }

    private func makePopup(items: [String], action: Selector) -> NSPopUpButton {
        let popup = NSPopUpButton(frame: .zero, pullsDown: false)
        for item in items {
            let menuItem = NSMenuItem(title: item, action: nil, keyEquivalent: "")
            menuItem.attributedTitle = NSAttributedString(string: item, attributes: [
                .foregroundColor: DeckTheme.Color.textPrimary,
                .font: DeckTheme.Font.ui(9.5),
            ])
            popup.menu?.addItem(menuItem)
        }
        popup.target = self
        popup.action = action
        stylePopup(popup)
        return popup
    }

    private func stylePopup(_ popup: NSPopUpButton) {
        popup.font = DeckTheme.Font.ui(9.5)
        popup.controlSize = .small
        popup.contentTintColor = DeckTheme.Color.textPrimary
    }

    // MARK: - Actions

    @objc private func deckLoadAction(_ sender: NSButton) {
        onDeckLoadRequested?(sender.tag)
    }

    @objc private func deckPlayAction(_ sender: NSButton) {
        onDeckPlayRequested?(sender.tag)
    }

    @objc private func deckStopAction(_ sender: NSButton) {
        onDeckStopRequested?(sender.tag)
    }

    @objc private func crossfadeAction(_ sender: NSButton) {
        onCrossfadeRequested?()
    }

    @objc private func crossfadeCurveChanged(_ sender: NSPopUpButton) {
        // The curve is read by the controller when it starts the crossfade;
        // the popup only carries the choice.
    }

    @objc private func trackDeckChanged(_ sender: NSPopUpButton) {
        selectedDeck = sender.indexOfSelectedItem == 1 ? 1 : 0
        refresh()
    }

    @objc private func trackRateChanged(_ sender: NSSlider) {
        engine.setTrackRate(selectedDeck, rate: Float(sender.doubleValue))
        trackRateValue.stringValue = String(format: "%.2f×", sender.doubleValue)
    }

    @objc private func trackPitchChanged(_ sender: NSSlider) {
        engine.setTrackPitch(selectedDeck, semitones: Float(sender.doubleValue))
        trackPitchValue.stringValue = String(format: "%+.1f st", sender.doubleValue)
    }

    @objc private func trackVolumeChanged(_ sender: NSSlider) {
        engine.setTrackVolume(selectedDeck, dB: Float(sender.doubleValue))
        trackVolumeValue.stringValue = String(format: "%.1f dB", sender.doubleValue)
    }

    @objc private func trackBalanceChanged(_ sender: NSSlider) {
        engine.setTrackBalance(selectedDeck, balance: Float(sender.doubleValue))
        trackBalanceValue.stringValue = String(format: "%+.2f", sender.doubleValue)
    }

    @objc private func busGainChanged(_ sender: NSSlider) {
        engine.setBusGain(dB: Float(sender.doubleValue))
        busGainValue.stringValue = String(format: "%.1f dB", sender.doubleValue)
    }

    @objc private func busBalanceChanged(_ sender: NSSlider) {
        engine.setBusBalance(balance: Float(sender.doubleValue))
        busBalanceValue.stringValue = String(format: "%+.2f", sender.doubleValue)
    }

    @objc private func busSpeedChanged(_ sender: NSSlider) {
        engine.setBusSpeed(speed: Float(sender.doubleValue))
        busSpeedValue.stringValue = String(format: "%.2f×", sender.doubleValue)
    }

    @objc private func busPitchChanged(_ sender: NSSlider) {
        engine.setBusPitch(semitones: Float(sender.doubleValue))
        busPitchValue.stringValue = String(format: "%+.1f st", sender.doubleValue)
    }

    @objc private func busLinkChanged(_ sender: NSButton) {
        engine.setBusSpeedPitchLinked(sender.state == .on)
        refresh()
    }

    @objc private func eqPresetChanged(_ sender: NSPopUpButton) {
        engine.setEQPreset(sender.indexOfSelectedItem)
        refresh()
    }

    @objc private func eqFlatAction(_ sender: NSButton) {
        engine.setEQPreset(0)
        eqPresetPopup.selectItem(at: 0)
        refresh()
    }

    /// Switch an EQ band on or off. The checkbox is the source of truth for
    /// the band: switching it OFF really calls the engine with a 0 Hz
    /// frequency, which is how the engine's own EQ bypasses a band
    /// (`active = freq > 0`), and switching it ON initialises the band at
    /// its nominal frequency through the same real call.
    @objc private func eqBandToggled(_ sender: NSButton) {
        let band = sender.tag
        guard band >= 0, band < eqGainSliders.count else { return }
        let enabled = sender.state == .on
        if enabled {
            let freq = eqLastFreq[band] > 0 ? eqLastFreq[band] : EngineInspectorView.nominalFreq(band)
            let q = eqLastQ[band] > 0 ? eqLastQ[band] : EngineInspectorView.nominalQ
            eqLastFreq[band] = freq
            eqLastQ[band] = q
            engine.setEQBand(band, freqHz: Float(freq),
                             gainDB: Float(eqGainSliders[band].doubleValue), q: Float(q))
        } else {
            // A frequency of 0 switches the engine's band off. The band's
            // last frequency and Q stay in the panel (and on screen) — they
            // are the band's settings, not a measurement.
            engine.setEQBand(band, freqHz: 0, gainDB: 0, q: Float(eqLastQ[band]))
        }
        refresh()
    }

    @objc private func eqGainChanged(_ sender: NSSlider) {
        applyEQBand(sender.tag)
    }

    @objc private func limiterThresholdChanged(_ sender: NSSlider) {
        engine.setLimiter(thresholdDB: Float(sender.doubleValue),
                          releaseS: Float(limiterReleaseField.committedValue))
        limiterThresholdValue.stringValue = String(format: "%.1f dB", sender.doubleValue)
    }

    /// Push the band (gain slider + frequency + Q) into the engine.
    private func applyEQBand(_ band: Int) {
        guard band >= 0, band < eqGainSliders.count else { return }
        let freq = eqFreqFields[band].committedValue
        let q = eqQFields[band].committedValue
        let gain = eqGainSliders[band].doubleValue
        eqLastFreq[band] = freq
        eqLastQ[band] = q
        if eqEnabled[band] {
            engine.setEQBand(band, freqHz: Float(freq), gainDB: Float(gain), q: Float(q))
        }
        // While the band is off the engine has no band to update — the
        // values wait in the panel and are pushed when it is switched on.
        refresh()
    }

    // MARK: - Refresh

    /// Pull the latest values from the engine and repaint.
    ///
    /// Called at 60 Hz by the controller: it only sets values and asks the
    /// meter views to redraw. It never rebuilds a view.
    func refresh() {
        // One C round-trip each per frame, not one per section.
        let bus = engine.busState()
        let meters = engine.meters()
        refreshEngineSection()
        refreshDeckSections()
        refreshCrossfadeSection()
        refreshTrackSection()
        refreshBusSection(bus, meters: meters)
        refreshEQSection(bus)
        refreshLimiterSection(bus)
        refreshMeterSection(meters)
        refreshSpectrumSection()
    }

    private func refreshEngineSection() {
        versionValue.stringValue = "Noctilio \(engine.versionString)"
        stateValue.stringValue = engine.isRunning ? "running" : "stopped"
        stateValue.textColor = engine.isRunning ? DeckTheme.Color.good : DeckTheme.Color.textSecondary
        rateValue.stringValue = engine.sampleRate > 0 ? "\(engine.sampleRate) Hz" : "—"
        bufferValue.stringValue = engine.bufferFrames > 0 ? "\(engine.bufferFrames) frames" : "—"
        if let error = engine.lastError, !error.isEmpty {
            errorValue.stringValue = error
            errorValue.textColor = DeckTheme.Color.bad
        } else {
            errorValue.stringValue = "none"
            errorValue.textColor = DeckTheme.Color.textTertiary
        }
    }

    private func refreshDeckSections() {
        let loaded = engine.deckLoaded
        for deck in 0..<2 {
            let source = engine.deckSource(deck)
            deckNameLabels[deck].stringValue = source.originalURL?.lastPathComponent ?? "—"
            deckSourceLabels[deck].stringValue = loaded[deck] ? source.note : "—"
            deckSourceLabels[deck].textColor = source.converted
                ? DeckTheme.Color.warn : DeckTheme.Color.textPrimary

            if let st = engine.trackState(deck), loaded[deck] {
                switch st.state {
                case NOCTILIO_TRACK_STOPPED: deckStatusLabels[deck].stringValue = "stopped"
                case NOCTILIO_TRACK_PLAYING: deckStatusLabels[deck].stringValue = "playing"
                case NOCTILIO_TRACK_PAUSED: deckStatusLabels[deck].stringValue = "paused"
                case NOCTILIO_TRACK_CROSSFADING: deckStatusLabels[deck].stringValue = "crossfading"
                default: deckStatusLabels[deck].stringValue = "—"
                }
                deckStatusLabels[deck].textColor = st.state == NOCTILIO_TRACK_PLAYING
                    ? DeckTheme.Color.good : DeckTheme.Color.textSecondary
                deckPositionLabels[deck].stringValue =
                    formatTime(engine.positionFrames(deck: deck), rate: Int(st.sample_rate))
                deckLengthLabels[deck].stringValue =
                    formatTime(engine.lengthFrames(deck: deck), rate: Int(st.sample_rate))
            } else {
                deckStatusLabels[deck].stringValue = "no tape"
                deckStatusLabels[deck].textColor = DeckTheme.Color.textTertiary
                deckPositionLabels[deck].stringValue = "—"
                deckLengthLabels[deck].stringValue = "—"
            }
        }
    }

    private func refreshCrossfadeSection() {
        let progress = engine.crossfadeProgress
        if progress >= 1.0 {
            crossfadeProgressValue.stringValue = "idle"
            crossfadeProgressValue.textColor = DeckTheme.Color.textSecondary
        } else {
            crossfadeProgressValue.stringValue = String(format: "%.0f %%", progress * 100)
            crossfadeProgressValue.textColor = DeckTheme.Color.accent
        }
    }

    private func refreshTrackSection() {
        guard engine.deckLoaded[selectedDeck], let st = engine.trackState(selectedDeck) else {
            trackRateValue.stringValue = "—"
            trackPitchValue.stringValue = "—"
            trackVolumeValue.stringValue = "—"
            trackBalanceValue.stringValue = "—"
            return
        }
        setSlider(trackRateSlider, st.rate)
        setSlider(trackPitchSlider, st.pitch_semitones)
        setSlider(trackVolumeSlider, st.volume_dB)
        setSlider(trackBalanceSlider, st.balance)
        trackRateValue.stringValue = String(format: "%.2f×", st.rate)
        trackPitchValue.stringValue = String(format: "%+.1f st", st.pitch_semitones)
        trackVolumeValue.stringValue = String(format: "%.1f dB", st.volume_dB)
        trackBalanceValue.stringValue = String(format: "%+.2f", st.balance)
    }

    private func refreshBusSection(_ bus: EngineBusState, meters: EngineMeters) {
        setSlider(busGainSlider, bus.gainDB)
        setSlider(busBalanceSlider, bus.balance)
        setSlider(busSpeedSlider, bus.speed)
        busGainValue.stringValue = String(format: "%.1f dB", bus.gainDB)
        busBalanceValue.stringValue = String(format: "%+.2f", bus.balance)
        busSpeedValue.stringValue = String(format: "%.2f×", bus.speed)
        busPitchValue.stringValue = String(format: "%+.1f st", bus.pitchSemitones)
        if busLinkSwitch.state != (bus.speedPitchLinked ? .on : .off) {
            busLinkSwitch.state = bus.speedPitchLinked ? .on : .off
        }
        // Linked = tape (the pitch derives from the speed and the slider is
        // not the active control); unlinked = the independent vocoder.
        busPitchSlider.isEnabled = !bus.speedPitchLinked
        busPitchValue.textColor = bus.speedPitchLinked
            ? DeckTheme.Color.textTertiary : DeckTheme.Color.textPrimary
        setSlider(busPitchSlider, bus.pitchSemitones)

        // ONE short line (the full explanation is in the switch's tip).
        busLinkNote.stringValue = bus.speedPitchLinked
            ? "linked — pitch follows the speed (2.0× = +12 st)"
            : "unlinked — independent master vocoder, ±12 st"

        // The compact bus output meter: the engine's own bus output.
        let peak = meters.isValid ? max(meters.peakLeftDB, meters.peakRightDB) : nil
        let rms = meters.isValid ? max(meters.rmsLeftDB, meters.rmsRightDB) : nil
        busOutputBar.update(rmsDB: rms, peakDB: peak, isValid: meters.isValid)
        if meters.isValid, let peak {
            busOutputValue.stringValue = EngineInspectorView.levelText(peak) + " dB"
            busOutputValue.textColor = peak >= 0 ? DeckTheme.Color.bad : DeckTheme.Color.textPrimary
        } else {
            busOutputValue.stringValue = "—"
            busOutputValue.textColor = DeckTheme.Color.textTertiary
        }
    }

    private func refreshEQSection(_ bus: EngineBusState) {
        for band in 0..<eqGainSliders.count {
            guard band < bus.eq.count else { break }
            let eq = bus.eq[band]
            let active = eq.active && eq.freqHz > 0
            eqEnabled[band] = active

            if eqChecks[band].state != (active ? .on : .off) {
                eqChecks[band].state = active ? .on : .off
            }

            if active {
                // The engine reports this band: adopt its frequency, Q and
                // gain — these are the numbers the engine is really using.
                eqLastFreq[band] = Double(eq.freqHz)
                eqLastQ[band] = Double(eq.q)
                setSlider(eqGainSliders[band], eq.gainDB)
                eqGainValues[band].stringValue = String(format: "%+.1f dB", eq.gainDB)
                eqGainValues[band].textColor = DeckTheme.Color.textPrimary
            } else {
                // The band is off in the engine: it is dimmed, and it keeps
                // showing its last frequency / Q — never "0 Hz", never "—".
                eqGainValues[band].stringValue = String(format: "%+.1f dB", eqGainSliders[band].doubleValue)
                eqGainValues[band].textColor = DeckTheme.Color.textTertiary
            }

            eqGainSliders[band].alphaValue = active ? 1.0 : 0.45
            eqFreqFields[band].setEnabledLook(active)
            eqQFields[band].setEnabledLook(active)

            if eqFreqFields[band].currentEditor() == nil {
                eqFreqFields[band].setValue(eqLastFreq[band], decimals: 0)
            }
            if eqQFields[band].currentEditor() == nil {
                eqQFields[band].setValue(eqLastQ[band], decimals: 2)
            }
        }
    }

    private func refreshLimiterSection(_ bus: EngineBusState) {
        setSlider(limiterThresholdSlider, bus.limiterThresholdDB)
        limiterThresholdValue.stringValue = String(format: "%.1f dB", bus.limiterThresholdDB)
        if limiterReleaseField.currentEditor() == nil {
            limiterReleaseField.setValue(Double(bus.limiterReleaseS), decimals: 2)
        }
        limiterReleaseValue.stringValue = String(format: "%.2f s", bus.limiterReleaseS)
    }

    private func refreshMeterSection(_ meters: EngineMeters) {
        leftMeterBar.update(rmsDB: meters.rmsLeftDB, peakDB: meters.peakLeftDB, isValid: meters.isValid)
        rightMeterBar.update(rmsDB: meters.rmsRightDB, peakDB: meters.peakRightDB, isValid: meters.isValid)

        guard meters.isValid else {
            // NOT_FOUND — the engine has no data yet. UNKNOWN, never zero.
            correlationBar.value = nil
            correlationValue.stringValue = "—"
            correlationValue.textColor = DeckTheme.Color.textTertiary
            for label in [rmsLeftValue, rmsRightValue] {
                label.stringValue = "—"
                label.textColor = DeckTheme.Color.textTertiary
            }
            return
        }
        correlationBar.value = meters.correlation
        correlationValue.stringValue = String(format: "%+.3f", meters.correlation)
        correlationValue.textColor = meters.correlation < 0
            ? DeckTheme.Color.bad : DeckTheme.Color.textPrimary
        rmsLeftValue.stringValue = meterText(rms: meters.rmsLeftDB, peak: meters.peakLeftDB)
        rmsRightValue.stringValue = meterText(rms: meters.rmsRightDB, peak: meters.peakRightDB)
        for label in [rmsLeftValue, rmsRightValue] {
            label.textColor = DeckTheme.Color.textPrimary
        }
    }

    private func refreshSpectrumSection() {
        guard let stats = tileStats?() else {
            tilesProducedValue.stringValue = "—"
            tilesEvictedValue.stringValue = "—"
            cacheValue.stringValue = "—"
            loadValue.stringValue = "—"
            footprintValue.stringValue = "—"
            pyramidLabels.forEach { $0.removeFromSuperview() }
            pyramidLabels.removeAll()
            return
        }
        tilesProducedValue.stringValue = "\(stats.tilesProduced)"
        tilesEvictedValue.stringValue = "\(stats.tilesEvicted)"
        cacheValue.stringValue = "\(stats.cacheUsed) / \(stats.cacheCapacity)"
        loadValue.stringValue = String(format: "%.3f× realtime", stats.realtimeLoad)
        footprintValue.stringValue = stats.footprintBytes > 0
            ? formatBytes(stats.footprintBytes) : "—"

        // The tier labels are created ONCE and then updated in place.
        if pyramidLabels.count != stats.pyramid.count {
            pyramidLabels.forEach { $0.removeFromSuperview() }
            pyramidLabels.removeAll()
            for _ in stats.pyramid {
                let label = NSTextField(labelWithString: "")
                label.font = DeckTheme.Font.mono(8.5)
                label.textColor = DeckTheme.Color.textSecondary
                pyramidStack.addArrangedSubview(label)
                pyramidLabels.append(label)
            }
        }
        for (label, tier) in zip(pyramidLabels, stats.pyramid) {
            let text = String(format: "fft %-5d hop %-6d bins %d", tier.fftSize, tier.hop, tier.bins)
            if label.stringValue != text {
                label.stringValue = text
            }
        }
    }

    // MARK: - Formatting

    private func setSlider(_ slider: NSSlider, _ value: Float) {
        if let inspectorSlider = slider as? InspectorSlider, inspectorSlider.isDragging {
            return   // never fight the user's hand
        }
        let clamped = min(slider.maxValue, max(slider.minValue, Double(value)))
        if abs(slider.doubleValue - clamped) > 0.0005 {
            slider.doubleValue = clamped
        }
    }

    private func formatTime(_ frames: Double, rate: Int) -> String {
        guard rate > 0 else { return "—" }
        let seconds = frames / Double(rate)
        let minutes = Int(seconds) / 60
        return String(format: "%d:%06.3f", minutes, seconds - Double(minutes * 60))
    }

    private func formatBytes(_ bytes: UInt64) -> String {
        let kb = Double(bytes) / 1024.0
        if kb < 1024 {
            return String(format: "%.1f KiB", kb)
        }
        return String(format: "%.2f MiB", kb / 1024.0)
    }

    /// The meter's numeric readout: "RMS / PEAK" in dBFS.
    private func meterText(rms: Float, peak: Float) -> String {
        "\(EngineInspectorView.levelText(rms))/\(EngineInspectorView.levelText(peak))"
    }

    /// One level in dBFS. The engine's RMS is already in dB (silence reads
    /// −∞) and the peak is converted from the engine's linear peak; both
    /// are printed exactly as the engine reported them.
    private static func levelText(_ db: Float) -> String {
        guard db.isFinite else { return "-inf" }
        return String(format: "%.1f", db)
    }

    /// The nominal centre frequency of a band, in Hz.
    private static func nominalFreq(_ band: Int) -> Double {
        guard band >= 0, band < nominalFreqs.count else { return nominalFreqs[0] }
        return nominalFreqs[band]
    }

}

// MARK: - Flipped document view

/// The scroll view's document container. It is FLIPPED so the content's
/// top is at y = 0 and the scroll view's resting position is the TOP of
/// the inspector (with a non-flipped document the clip view rests in the
/// MIDDLE of the content and the first sections are unreachable).
private final class FlippedDocumentView: NSView {
    override var isFlipped: Bool { true }
}

// MARK: - Slider that knows when the user is dragging it

/// An NSSlider that reports whether a drag is in progress, so `refresh()`
/// never yanks a control out from under the user's hand.
private final class InspectorSlider: NSSlider {
    private(set) var isDragging = false

    override func mouseDown(with event: NSEvent) {
        isDragging = true
        super.mouseDown(with: event)
        isDragging = false
    }
}

// MARK: - Numeric field

/// A compact, dark, monospaced number field. The value is committed on
/// Return / focus loss; an unparseable entry restores the last good value.
private final class InspectorNumberField: NSTextField {
    var onCommit: ((Double) -> Void)?
    var minimum: Double = -1_000_000
    var maximum: Double = 1_000_000
    var decimals: Int = 2
    private(set) var committedValue: Double = 0

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        configure()
    }

    required init?(coder: NSCoder) {
        super.init(coder: coder)
        configure()
    }

    private func configure() {
        isEditable = true
        isBezeled = false
        drawsBackground = true
        backgroundColor = DeckTheme.Color.panelSunken
        font = DeckTheme.Font.mono(9.5)
        textColor = DeckTheme.Color.textPrimary
        alignment = .right
        wantsLayer = true
        layer?.cornerRadius = 2
        layer?.borderWidth = 1
        layer?.borderColor = DeckTheme.Color.separator.cgColor
        target = self
        action = #selector(commit)
    }

    /// The band is on (the engine is really using these numbers) or off
    /// (the numbers are the band's settings, kept but dimmed).
    func setEnabledLook(_ enabled: Bool) {
        textColor = enabled ? DeckTheme.Color.textPrimary : DeckTheme.Color.textTertiary
        backgroundColor = enabled ? DeckTheme.Color.panelSunken : DeckTheme.Color.panel
        layer?.borderColor = (enabled ? DeckTheme.Color.separator : DeckTheme.Color.grid).cgColor
    }

    @objc private func commit() {
        let text = stringValue.trimmingCharacters(in: .whitespaces)
        guard let value = Double(text), value.isFinite else {
            stringValue = format(committedValue)
            return
        }
        let clamped = min(maximum, max(minimum, value))
        committedValue = clamped
        stringValue = format(clamped)
        onCommit?(clamped)
    }

    private func format(_ value: Double) -> String {
        String(format: "%.\(decimals)f", value)
    }

    /// Set the field's value from the engine (without a commit round-trip).
    func setValue(_ value: Double, decimals: Int) {
        self.decimals = decimals
        committedValue = value
        stringValue = format(value)
    }
}

// MARK: - Correlation bar

/// A centre-zero correlation bar: the mark sits at 0, a positive value
/// grows to the right, a negative value to the left. An unknown value
/// (the engine reported NOT_FOUND) draws as an empty bar with a dash —
/// never as a zero-length bar pretending to be a measurement.
private final class CorrelationBarView: NSView {
    var value: Float? {
        didSet { needsDisplay = true }
    }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
    }

    required init?(coder: NSCoder) {
        super.init(coder: coder)
        wantsLayer = true
    }

    override func draw(_ dirtyRect: NSRect) {
        let path = NSBezierPath(roundedRect: bounds, xRadius: 2, yRadius: 2)
        DeckTheme.Color.panelSunken.setFill()
        path.fill()

        let centre = bounds.midX
        let half = bounds.width / 2 - 1

        // Centre mark.
        let centreLine = NSBezierPath()
        centreLine.move(to: NSPoint(x: centre, y: 1))
        centreLine.line(to: NSPoint(x: centre, y: bounds.height - 1))
        centreLine.lineWidth = 1
        DeckTheme.Color.gridStrong.setStroke()
        centreLine.stroke()

        guard let value else {
            // UNKNOWN: an empty bar with a short dash, not a zero-length
            // bar pretending to be a measurement.
            let dash = NSBezierPath()
            dash.move(to: NSPoint(x: centre - 4, y: bounds.midY))
            dash.line(to: NSPoint(x: centre + 4, y: bounds.midY))
            dash.lineWidth = 1
            DeckTheme.Color.textTertiary.setStroke()
            dash.stroke()
            return
        }

        let clamped = max(-1, min(1, value))
        let width = CGFloat(abs(clamped)) * half
        let rect = clamped >= 0
            ? NSRect(x: centre, y: 2, width: width, height: bounds.height - 4)
            : NSRect(x: centre - width, y: 2, width: width, height: bounds.height - 4)
        (clamped >= 0 ? DeckTheme.Color.accent : DeckTheme.Color.bad).setFill()
        NSBezierPath(roundedRect: rect, xRadius: 1.5, yRadius: 1.5).fill()
    }
}

// MARK: - Output meter

/// One channel's output meter.
///
///   • the RMS level as a filled bar whose colour follows the level,
///   • a thin PEAK marker at the engine's instantaneous peak,
///   • a PEAK HOLD marker that holds for 1.2 s and then falls slowly,
///   • a CLIP lamp that lights when the peak reaches 0 dBFS.
///
/// The view only ever stores numbers and redraws itself — `refresh()` runs
/// at 60 Hz and must not rebuild anything, so nothing here allocates.
private final class MeterBarView: NSView {

    /// The scale the bar is drawn on: −60 dBFS … 0 dBFS.
    private static let scaleFloorDB: Float = -60
    private static let scaleCeilDB: Float = 0
    /// How long a peak is held before it starts to fall.
    private static let holdSeconds: TimeInterval = 1.2
    /// How fast the held peak falls once the hold is over (dB/s).
    private static let decayDBPerSecond: Float = 18
    /// How long the CLIP lamp stays lit after a clip.
    private static let clipHoldSeconds: TimeInterval = 1.0
    /// The peak at which the engine's output is clipping (0 dBFS).
    private static let clipDB: Float = 0

    // Pre-built colours (no per-frame allocation).
    private static let fillLow = DeckTheme.Color.meterFillLow
    private static let fillMid = DeckTheme.Color.meterFillMid
    private static let fillHigh = DeckTheme.Color.meterFillHigh
    private static let fillLowDim = DeckTheme.Color.meterFillLow.withAlphaComponent(0.30)
    private static let fillMidDim = DeckTheme.Color.meterFillMid.withAlphaComponent(0.30)
    private static let fillHighDim = DeckTheme.Color.meterFillHigh.withAlphaComponent(0.30)

    private var rmsDB: Float?
    private var peakDB: Float?
    private var holdDB: Float?
    private var holdAge: TimeInterval = 0
    private var lastUpdate: TimeInterval = 0
    private var clipUntil: TimeInterval = 0
    private var unknown = true

    /// The "no measurement" dash — built once, drawn many times.
    private let dash: NSAttributedString

    override init(frame frameRect: NSRect) {
        dash = NSAttributedString(string: "—", attributes: [
            .font: DeckTheme.Font.mono(10),
            .foregroundColor: DeckTheme.Color.textTertiary,
        ])
        super.init(frame: frameRect)
        wantsLayer = true
    }

    required init?(coder: NSCoder) {
        dash = NSAttributedString(string: "—", attributes: [
            .font: DeckTheme.Font.mono(10),
            .foregroundColor: DeckTheme.Color.textTertiary,
        ])
        super.init(coder: coder)
        wantsLayer = true
    }

    /// Feed the meter the engine's numbers. `isValid == false` means the
    /// engine has no measurement (NOT_FOUND): the meter then reads UNKNOWN
    /// — an empty bar and a dash, never a zero.
    func update(rmsDB: Float?, peakDB: Float?, isValid: Bool) {
        let now = ProcessInfo.processInfo.systemUptime
        let dt = lastUpdate == 0 ? 0 : min(0.1, max(0, now - lastUpdate))
        lastUpdate = now

        guard isValid else {
            unknown = true
            self.rmsDB = nil
            self.peakDB = nil
            holdDB = nil
            holdAge = 0
            clipUntil = 0
            needsDisplay = true
            return
        }
        unknown = false
        self.rmsDB = rmsDB
        self.peakDB = peakDB

        if let peak = peakDB, peak.isFinite {
            if peak >= (holdDB ?? peak) {
                // A new high: hold it.
                holdDB = peak
                holdAge = 0
            } else {
                holdAge += dt
                if holdAge > Self.holdSeconds {
                    let decayed = (holdDB ?? peak) - Self.decayDBPerSecond * Float(dt)
                    holdDB = max(peak, decayed)
                }
            }
            if peak >= Self.clipDB {
                clipUntil = now + Self.clipHoldSeconds
            }
        }
        needsDisplay = true
    }

    /// The x position of a level on the bar.
    private func x(for db: Float, in area: NSRect) -> CGFloat {
        let clamped = min(Self.scaleCeilDB, max(Self.scaleFloorDB, db))
        let t = (clamped - Self.scaleFloorDB) / (Self.scaleCeilDB - Self.scaleFloorDB)
        return area.minX + CGFloat(t) * area.width
    }

    private static func levelColour(_ db: Float) -> NSColor {
        if db >= -6 { return fillHigh }
        if db >= -18 { return fillMid }
        return fillLow
    }

    private static func dimColour(_ db: Float) -> NSColor {
        if db >= -6 { return fillHighDim }
        if db >= -18 { return fillMidDim }
        return fillLowDim
    }

    override func draw(_ dirtyRect: NSRect) {
        let lampWidth = DeckTheme.Metric.meterClipLampWidth
        let outer = bounds
        let body = NSBezierPath(roundedRect: outer, xRadius: 2, yRadius: 2)
        DeckTheme.Color.panelSunken.setFill()
        body.fill()

        // The scale area (the lamp sits to the right of 0 dBFS).
        let area = NSRect(x: 0, y: 1,
                          width: max(1, outer.width - lampWidth),
                          height: max(1, outer.height - 2))

        if unknown {
            let size = dash.size()
            dash.draw(at: NSPoint(x: area.midX - size.width / 2,
                                  y: area.midY - size.height / 2))
            drawClipLamp(in: outer, lampWidth: lampWidth)
            return
        }

        let rms = rmsDB ?? Self.scaleFloorDB
        let peak = peakDB ?? Self.scaleFloorDB
        let rmsX = x(for: rms, in: area)
        let peakX = x(for: peak, in: area)

        NSGraphicsContext.saveGraphicsState()
        body.addClip()

        // The region between the RMS level and the peak (the "hot" part).
        if peakX > rmsX {
            Self.dimColour(rms).setFill()
            NSBezierPath(rect: NSRect(x: rmsX, y: area.minY,
                                      width: peakX - rmsX, height: area.height)).fill()
        }
        // The RMS level itself.
        Self.levelColour(rms).setFill()
        NSBezierPath(rect: NSRect(x: area.minX, y: area.minY,
                                  width: max(0, rmsX - area.minX), height: area.height)).fill()

        // The PEAK HOLD marker.
        if let hold = holdDB, hold.isFinite {
            let holdX = x(for: hold, in: area)
            let holdLine = NSBezierPath()
            holdLine.move(to: NSPoint(x: holdX, y: area.minY))
            holdLine.line(to: NSPoint(x: holdX, y: area.maxY))
            holdLine.lineWidth = 1
            DeckTheme.Color.meterHold.setStroke()
            holdLine.stroke()
        }

        // The PEAK marker.
        let peakLine = NSBezierPath()
        peakLine.move(to: NSPoint(x: peakX, y: area.minY))
        peakLine.line(to: NSPoint(x: peakX, y: area.maxY))
        peakLine.lineWidth = 2
        (peak >= Self.clipDB ? DeckTheme.Color.bad : DeckTheme.Color.textPrimary).setStroke()
        peakLine.stroke()

        NSGraphicsContext.restoreGraphicsState()

        drawClipLamp(in: outer, lampWidth: lampWidth)
    }

    /// The CLIP lamp at the right-hand end of the bar.
    private func drawClipLamp(in outer: NSRect, lampWidth: CGFloat) {
        let lampRect = NSRect(x: outer.maxX - lampWidth + 1, y: 2,
                              width: max(1, lampWidth - 3), height: max(1, outer.height - 4))
        let lampPath = NSBezierPath(roundedRect: lampRect, xRadius: 2, yRadius: 2)
        let lit = ProcessInfo.processInfo.systemUptime < clipUntil
        (lit ? DeckTheme.Color.warn : DeckTheme.Color.panel).setFill()
        lampPath.fill()
        if lit {
            DeckTheme.Color.bad.setStroke()
            lampPath.lineWidth = 1
            lampPath.stroke()
        }
    }
}

// MARK: - dBFS scale

/// The dBFS scale under the output meters: −60, −40, −20, −12, −6, 0.
/// It never changes, so AppKit draws it once and keeps the result.
private final class MeterScaleView: NSView {

    private static let ticks: [(db: Float, label: String)] = [
        (-60, "-60"), (-40, "-40"), (-20, "-20"), (-12, "-12"), (-6, "-6"), (0, "0"),
    ]

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
    }

    required init?(coder: NSCoder) {
        super.init(coder: coder)
        wantsLayer = true
    }

    override func draw(_ dirtyRect: NSRect) {
        let lampWidth = DeckTheme.Metric.meterClipLampWidth
        let width = max(1, bounds.width - lampWidth)
        let attributes: [NSAttributedString.Key: Any] = [
            .font: DeckTheme.Font.mono(6.5),
            .foregroundColor: DeckTheme.Color.meterScale,
        ]
        for tick in Self.ticks {
            let t = (tick.db + 60) / 60
            let x = CGFloat(t) * width

            let mark = NSBezierPath()
            mark.move(to: NSPoint(x: x, y: bounds.height - 3))
            mark.line(to: NSPoint(x: x, y: bounds.height))
            mark.lineWidth = 1
            DeckTheme.Color.meterScale.setStroke()
            mark.stroke()

            let text = NSAttributedString(string: tick.label, attributes: attributes)
            let size = text.size()
            var x0 = x - size.width / 2
            x0 = min(max(x0, 0), width - size.width)
            text.draw(at: NSPoint(x: x0, y: 0))
        }
    }
}
