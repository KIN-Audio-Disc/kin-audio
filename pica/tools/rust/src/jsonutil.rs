//! Python-compatible accessors over the `lib-json` DOM.
//!
//! The retired packer read masters as Python dicts (`t.get("k", default)`,
//! truthiness, `int(x)`, `str(x)`). These helpers keep the same semantics on
//! `json::Value` so every refusal and byte stays identical.

use json::Value;

/// `obj[key]` for an object value.
pub fn get<'a>(obj: &'a Value, key: &str) -> Option<&'a Value> {
    match obj {
        Value::Object(members) => members.iter().find(|(k, _)| k == key).map(|(_, v)| v),
        _ => None,
    }
}

/// `obj.get(key)` as a string, only when the value is a JSON string.
pub fn get_str(obj: &Value, key: &str) -> Option<String> {
    match get(obj, key) {
        Some(Value::String(s)) => Some(s.clone()),
        _ => None,
    }
}

/// Python truthiness of a JSON value.
pub fn truthy(value: Option<&Value>) -> bool {
    match value {
        None | Some(Value::Null) => false,
        Some(Value::Bool(b)) => *b,
        Some(Value::Number(n)) => {
            let raw = n.as_str();
            match raw.parse::<f64>() {
                Ok(v) => v != 0.0,
                Err(_) => !raw.is_empty(),
            }
        }
        Some(Value::String(s)) => !s.is_empty(),
        Some(Value::Array(items)) => !items.is_empty(),
        Some(Value::Object(members)) => !members.is_empty(),
    }
}

/// Python `int(value)` for the JSON scalars a master carries.
pub fn py_int(value: &Value) -> Option<i64> {
    match value {
        Value::Number(n) => {
            let raw = n.as_str();
            if let Ok(v) = raw.parse::<i64>() {
                return Some(v);
            }
            raw.parse::<f64>().ok().map(|f| f as i64)
        }
        Value::String(s) => s
            .trim()
            .parse::<i64>()
            .ok()
            .or_else(|| s.trim().parse::<f64>().ok().map(|f| f as i64)),
        Value::Bool(b) => Some(if *b { 1 } else { 0 }),
        _ => None,
    }
}

/// `int(obj.get(key, default) or 0)` — the `or 0` idiom used for ids.
pub fn get_int_or_zero(obj: &Value, key: &str) -> i64 {
    match get(obj, key) {
        Some(v) if truthy(Some(v)) => py_int(v).unwrap_or(0),
        _ => 0,
    }
}

/// `int(obj.get(key, default))` with a default for an absent key.
pub fn get_int_or(obj: &Value, key: &str, default: i64) -> Option<i64> {
    match get(obj, key) {
        None => Some(default),
        Some(v) => py_int(v),
    }
}

/// `int(obj.get(key, 0) or 0)`.
pub fn get_int_zero_default(obj: &Value, key: &str) -> i64 {
    match get(obj, key) {
        Some(v) if truthy(Some(v)) => py_int(v).unwrap_or(0),
        _ => 0,
    }
}

/// Python `str(value)` for the scalar values a master carries.
pub fn py_str(value: &Value) -> String {
    match value {
        Value::String(s) => s.clone(),
        Value::Number(n) => n.as_str().to_string(),
        Value::Bool(b) => {
            if *b {
                "True".to_string()
            } else {
                "False".to_string()
            }
        }
        Value::Null => "None".to_string(),
        other => json::to_string(other),
    }
}

/// The array items of a value, or an empty slice for anything else.
pub fn as_array(value: Option<&Value>) -> &[Value] {
    match value {
        Some(Value::Array(items)) => items,
        _ => &[],
    }
}

/// The object members of a value, or an empty slice for anything else.
pub fn as_object(value: &Value) -> &[(String, Value)] {
    match value {
        Value::Object(members) => members,
        _ => &[],
    }
}

/// `bool` of a value's presence-and-truthiness, as `if t.get("k"):`.
pub fn has_truthy(obj: &Value, key: &str) -> bool {
    truthy(get(obj, key))
}
