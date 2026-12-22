//! `kin-bundle/1` manifest layer: typed entries, schema checks, unique
//! SHA-256, canonical emission and path safety.
//!
//! Authority: `catalog/schema/kin-bundle-1.json`, `catalog/docs/AUTHORITY.md`
//! §5 and §6 (`generated/rust/kin_bundle.rs` supplies `SCHEMA_ID`).

use std::collections::{BTreeMap, HashSet};

use crate::canonical;
use crate::error::BundleError;
use crate::SCHEMA_ID;

/// One manifest entry (ordered as in the `entries` array = `ENTR` order).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ManifestEntry {
    pub sha256: String,
    pub bytes: u64,
    pub role: String,
    pub media_type: Option<String>,
    pub path: Option<String>,
    pub codec: Option<json::Value>,
}

/// The `kin-bundle/1` manifest (schema is always `kin-bundle/1`).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Manifest {
    pub entries: Vec<ManifestEntry>,
}

impl Manifest {
    pub fn new(entries: Vec<ManifestEntry>) -> Self {
        Self { entries }
    }

    /// The manifest as a `lib-json` DOM (canonical emission sorts keys).
    pub fn to_json_value(&self) -> json::Value {
        let mut entries = Vec::new();
        for entry in &self.entries {
            let mut fields: Vec<(String, json::Value)> = Vec::new();
            fields.push((
                "bytes".to_string(),
                json::Value::Number(json::Number::Raw(entry.bytes.to_string())),
            ));
            if let Some(codec) = &entry.codec {
                fields.push(("codec".to_string(), codec.clone()));
            }
            if let Some(media_type) = &entry.media_type {
                fields.push((
                    "media_type".to_string(),
                    json::Value::String(media_type.clone()),
                ));
            }
            if let Some(path) = &entry.path {
                fields.push(("path".to_string(), json::Value::String(path.clone())));
            }
            fields.push(("role".to_string(), json::Value::String(entry.role.clone())));
            fields.push((
                "sha256".to_string(),
                json::Value::String(entry.sha256.clone()),
            ));
            entries.push(json::Value::Object(fields));
        }
        json::Value::Object(vec![
            ("entries".to_string(), json::Value::Array(entries)),
            (
                "schema".to_string(),
                json::Value::String(SCHEMA_ID.to_string()),
            ),
        ])
    }

    /// Canonical JSON bytes for the `MANF` chunk.
    pub fn to_canonical_bytes(&self) -> Vec<u8> {
        let mut out = Vec::new();
        canonical::emit_value(&self.to_json_value(), &mut out);
        out
    }
}

fn find_member<'a>(entries: &'a [(String, json::Value)], name: &str) -> Option<&'a json::Value> {
    entries
        .iter()
        .find(|(key, _)| key == name)
        .map(|(_, value)| value)
}

fn is_sha256_hex(text: &str) -> bool {
    text.len() == 64
        && text
            .bytes()
            .all(|byte| byte.is_ascii_digit() || (b'a'..=b'f').contains(&byte))
}

/// Validate and decode a 64-lowercase-hex SHA-256 string.
pub fn parse_sha256_hex(text: &str) -> Result<[u8; 32], BundleError> {
    if !is_sha256_hex(text) {
        return Err(BundleError::new(
            "MANIFEST_STRUCTURE",
            format!("sha256 must be 64 lowercase hex characters, got '{text}'"),
        ));
    }
    let mut digest = [0u8; 32];
    let bytes = text.as_bytes();
    for (index, slot) in digest.iter_mut().enumerate() {
        let high = (bytes[index * 2] as char).to_digit(16).unwrap_or(0) as u8;
        let low = (bytes[index * 2 + 1] as char).to_digit(16).unwrap_or(0) as u8;
        *slot = (high << 4) | low;
    }
    Ok(digest)
}

/// SHA-256 of `data` as 64 lowercase hex characters (via `lib-sha256`).
pub fn sha256_hex(data: &[u8]) -> String {
    hex_string(&sha256::digest(data))
}

/// Lowercase hex encoding of arbitrary bytes.
pub fn hex_string(bytes: &[u8]) -> String {
    let mut out = String::with_capacity(bytes.len() * 2);
    for byte in bytes {
        out.push_str(&format!("{byte:02x}"));
    }
    out
}

fn parse_u64_non_negative(value: &json::Value, what: &str) -> Result<u64, BundleError> {
    match value {
        json::Value::Number(json::Number::Raw(raw)) => {
            if raw.starts_with('-') {
                return Err(BundleError::new(
                    "MANIFEST_STRUCTURE",
                    format!("{what} must be a non-negative integer, got '{raw}'"),
                ));
            }
            raw.parse::<u64>().map_err(|_| {
                BundleError::new(
                    "MANIFEST_STRUCTURE",
                    format!("{what} must fit an unsigned 64-bit integer, got '{raw}'"),
                )
            })
        }
        _ => Err(BundleError::new(
            "MANIFEST_STRUCTURE",
            format!("{what} must be an integer"),
        )),
    }
}

fn non_empty_string(value: &json::Value, what: &str) -> Result<String, BundleError> {
    match value {
        json::Value::String(text) if !text.is_empty() => Ok(text.clone()),
        _ => Err(BundleError::new(
            "MANIFEST_STRUCTURE",
            format!("{what} must be a non-empty string"),
        )),
    }
}

/// Validate a bundle-relative path: no absolute path, no `\`, no `.`/`..`/empty
/// segment, no control characters.
pub fn validate_safe_path(path: &str) -> Result<(), BundleError> {
    if path.is_empty() {
        return Err(BundleError::new("PATH_TRAVERSAL", "empty path"));
    }
    if path.starts_with('/') {
        return Err(BundleError::new(
            "PATH_TRAVERSAL",
            format!("absolute path '{path}'"),
        ));
    }
    if path.contains('\\') {
        return Err(BundleError::new(
            "PATH_TRAVERSAL",
            format!("path '{path}' contains a backslash"),
        ));
    }
    if path.chars().any(|ch| (ch as u32) < 0x20 || ch == '\u{7f}') {
        return Err(BundleError::new(
            "PATH_TRAVERSAL",
            format!("path '{path}' contains a control character"),
        ));
    }
    for segment in path.split('/') {
        if segment.is_empty() || segment == "." || segment == ".." {
            return Err(BundleError::new(
                "PATH_TRAVERSAL",
                format!("path '{path}' contains a forbidden segment"),
            ));
        }
    }
    Ok(())
}

/// Validate present `path` values in a manifest: safe, unique, and no
/// file/directory prefix collisions.
pub fn validate_paths(entries: &[ManifestEntry]) -> Result<(), BundleError> {
    let mut paths: HashSet<&str> = HashSet::new();
    for entry in entries {
        if let Some(path) = entry.path.as_deref() {
            validate_safe_path(path)?;
            if !paths.insert(path) {
                return Err(BundleError::new(
                    "DUPLICATE_PATH",
                    format!("duplicate path '{path}'"),
                ));
            }
        }
    }
    for entry in entries {
        let Some(path) = entry.path.as_deref() else {
            continue;
        };
        let mut offset = 0usize;
        while let Some(relative) = path[offset..].find('/') {
            let end = offset + relative;
            if paths.contains(&path[..end]) {
                return Err(BundleError::new(
                    "PATH_CONFLICT",
                    format!(
                        "path '{}' is both a file and a directory prefix of '{path}'",
                        &path[..end]
                    ),
                ));
            }
            offset = end + 1;
        }
    }
    Ok(())
}

/// Require every entry to carry a path (unpack needs one destination each).
pub fn require_paths(manifest: &Manifest) -> Result<Vec<String>, BundleError> {
    let mut paths = Vec::with_capacity(manifest.entries.len());
    for (index, entry) in manifest.entries.iter().enumerate() {
        match &entry.path {
            Some(path) => paths.push(path.clone()),
            None => {
                return Err(BundleError::new(
                    "MISSING_PATH",
                    format!("manifest entry {index} has no path"),
                ))
            }
        }
    }
    Ok(paths)
}

/// Parse and validate `MANF` bytes: canonical JSON, `kin-bundle/1` structure,
/// unique SHA-256 and safe unique paths (AUTHORITY §5).
pub fn parse_manifest(bytes: &[u8]) -> Result<Manifest, BundleError> {
    let value = canonical::parse_canonical(bytes)?;
    manifest_from_value(&value)
}

fn manifest_from_value(value: &json::Value) -> Result<Manifest, BundleError> {
    let root = match value {
        json::Value::Object(entries) => entries,
        _ => {
            return Err(BundleError::new(
                "MANIFEST_STRUCTURE",
                "manifest root must be a JSON object",
            ))
        }
    };
    for (key, _) in root {
        if key != "schema" && key != "entries" {
            return Err(BundleError::new(
                "MANIFEST_STRUCTURE",
                format!("unknown root property '{key}'"),
            ));
        }
    }
    match find_member(root, "schema") {
        Some(json::Value::String(schema)) if schema == SCHEMA_ID => {}
        Some(other) => {
            return Err(BundleError::new(
                "MANIFEST_SCHEMA",
                format!("schema must be '{SCHEMA_ID}', got {other:?}"),
            ))
        }
        None => {
            return Err(BundleError::new(
                "MANIFEST_SCHEMA",
                format!("missing required property 'schema' ('{SCHEMA_ID}')"),
            ))
        }
    }
    let raw_entries = match find_member(root, "entries") {
        Some(json::Value::Array(items)) => items,
        Some(_) => {
            return Err(BundleError::new(
                "MANIFEST_STRUCTURE",
                "'entries' must be an array",
            ))
        }
        None => {
            return Err(BundleError::new(
                "MANIFEST_STRUCTURE",
                "missing required property 'entries'",
            ))
        }
    };

    let mut entries = Vec::with_capacity(raw_entries.len());
    let mut seen_sha: BTreeMap<String, usize> = BTreeMap::new();
    for (index, raw_entry) in raw_entries.iter().enumerate() {
        let fields = match raw_entry {
            json::Value::Object(fields) => fields,
            _ => {
                return Err(BundleError::new(
                    "MANIFEST_STRUCTURE",
                    format!("entries[{index}] must be an object"),
                ))
            }
        };
        for (key, _) in fields {
            if !matches!(
                key.as_str(),
                "sha256" | "bytes" | "role" | "media_type" | "path" | "codec"
            ) {
                return Err(BundleError::new(
                    "MANIFEST_STRUCTURE",
                    format!("entries[{index}] has unknown property '{key}'"),
                ));
            }
        }
        let sha256 = match find_member(fields, "sha256") {
            Some(json::Value::String(text)) if is_sha256_hex(text) => text.clone(),
            Some(_) => {
                return Err(BundleError::new(
                    "MANIFEST_STRUCTURE",
                    format!("entries[{index}].sha256 must be 64 lowercase hex characters"),
                ))
            }
            None => {
                return Err(BundleError::new(
                    "MANIFEST_STRUCTURE",
                    format!("entries[{index}] is missing 'sha256'"),
                ))
            }
        };
        let bytes = match find_member(fields, "bytes") {
            Some(value) => parse_u64_non_negative(value, &format!("entries[{index}].bytes"))?,
            None => {
                return Err(BundleError::new(
                    "MANIFEST_STRUCTURE",
                    format!("entries[{index}] is missing 'bytes'"),
                ))
            }
        };
        let role = match find_member(fields, "role") {
            Some(value) => non_empty_string(value, &format!("entries[{index}].role"))?,
            None => {
                return Err(BundleError::new(
                    "MANIFEST_STRUCTURE",
                    format!("entries[{index}] is missing 'role'"),
                ))
            }
        };
        let media_type = match find_member(fields, "media_type") {
            Some(value) => Some(non_empty_string(
                value,
                &format!("entries[{index}].media_type"),
            )?),
            None => None,
        };
        let path = match find_member(fields, "path") {
            Some(value) => Some(non_empty_string(value, &format!("entries[{index}].path"))?),
            None => None,
        };
        let codec = match find_member(fields, "codec") {
            Some(value @ json::Value::Object(_)) => Some(value.clone()),
            Some(_) => {
                return Err(BundleError::new(
                    "MANIFEST_STRUCTURE",
                    format!("entries[{index}].codec must be an object"),
                ))
            }
            None => None,
        };
        if let Some(previous) = seen_sha.insert(sha256.clone(), index) {
            return Err(BundleError::new(
                "DUPLICATE_SHA256",
                format!("entries[{previous}] and entries[{index}] share sha256 {sha256}"),
            ));
        }
        entries.push(ManifestEntry {
            sha256,
            bytes,
            role,
            media_type,
            path,
            codec,
        });
    }
    validate_paths(&entries)?;
    Ok(Manifest::new(entries))
}

/// Validate a share-bundle `manifest.json`: valid JSON with `schema`
/// `"kin-share-bundle/1"`. The full SHARE-BUNDLE §2 contract stays with
/// `KIN-AGENTS/tools/validate-share-bundle.mjs`; this tool does not invent a
/// second metadata authority.
pub fn validate_share_manifest(bytes: &[u8]) -> Result<(), BundleError> {
    if utf::utf8_validate(bytes).is_err() {
        return Err(BundleError::new(
            "SHARE_MANIFEST_JSON",
            "manifest.json is not valid UTF-8",
        ));
    }
    let value = json::parse(bytes).map_err(|refusal| {
        BundleError::new(
            "SHARE_MANIFEST_JSON",
            format!("manifest.json is not valid JSON ({})", refusal.name()),
        )
    })?;
    let entries = match value {
        json::Value::Object(entries) => entries,
        _ => {
            return Err(BundleError::new(
                "SHARE_MANIFEST_JSON",
                "manifest.json must be a JSON object",
            ))
        }
    };
    let mut schemas = entries.iter().filter(|(key, _)| key == "schema");
    let mut found = false;
    for (_, schema) in schemas.by_ref() {
        found = true;
        match schema {
            json::Value::String(text) if text == "kin-share-bundle/1" => {}
            _ => {
                return Err(BundleError::new(
                    "SHARE_MANIFEST_SCHEMA",
                    "manifest.json schema must be \"kin-share-bundle/1\"",
                ))
            }
        }
    }
    if !found {
        return Err(BundleError::new(
            "SHARE_MANIFEST_SCHEMA",
            "manifest.json is missing schema \"kin-share-bundle/1\"",
        ));
    }
    Ok(())
}

/// Profile role mapping for a bundle-relative path.
///
/// `catalog.pica` -> `pica`; `catalog.assets.json`, `audio.index` and
/// `manifest.json` -> `meta`; `user.delta.json` -> `user`; `audio/*` ->
/// `audio`; `art/*` -> `art`; any other regular file -> `meta`.
pub fn role_for_path(relative: &str) -> &'static str {
    match relative {
        "catalog.pica" => "pica",
        "catalog.assets.json" | "audio.index" | "manifest.json" => "meta",
        "user.delta.json" => "user",
        _ if relative.starts_with("audio/") => "audio",
        _ if relative.starts_with("art/") => "art",
        _ => "meta",
    }
}

/// Media type by file extension where known; unknown extensions omit it.
pub fn media_type_for_path(relative: &str) -> Option<&'static str> {
    let extension = std::path::Path::new(relative)
        .extension()
        .and_then(|ext| ext.to_str())?
        .to_ascii_lowercase();
    match extension.as_str() {
        "json" => Some("application/json"),
        "pica" => Some("application/vnd.kin.pica"),
        "rgb444" => Some("application/vnd.kin.rgb444"),
        "mp3" => Some("audio/mpeg"),
        "flac" => Some("audio/flac"),
        "wav" => Some("audio/wav"),
        "opus" => Some("audio/opus"),
        "ogg" => Some("audio/ogg"),
        "m4a" => Some("audio/mp4"),
        "aac" => Some("audio/aac"),
        "txt" => Some("text/plain"),
        "bin" => Some("application/octet-stream"),
        _ => None,
    }
}
