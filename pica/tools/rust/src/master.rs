//! Master loading: `.json` masters and picauthor `.jsonl` exports.
//!
//! Port of the retired Python `picapack.load_master` / `load_master_any` and
//! of picauthor's `rows_to_master` (the single JSONL -> master mapping, so the
//! packer cannot diverge from the authoring tool). SQLite is gone (owner
//! decision 2026-12-21, option C): the JSONL master is the one authoring
//! authority, and this loader refuses `.db`/`.sqlite` paths by name.

use std::path::Path;

use json::Value;

use crate::cover::{pack_error, PackError};
use crate::jsonutil::{get, get_int_or_zero, get_str, py_str, truthy};

/// picauthor's `FORMAT_VERSION` — the master dict's declared format.
pub const FORMAT_VERSION: i64 = 2;
/// picauthor's `DEFAULT_ROLES`, in wire order.
pub const DEFAULT_ROLES: [&str; 2] = ["PRODUCER", "WRITER"];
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

/// Load a legacy JSON master (`.json`).
pub fn load_master(path: &Path) -> Result<Value, PackError> {
    let bytes = match std::fs::read(path) {
        Ok(bytes) => bytes,
        Err(error) => return pack_error(format!("{}: {error}", path.display())),
    };
    match json::parse(&bytes) {
        Ok(value) => Ok(value),
        Err(error) => pack_error(format!("{}: {}", path.display(), error.name())),
    }
}

/// Load a master from `.json` (legacy) or `.jsonl` (picauthor review surface).
pub fn load_master_any(path: &Path) -> Result<Value, PackError> {
    let lower = path.to_string_lossy().to_ascii_lowercase();
    if lower.ends_with(".jsonl") {
        return master_from_jsonl(path);
    }
    if lower.ends_with(".db") || lower.ends_with(".sqlite") || lower.ends_with(".sqlite3") {
        return pack_error(
            "SQLite masters (.db/.sqlite) are gone: the JSONL master is the one authoring \
             authority (picauthor --master M.jsonl) — export JSONL and pack that",
        );
    }
    load_master(path)
}

/// Build the packer master from a picauthor JSONL export.
pub fn master_from_jsonl(path: &Path) -> Result<Value, PackError> {
    let text = match std::fs::read_to_string(path) {
        Ok(text) => text,
        Err(error) => return pack_error(format!("{}: {error}", path.display())),
    };
    let mut rows = Vec::new();
    for (index, line) in text.lines().enumerate() {
        let line = line.trim();
        if line.is_empty() {
            continue;
        }
        let value = match json::parse(line.as_bytes()) {
            Ok(value) => value,
            Err(error) => {
                return pack_error(format!(
                    "{}:{}: {}",
                    path.display(),
                    index + 1,
                    error.name()
                ))
            }
        };
        if get(&value, "format").is_some() {
            continue;
        }
        let table = get_str(&value, "table").unwrap_or_default();
        if !TABLE_ORDER.contains(&table.as_str()) {
            return pack_error(format!(
                "{}:{}: unknown table {}",
                path.display(),
                index + 1,
                crate::fold::py_repr(&table)
            ));
        }
        rows.push(value);
    }
    rows_to_master(&rows)
}

fn rows_of<'a>(rows: &'a [Value], table: &str) -> Vec<&'a Value> {
    let mut out = Vec::new();
    for obj in rows {
        if get_str(obj, "table").as_deref() == Some(table) {
            if let Some(row) = get(obj, "row") {
                out.push(row);
            }
        }
    }
    out
}

/// Set a member on an ordered object, replacing an existing key in place
/// (Python dict assignment semantics; `lib-json` preserves duplicates).
fn set_member(members: &mut Vec<(String, Value)>, key: &str, value: Value) {
    if let Some(slot) = members.iter_mut().find(|(k, _)| k == key) {
        slot.1 = value;
    } else {
        members.push((key.to_string(), value));
    }
}

fn id_of(row: &Value) -> i64 {
    get(row, "id").and_then(crate::jsonutil::py_int).unwrap_or(0)
}

fn find_by_id<'a>(rows: &'a [&'a Value], id: i64) -> Option<&'a Value> {
    rows.iter().find(|r| id_of(r) == id).copied()
}

/// The single JSONL-row -> master-dict mapping (picauthor `rows_to_master`).
pub fn rows_to_master(rows: &[Value]) -> Result<Value, PackError> {
    let artists_rows = rows_of(rows, "artist");
    let works_rows = rows_of(rows, "work");
    let asset_rows = rows_of(rows, "asset");
    let tag_rows = rows_of(rows, "tag");
    let recording_rows = rows_of(rows, "recording");
    let work_right_rows = rows_of(rows, "work_right");
    let credit_rows = rows_of(rows, "recording_credit");
    let featuring_rows = rows_of(rows, "recording_featuring");
    let release_rows = rows_of(rows, "release");
    let release_track_rows = rows_of(rows, "release_track");
    let cover_rows = rows_of(rows, "release_cover");
    let recording_tag_rows = rows_of(rows, "recording_tag");

    let artist_name = |id: i64| -> Option<String> {
        find_by_id(&artists_rows, id).and_then(|r| get_str(r, "name"))
    };

    let mut vocabulary: Vec<String> = tag_rows
        .iter()
        .filter_map(|r| get_str(r, "name"))
        .collect();
    vocabulary.sort();

    let mut assets: Vec<String> = asset_rows
        .iter()
        .filter_map(|r| get_str(r, "sha256"))
        .collect();
    assets.sort();

    let mut covers: Vec<(i64, String)> = Vec::new();
    for r in &cover_rows {
        let release_id = get(r, "release_id").and_then(crate::jsonutil::py_int).unwrap_or(0);
        if let Some(sha) = get_str(r, "cover_sha256") {
            covers.push((release_id, sha));
        }
    }

    let mut ordered_tracks: Vec<&Value> = release_track_rows.clone();
    ordered_tracks.sort_by_key(|r| id_of(r));

    let mut tracks: Vec<Value> = Vec::new();
    for rt in ordered_tracks {
        let rec_id = get_int_or_zero(rt, "recording_id");
        let rel_id = get_int_or_zero(rt, "release_id");
        let Some(rec) = find_by_id(&recording_rows, rec_id) else {
            continue;
        };
        let Some(rel) = find_by_id(&release_rows, rel_id) else {
            continue;
        };
        let work = match get(rec, "work_id") {
            Some(v) if truthy(Some(v)) => {
                let wid = crate::jsonutil::py_int(v).unwrap_or(0);
                find_by_id(&works_rows, wid)
            }
            _ => None,
        };
        let artist_id = get_int_or_zero(rec, "artist_id");
        let artist = artist_name(artist_id).unwrap_or_default();
        let mut featurings: Vec<&Value> = featuring_rows
            .iter()
            .filter(|f| get_int_or_zero(f, "recording_id") == rec_id)
            .copied()
            .collect();
        featurings.sort_by_key(|f| get_int_or_zero(f, "pos"));
        let mut feat_names: Vec<String> = Vec::new();
        for f in featurings {
            let fid = get_int_or_zero(f, "artist_id");
            if let Some(name) = artist_name(fid) {
                if name != artist {
                    feat_names.push(name);
                }
            }
        }

        let mut seen: Vec<(String, String)> = Vec::new();
        let mut credits: Vec<(String, String)> = Vec::new();
        let mut rec_credits: Vec<&Value> = credit_rows
            .iter()
            .filter(|c| get_int_or_zero(c, "recording_id") == rec_id)
            .copied()
            .collect();
        rec_credits.sort_by(|a, b| {
            let ka = (
                get_str(a, "role").unwrap_or_default(),
                get_str(a, "name").unwrap_or_default(),
            );
            let kb = (
                get_str(b, "role").unwrap_or_default(),
                get_str(b, "name").unwrap_or_default(),
            );
            ka.cmp(&kb)
        });
        for c in rec_credits {
            let role = get_str(c, "role").unwrap_or_default();
            let name = get_str(c, "name").unwrap_or_default();
            let key = (role.clone(), name.clone());
            if !seen.contains(&key) {
                seen.push(key);
                credits.push((role, name));
            }
        }
        let work_id = match get(rec, "work_id") {
            Some(v) if truthy(Some(v)) => crate::jsonutil::py_int(v).unwrap_or(0),
            _ => 0,
        };
        let mut rights_rows: Vec<&Value> = work_right_rows
            .iter()
            .filter(|w| get_int_or_zero(w, "work_id") == work_id)
            .copied()
            .collect();
        rights_rows.sort_by(|a, b| {
            get_str(a, "writer")
                .unwrap_or_default()
                .cmp(&get_str(b, "writer").unwrap_or_default())
        });
        for wr in &rights_rows {
            let writer = get_str(wr, "writer").unwrap_or_default();
            let key = ("WRITER".to_string(), writer.clone());
            if !seen.contains(&key) {
                seen.push(key);
                credits.push(("WRITER".to_string(), writer));
            }
        }

        let mut tags: Vec<String> = recording_tag_rows
            .iter()
            .filter(|t| get_int_or_zero(t, "recording_id") == rec_id)
            .filter_map(|t| get_str(t, "tag"))
            .collect();
        tags.sort();

        let mut artists: Vec<String> = Vec::new();
        if !artist.is_empty() {
            artists.push(artist.clone());
        }
        artists.extend(feat_names);

        let mut members: Vec<(String, Value)> = Vec::new();
        members.push(("id".into(), Value::Number(json::Number::Raw(
            id_of(rt).to_string(),
        ))));
        members.push((
            "title".into(),
            Value::String(get_str(rec, "title").unwrap_or_default()),
        ));
        members.push(("line".into(), Value::String(artist.clone())));
        members.push((
            "track_no".into(),
            Value::Number(json::Number::Raw(get_int_or_zero(rt, "track_no").to_string())),
        ));
        members.push((
            "duration_s".into(),
            Value::Number(json::Number::Raw(
                get_int_or_zero(rec, "duration_s").to_string(),
            )),
        ));
        members.push(("album_id".into(), Value::Number(json::Number::Raw(id_of(rel).to_string()))));
        let artist_value = match get(rec, "artist_id") {
            Some(v) if truthy(Some(v)) => crate::jsonutil::py_int(v).unwrap_or(0),
            _ => 0,
        };
        members.push(("artist_id".into(), Value::Number(json::Number::Raw(artist_value.to_string()))));
        members.push(("art".into(), Value::Number(json::Number::Raw("0".into()))));
        members.push(("audio".into(), Value::Number(json::Number::Raw("0".into()))));
        members.push((
            "artists".into(),
            Value::Array(artists.into_iter().map(Value::String).collect()),
        ));
        members.push((
            "credits".into(),
            Value::Array(
                credits
                    .into_iter()
                    .map(|(role, name)| {
                        Value::Object(vec![
                            ("role".into(), Value::String(role)),
                            ("name".into(), Value::String(name)),
                        ])
                    })
                    .collect(),
            ),
        ));
        members.push((
            "label".into(),
            Value::String(get_str(rel, "label").unwrap_or_default()),
        ));
        members.push((
            "isrc".into(),
            Value::String(get_str(rec, "isrc").unwrap_or_default()),
        ));
        members.push((
            "iswc".into(),
            Value::String(
                work.and_then(|w| get_str(w, "iswc"))
                    .unwrap_or_default(),
            ),
        ));
        members.push((
            "tags".into(),
            Value::Array(tags.into_iter().map(Value::String).collect()),
        ));

        if let Some(y) = get(rel, "y") {
            if truthy(Some(y)) {
                let y = crate::jsonutil::py_int(y).unwrap_or(0);
                let m = match get(rel, "m") {
                    Some(v) if truthy(Some(v)) => crate::jsonutil::py_int(v).unwrap_or(1),
                    _ => 1,
                };
                let d = match get(rel, "d") {
                    Some(v) if truthy(Some(v)) => crate::jsonutil::py_int(v).unwrap_or(1),
                    _ => 1,
                };
                members.push((
                    "released".into(),
                    Value::Object(vec![
                        ("y".into(), Value::Number(json::Number::Raw(y.to_string()))),
                        ("m".into(), Value::Number(json::Number::Raw(m.to_string()))),
                        ("d".into(), Value::Number(json::Number::Raw(d.to_string()))),
                    ]),
                ));
            }
        }

        if !rights_rows.is_empty() {
            let rights: Vec<Value> = rights_rows
                .iter()
                .map(|w| {
                    Value::Object(vec![
                        (
                            "writer".into(),
                            Value::String(get_str(w, "writer").unwrap_or_default()),
                        ),
                        (
                            "share".into(),
                            Value::Number(json::Number::Raw(
                                get_int_or_zero(w, "share").to_string(),
                            )),
                        ),
                    ])
                })
                .collect();
            members.push(("rights".into(), Value::Array(rights)));
        }

        if let Some(sha) = get_str(rec, "audio_sha256") {
            if !sha.is_empty() {
                let id = content_asset_id(&sha)?;
                set_member(&mut members, "audio_sha256", Value::String(sha));
                set_member(
                    &mut members,
                    "audio",
                    Value::Number(json::Number::Raw(id.to_string())),
                );
            }
        }
        for key in ["audio_codec", "audio_sample_rate", "audio_channels"] {
            if let Some(v) = get(rec, key) {
                if !matches!(v, Value::Null) {
                    members.push((key.to_string(), v.clone()));
                }
            }
        }
        tracks.push(Value::Object(members));
    }
    tracks.sort_by_key(|t| get(t, "id").and_then(crate::jsonutil::py_int).unwrap_or(0));

    let mut release_list: Vec<&Value> = release_rows.clone();
    release_list.sort_by_key(|r| id_of(r));
    let releases: Vec<Value> = release_list
        .iter()
        .map(|r| {
            let id = id_of(r);
            let mut members = vec![
                ("id".to_string(), Value::Number(json::Number::Raw(id.to_string()))),
                (
                    "title".to_string(),
                    Value::String(get_str(r, "title").unwrap_or_default()),
                ),
            ];
            if let Some((_, sha)) = covers.iter().find(|(rid, _)| *rid == id) {
                members.push(("cover_sha256".to_string(), Value::String(sha.clone())));
            }
            Value::Object(members)
        })
        .collect();

    Ok(Value::Object(vec![
        (
            "format_version".into(),
            Value::Number(json::Number::Raw(FORMAT_VERSION.to_string())),
        ),
        (
            "vocabulary".into(),
            Value::Array(vocabulary.into_iter().map(Value::String).collect()),
        ),
        (
            "roles".into(),
            Value::Array(
                DEFAULT_ROLES
                    .iter()
                    .map(|r| Value::String((*r).to_string()))
                    .collect(),
            ),
        ),
        ("releases".into(), Value::Array(releases)),
        ("tracks".into(), Value::Array(tracks)),
        (
            "assets".into(),
            Value::Array(assets.into_iter().map(Value::String).collect()),
        ),
    ]))
}

/// picauthor's `content_asset_id`: the u32 asset id is the hash's first four
/// bytes, big-endian; 0 is not allowed (0 means "no audio").
pub fn content_asset_id(sha256_hex: &str) -> Result<u32, PackError> {
    if sha256_hex.len() != 64 {
        return pack_error(format!(
            "asset id needs a full sha256, got {}",
            if sha256_hex.is_empty() {
                "None".to_string()
            } else {
                crate::fold::py_repr(sha256_hex)
            }
        ));
    }
    let value = u32::from_str_radix(&sha256_hex[..8], 16).unwrap_or(0);
    if value == 0 {
        return pack_error(format!(
            "sha256 {sha256_hex} begins 00000000: it cannot carry a non-zero asset id, and \
             0 means 'no audio'. Re-encode or choose different bytes."
        ));
    }
    Ok(value)
}

/// `str(value)` for refusal text (re-exported for pack.rs).
pub fn value_str(value: &Value) -> String {
    py_str(value)
}
