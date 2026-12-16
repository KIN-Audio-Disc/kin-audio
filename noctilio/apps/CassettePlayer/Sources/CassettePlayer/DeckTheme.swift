//
// DeckTheme.swift
// CassettePlayer
//
// THE shared visual contract for the deck. Every view in the app draws its
// colours and metrics from here, so the app cannot drift into a half-dark,
// half-light state again.
//
// WHY THIS FILE EXISTS — the bug it fixes
// ---------------------------------------
// The old control strip painted a hard-coded near-black background
// (0.075, 0.078, 0.090) but used STOCK AppKit controls (`NSButton` with
// `.texturedRounded`, `NSSegmentedControl`, `NSSlider`) with NO appearance
// set. In the default (light) appearance those controls draw BLACK titles
// and BLACK symbol glyphs — black text on a near-black strip. The result was
// an unreadable toolbar: the "Open…" title, the stop glyph and the loop
// glyph were all invisible.
//
// The fix has two halves and BOTH are mandatory:
//   1. The app runs in the DARK appearance (`NSAppearance(named: .darkAqua)`)
//      so stock controls render their dark-mode variants — light titles,
//      light glyphs — automatically.
//   2. Every accent / custom-drawn element uses the explicit colours below,
//      so it is legible in either appearance.
//
// Rule for all future work: never hard-code a colour in a view. Import
// DeckTheme and use `DeckTheme.Color.*` / `DeckTheme.Metric.*`.

import AppKit

enum DeckTheme {

    // MARK: - Appearance

    /// The app's appearance. MUST be installed on NSApp before any window is
    /// created (see main.swift) — otherwise stock controls draw light-mode
    /// black titles over the dark strip and the toolbar is unreadable again.
    /// `NSAppearance(named:)` is failable; `.darkAqua` is always present on
    /// a shipping macOS, but fall back to the aqua appearance rather than
    /// trapping if it ever is not.
    static let appearance: NSAppearance = NSAppearance(named: .darkAqua)
        ?? NSAppearance(named: .aqua)
        ?? NSAppearance()

    // MARK: - Colours

    enum Color {
        /// Window / canvas background — the deep charcoal of the deck.
        static let background = NSColor(calibratedRed: 0.075, green: 0.078, blue: 0.090, alpha: 1)
        /// Raised panel background (inspector, control strip).
        static let panel = NSColor(calibratedRed: 0.114, green: 0.120, blue: 0.137, alpha: 1)
        /// Panel background one step further back (axis gutters, rows).
        static let panelSunken = NSColor(calibratedRed: 0.055, green: 0.058, blue: 0.070, alpha: 1)
        /// Hairline separators.
        static let separator = NSColor(calibratedWhite: 1.0, alpha: 0.10)

        /// Primary label text (always light — legible on every surface here).
        static let textPrimary = NSColor(calibratedWhite: 0.93, alpha: 1)
        /// Secondary label text (units, hints, axis minor labels).
        static let textSecondary = NSColor(calibratedWhite: 0.62, alpha: 1)
        /// Tertiary text (disabled, ticks).
        static let textTertiary = NSColor(calibratedWhite: 0.40, alpha: 1)

        /// The cassette accent — amber, as on a tape deck.
        static let accent = NSColor(calibratedRed: 0.85, green: 0.64, blue: 0.22, alpha: 1)
        /// Accent at rest (inactive loop button, unfocused badges).
        static let accentDim = NSColor(calibratedRed: 0.55, green: 0.42, blue: 0.16, alpha: 1)
        /// Accent text on an accent-filled surface (the play glyph).
        static let onAccent = NSColor(calibratedWhite: 0.10, alpha: 1)

        /// Playhead.
        static let playhead = NSColor(calibratedRed: 0.96, green: 0.94, blue: 0.88, alpha: 0.88)
        /// Loop region / selection.
        static let loop = NSColor(calibratedRed: 0.29, green: 0.62, blue: 0.92, alpha: 1)
        /// "Good / healthy" readouts (engine running, tiles paging).
        static let good = NSColor(calibratedRed: 0.42, green: 0.72, blue: 0.46, alpha: 1)
        /// "Bad / failed" readouts (engine init failed, over budget).
        static let bad = NSColor(calibratedRed: 0.85, green: 0.45, blue: 0.42, alpha: 1)
        /// Warning (clipping, near-limit).
        static let warn = NSColor(calibratedRed: 0.90, green: 0.70, blue: 0.25, alpha: 1)

        /// Waveform envelope fill.
        static let waveform = NSColor(calibratedRed: 0.72, green: 0.76, blue: 0.84, alpha: 0.85)
        /// Waveform RMS core (darker, inside the min/max envelope).
        static let waveformRMS = NSColor(calibratedRed: 0.42, green: 0.50, blue: 0.62, alpha: 0.95)
        /// Spectrogram grid lines / axis rules.
        static let grid = NSColor(calibratedWhite: 1.0, alpha: 0.07)
        /// Frequency-axis emphasis lines (octave marks).
        static let gridStrong = NSColor(calibratedWhite: 1.0, alpha: 0.14)

        // ── Output meters (the engine inspector's level meters) ──────────
        // The meter fills follow the level: quiet → green, hot → amber,
        // clipping → red. They are separate from `good` / `warn` / `bad`
        // so a meter never borrows the semantic colour of a status text.

        /// Meter fill for a comfortable level (below −18 dBFS).
        static let meterFillLow = NSColor(calibratedRed: 0.36, green: 0.78, blue: 0.46, alpha: 1)
        /// Meter fill for a hot level (−18…−6 dBFS).
        static let meterFillMid = NSColor(calibratedRed: 0.92, green: 0.75, blue: 0.24, alpha: 1)
        /// Meter fill at the top of the scale (above −6 dBFS).
        static let meterFillHigh = NSColor(calibratedRed: 0.90, green: 0.34, blue: 0.30, alpha: 1)
        /// The PEAK HOLD marker (bright, unmistakable against the fill).
        static let meterHold = NSColor(calibratedRed: 0.98, green: 0.88, blue: 0.52, alpha: 1)
        /// The dBFS scale ticks and their labels.
        static let meterScale = NSColor(calibratedWhite: 1.0, alpha: 0.34)
    }

    // MARK: - Fonts

    enum Font {
        /// Monospaced digits for time readouts and numeric fields.
        static func mono(_ size: CGFloat, weight: NSFont.Weight = .regular) -> NSFont {
            .monospacedDigitSystemFont(ofSize: size, weight: weight)
        }
        /// Monospaced (not digit-only) for tape names and codes.
        static func monoText(_ size: CGFloat, weight: NSFont.Weight = .regular) -> NSFont {
            .monospacedSystemFont(ofSize: size, weight: weight)
        }
        /// The system UI font.
        static func ui(_ size: CGFloat, weight: NSFont.Weight = .regular) -> NSFont {
            .systemFont(ofSize: size, weight: weight)
        }
        /// Small-caps section header.
        static func section(_ size: CGFloat = 10) -> NSFont {
            .systemFont(ofSize: size, weight: .semibold)
        }
    }

    // MARK: - Metrics

    enum Metric {
        /// The control strip height (top of the window).
        static let stripHeight: CGFloat = 34
        /// The zoom/scroll bar height (bottom of the window).
        static let zoomBarHeight: CGFloat = 18
        /// Width of the frequency-axis gutter on the left of the spectrogram.
        static let freqAxisWidth: CGFloat = 54
        /// Height of the time ruler under the spectrogram.
        static let timeRulerHeight: CGFloat = 20
        /// Width of the inspector column on the right.
        static let inspectorWidth: CGFloat = 268
        /// The width available INSIDE the inspector's padding — the width
        /// every inspector row is laid out against, so the key column, the
        /// sliders and the value column line up down the whole panel.
        static let inspectorContentWidth: CGFloat = inspectorWidth - 2 * pad
        /// Gap between the analysis canvas and the inspector.
        static let gap: CGFloat = 1
        /// Hairline separator thickness.
        static let hairline: CGFloat = 1
        /// Standard inner padding for panel content.
        static let pad: CGFloat = 10

        // ── Inspector metrics (added for the engine inspector) ──────────
        /// Width of the key column, so every value in the inspector starts
        /// (and ends) at the same x — the panel reads as an instrument.
        static let keyWidth: CGFloat = 74
        /// Width of the value column on the right of a row.
        static let valueWidth: CGFloat = 58
        /// Width of one output meter's bar.
        static let meterBarWidth: CGFloat = 150
        /// Height of one output meter's bar.
        static let meterBarHeight: CGFloat = 14
        /// Height of the dBFS scale drawn under the meter bars.
        static let meterScaleHeight: CGFloat = 12
        /// Width of the CLIP lamp at the right-hand end of a meter bar.
        static let meterClipLampWidth: CGFloat = 10
        /// Width of the L / R channel tag in front of a meter bar.
        static let meterChannelWidth: CGFloat = 12
        /// Width of the compact bus-output meter.
        static let busMeterWidth: CGFloat = 118
        /// Width of an EQ band's name ("B3 · 500 Hz").
        static let eqBandLabelWidth: CGFloat = 72
        /// Width of an EQ band's enable checkbox.
        static let eqCheckWidth: CGFloat = 14
        /// Width of an EQ band's frequency field.
        static let eqFreqFieldWidth: CGFloat = 46
        /// Width of an EQ band's Q field.
        static let eqQFieldWidth: CGFloat = 38
        /// Width of a plain numeric field (the limiter's release time).
        static let numberFieldWidth: CGFloat = 46
    }

    // MARK: - Helpers

    /// Install the deck appearance on the application. Call BEFORE creating
    /// any window — a window created under the light appearance keeps it,
    /// and its stock controls would draw black titles over the dark strip.
    static func install() {
        NSApp.appearance = appearance
    }

    /// A section header label (uppercase, secondary colour) for inspector
    /// groups and panel headers.
    static func sectionLabel(_ text: String) -> NSTextField {
        let label = NSTextField(labelWithString: text.uppercased())
        label.font = Font.section()
        label.textColor = Color.textSecondary
        label.alignment = .left
        return label
    }

    /// A section header that is VISUALLY DISTINCT from the body: uppercase,
    /// semibold, in the deck's accent colour. `sectionLabel` above stays
    /// the quiet variant for panel headers that are not group titles.
    static func sectionHeading(_ text: String) -> NSTextField {
        let label = NSTextField(labelWithString: text.uppercased())
        label.font = Font.section(9.5)
        label.textColor = Color.accent
        label.alignment = .left
        return label
    }

    /// A hairline rule used under a section heading, so the inspector has
    /// visible structure instead of a wall of same-sized text.
    static func sectionRule() -> NSView {
        let rule = NSView()
        rule.wantsLayer = true
        rule.layer?.backgroundColor = Color.separator.cgColor
        rule.translatesAutoresizingMaskIntoConstraints = false
        rule.heightAnchor.constraint(equalToConstant: Metric.hairline).isActive = true
        return rule
    }

    /// A monospaced numeric value label used across the inspector.
    static func valueLabel(_ text: String = "—", size: CGFloat = 11) -> NSTextField {
        let label = NSTextField(labelWithString: text)
        label.font = Font.mono(size)
        label.textColor = Color.textPrimary
        label.alignment = .right
        label.lineBreakMode = .byTruncatingTail
        return label
    }
}
