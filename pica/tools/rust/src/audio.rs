//! The AUDIO frame descriptor (`CATALOG.md` §7.6, §14).
//!
//! Port of the retired `picapack.audio_descriptor` / `audio_payload` /
//! `audio_asset_key`: codec u16 LE (0 NONE, 1..7 codecs), channels u8,
//! bits_per_sample u8 (8|16|24|32), sample_rate u32 (bare Hz), asset u32 =
//! 12 payload bytes.

use json::Value;

use crate::cover::{pack_error, PackError};
use crate::fold::py_repr;
use crate::jsonutil::{get, py_int, py_str};

pub const AUDIO_CODEC_NONE: u16 = 0;
pub const AUDIO_CODEC_MP3: u16 = 1;
pub const AUDIO_CODEC_WAV: u16 = 2;
pub const AUDIO_CODEC_FLAC: u16 = 3;
pub const AUDIO_CODEC_AAC: u16 = 4;
pub const AUDIO_CODEC_OPUS: u16 = 5;
pub const AUDIO_CODEC_VORBIS: u16 = 6;
pub const AUDIO_CODEC_ALAC: u16 = 7;

/// Every accepted `audio_codec` name, in enum order.
pub const AUDIO_CODECS: [(&str, u16); 8] = [
    ("NONE", AUDIO_CODEC_NONE),
    ("MP3", AUDIO_CODEC_MP3),
    ("WAV", AUDIO_CODEC_WAV),
    ("FLAC", AUDIO_CODEC_FLAC),
    ("AAC", AUDIO_CODEC_AAC),
    ("OPUS", AUDIO_CODEC_OPUS),
    ("VORBIS", AUDIO_CODEC_VORBIS),
    ("ALAC", AUDIO_CODEC_ALAC),
];

/// `(codec, NAME)` for report text.
pub const AUDIO_CODEC_NAMES: [(u16, &str); 8] = [
    (AUDIO_CODEC_NONE, "NONE"),
    (AUDIO_CODEC_MP3, "MP3"),
    (AUDIO_CODEC_WAV, "WAV"),
    (AUDIO_CODEC_FLAC, "FLAC"),
    (AUDIO_CODEC_AAC, "AAC"),
    (AUDIO_CODEC_OPUS, "OPUS"),
    (AUDIO_CODEC_VORBIS, "VORBIS"),
    (AUDIO_CODEC_ALAC, "ALAC"),
];

/// AUDIO payload length on the wire.
pub const AUDIO_PAYLOAD_LEN: u16 = 12;
/// AUDIO frame length including the 4-byte frame header.
pub const AUDIO_FRAME_LEN: u16 = 4 + AUDIO_PAYLOAD_LEN;

/// The fixture set's encoder configuration, which is also the device's:
/// 44.1 kHz stereo MP3. These are DEFAULTS, not literals baked into the wire.
pub const AUDIO_DEFAULT_SAMPLE_RATE: u32 = 44100;
pub const AUDIO_DEFAULT_CHANNELS: u8 = 2;

/// Legal bits_per_sample per codec (`CATALOG.md` §7.6).
pub fn legal_bits(codec: u16) -> &'static [u8] {
    match codec {
        AUDIO_CODEC_MP3 => &[16],
        AUDIO_CODEC_WAV => &[8, 16, 24, 32],
        AUDIO_CODEC_FLAC => &[8, 16, 24],
        AUDIO_CODEC_AAC => &[16],
        AUDIO_CODEC_OPUS => &[16],
        AUDIO_CODEC_VORBIS => &[16],
        AUDIO_CODEC_ALAC => &[16, 24, 32],
        _ => &[],
    }
}

/// `audio/<sha256>.<ext>` (vorbis `.ogg`, alac `.m4a`).
pub fn audio_asset_key(codec: u16, sha256: &str) -> Result<String, PackError> {
    let ext = match codec {
        AUDIO_CODEC_MP3 => "mp3",
        AUDIO_CODEC_WAV => "wav",
        AUDIO_CODEC_FLAC => "flac",
        AUDIO_CODEC_AAC => "aac",
        AUDIO_CODEC_OPUS => "opus",
        AUDIO_CODEC_VORBIS => "ogg",
        AUDIO_CODEC_ALAC => "m4a",
        other => return pack_error(format!("codec {other} has no audio asset extension")),
    };
    Ok(format!("audio/{sha256}.{ext}"))
}

/// One track's AUDIO descriptor, in wire order.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct AudioDescriptor {
    pub codec: u16,
    pub channels: u8,
    pub bits: u8,
    pub rate: u32,
    pub asset: u32,
    /// True only when nothing came from the documented defaults.
    pub declared: bool,
}

/// `(codec, channels, bits, sample_rate, asset, declared)` for one track.
///
/// The packer does not sniff or transcode audio bytes: the master's declared
/// codec is the input. Values come from the track where it declares them
/// (`audio_codec`, `audio_sample_rate`, `audio_channels`,
/// `audio_bits_per_sample`); where it does not, the fixture-set encoder's
/// defaults apply for MP3 (44.1 kHz stereo, 16-bit output).
pub fn audio_descriptor(track: &Value) -> Result<AudioDescriptor, PackError> {
    let tid = get(track, "id").and_then(py_int).unwrap_or(0);
    let raw = get(track, "audio_codec");
    let raw_present = !matches!(raw, None | Some(Value::Null));
    let name = if raw_present {
        py_str(raw.unwrap()).to_ascii_uppercase()
    } else {
        "MP3".to_string()
    };
    let Some((_, codec)) = AUDIO_CODECS.iter().find(|(n, _)| *n == name) else {
        let mut supported: Vec<&str> = AUDIO_CODECS.iter().map(|(n, _)| *n).collect();
        supported.sort();
        let raw_text = match raw {
            Some(Value::String(s)) => py_repr(s),
            Some(other) => py_str(other),
            None => "None".to_string(),
        };
        return pack_error(format!(
            "unknown audio codec {raw_text} on track {tid}: supported codecs are {}",
            supported.join(", ")
        ));
    };
    let codec = *codec;
    let asset = match get(track, "audio") {
        Some(v) if crate::jsonutil::truthy(Some(v)) => py_int(v).unwrap_or(0),
        _ => 0,
    };
    if asset < 0 || asset > 0xFFFF_FFFF {
        return pack_error(format!("audio asset id {asset} on track {tid} is not a u32"));
    }
    let declared = raw_present;
    if codec == AUDIO_CODEC_NONE {
        let rate = match get(track, "audio_sample_rate") {
            Some(v) if crate::jsonutil::truthy(Some(v)) => py_int(v).unwrap_or(0),
            _ => 0,
        };
        let channels = match get(track, "audio_channels") {
            Some(v) if crate::jsonutil::truthy(Some(v)) => py_int(v).unwrap_or(0),
            _ => 0,
        };
        let bits = match get(track, "audio_bits_per_sample") {
            Some(v) if crate::jsonutil::truthy(Some(v)) => py_int(v).unwrap_or(0),
            _ => 0,
        };
        if rate != 0 || channels != 0 || bits != 0 || asset != 0 {
            return pack_error(format!(
                "track {tid} declares audio codec NONE but carries rate={rate} \
                 channels={channels} bits={bits} asset={asset}; NONE states no audio \
                 metadata at all"
            ));
        }
        return Ok(AudioDescriptor {
            codec,
            channels: 0,
            bits: 0,
            rate: 0,
            asset: 0,
            declared,
        });
    }
    let rate_value = match get(track, "audio_sample_rate") {
        None => Some(AUDIO_DEFAULT_SAMPLE_RATE as i64),
        Some(v) if matches!(v, Value::Null) => Some(AUDIO_DEFAULT_SAMPLE_RATE as i64),
        Some(v) => py_int(v),
    };
    let channels_value = match get(track, "audio_channels") {
        None => Some(AUDIO_DEFAULT_CHANNELS as i64),
        Some(v) if matches!(v, Value::Null) => Some(AUDIO_DEFAULT_CHANNELS as i64),
        Some(v) => py_int(v),
    };
    let rate = rate_value.unwrap_or(0);
    let channels = channels_value.unwrap_or(0);
    let declared = declared
        && !matches!(get(track, "audio_sample_rate"), None | Some(Value::Null))
        && !matches!(get(track, "audio_channels"), None | Some(Value::Null));
    if rate <= 0 || rate > 0xFFFF_FFFF {
        return pack_error(format!(
            "audio sample rate {rate} on track {tid} is not a bare Hz count"
        ));
    }
    if channels != 1 && channels != 2 {
        return pack_error(format!(
            "audio channels {channels} on track {tid} is neither 1 (mono) nor 2 (stereo)"
        ));
    }
    let legal = legal_bits(codec);
    let raw_bits = get(track, "audio_bits_per_sample");
    let bits = match raw_bits {
        None | Some(Value::Null) => {
            if codec != AUDIO_CODEC_MP3 {
                let list: Vec<String> = legal.iter().map(|b| b.to_string()).collect();
                return pack_error(format!(
                    "audio codec {name} on track {tid} requires audio_bits_per_sample \
                     (one of {})",
                    list.join("/")
                ));
            }
            16u8 // MP3 output is 16-bit
        }
        Some(v) => {
            let bits = py_int(v).unwrap_or(0);
            if bits < 0 || bits > 255 || !legal.iter().any(|b| *b as i64 == bits) {
                let list: Vec<String> = legal.iter().map(|b| b.to_string()).collect();
                return pack_error(format!(
                    "audio bits_per_sample {bits} on track {tid} is illegal for {name} \
                     (want one of {})",
                    list.join("/")
                ));
            }
            bits as u8
        }
    };
    if asset == 0 {
        return pack_error(format!(
            "audio codec {name} on track {tid} requires a non-zero asset id: \
             AUDIO requires asset != 0 for codecs 1..7"
        ));
    }
    Ok(AudioDescriptor {
        codec,
        channels: channels as u8,
        bits,
        rate: rate as u32,
        asset: asset as u32,
        declared,
    })
}

/// The 12-byte AUDIO payload in wire order (`CATALOG.md` §7.6).
pub fn audio_payload(d: &AudioDescriptor) -> [u8; AUDIO_PAYLOAD_LEN as usize] {
    let mut out = [0u8; AUDIO_PAYLOAD_LEN as usize];
    out[0..2].copy_from_slice(&d.codec.to_le_bytes());
    out[2] = d.channels;
    out[3] = d.bits;
    out[4..8].copy_from_slice(&d.rate.to_le_bytes());
    out[8..12].copy_from_slice(&d.asset.to_le_bytes());
    out
}
