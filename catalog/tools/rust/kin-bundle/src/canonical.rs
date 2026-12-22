//! Canonical JSON for the `kin-bundle/1` manifest (AUTHORITY §5).
//!
//! Rules enforced here (the MANF chunk bytes, not just the parsed document):
//! UTF-8 without BOM; object keys sorted by UTF-8 bytes; no insignificant
//! whitespace; integers only (no fraction/exponent, no `-0`); duplicate keys
//! refused; minimal escaping (`"`, `\`, `\b`, `\f`, `\n`, `\r`, `\t`, and
//! `\u00xx` lowercase for other controls; everything else raw UTF-8).
//!
//! The parser is `lib-json` strict RFC 8259 (`json::parse`, which preserves
//! duplicate keys and raw number text) and UTF-8 checking is `lib-utf`.

use crate::error::BundleError;

/// Emit one JSON value in canonical form into `out`.
pub fn emit_value(value: &json::Value, out: &mut Vec<u8>) {
    match value {
        json::Value::Null => out.extend_from_slice(b"null"),
        json::Value::Bool(true) => out.extend_from_slice(b"true"),
        json::Value::Bool(false) => out.extend_from_slice(b"false"),
        json::Value::Number(json::Number::Raw(raw)) => out.extend_from_slice(raw.as_bytes()),
        json::Value::String(text) => emit_string(text, out),
        json::Value::Array(items) => {
            out.push(b'[');
            for (index, item) in items.iter().enumerate() {
                if index > 0 {
                    out.push(b',');
                }
                emit_value(item, out);
            }
            out.push(b']');
        }
        json::Value::Object(entries) => {
            let mut sorted: Vec<&(String, json::Value)> = entries.iter().collect();
            sorted.sort_by(|left, right| left.0.as_bytes().cmp(right.0.as_bytes()));
            out.push(b'{');
            for (index, (key, item)) in sorted.iter().enumerate() {
                if index > 0 {
                    out.push(b',');
                }
                emit_string(key, out);
                out.push(b':');
                emit_value(item, out);
            }
            out.push(b'}');
        }
    }
}

/// Canonical JSON text for a value (always UTF-8, never fails).
pub fn emit_canonical(value: &json::Value) -> String {
    let mut out = Vec::new();
    emit_value(value, &mut out);
    String::from_utf8(out).unwrap_or_default()
}

fn emit_string(text: &str, out: &mut Vec<u8>) {
    out.push(b'"');
    for ch in text.chars() {
        match ch {
            '"' => out.extend_from_slice(b"\\\""),
            '\\' => out.extend_from_slice(b"\\\\"),
            '\u{0008}' => out.extend_from_slice(b"\\b"),
            '\u{000C}' => out.extend_from_slice(b"\\f"),
            '\n' => out.extend_from_slice(b"\\n"),
            '\r' => out.extend_from_slice(b"\\r"),
            '\t' => out.extend_from_slice(b"\\t"),
            c if (c as u32) < 0x20 => {
                let escaped = format!("\\u{:04x}", c as u32);
                out.extend_from_slice(escaped.as_bytes());
            }
            c => {
                let mut buffer = [0u8; 4];
                out.extend_from_slice(c.encode_utf8(&mut buffer).as_bytes());
            }
        }
    }
    out.push(b'"');
}

fn check_duplicate_keys(value: &json::Value) -> Result<(), BundleError> {
    match value {
        json::Value::Array(items) => {
            for item in items {
                check_duplicate_keys(item)?;
            }
        }
        json::Value::Object(entries) => {
            let mut seen: std::collections::BTreeSet<&str> = std::collections::BTreeSet::new();
            for (key, item) in entries {
                if !seen.insert(key.as_str()) {
                    return Err(BundleError::new(
                        "MANIFEST_DUPLICATE_KEY",
                        format!("duplicate object key '{key}'"),
                    ));
                }
                check_duplicate_keys(item)?;
            }
        }
        _ => {}
    }
    Ok(())
}

fn is_canonical_integer(raw: &str) -> bool {
    let bytes = raw.as_bytes();
    if bytes.is_empty() {
        return false;
    }
    let digits = if bytes[0] == b'-' {
        if bytes.len() == 1 || bytes[1] == b'0' {
            return false;
        }
        &bytes[1..]
    } else {
        bytes
    };
    if digits.is_empty() {
        return false;
    }
    if digits[0] == b'0' && digits.len() > 1 {
        return false;
    }
    digits.iter().all(|byte| byte.is_ascii_digit())
}

fn check_integers(value: &json::Value) -> Result<(), BundleError> {
    match value {
        json::Value::Number(json::Number::Raw(raw)) => {
            if !is_canonical_integer(raw) {
                return Err(BundleError::new(
                    "MANIFEST_NOT_CANONICAL",
                    format!("manifest numbers must be canonical integers, got '{raw}'"),
                ));
            }
            Ok(())
        }
        json::Value::Array(items) => {
            for item in items {
                check_integers(item)?;
            }
            Ok(())
        }
        json::Value::Object(entries) => {
            for (_, item) in entries {
                check_integers(item)?;
            }
            Ok(())
        }
        _ => Ok(()),
    }
}

/// Parse manifest bytes and prove they are canonical JSON (AUTHORITY §5).
///
/// Returns the parsed `lib-json` DOM only when the input bytes are valid
/// UTF-8 (no BOM), valid strict JSON, contain no duplicate object keys, only
/// canonical integers, and are byte-identical to the canonical re-emission.
pub fn parse_canonical(input: &[u8]) -> Result<json::Value, BundleError> {
    if input.starts_with(&[0xEF, 0xBB, 0xBF]) {
        return Err(BundleError::new(
            "MANIFEST_NOT_CANONICAL",
            "manifest must not start with a UTF-8 BOM",
        ));
    }
    if utf::utf8_validate(input).is_err() {
        return Err(BundleError::new(
            "MANIFEST_JSON",
            "manifest is not valid UTF-8",
        ));
    }
    let value = json::parse(input).map_err(|refusal| {
        BundleError::new(
            "MANIFEST_JSON",
            format!("manifest is not valid JSON ({})", refusal.name()),
        )
    })?;
    check_duplicate_keys(&value)?;
    check_integers(&value)?;

    let mut canonical = Vec::new();
    emit_value(&value, &mut canonical);
    if canonical != input {
        return Err(BundleError::new(
            "MANIFEST_NOT_CANONICAL",
            format!(
                "manifest bytes are not canonical JSON ({} bytes vs {} canonical bytes)",
                input.len(),
                canonical.len()
            ),
        ));
    }
    Ok(value)
}
