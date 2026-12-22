//! Shared constants, fixture paths and Python-parity helpers for the
//! JSONL authoring path.

use std::path::{Path, PathBuf};

use json::Value;

use crate::fold::py_repr;
use crate::jsonutil::{as_array, get, py_str};

/// picauthor's `FORMAT_VERSION` — the master dict's declared format.
pub const FORMAT_VERSION: i64 = 2;
/// picauthor's `DEFAULT_ROLES`, in wire order.
pub const DEFAULT_ROLES: [&str; 2] = ["PRODUCER", "WRITER"];

/// The fixture set's encoder descriptor (CATALOG.md §7.6, §14.6): MP3 at
/// 44100 Hz bare, stereo unless the pressing states Mono.
pub const AUDIO_CODEC_VALUES: [&str; 2] = ["MP3", "NONE"];
pub const FIXTURE_AUDIO_CODEC: &str = "MP3";
pub const FIXTURE_AUDIO_SAMPLE_RATE: i64 = 44100;
pub const FIXTURE_AUDIO_CHANNELS: i64 = 2;
pub const FIXTURE_PCM_BYTES_PER_SAMPLE: i64 = 2;

/// Tracklist entries that are not audio and are never seeded.
pub const NON_AUDIO_POSITIONS: [&str; 5] = ["data", "video", "cd-rom", "rom", "multimedia"];

/// `pica/fixtures` — the crate lives at `pica/tools/rust`.
pub fn pica_root() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR")).join("..").join("..")
}

pub fn seed_dir() -> PathBuf {
    pica_root().join("fixtures").join("discogs")
}

pub fn default_fixture() -> PathBuf {
    seed_dir().join("kind-of-blue.json")
}

pub(crate) fn sha256_hex(bytes: &[u8]) -> String {
    let digest = sha256::digest(bytes);
    digest.iter().map(|b| format!("{b:02x}")).collect()
}

/// Python `%r` of a JSON value (for refusal text parity).
pub fn repr_value(value: &Value) -> String {
    match value {
        Value::Null => "None".to_string(),
        Value::String(s) => py_repr(s),
        Value::Number(n) => n.as_str().to_string(),
        Value::Bool(b) => {
            if *b {
                "True".to_string()
            } else {
                "False".to_string()
            }
        }
        other => py_str(other),
    }
}

pub(crate) fn arr<'a>(obj: &'a Value, key: &str) -> &'a [Value] {
    as_array(get(obj, key))
}

/// `str(obj.get(key, ""))` with absent/null as the empty string.
pub(crate) fn text_or_empty(obj: &Value, key: &str) -> String {
    match get(obj, key) {
        None | Some(Value::Null) => String::new(),
        Some(v) => py_str(v),
    }
}

pub(crate) fn truthy_value(value: Option<&Value>) -> bool {
    crate::jsonutil::truthy(value)
}
