//! `kin-release-song/1` (and sibling `kin-playlist/1` / `kin-work-rights/1`)
//! validator.
//!
//! Port of the retired `catalog/src/validate.py` with the same keyword subset,
//! dispatch order, named refusals and document invariants. The schema is
//! walked completely before an instance is read: a keyword outside the
//! supported subset is always an `UnsupportedKeywordError`, never a silently
//! ignored constraint. No clock, RNG, network or filesystem access.

use crate::regex;
use crate::value::{compact_sorted, fmt_value, json_eq, number_cmp, py_ne_zero, py_str, py_truthy, J};

pub const ASCII_FOLD_PATTERN: &str = "^[ -~]+$";

pub const JSON_TYPES: &[&str] = &[
    "null", "boolean", "object", "array", "number", "integer", "string",
];

/// The complete supported keyword set (Python `_KEYWORD_RULES` keys).
pub const SUPPORTED_KEYWORDS: &[&str] = &[
    "$schema",
    "$id",
    "title",
    "description",
    "type",
    "required",
    "properties",
    "additionalProperties",
    "enum",
    "const",
    "pattern",
    "minimum",
    "maximum",
    "minLength",
    "maxLength",
    "items",
    "minItems",
    "maxItems",
    "uniqueItems",
];

/// Instance-validator dispatch order (Python `_KEYWORD_ORDER`).
pub const KEYWORD_ORDER: &[&str] = &[
    "type",
    "required",
    "properties",
    "additionalProperties",
    "const",
    "enum",
    "pattern",
    "minimum",
    "maximum",
    "minLength",
    "maxLength",
    "minItems",
    "maxItems",
    "items",
    "uniqueItems",
];

pub const DOCUMENT_CHECKS: &[&str] = &["kin-release-song/1", "kin-playlist/1", "kin-work-rights/1"];

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct UnsupportedKeywordError {
    pub keyword: String,
    pub path: String,
    pub detail: String,
}

impl UnsupportedKeywordError {
    fn new(keyword: &str, path: &str, detail: &str) -> Self {
        Self {
            keyword: keyword.to_string(),
            path: path.to_string(),
            detail: detail.to_string(),
        }
    }
}

impl std::fmt::Display for UnsupportedKeywordError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(
            f,
            "UNSUPPORTED_KEYWORD {}: {} — {}",
            self.path, self.keyword, self.detail
        )
    }
}

impl std::error::Error for UnsupportedKeywordError {}

fn child_index(path: &str, index: usize) -> String {
    format!("{path}[{index}]")
}

fn child_key(path: &str, key: &str) -> String {
    if regex::is_identifier(key) {
        format!("{path}.{key}")
    } else {
        format!("{path}[{}]", compact_sorted(&J::String(key.to_string())))
    }
}

/// Python `_fmt`: compact, sorted, ensure_ascii=False JSON.
fn fmt(value: &J) -> String {
    fmt_value(value)
}

fn fold_code(schema: &J, default: &'static str) -> &'static str {
    if schema.get("pattern").and_then(J::as_str) == Some(ASCII_FOLD_PATTERN) {
        "BAD_FOLD"
    } else {
        default
    }
}

// ── Schema scan ──────────────────────────────────────────────────────────

fn scan_schema(schema: &J, path: &str) -> Result<(), UnsupportedKeywordError> {
    match schema {
        J::Array(items) => {
            for (index, item) in items.iter().enumerate() {
                scan_schema(item, &child_index(path, index))?;
            }
            Ok(())
        }
        J::Object(entries) => {
            for (key, value) in entries {
                let keyword_path = child_key(path, key);
                scan_keyword(key, value, &keyword_path)?;
            }
            Ok(())
        }
        _ => Ok(()),
    }
}

fn scan_keyword(keyword: &str, value: &J, path: &str) -> Result<(), UnsupportedKeywordError> {
    match keyword {
        "$schema" | "$id" | "title" | "description" | "required" | "enum" | "const"
        | "pattern" | "minimum" | "maximum" | "minLength" | "maxLength" | "minItems"
        | "maxItems" | "uniqueItems" => Ok(()),
        "type" => {
            let mut names: Vec<&J> = Vec::new();
            match value {
                J::String(_) => names.push(value),
                J::Array(items) => names.extend(items.iter()),
                _ => {}
            }
            for name in names {
                let text = py_str(name);
                if !JSON_TYPES.contains(&text.as_str()) {
                    return Err(UnsupportedKeywordError::new(
                        keyword,
                        path,
                        &format!("type '{text}' is not supported"),
                    ));
                }
            }
            Ok(())
        }
        "properties" => {
            if let J::Object(entries) = value {
                for (name, subschema) in entries {
                    scan_schema(subschema, &child_key(path, name))?;
                }
            }
            Ok(())
        }
        "additionalProperties" => {
            if value.is_object() {
                return Err(UnsupportedKeywordError::new(
                    keyword,
                    path,
                    "schema-valued additionalProperties is not supported",
                ));
            }
            Ok(())
        }
        "items" => {
            if value.is_array() {
                return Err(UnsupportedKeywordError::new(
                    keyword,
                    path,
                    "tuple-form items is not supported",
                ));
            }
            scan_schema(value, path)
        }
        _ => Err(UnsupportedKeywordError::new(
            keyword,
            path,
            "keyword is outside the supported JSON Schema subset",
        )),
    }
}

// ── Instance validation ──────────────────────────────────────────────────

fn matches_type(value: &J, name: &str) -> bool {
    let actual = value.json_type();
    actual == name || (name == "number" && actual == "integer")
}

fn validate_keyword(
    keyword: &str,
    schema: &J,
    instance: &J,
    path: &str,
    out: &mut Vec<String>,
) -> bool {
    match keyword {
        "$schema" | "$id" | "title" | "description" => true,
        "type" => {
            if let Some(declared) = schema.get("type") {
                let names: Vec<String> = match declared {
                    J::String(text) => vec![text.clone()],
                    J::Array(items) => items.iter().map(py_str).collect(),
                    _ => Vec::new(),
                };
                if !names.iter().any(|name| matches_type(instance, name)) {
                    out.push(format!(
                        "TYPE {path}: expected {}, got {}",
                        names.join("|"),
                        instance.json_type()
                    ));
                    return false;
                }
            }
            true
        }
        "required" => {
            if let (Some(required), true) = (schema.get("required"), instance.is_object()) {
                if let J::Array(keys) = required {
                    for key_value in keys {
                        if let Some(key) = key_value.as_str() {
                            if !instance.has(key) {
                                let code = if path == "$" && key == "schema" {
                                    "MISSING_SCHEMA"
                                } else {
                                    "REQUIRED"
                                };
                                out.push(format!(
                                    "{code} {path}: missing required property '{key}'"
                                ));
                            }
                        }
                    }
                }
            }
            true
        }
        "properties" => {
            if let (Some(J::Object(properties)), true) = (schema.get("properties"), instance.is_object())
            {
                for (key, subschema) in properties {
                    if let Some(value) = instance.get(key) {
                        validate_node(subschema, value, &child_key(path, key), out);
                    }
                }
            }
            true
        }
        "additionalProperties" => {
            if schema.get("additionalProperties") == Some(&J::Bool(false)) && instance.is_object()
            {
                let declared: &[(String, J)] = schema
                    .get("properties")
                    .and_then(J::as_object)
                    .unwrap_or(&[]);
                if let Some(entries) = instance.as_object() {
                    for (key, _) in entries {
                        if !declared.iter().any(|(name, _)| name == key) {
                            out.push(format!(
                                "ADDITIONAL_PROPERTY {}: property '{key}' is not declared",
                                child_key(path, key)
                            ));
                        }
                    }
                }
            }
            true
        }
        "const" => {
            if let Some(expected) = schema.get("const") {
                if !json_eq(instance, expected) {
                    out.push(format!(
                        "CONST {path}: expected {}, got {}",
                        fmt(expected),
                        fmt(instance)
                    ));
                }
            }
            true
        }
        "enum" => {
            if let Some(options) = schema.get("enum") {
                if let J::Array(items) = options {
                    if !items.iter().any(|option| json_eq(instance, option)) {
                        out.push(format!(
                            "ENUM {path}: {} is not in {}",
                            fmt(instance),
                            fmt(options)
                        ));
                    }
                }
            }
            true
        }
        "pattern" => {
            if let (Some(pattern), Some(text)) =
                (schema.get("pattern").and_then(J::as_str), instance.as_str())
            {
                if !regex::search(pattern, text) {
                    let code = fold_code(schema, "PATTERN");
                    out.push(format!(
                        "{code} {path}: {} does not match {}",
                        fmt(instance),
                        fmt(&J::String(pattern.to_string()))
                    ));
                }
            }
            true
        }
        "minimum" => {
            if let (true, Some(minimum)) = (instance.is_number(), schema.get("minimum")) {
                if number_cmp(instance, minimum) == Some(std::cmp::Ordering::Less) {
                    out.push(format!(
                        "MINIMUM {path}: {} is below {}",
                        fmt(instance),
                        fmt(minimum)
                    ));
                }
            }
            true
        }
        "maximum" => {
            if let (true, Some(maximum)) = (instance.is_number(), schema.get("maximum")) {
                if number_cmp(instance, maximum) == Some(std::cmp::Ordering::Greater) {
                    out.push(format!(
                        "MAXIMUM {path}: {} is above {}",
                        fmt(instance),
                        fmt(maximum)
                    ));
                }
            }
            true
        }
        "minLength" => {
            if let (Some(text), Some(minimum)) = (instance.as_str(), schema.get("minLength")) {
                let len = text.chars().count();
                if number_cmp(&J::Number(len.to_string()), minimum)
                    == Some(std::cmp::Ordering::Less)
                {
                    let code = fold_code(schema, "MIN_LENGTH");
                    out.push(format!(
                        "{code} {path}: length {len} is below {}",
                        py_str(minimum)
                    ));
                }
            }
            true
        }
        "maxLength" => {
            if let (Some(text), Some(maximum)) = (instance.as_str(), schema.get("maxLength")) {
                let len = text.chars().count();
                if number_cmp(&J::Number(len.to_string()), maximum)
                    == Some(std::cmp::Ordering::Greater)
                {
                    out.push(format!(
                        "MAX_LENGTH {path}: length {len} is above {}",
                        py_str(maximum)
                    ));
                }
            }
            true
        }
        "minItems" => {
            if let (Some(items), Some(minimum)) = (instance.as_array(), schema.get("minItems")) {
                let len = items.len();
                if number_cmp(&J::Number(len.to_string()), minimum)
                    == Some(std::cmp::Ordering::Less)
                {
                    out.push(format!(
                        "MIN_ITEMS {path}: {len} items is below {}",
                        py_str(minimum)
                    ));
                }
            }
            true
        }
        "maxItems" => {
            if let (Some(items), Some(maximum)) = (instance.as_array(), schema.get("maxItems")) {
                let len = items.len();
                if number_cmp(&J::Number(len.to_string()), maximum)
                    == Some(std::cmp::Ordering::Greater)
                {
                    out.push(format!(
                        "MAX_ITEMS {path}: {len} items is above {}",
                        py_str(maximum)
                    ));
                }
            }
            true
        }
        "items" => {
            if let (Some(items), Some(item_schema)) = (instance.as_array(), schema.get("items")) {
                for (index, item) in items.iter().enumerate() {
                    validate_node(item_schema, item, &child_index(path, index), out);
                }
            }
            true
        }
        "uniqueItems" => {
            if schema.get("uniqueItems") == Some(&J::Bool(true)) {
                if let Some(items) = instance.as_array() {
                    let mut seen: Vec<String> = Vec::new();
                    for (index, item) in items.iter().enumerate() {
                        let encoded = fmt(item);
                        if seen.contains(&encoded) {
                            out.push(format!(
                                "UNIQUE_ITEMS {}: duplicate item {encoded}",
                                child_index(path, index)
                            ));
                        } else {
                            seen.push(encoded);
                        }
                    }
                }
            }
            true
        }
        _ => false,
    }
}

fn validate_node(schema: &J, instance: &J, path: &str, out: &mut Vec<String>) {
    if !schema.is_object() {
        return;
    }
    for keyword in KEYWORD_ORDER {
        if schema.has(keyword) && !validate_keyword(keyword, schema, instance, path, out) {
            return;
        }
    }
}

// ── Document invariants ──────────────────────────────────────────────────

const AUDIO_BITS_MP3: &[i128] = &[16];
const AUDIO_BITS_WAV: &[i128] = &[8, 16, 24, 32];
const AUDIO_BITS_FLAC: &[i128] = &[8, 16, 24];
const AUDIO_BITS_AAC: &[i128] = &[16];
const AUDIO_BITS_OPUS: &[i128] = &[16];
const AUDIO_BITS_VORBIS: &[i128] = &[16];
const AUDIO_BITS_ALAC: &[i128] = &[16, 24, 32];

fn audio_ext(codec: &str) -> Option<&'static str> {
    match codec {
        "MP3" => Some("mp3"),
        "WAV" => Some("wav"),
        "FLAC" => Some("flac"),
        "AAC" => Some("aac"),
        "OPUS" => Some("opus"),
        "VORBIS" => Some("ogg"),
        "ALAC" => Some("m4a"),
        _ => None,
    }
}

fn audio_bits(codec: &str) -> Option<&'static [i128]> {
    match codec {
        "MP3" => Some(AUDIO_BITS_MP3),
        "WAV" => Some(AUDIO_BITS_WAV),
        "FLAC" => Some(AUDIO_BITS_FLAC),
        "AAC" => Some(AUDIO_BITS_AAC),
        "OPUS" => Some(AUDIO_BITS_OPUS),
        "VORBIS" => Some(AUDIO_BITS_VORBIS),
        "ALAC" => Some(AUDIO_BITS_ALAC),
        _ => None,
    }
}

fn get_or_null(value: &J, key: &str) -> J {
    value.get(key).cloned().unwrap_or(J::Null)
}

fn pair_contains(list: &[(J, J)], a: &J, b: &J) -> bool {
    list.iter().any(|(x, y)| json_eq(x, a) && json_eq(y, b))
}

fn pair_add(list: &mut Vec<(J, J)>, a: &J, b: &J) {
    if !pair_contains(list, a, b) {
        list.push((a.clone(), b.clone()));
    }
}

fn hex8(text: &str) -> Option<u32> {
    let mut first = String::new();
    for ch in text.chars().take(8) {
        first.push(ch);
    }
    u32::from_str_radix(&first, 16).ok()
}

fn check_release_song(doc: &J) -> Vec<String> {
    let mut out = Vec::new();
    let release = match doc.get("release") {
        Some(value) if value.is_object() => value,
        _ => return out,
    };
    let songs = match doc.get("songs") {
        Some(value) => match value.as_array() {
            Some(items) => items,
            None => return out,
        },
        None => return out,
    };

    let release_id = get_or_null(release, "release_id");
    let mut seen_keys: Vec<(J, J)> = Vec::new();
    for (index, song) in songs.iter().enumerate() {
        if !song.is_object() {
            continue;
        }
        let base = child_index("$.songs", index);
        let key_release = get_or_null(song, "release_id");
        let key_track = get_or_null(song, "track_no");
        if pair_contains(&seen_keys, &key_release, &key_track) {
            out.push(format!(
                "DUPLICATE_TRACK_KEY {base}: ({}, {}) appears more than once",
                py_str(&key_release),
                py_str(&key_track)
            ));
        }
        pair_add(&mut seen_keys, &key_release, &key_track);

        if !json_eq(&key_release, &release_id) {
            out.push(format!(
                "RELEASE_ID_MISMATCH {base}.release_id: {} != release.release_id {}",
                fmt(&key_release),
                fmt(&release_id)
            ));
        }

        let audio = match song.get("audio") {
            Some(value) if value.is_object() => value,
            _ => continue,
        };
        let codec = audio.get("codec").and_then(J::as_str);
        let ext = codec.and_then(audio_ext);
        if let Some(sha256) = audio.get("sha256").and_then(J::as_str) {
            if let Some(expected_asset) = hex8(sha256) {
                let expected_value = J::Number(expected_asset.to_string());
                let actual_asset = get_or_null(audio, "asset_id");
                if !json_eq(&actual_asset, &expected_value) {
                    out.push(format!(
                        "AUDIO_ASSET_ID_MISMATCH {base}.audio.asset_id: {} != first four digest bytes {expected_asset}",
                        fmt(&actual_asset)
                    ));
                }
                if let Some(ext) = ext {
                    let expected_key = format!("audio/{sha256}.{ext}");
                    let actual_key = get_or_null(audio, "key");
                    if !json_eq(&actual_key, &J::String(expected_key.clone())) {
                        out.push(format!(
                            "AUDIO_KEY_MISMATCH {base}.audio.key: {} != {}",
                            fmt(&actual_key),
                            fmt(&J::String(expected_key))
                        ));
                    }
                }
            }
        }

        if codec == Some("NONE") {
            let mut bad: Vec<&str> = Vec::new();
            if py_ne_zero(&get_or_null(audio, "channels")) {
                bad.push("channels");
            }
            if py_ne_zero(&get_or_null(audio, "sample_rate_hz")) {
                bad.push("sample_rate_hz");
            }
            if py_ne_zero(&get_or_null(audio, "asset_id")) {
                bad.push("asset_id");
            }
            for name in ["sha256", "key", "bytes", "bits_per_sample"] {
                if audio.has(name) {
                    bad.push(name);
                }
            }
            if !bad.is_empty() {
                out.push(format!(
                    "NONE_WITH_PARAMETERS {base}.audio: codec NONE forbids {}",
                    bad.join(", ")
                ));
            }
        } else if let Some(codec_name) = codec {
            if let Some(legal_bits) = audio_bits(codec_name) {
                let missing_code = if codec_name == "MP3" {
                    "MP3_MISSING_PARAMETERS"
                } else {
                    "AUDIO_MISSING_PARAMETERS"
                };
                let channels = get_or_null(audio, "channels");
                let channels_ok = channels.is_integer()
                    && channels
                        .as_i128()
                        .map(|value| (1..=2).contains(&value))
                        .unwrap_or(false);
                if !channels_ok {
                    out.push(format!(
                        "{missing_code} {base}.audio.channels: {codec_name} requires 1 or 2 channels"
                    ));
                }
                let rate = get_or_null(audio, "sample_rate_hz");
                let rate_ok = rate.is_number()
                    && rate.as_f64().map(|value| value > 0.0).unwrap_or(false);
                if !rate_ok {
                    out.push(format!(
                        "{missing_code} {base}.audio.sample_rate_hz: {codec_name} requires a rate above 0"
                    ));
                }
                let bits = audio.get("bits_per_sample");
                match bits {
                    None | Some(J::Null) => {
                        if codec_name != "MP3" {
                            out.push(format!(
                                "AUDIO_MISSING_PARAMETERS {base}.audio.bits_per_sample: {codec_name} requires bits_per_sample"
                            ));
                        }
                    }
                    Some(bits_value) => {
                        let legal = bits_value.is_integer()
                            && bits_value
                                .as_i128()
                                .map(|value| legal_bits.contains(&value))
                                .unwrap_or(false);
                        if !legal {
                            let depths = legal_bits
                                .iter()
                                .map(|value| value.to_string())
                                .collect::<Vec<_>>()
                                .join("/");
                            out.push(format!(
                                "AUDIO_BITS_ILLEGAL {base}.audio.bits_per_sample: {codec_name} legal bit depths are {depths}"
                            ));
                        }
                    }
                }
            }
        }

        if let Some(credits) = song.get("credits").and_then(J::as_array) {
            for (credit_index, credit) in credits.iter().enumerate() {
                if !credit.is_object() {
                    continue;
                }
                let credit_path = child_index(&child_key(&base, "credits"), credit_index);
                let role = credit.get("role").and_then(J::as_str);
                if role == Some("USER") && !credit.has("role_name") {
                    out.push(format!(
                        "USER_CREDIT_ROLE_NAME_REQUIRED {credit_path}.role_name: USER credit requires a role_name"
                    ));
                } else if matches!(role, Some("PRODUCER") | Some("WRITER"))
                    && credit.has("role_name")
                {
                    out.push(format!(
                        "CREDIT_ROLE_NAME_FORBIDDEN {credit_path}.role_name: {} credit must not carry a role_name",
                        role.unwrap_or("")
                    ));
                }
            }
        }

        if let Some(custom) = song.get("custom").and_then(J::as_array) {
            let mut names: Vec<&str> = Vec::new();
            for (custom_index, row) in custom.iter().enumerate() {
                if !row.is_object() {
                    continue;
                }
                let name = row.get("name");
                if let Some(name_text) = name.and_then(J::as_str) {
                    if names.contains(&name_text) {
                        out.push(format!(
                            "DUPLICATE_CUSTOM_NAME {}.name: custom name {} repeats",
                            child_index(&child_key(&base, "custom"), custom_index),
                            fmt(&J::String(name_text.to_string()))
                        ));
                    }
                    names.push(name_text);
                }
            }
        }
    }

    if let Some(cover) = release.get("cover") {
        if cover.is_object() {
            if let Some(art) = cover.get("art").and_then(J::as_array) {
                for (art_index, row) in art.iter().enumerate() {
                    if !row.is_object() {
                        continue;
                    }
                    let width = row.get("w");
                    let height = row.get("h");
                    let declared = row.get("bytes");
                    if let (Some(width), Some(height), Some(declared)) = (width, height, declared) {
                        if width.is_integer() && height.is_integer() && declared.is_integer() {
                            if let (Some(w), Some(h), Some(d)) =
                                (width.as_i128(), height.as_i128(), declared.as_i128())
                            {
                                let expected = 2i128
                                    .checked_mul(w)
                                    .and_then(|value| value.checked_mul(h))
                                    .unwrap_or(i128::MAX);
                                if d != expected {
                                    out.push(format!(
                                        "ART_BYTES_MISMATCH $.release.cover.art[{art_index}].bytes: {d} != 2*{w}*{h} = {expected}"
                                    ));
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    out
}

fn pair_set(reference: Option<&J>) -> Option<Vec<(J, J)>> {
    let reference = reference?;
    if !reference.is_object()
        || reference.get("schema").and_then(J::as_str) != Some("kin-release-song/1")
    {
        return None;
    }
    let songs = reference.get("songs")?.as_array()?;
    let mut pairs: Vec<(J, J)> = Vec::new();
    for song in songs {
        if song.is_object() {
            let a = get_or_null(song, "release_id");
            let b = get_or_null(song, "track_no");
            pair_add(&mut pairs, &a, &b);
        }
    }
    Some(pairs)
}

fn check_playlist(doc: &J, reference: Option<&J>) -> Vec<String> {
    let mut out = Vec::new();
    let playlist = match doc.get("playlist") {
        Some(value) if value.is_object() => value,
        _ => return out,
    };

    if let Some(name) = playlist.get("name") {
        if name.is_object() {
            if let Some(canon) = name.get("canon").and_then(J::as_str) {
                if canon.len() > 16 {
                    out.push(
                        "PLAYLIST_NAME_TOO_LONG $.playlist.name.canon: name must fit the LU01 16-byte limit"
                            .to_string(),
                    );
                }
            }
        }
    }

    if let (Some(created), Some(updated)) = (
        playlist.get("created_at_tick"),
        playlist.get("updated_at_tick"),
    ) {
        if created.is_integer() && updated.is_integer() {
            if let (Some(created_value), Some(updated_value)) =
                (created.as_i128(), updated.as_i128())
            {
                if updated_value < created_value {
                    out.push(format!(
                        "PLAYLIST_TIME_MISMATCH $.playlist.updated_at_tick: {updated_value} < created {created_value}"
                    ));
                }
            }
        }
    }

    let entries = match playlist.get("entries").and_then(J::as_array) {
        Some(entries) => entries,
        None => return out,
    };
    if entries.len() > 64 {
        out.push(format!(
            "PLAYLIST_OUT_OF_RANGE $.playlist.entries: {} entries exceeds 64",
            entries.len()
        ));
    }
    let known = pair_set(reference);
    let mut seen: Vec<(J, J)> = Vec::new();
    for (index, entry) in entries.iter().enumerate() {
        if !entry.is_object() {
            continue;
        }
        let path = child_index("$.playlist.entries", index);
        let a = get_or_null(entry, "release_id");
        let b = get_or_null(entry, "track_no");
        if pair_contains(&seen, &a, &b) {
            out.push(format!(
                "PLAYLIST_DUPLICATE_ENTRY {path}: ({}, {}) repeats",
                py_str(&a),
                py_str(&b)
            ));
        }
        pair_add(&mut seen, &a, &b);
        let a_out = a.is_integer()
            && a.as_i128()
                .map(|value| value > 4_294_967_295)
                .unwrap_or(false);
        let b_out = b.is_integer() && b.as_i128().map(|value| value > 65_535).unwrap_or(false);
        if a_out || b_out {
            out.push(format!(
                "PLAYLIST_OUT_OF_RANGE {path}: pair is outside weaver u32/u16 bounds"
            ));
        }
        if let Some(known) = &known {
            if !pair_contains(known, &a, &b) {
                out.push(format!(
                    "PLAYLIST_UNRESOLVED_PAIR {path}: ({}, {}) is absent from the canonical release/song reference",
                    py_str(&a),
                    py_str(&b)
                ));
            }
        }
    }
    out
}

fn check_work_rights(doc: &J, reference: Option<&J>) -> Vec<String> {
    let mut out = Vec::new();
    let work = match doc.get("work") {
        Some(value) if value.is_object() => value,
        _ => return out,
    };
    if !py_truthy(&get_or_null(work, "isrc")) && !py_truthy(&get_or_null(work, "iswc")) {
        out.push("WORK_IDENTIFIER_REQUIRED $.work: an ISRC or an ISWC is required".to_string());
    }

    if let Some(writers) = work.get("writers").and_then(J::as_array) {
        let mut shares: Vec<i128> = Vec::new();
        let mut all_integer = true;
        for writer in writers {
            if writer.is_object() {
                let percentage = get_or_null(writer, "percentage");
                if percentage.is_integer() {
                    match percentage.as_i128() {
                        Some(value) => shares.push(value),
                        None => all_integer = false,
                    }
                } else {
                    all_integer = false;
                }
            }
        }
        if all_integer {
            let sum: i128 = shares.iter().sum();
            if sum != 100 {
                out.push(format!("WORK_SHARE_SUM $.work.writers: {sum} != 100"));
            }
        }
        let mut seen: Vec<(J, J)> = Vec::new();
        for (index, writer) in writers.iter().enumerate() {
            if !writer.is_object() {
                continue;
            }
            let a = get_or_null(writer, "pro");
            let b = get_or_null(writer, "ipi");
            if pair_contains(&seen, &a, &b) {
                out.push(format!(
                    "WORK_DUPLICATE_WRITER {}: {} repeats",
                    child_index("$.work.writers", index),
                    compact_sorted(&J::Array(vec![a.clone(), b.clone()]))
                ));
            }
            pair_add(&mut seen, &a, &b);
        }
    }

    if let Some(royalty) = work.get("producer_royalty") {
        if royalty.is_object()
            && royalty.get("kind").and_then(J::as_str) == Some("NONE")
            && py_ne_zero(&get_or_null(royalty, "percentage"))
        {
            out.push(
                "WORK_ROYALTY_MISMATCH $.work.producer_royalty: NONE forbids a non-zero percentage"
                    .to_string(),
            );
        }
    }

    if let Some(known) = pair_set(reference) {
        let a = get_or_null(work, "release_id");
        let b = get_or_null(work, "track_no");
        if !pair_contains(&known, &a, &b) {
            out.push(format!(
                "WORK_PAIR_UNRESOLVED $.work: ({}, {}) is absent from the canonical release/song reference",
                py_str(&a),
                py_str(&b)
            ));
        }
    }
    out
}

/// Return every named refusal; an empty list means the document is canonical.
///
/// `reference` is an optional `kin-release-song/1` document used only to
/// resolve sibling pairs; it never becomes part of the instance.
pub fn validate(
    schema: &J,
    instance: &J,
    reference: Option<&J>,
) -> Result<Vec<String>, UnsupportedKeywordError> {
    scan_schema(schema, "$")?;
    let mut refusals = Vec::new();
    validate_node(schema, instance, "$", &mut refusals);
    if !refusals.is_empty() || !instance.is_object() {
        return Ok(refusals);
    }
    let check = match instance.get("schema").and_then(J::as_str) {
        Some("kin-playlist/1") => check_playlist(instance, reference),
        Some("kin-work-rights/1") => check_work_rights(instance, reference),
        _ => check_release_song(instance),
    };
    Ok(check)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn keyword_rules_are_complete() {
        for keyword in SUPPORTED_KEYWORDS {
            assert!(
                scan_keyword(keyword, &J::Null, "$").is_ok(),
                "scanner missing for {keyword}"
            );
            let mut out = Vec::new();
            assert!(
                validate_keyword(keyword, &J::Object(vec![]), &J::Null, "$", &mut out),
                "instance validator missing for {keyword}"
            );
        }
        for keyword in KEYWORD_ORDER {
            assert!(SUPPORTED_KEYWORDS.contains(keyword), "{keyword}");
        }
    }

    #[test]
    fn document_checks_include_the_sibling_contracts() {
        assert!(DOCUMENT_CHECKS.contains(&"kin-release-song/1"));
        assert!(DOCUMENT_CHECKS.contains(&"kin-playlist/1"));
        assert!(DOCUMENT_CHECKS.contains(&"kin-work-rights/1"));
    }
}
