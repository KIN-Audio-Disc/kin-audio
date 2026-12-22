//! Shared constants, fixture paths and output-formatting helpers for the
//! audio fixture workflow (used by `selection`, `prune`, `attach`, `tools`).

use std::path::PathBuf;

use json::Value;

use crate::author::pica_root;
use crate::jsonutil::{get, py_str};

/// The catalog's declared decoder configuration (CATALOG.md §7.6).
pub const CODEC: &str = "MP3";
pub const SAMPLE_RATE: i64 = 44100;
pub const CHANNELS: i64 = 2;
pub const BITRATE: &str = "128k";
/// The owned encoder's constant bitrate in kbps (the numeric `BITRATE`).
pub const BITRATE_KBPS: u32 = 128;
/// Encoder priming samples before input sample 0 (`mp3` crate contract): the
/// encoded MP3 decodes `ENCODER_DELAY_SAMPLES` frames ahead of the source.
pub const ENCODER_DELAY_SAMPLES: usize = mp3::ENCODER_DELAY_SAMPLES;

/// Provenance `note` text (frozen: the committed `provenance.json` carries it).
pub const PROVENANCE_NOTE: &str =
    "DEVELOPMENT fixture audio. Rights are not cleared for shipping; see tools/picauthor/audio_fetch.py";

/// Release-platitude words removed from title tokens.
pub const NOISE: [&str; 16] = [
    "official",
    "video",
    "videos",
    "audio",
    "music",
    "lyric",
    "lyrics",
    "hd",
    "hq",
    "remaster",
    "remastered",
    "version",
    "album",
    "full",
    "song",
    "the",
];

pub fn audio_dir() -> PathBuf {
    pica_root().join("fixtures").join("audio")
}

pub fn selection_path() -> PathBuf {
    audio_dir().join("selection.json")
}

pub fn fixture_dir() -> PathBuf {
    pica_root().join("fixtures").join("discogs")
}

pub(crate) fn chars_take(text: &str, n: usize) -> String {
    text.chars().take(n).collect()
}

pub(crate) fn pad_right(text: &str, width: usize) -> String {
    let len = text.chars().count();
    if len >= width {
        text.to_string()
    } else {
        format!("{text}{}", " ".repeat(width - len))
    }
}

pub(crate) fn first_line(text: &str) -> &str {
    text.lines().next().unwrap_or("")
}

pub(crate) fn tail_chars(text: &str, n: usize) -> String {
    let chars: Vec<char> = text.chars().collect();
    let start = chars.len().saturating_sub(n);
    chars[start..].iter().collect()
}

pub(crate) fn text_or_empty(obj: &Value, key: &str) -> String {
    match get(obj, key) {
        None | Some(Value::Null) => String::new(),
        Some(v) => py_str(v),
    }
}
