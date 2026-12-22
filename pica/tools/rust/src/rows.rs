//! The JSONL master — the one authoring authority for pica.
//!
//! Owner decision 2026-12-21 (option C): SQLite is dropped from the authoring
//! path. The master is the committed JSONL file (`pica-master-jsonl` v1: a
//! header line plus one `{"row": {...}, "table": "..."}` line per row, in
//! `TABLE_ORDER` and primary-key order). This module is the store the authoring
//! commands mutate in memory and write back canonically.
//!
//! The table/column/PK shape is the schema the retired SQLite migrations
//! defined (`artist`, `work`, `asset`, `tag`, `recording`, `work_right`,
//! `recording_credit`, `recording_featuring`, `release`, `release_track`,
//! `release_cover`, `recording_tag`) — now expressed as data here, with no
//! migrations and no SQLite. `INSERT OR IGNORE` / `INSERT OR REPLACE` semantics
//! the seeder relied on are kept by [`Master::insert_or_ignore`] and
//! [`Master::insert_or_replace`]; integer primary keys are assigned
//! `max(id) + 1` exactly as SQLite's `INTEGER PRIMARY KEY` rowid did, so a
//! re-seed from the committed fixtures reproduces the committed JSONL ids.

use std::path::Path;

use json::Value;

use crate::jsonutil::{get, get_str, py_int, py_str, truthy};
use crate::pyjson;

/// picauthor's export/import table order (dependencies first).
pub const TABLE_ORDER: [&str; 12] = [
    "artist",
    "work",
    "asset",
    "tag",
    "recording",
    "work_right",
    "recording_credit",
    "recording_featuring",
    "release",
    "release_track",
    "release_cover",
    "recording_tag",
];

/// Header line of a `pica-master-jsonl` v1 file.
pub const HEADER_FORMAT: &str = "pica-master-jsonl";
pub const HEADER_VERSION: i64 = 1;

fn table_index(table: &str) -> Option<usize> {
    TABLE_ORDER.iter().position(|t| *t == table)
}

/// Every column of `table`, in the retired migration's declaration order.
pub fn columns(table: &str) -> &'static [&'static str] {
    match table {
        "artist" => &["id", "name"],
        "work" => &["id", "title", "iswc"],
        "asset" => &["sha256", "path", "bytes"],
        "tag" => &["name"],
        "recording" => &[
            "id",
            "work_id",
            "artist_id",
            "title",
            "isrc",
            "duration_s",
            "audio_sha256",
            "audio_codec",
            "audio_sample_rate",
            "audio_channels",
        ],
        "work_right" => &["work_id", "writer", "share"],
        "recording_credit" => &["recording_id", "role", "name"],
        "recording_featuring" => &["recording_id", "pos", "artist_id"],
        "release" => &[
            "id",
            "title",
            "upc",
            "discogs_release_id",
            "label",
            "y",
            "m",
            "d",
        ],
        "release_track" => &["id", "release_id", "recording_id", "track_no"],
        "release_cover" => &["release_id", "cover_sha256"],
        "recording_tag" => &["recording_id", "tag"],
        _ => &[],
    }
}

/// The primary key used to order export and to merge (`import`).
///
/// `recording_credit` had no SQL primary key; its identity is the
/// `(recording_id, role, name)` tuple the exporter orders by, and `import`
/// replaces on it so a merge cannot duplicate a billing row.
pub fn pk(table: &str) -> &'static [&'static str] {
    match table {
        "artist" => &["id"],
        "work" => &["id"],
        "asset" => &["sha256"],
        "tag" => &["name"],
        "recording" => &["id"],
        "work_right" => &["work_id", "writer"],
        "recording_credit" => &["recording_id", "role", "name"],
        "recording_featuring" => &["recording_id", "pos"],
        "release" => &["id"],
        "release_track" => &["id"],
        "release_cover" => &["release_id"],
        "recording_tag" => &["recording_id", "tag"],
        _ => &[],
    }
}

fn column_default(table: &str, column: &str) -> Option<Value> {
    match (table, column) {
        ("asset", "bytes") => Some(int(0)),
        _ => None,
    }
}

// ---- value constructors / accessors ----

pub fn int(v: i64) -> Value {
    Value::Number(json::Number::Raw(v.to_string()))
}

pub fn float(v: f64) -> Value {
    Value::Number(json::Number::Raw(pyjson::py_float_repr(v)))
}

pub fn str_value(v: &str) -> Value {
    Value::String(v.to_string())
}

pub fn null() -> Value {
    Value::Null
}

pub fn opt_int(v: Option<i64>) -> Value {
    match v {
        Some(v) => int(v),
        None => Value::Null,
    }
}

pub fn opt_str(v: Option<&str>) -> Value {
    match v {
        Some(v) => Value::String(v.to_string()),
        None => Value::Null,
    }
}

pub fn object(pairs: Vec<(&str, Value)>) -> Value {
    Value::Object(
        pairs
            .into_iter()
            .map(|(k, v)| (k.to_string(), v))
            .collect(),
    )
}

/// Set a member on an object row, replacing in place (dict assignment order).
pub fn set(row: &mut Value, key: &str, value: Value) {
    if let Value::Object(members) = row {
        if let Some(slot) = members.iter_mut().find(|(k, _)| k == key) {
            slot.1 = value;
        } else {
            members.push((key.to_string(), value));
        }
    }
}

/// Remove a member from an object row, if present.
pub fn remove(row: &mut Value, key: &str) {
    if let Value::Object(members) = row {
        members.retain(|(k, _)| k != key);
    }
}

/// `row[key]` as an integer, `None` for absent or JSON `null`.
pub fn row_int(row: &Value, key: &str) -> Option<i64> {
    match get(row, key) {
        None | Some(Value::Null) => None,
        Some(v) => py_int(v),
    }
}

/// `row[key]` as a string only when the value is a JSON string.
pub fn row_str(row: &Value, key: &str) -> Option<String> {
    get_str(row, key)
}

/// `row[key]` as a string for any scalar (`str(x)`), `""` for absent/null.
pub fn row_text(row: &Value, key: &str) -> String {
    match get(row, key) {
        None | Some(Value::Null) => String::new(),
        Some(v) => py_str(v),
    }
}

/// Python truthiness of `row[key]`.
pub fn row_truthy(row: &Value, key: &str) -> bool {
    truthy(get(row, key))
}

fn value_eq(a: &Value, b: &Value) -> bool {
    match (a, b) {
        (Value::Null, Value::Null) => true,
        (Value::Bool(x), Value::Bool(y)) => x == y,
        (Value::Number(_), Value::Number(_)) => py_int(a) == py_int(b),
        (Value::String(x), Value::String(y)) => x == y,
        (Value::Array(x), Value::Array(y)) => x == y,
        (Value::Object(x), Value::Object(y)) => x == y,
        _ => false,
    }
}

fn cmp_value(a: &Value, b: &Value) -> std::cmp::Ordering {
    use std::cmp::Ordering;
    // SQLite ASC ordering: NULL < numeric < text.
    let rank = |v: &Value| match v {
        Value::Null => 0u8,
        Value::Number(_) => 1,
        Value::String(_) => 2,
        _ => 3,
    };
    let (ra, rb) = (rank(a), rank(b));
    if ra != rb {
        return ra.cmp(&rb);
    }
    match (a, b) {
        (Value::Number(_), Value::Number(_)) => {
            let (x, y) = (py_int(a).unwrap_or(0), py_int(b).unwrap_or(0));
            x.cmp(&y)
        }
        (Value::String(x), Value::String(y)) => x.cmp(y),
        _ => Ordering::Equal,
    }
}

fn pk_cmp(table: &str, a: &Value, b: &Value) -> std::cmp::Ordering {
    for column in pk(table) {
        let va = get(a, column).unwrap_or(&Value::Null);
        let vb = get(b, column).unwrap_or(&Value::Null);
        let ord = cmp_value(va, vb);
        if ord != std::cmp::Ordering::Equal {
            return ord;
        }
    }
    std::cmp::Ordering::Equal
}

fn same_pk(table: &str, a: &Value, b: &Value) -> bool {
    for column in pk(table) {
        let va = get(a, column).unwrap_or(&Value::Null);
        let vb = get(b, column).unwrap_or(&Value::Null);
        if !value_eq(va, vb) {
            return false;
        }
    }
    true
}

/// Normalize one row to `table`'s full column set (missing columns take their
/// default or `null`, unknown columns are refused by name).
pub fn normalize_row(table: &str, row: &Value, context: &str) -> Result<Value, String> {
    let Value::Object(members) = row else {
        return Err(format!("{context}: row for table {table} is not an object"));
    };
    let cols = columns(table);
    for (key, _) in members {
        if !cols.contains(&key.as_str()) {
            return Err(format!(
                "{context}: table {table} has no column {}",
                crate::fold::py_repr(key)
            ));
        }
    }
    let mut out = Vec::with_capacity(cols.len());
    for column in cols {
        let value = match members.iter().find(|(k, _)| k == column) {
            Some((_, v)) => v.clone(),
            None => column_default(table, column).unwrap_or(Value::Null),
        };
        out.push((column.to_string(), value));
    }
    Ok(Value::Object(out))
}

/// The JSONL master: rows per table, in memory, mutated and written back
/// canonically.
#[derive(Clone)]
pub struct Master {
    tables: Vec<Vec<Value>>,
}

impl Default for Master {
    fn default() -> Self {
        Self::new()
    }
}

impl Master {
    pub fn new() -> Self {
        Master {
            tables: vec![Vec::new(); TABLE_ORDER.len()],
        }
    }

    fn slot(&self, table: &str) -> Option<&Vec<Value>> {
        table_index(table).map(|i| &self.tables[i])
    }

    fn slot_mut(&mut self, table: &str) -> &mut Vec<Value> {
        let index = table_index(table).expect("known table");
        &mut self.tables[index]
    }

    pub fn rows(&self, table: &str) -> &[Value] {
        self.slot(table).map(|v| v.as_slice()).unwrap_or(&[])
    }

    pub fn rows_mut(&mut self, table: &str) -> &mut Vec<Value> {
        self.slot_mut(table)
    }

    pub fn count(&self, table: &str) -> usize {
        self.rows(table).len()
    }

    /// Per-table row counts in `TABLE_ORDER`.
    pub fn counts(&self) -> Vec<(&'static str, usize)> {
        TABLE_ORDER
            .iter()
            .map(|t| (*t, self.count(t)))
            .collect()
    }

    pub fn total_rows(&self) -> usize {
        self.tables.iter().map(|t| t.len()).sum()
    }

    /// SQLite `INTEGER PRIMARY KEY` assignment: `max(id) + 1`, 1 when empty.
    pub fn next_id(&self, table: &str) -> i64 {
        let mut max: i64 = 0;
        for row in self.rows(table) {
            if let Some(id) = row_int(row, "id") {
                if id > max {
                    max = id;
                }
            }
        }
        max + 1
    }

    /// Append a normalized row (plain `INSERT`).
    pub fn insert(&mut self, table: &str, row: Value) {
        let row = normalize_row(table, &row, "insert").unwrap_or(row);
        self.slot_mut(table).push(row);
    }

    /// `INSERT OR IGNORE`: insert unless a row with the same primary key exists.
    /// Returns true when a row was inserted.
    pub fn insert_or_ignore(&mut self, table: &str, row: Value) -> bool {
        let row = normalize_row(table, &row, "insert").unwrap_or(row);
        let exists = self.rows(table).iter().any(|r| same_pk(table, r, &row));
        if exists {
            return false;
        }
        self.slot_mut(table).push(row);
        true
    }

    /// `INSERT OR REPLACE`: replace the row with the same primary key in place,
    /// or append when there is none. Returns true when an existing row was
    /// replaced.
    pub fn insert_or_replace(&mut self, table: &str, row: Value) -> bool {
        let row = normalize_row(table, &row, "insert").unwrap_or(row);
        let index = self
            .rows(table)
            .iter()
            .position(|r| same_pk(table, r, &row));
        match index {
            Some(at) => {
                self.slot_mut(table)[at] = row;
                true
            }
            None => {
                self.slot_mut(table).push(row);
                false
            }
        }
    }

    /// Index of the first row matching `predicate`.
    pub fn find_index(&self, table: &str, predicate: impl Fn(&Value) -> bool) -> Option<usize> {
        self.rows(table).iter().position(|r| predicate(r))
    }

    /// First row matching `predicate`.
    pub fn find(&self, table: &str, predicate: impl Fn(&Value) -> bool) -> Option<&Value> {
        self.rows(table).iter().find(|r| predicate(r))
    }

    /// Delete every row matching `predicate`; returns the number deleted.
    pub fn delete_where(&mut self, table: &str, predicate: impl Fn(&Value) -> bool) -> usize {
        let rows = self.slot_mut(table);
        let before = rows.len();
        rows.retain(|r| !predicate(r));
        before - rows.len()
    }

    /// Rows of `table` sorted by primary key (export order).
    pub fn sorted_rows(&self, table: &str) -> Vec<&Value> {
        let mut rows: Vec<&Value> = self.rows(table).iter().collect();
        rows.sort_by(|a, b| pk_cmp(table, a, b));
        rows
    }

    /// The flat `{"row": ..., "table": ...}` list `rows_to_master` consumes,
    /// in `TABLE_ORDER` and primary-key order.
    pub fn flat_rows(&self) -> Vec<Value> {
        let mut out = Vec::new();
        for table in TABLE_ORDER {
            for row in self.sorted_rows(table) {
                out.push(Value::Object(vec![
                    ("row".to_string(), row.clone()),
                    ("table".to_string(), Value::String(table.to_string())),
                ]));
            }
        }
        out
    }

    /// Load a master from a JSONL file; a missing file is an error.
    pub fn load(path: &Path) -> Result<Master, String> {
        let text = std::fs::read_to_string(path)
            .map_err(|error| format!("{}: {error}", path.display()))?;
        Self::parse_jsonl(&text, &path.display().to_string())
    }

    /// Load a master, or start from an empty one when the file does not exist
    /// yet (the commands that create a master: `seed`, `seed-all`, `import`).
    pub fn load_or_empty(path: &Path) -> Result<Master, String> {
        if !path.exists() {
            return Ok(Master::new());
        }
        Self::load(path)
    }

    /// Parse a `pica-master-jsonl` text. Format/version header lines are
    /// skipped exactly as the Python importer skipped any object with a
    /// `format` key; rows are merged by primary key in `TABLE_ORDER`.
    pub fn parse_jsonl(text: &str, origin: &str) -> Result<Master, String> {
        let mut staged: Vec<Vec<Value>> = vec![Vec::new(); TABLE_ORDER.len()];
        for (index, line) in text.lines().enumerate() {
            let line = line.trim();
            if line.is_empty() {
                continue;
            }
            let value = json::parse(line.as_bytes()).map_err(|error| {
                format!("{}:{}: {}", origin, index + 1, error.name())
            })?;
            if get(&value, "format").is_some() {
                continue;
            }
            let table = get_str(&value, "table").unwrap_or_default();
            let Some(slot) = table_index(&table) else {
                return Err(format!(
                    "{}:{}: unknown table {}",
                    origin,
                    index + 1,
                    crate::fold::py_repr(&table)
                ));
            };
            let row = get(&value, "row").cloned().unwrap_or_else(|| Value::Object(vec![]));
            let row = normalize_row(
                &table,
                &row,
                &format!("{}:{}", origin, index + 1),
            )?;
            staged[slot].push(row);
        }
        let mut master = Master::new();
        for (slot, rows) in staged.into_iter().enumerate() {
            let table = TABLE_ORDER[slot];
            for row in rows {
                master.insert_or_replace(table, row);
            }
        }
        Ok(master)
    }

    /// Merge rows from another JSONL master into this one (primary-key
    /// replace), in `TABLE_ORDER`. Returns per-table counts of merged rows.
    pub fn merge(&mut self, other: &Master) -> Vec<(&'static str, usize)> {
        let mut counts = Vec::new();
        for table in TABLE_ORDER {
            let rows: Vec<Value> = other.rows(table).to_vec();
            for row in &rows {
                self.insert_or_replace(table, row.clone());
            }
            counts.push((table, rows.len()));
        }
        counts
    }

    /// Canonical JSONL export (`picauthor export`): the header line plus one
    /// `{"row": ..., "table": ...}` object per line, tables in `TABLE_ORDER`,
    /// rows in primary-key order, keys sorted, non-ASCII raw — byte-identical
    /// to Python's `json.dumps(..., sort_keys=True, ensure_ascii=False)`.
    pub fn to_jsonl(&self) -> String {
        let header = Value::Object(vec![
            ("format".to_string(), Value::String(HEADER_FORMAT.to_string())),
            ("version".to_string(), int(HEADER_VERSION)),
        ]);
        let mut out = String::new();
        out.push_str(&pyjson::dumps(&header, true, None));
        out.push('\n');
        for table in TABLE_ORDER {
            for row in self.sorted_rows(table) {
                let line = Value::Object(vec![
                    ("row".to_string(), row.clone()),
                    ("table".to_string(), Value::String(table.to_string())),
                ]);
                out.push_str(&pyjson::dumps(&line, true, None));
                out.push('\n');
            }
        }
        out
    }

    /// Write the canonical JSONL master to `path`.
    pub fn write_jsonl(&self, path: &Path) -> Result<(), String> {
        if let Some(parent) = path.parent() {
            if !parent.as_os_str().is_empty() {
                std::fs::create_dir_all(parent)
                    .map_err(|error| format!("{}: {error}", parent.display()))?;
            }
        }
        std::fs::write(path, self.to_jsonl())
            .map_err(|error| format!("{}: {error}", path.display()))
    }
}

/// Refuse a SQLite master path by name (the DB path is gone).
pub fn refuse_sqlite_path(path: &Path) -> Result<(), String> {
    let lower = path.to_string_lossy().to_ascii_lowercase();
    if lower.ends_with(".db") || lower.ends_with(".sqlite") || lower.ends_with(".sqlite3") {
        return Err(format!(
            "SQLite masters (.db/.sqlite) are gone: the JSONL master is the one authoring \
             authority — pass a .jsonl master instead of {}",
            path.display()
        ));
    }
    Ok(())
}
