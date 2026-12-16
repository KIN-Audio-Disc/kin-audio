//
// FrequencyScale.swift
// CassettePlayer
//
// The frequency axis SCALE (logarithmic by default, linear on request) and
// the ONE world-coordinate mapping that the renderer and every axis view
// use, so the labels can never drift away from the picture.
//
// WHY LOGARITHMIC BY DEFAULT
//   A linear 0…Nyquist axis puts a 440 Hz tone at 2 % of a 600 pt panel —
//   the spectrogram reads as EMPTY (the original bug). Every audio tool
//   (and every music app) uses a log axis: the same tone then sits at
//   ~44 % of the panel height, and the useful 20 Hz…20 kHz band gets the
//   space it deserves.
//
// THE TWO COORDINATES
//   • LINEAR FRACTION f — 0…1 of Nyquist. This is what the engine's TILES
//     are addressed in: a tile row is a range of FFT bins, and a bin's
//     frequency is linear in Hz. The engine knows nothing about log axes.
//   • WORLD u — the VIEW coordinate, 0 = the bottom of the panel, 1 = the
//     top. In LINEAR mode u == f. In LOG mode u is the log compression of
//     f, so the panel's height is spent logarithmically.
//
//   worldU(linearFraction:) is the only place the compression happens, and
//   linearFraction(worldU:) is its exact inverse. The renderer stores its
//   frequency state in u (the "centerFreq"/"freqSpan" properties), so a
//   scale switch is a pure re-interpretation of the same window.
//
// THE NYQUIST
//   The log axis needs a floor (20 Hz — below that nothing is audible) and
//   the floor is a fraction of Nyquist, so the mapping takes the stream's
//   Nyquist. The renderer and the axis views BOTH take it from
//   `SpectrogramRenderer.mappingNyquist`, so they can never disagree. The
//   default (nominalNyquist) is only used when no provider is attached yet.
//
//   The value 20 Hz / 22 050 Hz is the classic CD-rate floor; with the
//   nominal Nyquist it reproduces the reference numbers: a 440 Hz tone in a
//   44.1 kHz stream lands at u ≈ 0.44 — 44 % of the panel height.

import CoreGraphics
import Foundation

enum FrequencyScale: Int, CaseIterable {
    /// Octave-spaced (musical) frequency axis — the default.
    case logarithmic = 0
    /// Straight 0…Nyquist axis.
    case linear = 1

    var displayName: String {
        switch self {
        case .logarithmic: return "Log"
        case .linear: return "Linear"
        }
    }

    // MARK: - Constants

    /// The lowest frequency the logarithmic axis shows.
    static let logFloorHz: Double = 20.0

    /// The Nyquist used when no stream is attached yet (44.1 kHz).
    static let nominalNyquist: Double = 22_050.0

    /// The log axis' floor as a fraction of the given Nyquist.
    static func logFloorFraction(nyquist: Double) -> Double {
        guard nyquist > logFloorHz else { return 0 }
        return logFloorHz / nyquist
    }

    // MARK: - The mapping

    /// world u (0 = bottom of the panel, 1 = top) for a LINEAR normalised
    /// frequency (0…1 of Nyquist).
    func worldU(linearFraction f: Double, nyquist: Double = FrequencyScale.nominalNyquist) -> Double {
        switch self {
        case .linear:
            return min(max(f, 0), 1)
        case .logarithmic:
            let fmin = FrequencyScale.logFloorFraction(nyquist: nyquist)
            guard fmin > 0, fmin < 1 else { return min(max(f, 0), 1) }
            let fc = min(max(f, fmin), 1)
            let u = log(fc / fmin) / log(1.0 / fmin)
            return min(max(u, 0), 1)
        }
    }

    /// The inverse: a LINEAR normalised frequency (0…1 of Nyquist) for a
    /// world coordinate.
    func linearFraction(worldU u: Double, nyquist: Double = FrequencyScale.nominalNyquist) -> Double {
        switch self {
        case .linear:
            return min(max(u, 0), 1)
        case .logarithmic:
            let fmin = FrequencyScale.logFloorFraction(nyquist: nyquist)
            guard fmin > 0, fmin < 1 else { return min(max(u, 0), 1) }
            let uc = min(max(u, 0), 1)
            // f = fmin · (1/fmin)^u  (the exact inverse of worldU)
            return fmin * pow(1.0 / fmin, uc)
        }
    }

    /// The frequency in Hz at a world coordinate.
    func hz(worldU u: Double, nyquist: Double) -> Double {
        linearFraction(worldU: u, nyquist: nyquist) * nyquist
    }

    /// A compact label for a world coordinate: "440", "1k", "22k".
    func label(worldU u: Double, nyquist: Double) -> String {
        FrequencyScale.formatHz(hz(worldU: u, nyquist: nyquist))
    }

    /// "440" / "1k" / "22k" — the label style used by every axis.
    static func formatHz(_ hz: Double) -> String {
        let h = max(0, hz)
        if h >= 1000 {
            let k = h / 1000
            if abs(k - k.rounded()) < 0.05 { return "\(Int(k.rounded()))k" }
            return String(format: "%.1fk", k)
        }
        if h >= 10 { return "\(Int(h.rounded()))" }
        return String(format: "%.1f", h)
    }
}

// MARK: - The visible frequency window

/// The visible frequency window, in world-u coordinates.
///
/// The renderer and the axis views share THIS type, so the picture and the
/// labels are computed by the same arithmetic and cannot drift:
///
///     u = 0.5 (centre)  ─┐
///     u = bottomU       ─┴─ the bottom of the panel
///     u = topU          ─┐
///                        ─┴─ the top of the panel
struct FrequencyWindow {
    /// The world-u at the middle of the panel.
    var centerU: Double
    /// The world-u span of the panel (1 = the whole axis).
    var spanU: Double

    /// The world-u at the bottom edge of the panel.
    var bottomU: Double { centerU - spanU / 2 }
    /// The world-u at the top edge of the panel.
    var topU: Double { centerU + spanU / 2 }

    /// world u → NDC y (Metal convention: -1 = bottom, +1 = top).
    func ndcY(forU u: Double) -> Double {
        guard spanU > 0 else { return 0 }
        return (u - centerU) / spanU * 2.0
    }

    /// world u → view y in points.
    ///
    /// AppKit views are NOT flipped by default: y = 0 is the BOTTOM of the
    /// view. The lowest frequency (u = bottomU) therefore maps to y = 0 —
    /// the bottom of the panel — and the highest to y = height. The Metal
    /// canvas uses ndcY() above, which agrees: u = bottomU → NDC −1 → the
    /// bottom of the drawable.
    func viewY(forU u: Double, height: CGFloat) -> CGFloat {
        guard spanU > 0 else { return height / 2 }
        return height * (u - bottomU) / spanU
    }

    /// view y (points, 0 = the bottom of the view) → world u.
    func u(atViewY y: CGFloat, height: CGFloat) -> Double {
        guard height > 0, spanU > 0 else { return centerU }
        return bottomU + (Double(y / height)) * spanU
    }
}
