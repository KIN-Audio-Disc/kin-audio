//
// WAVLoader.swift
// CassettePlayer
//
// WAV loading: validates the RIFF/fmt header ourselves (so non-PCM files are
// rejected with a clear error instead of silently mis-decoding), then decodes
// with AVAudioFile/ExtAudioFile to interleaved stereo Float32. Mono files are
// upmixed to dual-mono. Reports sample rate / channels / frame count / duration.

import AVFoundation
import Foundation

enum WAVLoader {
    struct LoadedAudio {
        let url: URL
        let sampleRate: Int
        let sourceChannels: Int
        let frameCount: Int
        let duration: Double
        /// Interleaved stereo Float32 PCM in [-1, 1]. Mono sources are
        /// upmixed to dual-mono (L == R).
        let pcm: [Float]
    }

    enum LoadError: LocalizedError {
        case notAFile
        case notWave
        case missingFmt
        case nonPCM(formatTag: UInt16, details: String)
        case unreadable(String)
        case empty

        var errorDescription: String? {
            switch self {
            case .notAFile: return "The path is not a readable file."
            case .notWave: return "Not a RIFF/WAVE file."
            case .missingFmt: return "WAVE file is missing its fmt chunk."
            case .nonPCM(let tag, let details):
                return "Not a PCM WAV (format tag 0x\(String(tag, radix: 16))\(details.isEmpty ? "" : " — \(details)")). Only uncompressed PCM / IEEE-float WAV files are supported."
            case .unreadable(let msg): return "Could not decode audio: \(msg)"
            case .empty: return "The file contains no audio frames."
            }
        }
    }

    /// Load and decode a WAV into interleaved stereo Float32.
    static func load(url: URL) throws -> LoadedAudio {
        // 1) Header validation (deterministic, no audio pipeline involved).
        //    Throws on non-PCM / non-WAVE without touching the decoder.
        _ = try readHeader(url: url)

        // 2) Decode via AVAudioFile → ExtAudioFile (handles endianness and
        //    integer→float conversion). Open directly as Float32 at the file's
        //    native sample rate and native channel count, then hand-interleave.
        let file: AVAudioFile
        do {
            file = try AVAudioFile(forReading: url,
                                   commonFormat: .pcmFormatFloat32,
                                   interleaved: false)
        } catch {
            throw LoadError.unreadable(error.localizedDescription)
        }

        let nativeRate = file.processingFormat.sampleRate
        guard nativeRate > 0 else { throw LoadError.unreadable("sample rate is 0") }

        let fileChannels = Int(file.processingFormat.channelCount)
        let totalFrames = Int(file.length)
        guard totalFrames > 0 else { throw LoadError.empty }

        var interleaved = [Float]()
        interleaved.reserveCapacity(totalFrames * 2)

        let capacity = AVAudioFrameCount(65536)
        let readFormat = file.processingFormat
        let buffer = AVAudioPCMBuffer(pcmFormat: readFormat, frameCapacity: capacity)!
        var read: AVAudioFrameCount = 0
        repeat {
            try file.read(into: buffer, frameCount: capacity)
            read = buffer.frameLength
            guard read > 0 else { break }
            guard let channels = buffer.floatChannelData else {
                throw LoadError.unreadable("decoder produced no samples")
            }
            if fileChannels >= 2 {
                let ch0 = channels[0]
                let ch1 = channels[1]
                for f in 0..<Int(read) {
                    interleaved.append(ch0[f])
                    interleaved.append(ch1[f])
                }
            } else {
                // Mono → dual-mono upmix.
                let ch0 = channels[0]
                for f in 0..<Int(read) {
                    let s = ch0[f]
                    interleaved.append(s)
                    interleaved.append(s)
                }
            }
        } while read == capacity

        let frames = interleaved.count / 2
        guard frames > 0 else { throw LoadError.empty }

        return LoadedAudio(
            url: url,
            sampleRate: Int(nativeRate.rounded()),
            sourceChannels: fileChannels,
            frameCount: frames,
            duration: Double(frames) / nativeRate,
            pcm: interleaved
        )
    }

    /// Minimal RIFF/WAVE header parse — enough to reject non-PCM before the
    /// audio pipeline touches the file.
    struct Header {
        let formatTag: UInt16
        let channels: UInt16
        let sampleRate: UInt32
        let bitsPerSample: UInt16
    }

    static func readHeader(url: URL) throws -> Header {
        let data: Data
        do {
            data = try Data(contentsOf: url, options: .mappedIfSafe)
        } catch {
            throw LoadError.notAFile
        }
        guard data.count >= 44 else { throw LoadError.notWave }

        func ascii(_ range: Range<Int>) -> String {
            String(decoding: data[range], as: UTF8.self)
        }
        guard ascii(0..<4) == "RIFF", ascii(8..<12) == "WAVE" else {
            throw LoadError.notWave
        }

        var offset = 12
        var header: Header?
        while offset + 8 <= data.count {
            let chunkID = ascii(offset..<(offset + 4))
            let size = Int(data.getUInt32LE(at: offset + 4))
            let body = offset + 8
            if chunkID == "fmt " {
                guard body + 16 <= data.count else { throw LoadError.missingFmt }
                let tag = data.getUInt16LE(at: body)
                let channels = data.getUInt16LE(at: body + 2)
                let sampleRate = data.getUInt32LE(at: body + 4)
                let bits = data.getUInt16LE(at: body + 14)
                // WAVE_FORMAT_EXTENSIBLE: the real codec is the first two bytes
                // of the SubFormat GUID (body + 24).
                if tag == 0xFFFE, body + 26 <= data.count {
                    let sub = data.getUInt16LE(at: body + 24)
                    guard sub == 1 || sub == 3 else {
                        throw LoadError.nonPCM(formatTag: sub, details: "extensible WAV")
                    }
                } else if tag != 1 && tag != 3 {
                    // 1 = PCM, 3 = IEEE float. Everything else (ADPCM, ALAW,
                    // MPEG, …) is rejected: not a quantised u8-dB tile source.
                    throw LoadError.nonPCM(formatTag: tag, details: "not uncompressed PCM")
                }
                header = Header(formatTag: tag, channels: channels, sampleRate: sampleRate, bitsPerSample: bits)
                break
            }
            offset = body + size + (size % 2)   // chunks are word-aligned
        }
        guard let header else { throw LoadError.missingFmt }
        return header
    }

    /// A short synthesized demo tape (≈8 s, A3/E4/C#4-ish blend, soft tremolo)
    /// so the app demos itself when launched without a file argument.
    static func makeDemoTonePCM() -> (pcm: [Float], sampleRate: Int) {
        let sr = 44100
        let seconds = 8
        let n = sr * seconds
        var pcm = [Float](repeating: 0, count: n * 2)
        for i in 0..<n {
            let t = Double(i) / Double(sr)
            let env = 0.55 + 0.45 * sin(2.0 * .pi * 0.4 * t)       // slow tremolo
            let f = 440.0 * (1.0 + 0.02 * sin(2.0 * .pi * 1.3 * t)) // gentle wow
            let tone1 = sin(2.0 * .pi * f * t) * 0.55
            let tone2 = sin(2.0 * .pi * f * 2.0 * t) * 0.28
            let tone3 = sin(2.0 * .pi * f * 1.5 * t) * 0.17
            let l = Float(0.30 * env * (tone1 + tone2))
            let r = Float(0.30 * env * (tone1 + tone3))
            pcm[2 * i] = l
            pcm[2 * i + 1] = r
        }
        return (pcm, sr)
    }
}

// MARK: - Little-endian readers

extension Data {
    func getUInt16LE(at offset: Int) -> UInt16 {
        UInt16(self[offset]) | (UInt16(self[offset + 1]) << 8)
    }
    func getUInt32LE(at offset: Int) -> UInt32 {
        UInt32(self[offset])
            | (UInt32(self[offset + 1]) << 8)
            | (UInt32(self[offset + 2]) << 16)
            | (UInt32(self[offset + 3]) << 24)
    }
}

// MARK: - WAV writer (fixtures for --selftest and demos)

/// Minimal RIFF writer producing PCM16 or Float32 WAVs. Only for tests/demos.
enum WAVWriter {
    /// Write PCM16 (or Float32 for `float: true`) WAV with `channels` tracks,
    /// `interleaved` samples already in [-1, 1].
    static func write(url: URL,
                      channels: Int,
                      sampleRate: Int,
                      interleavedSamples: [Float],
                      float: Bool = false) throws {
        var data = Data()
        data.append(contentsOf: Array("RIFF".utf8))
        let bytesPerSample = float ? 4 : 2
        let blockAlign = channels * bytesPerSample
        let byteRate = sampleRate * blockAlign
        let dataSize = interleavedSamples.count * bytesPerSample
        let riffSize = 4 + (8 + 16) + (8 + dataSize)   // WAVE + fmt + data

        data.appendLittleEndian(UInt32(riffSize))
        data.append(contentsOf: Array("WAVE".utf8))
        data.append(contentsOf: Array("fmt ".utf8))
        data.appendLittleEndian(UInt32(16))
        data.appendLittleEndian(UInt16(float ? 3 : 1)) // IEEE float / PCM
        data.appendLittleEndian(UInt16(channels))
        data.appendLittleEndian(UInt32(sampleRate))
        data.appendLittleEndian(UInt32(byteRate))
        data.appendLittleEndian(UInt16(blockAlign))
        data.appendLittleEndian(UInt16(8 * bytesPerSample))
        data.append(contentsOf: Array("data".utf8))
        data.appendLittleEndian(UInt32(dataSize))

        for sample in interleavedSamples {
            let clamped = min(1.0, max(-1.0, sample))
            if float {
                data.appendLittleEndian(Float32(clamped))
            } else {
                let v = Int16((clamped * 32767.0).rounded())
                data.appendLittleEndian(v)
            }
        }
        try data.write(to: url)
    }
}

extension Data {
    mutating func appendLittleEndian(_ value: UInt16) {
        append(UInt8(value & 0xFF))
        append(UInt8((value >> 8) & 0xFF))
    }
    mutating func appendLittleEndian(_ value: UInt32) {
        append(UInt8(value & 0xFF))
        append(UInt8((value >> 8) & 0xFF))
        append(UInt8((value >> 16) & 0xFF))
        append(UInt8((value >> 24) & 0xFF))
    }
    mutating func appendLittleEndian(_ value: Int16) {
        appendLittleEndian(UInt16(bitPattern: value))
    }
    mutating func appendLittleEndian(_ value: Float32) {
        appendLittleEndian(value.bitPattern)
    }
}