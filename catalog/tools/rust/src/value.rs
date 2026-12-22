//! JSON value layer for the catalog host tools.
//!
//! Parsing is `lib-json`'s strict RFC 8259 DOM (`json::parse`), converted to a
//! small local tree with Python-`dict` duplicate-key semantics (last value
//! wins at the first key position). Emission is deterministic:
//! `sort_keys=True`, `indent=2`, `ensure_ascii=False` with a trailing newline
//! for canonical files, and the compact sorted form used by refusal details.
//! `lib-json` remains the parser and its `Refusal` names are the refusal names.

use std::collections::BTreeSet;

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum J {
    Null,
    Bool(bool),
    Number(String),
    String(String),
    Array(Vec<J>),
    Object(Vec<(String, J)>),
}

/// lib-json parse/validate refusal, carrying its stable diagnostic name.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct JsonError {
    pub code: &'static str,
}

impl std::fmt::Display for JsonError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(self.code)
    }
}

impl J {
    pub fn str(text: impl Into<String>) -> J {
        J::String(text.into())
    }

    pub fn int(value: i64) -> J {
        J::Number(value.to_string())
    }

    pub fn uint(value: u64) -> J {
        J::Number(value.to_string())
    }

    pub fn object(entries: Vec<(&str, J)>) -> J {
        J::Object(
            entries
                .into_iter()
                .map(|(k, v)| (k.to_string(), v))
                .collect(),
        )
    }

    pub fn is_object(&self) -> bool {
        matches!(self, J::Object(_))
    }

    pub fn is_array(&self) -> bool {
        matches!(self, J::Array(_))
    }

    pub fn as_str(&self) -> Option<&str> {
        match self {
            J::String(text) => Some(text),
            _ => None,
        }
    }

    pub fn as_array(&self) -> Option<&[J]> {
        match self {
            J::Array(items) => Some(items),
            _ => None,
        }
    }

    pub fn as_object(&self) -> Option<&[(String, J)]> {
        match self {
            J::Object(entries) => Some(entries),
            _ => None,
        }
    }

    pub fn as_object_mut(&mut self) -> Option<&mut Vec<(String, J)>> {
        match self {
            J::Object(entries) => Some(entries),
            _ => None,
        }
    }

    pub fn as_array_mut(&mut self) -> Option<&mut Vec<J>> {
        match self {
            J::Array(items) => Some(items),
            _ => None,
        }
    }

    /// Object member lookup; duplicate keys were normalised on parse.
    pub fn get(&self, key: &str) -> Option<&J> {
        match self {
            J::Object(entries) => entries.iter().rev().find(|(k, _)| k == key).map(|(_, v)| v),
            _ => None,
        }
    }

    pub fn get_mut(&mut self, key: &str) -> Option<&mut J> {
        match self {
            J::Object(entries) => entries
                .iter_mut()
                .rev()
                .find(|(k, _)| k == key)
                .map(|(_, v)| v),
            _ => None,
        }
    }

    pub fn has(&self, key: &str) -> bool {
        self.get(key).is_some()
    }

    /// Insert or update an object member with Python-dict order (first
    /// insertion position is kept, value replaced).
    pub fn set(&mut self, key: &str, value: J) {
        if let J::Object(entries) = self {
            if let Some((_, slot)) = entries.iter_mut().find(|(k, _)| k == key) {
                *slot = value;
            } else {
                entries.push((key.to_string(), value));
            }
        }
    }

    pub fn remove(&mut self, key: &str) {
        if let J::Object(entries) = self {
            entries.retain(|(k, _)| k != key);
        }
    }

    pub fn as_i128(&self) -> Option<i128> {
        match self {
            J::Number(raw) if is_integer_text(raw) => raw.parse::<i128>().ok(),
            _ => None,
        }
    }

    pub fn as_f64(&self) -> Option<f64> {
        match self {
            J::Number(raw) => raw.parse::<f64>().ok(),
            _ => None,
        }
    }

    /// Python `isinstance(v, int) and not isinstance(v, bool)`.
    pub fn is_integer(&self) -> bool {
        matches!(self, J::Number(raw) if is_integer_text(raw))
    }

    pub fn is_number(&self) -> bool {
        matches!(self, J::Number(_))
    }

    /// Python `json` type name.
    pub fn json_type(&self) -> &'static str {
        match self {
            J::Null => "null",
            J::Bool(_) => "boolean",
            J::Number(raw) => {
                if is_integer_text(raw) {
                    "integer"
                } else {
                    "number"
                }
            }
            J::String(_) => "string",
            J::Array(_) => "array",
            J::Object(_) => "object",
        }
    }
}

fn is_integer_text(raw: &str) -> bool {
    !raw.bytes().any(|b| b == b'.' || b == b'e' || b == b'E')
}

/// Convert the lib-json DOM to `J` with Python dict semantics for duplicate
/// keys: the last value wins at the first key position.
pub fn from_libjson(value: json::Value) -> J {
    match value {
        json::Value::Null => J::Null,
        json::Value::Bool(flag) => J::Bool(flag),
        json::Value::Number(json::Number::Raw(raw)) => J::Number(raw),
        json::Value::String(text) => J::String(text),
        json::Value::Array(items) => J::Array(items.into_iter().map(from_libjson).collect()),
        json::Value::Object(entries) => {
            let mut out: Vec<(String, J)> = Vec::with_capacity(entries.len());
            for (key, value) in entries {
                let converted = from_libjson(value);
                if let Some((_, slot)) = out.iter_mut().find(|(k, _)| k == &key) {
                    *slot = converted;
                } else {
                    out.push((key, converted));
                }
            }
            J::Object(out)
        }
    }
}

/// Parse JSON bytes with `lib-json`'s strict RFC 8259 parser (UTF-8 checked by
/// `lib-utf` first; the refusal name matches `lib-json`'s `BAD_UTF8`).
pub fn parse_json_bytes(input: &[u8]) -> Result<J, JsonError> {
    if utf::utf8_validate(input).is_err() {
        return Err(JsonError { code: "BAD_UTF8" });
    }
    json::parse(input)
        .map(from_libjson)
        .map_err(|refusal| JsonError {
            code: refusal.name(),
        })
}

pub fn parse_json_str(input: &str) -> Result<J, JsonError> {
    parse_json_bytes(input.as_bytes())
}

/// Python `json.dumps(..., ensure_ascii=False, sort_keys=True,
/// separators=(",", ":"))`.
pub fn compact_sorted(value: &J) -> String {
    let mut out = String::new();
    write_compact(value, &mut out);
    out
}

fn write_compact(value: &J, out: &mut String) {
    match value {
        J::Null => out.push_str("null"),
        J::Bool(true) => out.push_str("true"),
        J::Bool(false) => out.push_str("false"),
        J::Number(raw) => out.push_str(raw),
        J::String(text) => write_json_string(text, out),
        J::Array(items) => {
            out.push('[');
            for (index, item) in items.iter().enumerate() {
                if index > 0 {
                    out.push(',');
                }
                write_compact(item, out);
            }
            out.push(']');
        }
        J::Object(entries) => {
            let mut sorted: Vec<&(String, J)> = entries.iter().collect();
            sorted.sort_by(|a, b| a.0.cmp(&b.0));
            out.push('{');
            for (index, (key, item)) in sorted.iter().enumerate() {
                if index > 0 {
                    out.push(',');
                }
                write_json_string(key, out);
                out.push(':');
                write_compact(item, out);
            }
            out.push('}');
        }
    }
}

/// Python `json.dumps(..., ensure_ascii=False, sort_keys=True, indent=2)`
/// (no trailing newline).
pub fn pretty_sorted(value: &J) -> String {
    let mut out = String::new();
    write_pretty(value, 0, &mut out);
    out
}

/// Canonical file emission: sorted keys, two-space indent, UTF-8 raw and a
/// trailing newline (byte-identical to the retired Python `--out` files).
pub fn canonical_json(value: &J) -> String {
    let mut text = pretty_sorted(value);
    text.push('\n');
    text
}

fn push_indent(out: &mut String, level: usize) {
    for _ in 0..level {
        out.push_str("  ");
    }
}

fn write_pretty(value: &J, level: usize, out: &mut String) {
    match value {
        J::Null => out.push_str("null"),
        J::Bool(true) => out.push_str("true"),
        J::Bool(false) => out.push_str("false"),
        J::Number(raw) => out.push_str(raw),
        J::String(text) => write_json_string(text, out),
        J::Array(items) => {
            if items.is_empty() {
                out.push_str("[]");
                return;
            }
            out.push_str("[\n");
            for (index, item) in items.iter().enumerate() {
                push_indent(out, level + 1);
                write_pretty(item, level + 1, out);
                if index + 1 < items.len() {
                    out.push(',');
                }
                out.push('\n');
            }
            push_indent(out, level);
            out.push(']');
        }
        J::Object(entries) => {
            if entries.is_empty() {
                out.push_str("{}");
                return;
            }
            let mut sorted: Vec<&(String, J)> = entries.iter().collect();
            sorted.sort_by(|a, b| a.0.cmp(&b.0));
            out.push_str("{\n");
            for (index, (key, item)) in sorted.iter().enumerate() {
                push_indent(out, level + 1);
                write_json_string(key, out);
                out.push_str(": ");
                write_pretty(item, level + 1, out);
                if index + 1 < sorted.len() {
                    out.push(',');
                }
                out.push('\n');
            }
            push_indent(out, level);
            out.push('}');
        }
    }
}

/// Python `json.dumps(str, ensure_ascii=False)` string escaping.
fn write_json_string(text: &str, out: &mut String) {
    out.push('"');
    for ch in text.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\u{0008}' => out.push_str("\\b"),
            '\u{000C}' => out.push_str("\\f"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => {
                out.push_str(&format!("\\u{:04x}", c as u32));
            }
            c => out.push(c),
        }
    }
    out.push('"');
}

/// Python `json.dumps(..., sort_keys=True, separators=(",", ":"),
/// ensure_ascii=False)` for the values refusal details embed.
pub fn fmt_value(value: &J) -> String {
    compact_sorted(value)
}

/// Python `str(value)` for simple values embedded in refusal details.
pub fn py_str(value: &J) -> String {
    match value {
        J::Null => "None".to_string(),
        J::Bool(true) => "True".to_string(),
        J::Bool(false) => "False".to_string(),
        J::Number(raw) => raw.clone(),
        J::String(text) => text.clone(),
        J::Array(items) => {
            let parts: Vec<String> = items.iter().map(py_repr).collect();
            format!("[{}]", parts.join(", "))
        }
        J::Object(entries) => {
            let parts: Vec<String> = entries
                .iter()
                .map(|(k, v)| format!("{}: {}", py_repr(&J::String(k.clone())), py_repr(v)))
                .collect();
            format!("{{{}}}", parts.join(", "))
        }
    }
}

/// Python `repr(value)` for string refusal details.
pub fn py_repr(value: &J) -> String {
    match value {
        J::Null => "None".to_string(),
        J::Bool(true) => "True".to_string(),
        J::Bool(false) => "False".to_string(),
        J::Number(raw) => raw.clone(),
        J::String(text) => {
            let quote = if text.contains('\'') && !text.contains('"') {
                '"'
            } else {
                '\''
            };
            let mut out = String::new();
            out.push(quote);
            for ch in text.chars() {
                match ch {
                    '\\' => out.push_str("\\\\"),
                    '\n' => out.push_str("\\n"),
                    '\r' => out.push_str("\\r"),
                    '\t' => out.push_str("\\t"),
                    c if c == quote => {
                        out.push('\\');
                        out.push(c);
                    }
                    c if (c as u32) < 0x20 || c as u32 == 0x7F => {
                        out.push_str(&format!("\\x{:02x}", c as u32));
                    }
                    c => out.push(c),
                }
            }
            out.push(quote);
            out
        }
        J::Array(_) | J::Object(_) => compact_sorted(value),
    }
}

/// JSON/Python equality used by `const`, `enum` and pair sets. Numbers are
/// compared by value (so `1` equals `1.0`), objects ignore key order.
pub fn json_eq(a: &J, b: &J) -> bool {
    match (a, b) {
        (J::Null, J::Null) => true,
        (J::Bool(x), J::Bool(y)) => x == y,
        (J::String(x), J::String(y)) => x == y,
        (J::Number(x), J::Number(y)) => number_eq(x, y),
        (J::Array(x), J::Array(y)) => {
            x.len() == y.len() && x.iter().zip(y.iter()).all(|(p, q)| json_eq(p, q))
        }
        (J::Object(x), J::Object(y)) => {
            x.len() == y.len()
                && x.iter().all(|(k, v)| {
                    y.iter()
                        .find(|(yk, _)| yk == k)
                        .map(|(_, yv)| json_eq(v, yv))
                        .unwrap_or(false)
                })
        }
        _ => false,
    }
}

fn number_eq(a: &str, b: &str) -> bool {
    if is_integer_text(a) && is_integer_text(b) {
        if let (Ok(x), Ok(y)) = (a.parse::<i128>(), b.parse::<i128>()) {
            return x == y;
        }
    }
    match (a.parse::<f64>(), b.parse::<f64>()) {
        (Ok(x), Ok(y)) => x == y,
        _ => a == b,
    }
}

/// Numeric comparison used by `minimum`/`maximum` (Python compares int/float
/// exactly by magnitude; f64 is sufficient for the bounded schema numbers,
/// and exact integer comparison is used when both sides are integer text).
pub fn number_cmp(a: &J, b: &J) -> Option<std::cmp::Ordering> {
    match (a, b) {
        (J::Number(x), J::Number(y)) => {
            if is_integer_text(x) && is_integer_text(y) {
                if let (Ok(ix), Ok(iy)) = (x.parse::<i128>(), y.parse::<i128>()) {
                    return Some(ix.cmp(&iy));
                }
            }
            let fx = x.parse::<f64>().ok()?;
            let fy = y.parse::<f64>().ok()?;
            fx.partial_cmp(&fy)
        }
        _ => None,
    }
}

/// Python equality against the integer 0 (used by `NONE` parameter checks and
/// `percentage != 0`). `None != 0` is true; `False == 0` is true.
pub fn py_ne_zero(value: &J) -> bool {
    match value {
        J::Bool(flag) => *flag,
        J::Number(raw) => match raw.parse::<f64>() {
            Ok(n) => n != 0.0,
            Err(_) => true,
        },
        _ => true,
    }
}

/// Python equality against an integer constant for the small places the
/// validator uses (art descriptor `bytes` / `fmt` checks).
pub fn py_eq_int(value: &J, expected: i128) -> bool {
    match value {
        J::Bool(flag) => (*flag as i128) == expected,
        J::Number(raw) => {
            if let Ok(parsed) = raw.parse::<i128>() {
                if is_integer_text(raw) {
                    return parsed == expected;
                }
            }
            raw.parse::<f64>()
                .map(|n| n == expected as f64)
                .unwrap_or(false)
        }
        _ => false,
    }
}

/// Python truthiness for refusal invariants.
pub fn py_truthy(value: &J) -> bool {
    match value {
        J::Null => false,
        J::Bool(flag) => *flag,
        J::Number(raw) => raw.parse::<f64>().map(|n| n != 0.0).unwrap_or(true),
        J::String(text) => !text.is_empty(),
        J::Array(items) => !items.is_empty(),
        J::Object(entries) => !entries.is_empty(),
    }
}

/// Sorted unique strings helper used by projection vocabulary/tags/assets.
pub fn sorted_unique<I: IntoIterator<Item = String>>(items: I) -> Vec<String> {
    let set: BTreeSet<String> = items.into_iter().collect();
    set.into_iter().collect()
}
