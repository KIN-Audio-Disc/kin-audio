//
// main.swift
// CassettePlayer
//
// Entry point. `--selftest` runs all non-GUI logic headlessly and exits 0/1.
// Any other first non-flag argument is a .wav path; with no path the app
// demos itself with a synthesized cassette tone.

import AppKit

let args = CommandLine.arguments

if args.contains("--help") || args.contains("-h") {
    print("""
    CassettePlayer — cassette-style WAV player with a zoomable Metal spectrogram.

    Usage:
      swift run CassettePlayer [--selftest] [path/to/tape.wav]

      --selftest   Run the headless adapter smoke test (engine init, tile
                   geometry vs the live C API, known-tone peak, pickLevel
                   delegation) and exit 0 on success, non-zero on failure.
                   No GUI, no audio device required.
      <file.wav>   Load this WAV (Open… / ⌘O works too).
      (none)       Launch with a built-in demo tone.

    Gestures on the spectrogram:
      drag             scrub (seek) · ⌘-drag  loop region · ⌥-drag / right-drag  pan
      scroll           time zoom   · ⌥-scroll  frequency zoom · pinch  uniform zoom
      double-click     play/pause  · ⌘-double-click  reset view
    """)
    exit(0)
}

if args.contains("--selftest") {
    exit(SelfTest.runAll())
}

let app = NSApplication.shared
// Install the deck's DARK appearance BEFORE any window exists. Without it
// the stock AppKit controls in the control strip render their light-mode
// variants — black titles and black symbol glyphs on the dark strip, which
// made the toolbar unreadable. A window created before this call keeps the
// light appearance, so the order matters.
DeckTheme.install()
let delegate = AppDelegate()
app.delegate = delegate
app.setActivationPolicy(.regular)
app.run()