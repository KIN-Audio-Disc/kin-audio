//! Python-`json`-compatible serialization over the `lib-json` DOM.
//!
//! The authoring path writes files that are committed goldens produced by
//! Python's `json` module (`export` JSONL, `catalog.assets.json`,
//! `provenance.json`, `selection.json`, `art-publish --json`). To stay
//! byte-identical this module reproduces `json.dumps` / `json.dump` exactly:
//!
//! * `ensure_ascii=False`: non-ASCII UTF-8 is emitted raw; `"` and `\` are
//!   escaped; `\b \f \n \r \t` use their short escapes and every other control
//!   character (`< 0x20`) is `\u00xx` lowercase — the same table CPython's
//!   `c_encode_basestring` uses;
//! * default separators `(', ', ': ')` when `indent` is `None`;
//! * `indent = Some(n)` uses Python's pretty layout (`',\n'` item separator,
//!   `': '` key separator, empty containers inline `[]` / `{}`);
//! * `sort_keys` sorts object members by key (code-point order == UTF-8 byte
//!   order);
//! * numbers keep their exact JSON text (`Number::Raw`), and floats built in
//!   Rust are formatted with [`py_float_repr`] (Python `repr(float)` shape:
//!   always a decimal point or exponent, two-digit exponent).

use json::Value;

/// Python's `repr(float)` for the finite values this tool builds.
pub fn py_float_repr(value: f64) -> String {
    if value.is_nan() {
        return "NaN".to_string();
    }
    if value.is_infinite() {
        return if value > 0.0 { "Infinity" } else { "-Infinity" }.to_string();
    }
    // Python's repr uses scientific notation when the decimal exponent is
    // below -4 or at least 16 (`float_repr_style == 'short'`).
    let scientific = format!("{value:e}");
    let (mantissa, exponent) = match scientific.split_once('e') {
        Some(pair) => pair,
        None => return scientific,
    };
    let exp: i32 = exponent.parse().unwrap_or(0);
    if exp < -4 || exp >= 16 {
        let (sign, digits) = if exp < 0 {
            ('-', (-exp).to_string())
        } else {
            ('+', exp.to_string())
        };
        let digits = if digits.len() < 2 {
            format!("0{digits}")
        } else {
            digits
        };
        return format!("{mantissa}e{sign}{digits}");
    }
    let text = format!("{value}");
    if text.contains('.') {
        text
    } else {
        format!("{text}.0")
    }
}

fn write_string(text: &str, out: &mut String) {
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

fn ordered<'a>(members: &'a [(String, Value)], sort_keys: bool) -> Vec<&'a (String, Value)> {
    let mut items: Vec<&(String, Value)> = members.iter().collect();
    if sort_keys {
        items.sort_by(|a, b| a.0.cmp(&b.0));
    }
    items
}

fn write_compact(value: &Value, sort_keys: bool, out: &mut String) {
    match value {
        Value::Null => out.push_str("null"),
        Value::Bool(true) => out.push_str("true"),
        Value::Bool(false) => out.push_str("false"),
        Value::Number(number) => out.push_str(number.as_str()),
        Value::String(text) => write_string(text, out),
        Value::Array(items) => {
            out.push('[');
            for (index, item) in items.iter().enumerate() {
                if index > 0 {
                    out.push_str(", ");
                }
                write_compact(item, sort_keys, out);
            }
            out.push(']');
        }
        Value::Object(members) => {
            out.push('{');
            for (index, (key, item)) in ordered(members, sort_keys).into_iter().enumerate() {
                if index > 0 {
                    out.push_str(", ");
                }
                write_string(key, out);
                out.push_str(": ");
                write_compact(item, sort_keys, out);
            }
            out.push('}');
        }
    }
}

fn write_indented(value: &Value, sort_keys: bool, indent: usize, level: usize, out: &mut String) {
    let pad = |n: usize| " ".repeat(n * indent);
    match value {
        Value::Array(items) if !items.is_empty() => {
            out.push_str("[\n");
            for (index, item) in items.iter().enumerate() {
                out.push_str(&pad(level + 1));
                write_indented(item, sort_keys, indent, level + 1, out);
                if index + 1 < items.len() {
                    out.push(',');
                }
                out.push('\n');
            }
            out.push_str(&pad(level));
            out.push(']');
        }
        Value::Object(members) if !members.is_empty() => {
            out.push_str("{\n");
            let items = ordered(members, sort_keys);
            let len = items.len();
            for (index, (key, item)) in items.into_iter().enumerate() {
                out.push_str(&pad(level + 1));
                write_string(key, out);
                out.push_str(": ");
                write_indented(item, sort_keys, indent, level + 1, out);
                if index + 1 < len {
                    out.push(',');
                }
                out.push('\n');
            }
            out.push_str(&pad(level));
            out.push('}');
        }
        other => write_compact(other, sort_keys, out),
    }
}

/// `json.dumps(value, sort_keys=sort_keys, ensure_ascii=False[, indent=N])`.
pub fn dumps(value: &Value, sort_keys: bool, indent: Option<usize>) -> String {
    let mut out = String::new();
    match indent {
        Some(width) => write_indented(value, sort_keys, width, 0, &mut out),
        None => write_compact(value, sort_keys, &mut out),
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    fn parse(text: &str) -> Value {
        json::parse(text.as_bytes()).unwrap()
    }

    #[test]
    fn compact_matches_python_default_separators_and_sorts_keys() {
        let value = parse(r#"{"b": [1, 2], "a": {"z": null, "y": "Björk"}}"#);
        assert_eq!(
            dumps(&value, true, None),
            r#"{"a": {"y": "Björk", "z": null}, "b": [1, 2]}"#
        );
        assert_eq!(
            dumps(&value, false, None),
            r#"{"b": [1, 2], "a": {"z": null, "y": "Björk"}}"#
        );
    }

    #[test]
    fn indent_two_matches_python_layout() {
        let value = parse(r#"{"a": [1, 2], "b": {}, "c": [], "d": {"x": "y"}}"#);
        let want = "{\n  \"a\": [\n    1,\n    2\n  ],\n  \"b\": {},\n  \"c\": [],\n  \"d\": {\n    \"x\": \"y\"\n  }\n}";
        assert_eq!(dumps(&value, false, Some(2)), want);
    }

    #[test]
    fn escapes_match_python_ensure_ascii_false() {
        let value = Value::String("a\"b\\c\n\t\u{0008}\u{000c}\u{0001}é".to_string());
        assert_eq!(
            dumps(&value, false, None),
            "\"a\\\"b\\\\c\\n\\t\\b\\f\\u0001é\""
        );
    }

    #[test]
    fn float_repr_matches_python() {
        assert_eq!(py_float_repr(841.266667), "841.266667");
        assert_eq!(py_float_repr(463.0), "463.0");
        assert_eq!(py_float_repr(0.0), "0.0");
        assert_eq!(py_float_repr(1e-5), "1e-05");
        assert_eq!(py_float_repr(1e20), "1e+20");
    }
}
