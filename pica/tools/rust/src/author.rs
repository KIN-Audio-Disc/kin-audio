//! The JSONL authoring path: Discogs fixture → master rows, the pre-pack
//! integrity gates, and the JSONL export/import merge.
//!
//! Port of `tools/picauthor/picauthor.py` with SQLite removed (owner decision
//! 2026-12-21, option C). The master is the JSONL file ([`crate::rows::Master`])
//! — the one authoring authority — and every command mutates that store and
//! writes it back canonically. There are no migrations and no `.db`.
//!
//! Offline only: the Python `--online` fetch is dropped (the recorded fixtures
//! under `fixtures/discogs/` are committed). Every mapping rule — audio-track
//! filtering, UPC extraction, writer/producer/featuring roles, the even share
//! split, the deterministic fixture hashes, the per-release audio descriptor —
//! is ported verbatim so `seed-all` reproduces the committed ids and rows.

use std::collections::BTreeMap;
use std::path::{Path, PathBuf};

use json::Value;

use crate::fold::py_repr;
use crate::jsonutil::{as_array, get, py_int, py_str};
use crate::rows::{self, Master};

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

fn sha256_hex(bytes: &[u8]) -> String {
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

fn arr<'a>(obj: &'a Value, key: &str) -> &'a [Value] {
    as_array(get(obj, key))
}

/// `str(obj.get(key, ""))` with absent/null as the empty string.
fn text_or_empty(obj: &Value, key: &str) -> String {
    match get(obj, key) {
        None | Some(Value::Null) => String::new(),
        Some(v) => py_str(v),
    }
}

fn truthy_value(value: Option<&Value>) -> bool {
    crate::jsonutil::truthy(value)
}

// ---- Discogs -> master mapping rules (CATALOG.md §12.5) ----

pub fn is_writer_role(role: &str) -> bool {
    let r = role.to_lowercase();
    r.contains("writ") || r.contains("words by") || r.contains("compos") || r.contains("lyric")
}

pub fn is_producer_role(role: &str) -> bool {
    role.to_lowercase().contains("producer")
}

pub fn is_featuring_role(role: &str) -> bool {
    role.to_lowercase().contains("feat")
}

fn role_of(entry: &Value) -> String {
    match get(entry, "role") {
        None | Some(Value::Null) => String::new(),
        Some(v) => py_str(v),
    }
}

/// The tracklist entries that are audio: structural rows (`type_` not
/// `track`) and non-audio data sessions are skipped deterministically.
pub fn audio_tracks(data: &Value) -> Vec<&Value> {
    let mut out = Vec::new();
    for track in arr(data, "tracklist") {
        let kind = match get(track, "type_") {
            None => "track".to_string(),
            Some(v) => py_str(v),
        };
        if kind.to_lowercase() != "track" {
            continue;
        }
        let position = match get(track, "position") {
            None | Some(Value::Null) => String::new(),
            Some(v) => py_str(v),
        };
        if NON_AUDIO_POSITIONS.contains(&position.trim().to_lowercase().as_str()) {
            continue;
        }
        out.push(track);
    }
    out
}

/// UPC: a typed UPC identifier verbatim, else a Barcode identifier whose
/// digits are 12 or 13 long; `None` where absent.
pub fn extract_upc(data: &Value) -> Option<String> {
    let identifiers = arr(data, "identifiers");
    for ident in identifiers {
        if text_or_empty(ident, "type").to_uppercase() == "UPC" {
            return Some(match get(ident, "value") {
                None | Some(Value::Null) => "None".to_string(),
                Some(v) => py_str(v),
            });
        }
    }
    for ident in identifiers {
        if text_or_empty(ident, "type").to_uppercase() == "BARCODE" {
            let raw = match get(ident, "value") {
                None | Some(Value::Null) => String::new(),
                Some(v) => py_str(v),
            };
            let digits: String = raw.chars().filter(|c| c.is_ascii_digit()).collect();
            if digits.len() == 12 || digits.len() == 13 {
                return Some(digits);
            }
        }
    }
    None
}

/// The release's primary image URI (first `type == primary`, else the first
/// image with a URI).
pub fn primary_image_uri(data: &Value) -> Option<String> {
    let images = arr(data, "images");
    for image in images {
        let kind = text_or_empty(image, "type").to_lowercase();
        if kind == "primary" && truthy_value(get(image, "uri")) {
            return Some(py_str(get(image, "uri").unwrap()));
        }
    }
    for image in images {
        if truthy_value(get(image, "uri")) {
            return Some(py_str(get(image, "uri").unwrap()));
        }
    }
    None
}

/// Stand-in content key for a cover with no vendored JPEG.
pub fn fixture_cover_sha256(uri: &str) -> String {
    sha256_hex(format!("pica-fixture-cover:{uri}").as_bytes())
}

/// `(sha256, bytes, path)` for a vendored cover, or `None` when absent.
pub fn vendored_cover(slug: &str) -> Option<(String, i64, String)> {
    let path = pica_root()
        .join("fixtures")
        .join("cover")
        .join(format!("{slug}.jpg"));
    if !path.is_file() {
        return None;
    }
    let data = std::fs::read(&path).ok()?;
    let len = data.len() as i64;
    Some((
        sha256_hex(&data),
        len,
        format!("fixtures/cover/{slug}.jpg"),
    ))
}

/// Split 100 over `n` writers as evenly as possible: the alphabetically-first
/// writers take the +1s.
pub fn split_shares(n: usize) -> Vec<i64> {
    let base = 100 / n as i64;
    let rem = 100 % n as i64;
    (0..n as i64)
        .map(|i| if i < rem { base + 1 } else { base })
        .collect()
}

/// Trim, drop empties, dedupe preserving first-seen order.
pub fn ordered_unique(names: impl IntoIterator<Item = String>) -> Vec<String> {
    let mut seen: Vec<String> = Vec::new();
    let mut out: Vec<String> = Vec::new();
    for name in names {
        let name = name.trim().to_string();
        if name.is_empty() || seen.contains(&name) {
            continue;
        }
        seen.push(name.clone());
        out.push(name);
    }
    out
}

/// `'m:ss'` -> seconds; refuses garbage with the Python tool's message.
pub fn parse_duration(value: &Value) -> Result<i64, String> {
    let text = match value {
        Value::Null => "None".to_string(),
        other => py_str(other),
    };
    let bad = || format!("bad Discogs duration {}", repr_value(value));
    let parts: Vec<&str> = text.trim().split(':').collect();
    if parts.len() == 2 {
        let a: i64 = parts[0].trim().parse().map_err(|_| bad())?;
        let b: i64 = parts[1].trim().parse().map_err(|_| bad())?;
        return Ok(a * 60 + b);
    }
    parts[0].trim().parse::<i64>().map_err(|_| bad())
}

/// The channel count the recorded fixture states: Mono -> 1, otherwise the
/// stereo descriptor. A fixture stating both is refused.
pub fn fixture_audio_channels(data: &Value) -> Result<i64, String> {
    let mut mono = false;
    let mut stereo = false;
    for fmt in arr(data, "formats") {
        for desc in arr(fmt, "descriptions") {
            let token = match desc {
                Value::Null => String::new(),
                other => py_str(other).trim().to_lowercase(),
            };
            mono = mono || token == "mono";
            stereo = stereo || token == "stereo";
        }
    }
    if mono && stereo {
        return Err(format!(
            "release {} states both Mono and Stereo in formats[].descriptions; \
             the channel count would mean two things at once",
            repr_value(get(data, "id").unwrap_or(&Value::Null))
        ));
    }
    Ok(if mono { 1 } else { FIXTURE_AUDIO_CHANNELS })
}

/// Deterministic stand-in content hash for fixture audio, keyed on ISRC.
pub fn fixture_audio_sha256(isrc: &str) -> String {
    sha256_hex(format!("pica-fixture-audio:{isrc}").as_bytes())
}

fn get_or_create_artist(master: &mut Master, name: &str) -> i64 {
    if let Some(row) = master.find("artist", |r| rows::row_str(r, "name").as_deref() == Some(name)) {
        return rows::row_int(row, "id").unwrap_or(0);
    }
    let id = master.next_id("artist");
    master.insert(
        "artist",
        rows::object(vec![
            ("id", rows::int(id)),
            ("name", rows::str_value(name)),
        ]),
    );
    id
}

/// Delete a recording (and its credits/tags/featurings, plus its work and
/// rights when nothing else references the work) once no release_track row
/// points at it.
fn gc_recording(master: &mut Master, recording_id: i64) {
    if master
        .rows("release_track")
        .iter()
        .any(|r| rows::row_int(r, "recording_id") == Some(recording_id))
    {
        return;
    }
    let work_id = master
        .find("recording", |r| rows::row_int(r, "id") == Some(recording_id))
        .and_then(|r| rows::row_int(r, "work_id"));
    master.delete_where("recording_credit", |r| {
        rows::row_int(r, "recording_id") == Some(recording_id)
    });
    master.delete_where("recording_tag", |r| {
        rows::row_int(r, "recording_id") == Some(recording_id)
    });
    master.delete_where("recording_featuring", |r| {
        rows::row_int(r, "recording_id") == Some(recording_id)
    });
    master.delete_where("recording", |r| rows::row_int(r, "id") == Some(recording_id));
    if let Some(work_id) = work_id {
        let still = master
            .rows("recording")
            .iter()
            .any(|r| rows::row_int(r, "work_id") == Some(work_id));
        if !still {
            master.delete_where("work_right", |r| rows::row_int(r, "work_id") == Some(work_id));
            master.delete_where("work", |r| rows::row_int(r, "id") == Some(work_id));
        }
    }
}

fn track_extraartist_names(track: &Value, predicate: impl Fn(&str) -> bool) -> Vec<String> {
    arr(track, "extraartists")
        .iter()
        .filter(|x| predicate(&role_of(x)))
        .map(|x| text_or_empty(x, "name"))
        .collect()
}

/// Upsert one Discogs release payload into the master. Idempotent: re-running
/// reuses the same release/recording/work ids (recordings are matched on ISRC
/// where present, else on this release's track position), so a re-seed writes
/// byte-identical JSONL. Returns the release id.
pub fn seed_release(
    master: &mut Master,
    data: &Value,
    cover_slug: Option<&str>,
) -> Result<i64, String> {
    let Some(discogs_value) = get(data, "id").filter(|v| !matches!(v, Value::Null)) else {
        return Err("Discogs payload has no release id".to_string());
    };
    let discogs_id = py_int(discogs_value)
        .ok_or_else(|| format!("Discogs payload has a non-integer id {}", repr_value(discogs_value)))?;

    let labels = arr(data, "labels");
    let label: Option<String> = if let Some(first) = labels.first() {
        match get(first, "name") {
            None | Some(Value::Null) => None,
            Some(v) => Some(py_str(v)),
        }
    } else {
        None
    };
    let upc = extract_upc(data);
    let released = match get(data, "released") {
        Some(v) if truthy_value(Some(v)) => py_str(v),
        _ => String::new(),
    };
    let parts: Vec<&str> = released.split('-').collect();
    let parsed_date: Option<(i64, i64, i64)> = if parts.len() == 3 {
        match (
            parts[0].trim().parse::<i64>(),
            parts[1].trim().parse::<i64>(),
            parts[2].trim().parse::<i64>(),
        ) {
            (Ok(y), Ok(m), Ok(d)) => Some((y, m, d)),
            _ => None,
        }
    } else {
        None
    };
    let (y, m, d): (Option<i64>, Option<i64>, Option<i64>) = match parsed_date {
        Some((y, m, d)) => (Some(y), Some(m), Some(d)),
        None => (
            get(data, "year").filter(|v| !matches!(v, Value::Null)).and_then(py_int),
            None,
            None,
        ),
    };

    let release_writers = ordered_unique(track_extraartist_names(data, is_writer_role));
    let release_producers = ordered_unique(track_extraartist_names(data, is_producer_role));

    let audio_codec = FIXTURE_AUDIO_CODEC.to_string();
    let audio_sample_rate = FIXTURE_AUDIO_SAMPLE_RATE;
    let audio_channels = fixture_audio_channels(data)?;

    let release_id = match master
        .find_index("release", |r| {
            rows::row_int(r, "discogs_release_id") == Some(discogs_id)
        }) {
        Some(index) => {
            let row = &mut master.rows_mut("release")[index];
            rows::set(row, "title", rows::str_value(&text_or_empty(data, "title")));
            rows::set(row, "upc", rows::opt_str(upc.as_deref()));
            rows::set(row, "label", rows::opt_str(label.as_deref()));
            rows::set(row, "y", rows::opt_int(y));
            rows::set(row, "m", rows::opt_int(m));
            rows::set(row, "d", rows::opt_int(d));
            rows::row_int(row, "id").unwrap_or(0)
        }
        None => {
            let id = master.next_id("release");
            master.insert(
                "release",
                rows::object(vec![
                    ("id", rows::int(id)),
                    ("title", rows::str_value(&text_or_empty(data, "title"))),
                    ("upc", rows::opt_str(upc.as_deref())),
                    ("discogs_release_id", rows::int(discogs_id)),
                    ("label", rows::opt_str(label.as_deref())),
                    ("y", rows::opt_int(y)),
                    ("m", rows::opt_int(m)),
                    ("d", rows::opt_int(d)),
                ]),
            );
            id
        }
    };

    // Controlled vocabulary rows the fixture needs.
    for bucket in ["genres", "styles"] {
        for raw in arr(data, bucket) {
            let tag = match raw {
                Value::Null => String::new(),
                other => py_str(other),
            }
            .trim()
            .to_lowercase();
            if !tag.is_empty() {
                master.insert_or_ignore(
                    "tag",
                    rows::object(vec![("name", rows::str_value(&tag))]),
                );
            }
        }
    }

    if let Some(uri) = primary_image_uri(data) {
        let slug = cover_slug
            .map(|s| s.to_string())
            .unwrap_or_else(|| format!("discogs-{discogs_id}"));
        let (sha, nbytes, asset_path) = match vendored_cover(&slug) {
            Some(found) => found,
            None => (fixture_cover_sha256(&uri), 0, format!("fixture/cover/{slug}.jpg")),
        };
        master.insert_or_ignore(
            "asset",
            rows::object(vec![
                ("sha256", rows::str_value(&sha)),
                ("path", rows::str_value(&asset_path)),
                ("bytes", rows::int(nbytes)),
            ]),
        );
        master.insert_or_replace(
            "release_cover",
            rows::object(vec![
                ("release_id", rows::int(release_id)),
                ("cover_sha256", rows::str_value(&sha)),
            ]),
        );
    }

    let old_tracks: BTreeMap<i64, (i64, i64)> = master
        .rows("release_track")
        .iter()
        .filter(|r| rows::row_int(r, "release_id") == Some(release_id))
        .filter_map(|r| {
            Some((
                rows::row_int(r, "track_no")?,
                (rows::row_int(r, "id")?, rows::row_int(r, "recording_id")?),
            ))
        })
        .collect();
    let mut seen_track_nos: Vec<i64> = Vec::new();

    let tracks = audio_tracks(data);
    for (index, tr) in tracks.iter().enumerate() {
        let i = (index + 1) as i64;
        let mut isrc: Option<String> = None;
        let mut iswc: Option<String> = None;
        for ident in arr(tr, "identifiers") {
            let kind = text_or_empty(ident, "type").to_uppercase();
            let value = get(ident, "value").map(|v| match v {
                Value::Null => "None".to_string(),
                other => py_str(other),
            });
            if kind == "ISRC" {
                isrc = value;
            } else if kind == "ISWC" {
                iswc = value;
            }
        }
        let artists: Vec<String> = arr(tr, "artists")
            .iter()
            .map(|a| text_or_empty(a, "name"))
            .collect();
        let main_artist = if !artists.is_empty() {
            artists[0].clone()
        } else {
            arr(data, "artists")
                .first()
                .map(|a| text_or_empty(a, "name"))
                .unwrap_or_default()
        };
        let artist_id = get_or_create_artist(master, &main_artist);

        let mut writer_names = track_extraartist_names(tr, is_writer_role);
        writer_names.extend(release_writers.iter().cloned());
        let writers = ordered_unique(writer_names);
        let mut producer_names = track_extraartist_names(tr, is_producer_role);
        producer_names.extend(release_producers.iter().cloned());
        let producers = ordered_unique(producer_names);
        let mut featuring_names: Vec<String> = artists.iter().skip(1).cloned().collect();
        featuring_names.extend(
            arr(tr, "extraartists")
                .iter()
                .filter(|x| {
                    let role = role_of(x);
                    !is_writer_role(&role) && !is_producer_role(&role) && is_featuring_role(&role)
                })
                .map(|x| text_or_empty(x, "name")),
        );
        let featurings: Vec<String> = ordered_unique(featuring_names)
            .into_iter()
            .filter(|name| name != &main_artist)
            .collect();

        let old = old_tracks.get(&i).copied();
        let old_recording_id = old.map(|(_, rec)| rec);
        let old_work_id = old_recording_id.and_then(|rec_id| {
            master
                .find("recording", |r| rows::row_int(r, "id") == Some(rec_id))
                .and_then(|r| rows::row_int(r, "work_id"))
        });

        let iswc_truthy = iswc.as_deref().map(|s| !s.is_empty()).unwrap_or(false);
        let mut work_id: Option<i64> = None;
        if iswc_truthy || !writers.is_empty() {
            let work_title = text_or_empty(tr, "title");
            if iswc_truthy {
                let iswc_text = iswc.clone().unwrap_or_default();
                if let Some(found) = master
                    .find_index("work", |r| {
                        rows::row_str(r, "iswc").as_deref() == Some(iswc_text.as_str())
                    })
                {
                    let row = &mut master.rows_mut("work")[found];
                    rows::set(row, "title", rows::str_value(&work_title));
                    rows::set(row, "iswc", rows::opt_str(iswc.as_deref()));
                    work_id = rows::row_int(row, "id");
                }
            }
            if work_id.is_none() && old_work_id.is_some() && old_recording_id.is_some() {
                let wid = old_work_id.unwrap();
                if let Some(found) = master
                    .find_index("work", |r| rows::row_int(r, "id") == Some(wid))
                {
                    let row = &mut master.rows_mut("work")[found];
                    rows::set(row, "title", rows::str_value(&work_title));
                    rows::set(row, "iswc", rows::opt_str(iswc.as_deref()));
                    work_id = Some(wid);
                }
            }
            if work_id.is_none() {
                let id = master.next_id("work");
                master.insert(
                    "work",
                    rows::object(vec![
                        ("id", rows::int(id)),
                        ("title", rows::str_value(&work_title)),
                        ("iswc", rows::opt_str(iswc.as_deref())),
                    ]),
                );
                work_id = Some(id);
            }
            let wid = work_id.unwrap();
            master.delete_where("work_right", |r| rows::row_int(r, "work_id") == Some(wid));
            if !writers.is_empty() {
                let mut sorted_writers = writers.clone();
                sorted_writers.sort();
                let shares = split_shares(sorted_writers.len());
                for (writer, share) in sorted_writers.iter().zip(shares) {
                    master.insert(
                        "work_right",
                        rows::object(vec![
                            ("work_id", rows::int(wid)),
                            ("writer", rows::str_value(writer)),
                            ("share", rows::int(share)),
                        ]),
                    );
                }
            }
        }

        let duration_s = parse_duration(get(tr, "duration").unwrap_or(&Value::Null))?;
        let sha: Option<String> = match isrc.as_deref() {
            Some(code) if !code.is_empty() => Some(fixture_audio_sha256(code)),
            _ => None,
        };
        if let Some(ref sha) = sha {
            let code = isrc.clone().unwrap_or_default();
            master.insert_or_ignore(
                "asset",
                rows::object(vec![
                    ("sha256", rows::str_value(sha)),
                    ("path", rows::str_value(&format!("fixture/{code}.wav"))),
                    (
                        "bytes",
                        rows::int(
                            duration_s
                                * audio_sample_rate
                                * audio_channels
                                * FIXTURE_PCM_BYTES_PER_SAMPLE,
                        ),
                    ),
                ]),
            );
        }
        let audio_fields = |row: &mut Value| {
            rows::set(row, "work_id", rows::opt_int(work_id));
            rows::set(row, "artist_id", rows::int(artist_id));
            rows::set(row, "title", rows::str_value(&text_or_empty(tr, "title")));
            rows::set(row, "isrc", rows::opt_str(isrc.as_deref()));
            rows::set(row, "duration_s", rows::int(duration_s));
            rows::set(row, "audio_sha256", rows::opt_str(sha.as_deref()));
            rows::set(row, "audio_codec", rows::str_value(&audio_codec));
            rows::set(row, "audio_sample_rate", rows::int(audio_sample_rate));
            rows::set(row, "audio_channels", rows::int(audio_channels));
        };

        let by_isrc = match isrc.as_deref() {
            Some(code) if !code.is_empty() => master
                .find_index("recording", |r| {
                    rows::row_str(r, "isrc").as_deref() == Some(code)
                }),
            _ => None,
        };
        let recording_id = if let Some(found) = by_isrc {
            let row = &mut master.rows_mut("recording")[found];
            audio_fields(row);
            rows::row_int(row, "id").unwrap_or(0)
        } else if let Some(rec_id) = old_recording_id {
            if let Some(found) = master
                .find_index("recording", |r| rows::row_int(r, "id") == Some(rec_id))
            {
                let row = &mut master.rows_mut("recording")[found];
                audio_fields(row);
                rows::row_int(row, "id").unwrap_or(rec_id)
            } else {
                let id = master.next_id("recording");
                let mut row = rows::object(vec![
                    ("id", rows::int(id)),
                    ("work_id", rows::null()),
                    ("artist_id", rows::null()),
                    ("title", rows::null()),
                    ("isrc", rows::null()),
                    ("duration_s", rows::int(0)),
                    ("audio_sha256", rows::null()),
                    ("audio_codec", rows::null()),
                    ("audio_sample_rate", rows::null()),
                    ("audio_channels", rows::null()),
                ]);
                audio_fields(&mut row);
                master.insert("recording", row);
                id
            }
        } else {
            let id = master.next_id("recording");
            let mut row = rows::object(vec![
                ("id", rows::int(id)),
                ("work_id", rows::null()),
                ("artist_id", rows::null()),
                ("title", rows::null()),
                ("isrc", rows::null()),
                ("duration_s", rows::int(0)),
                ("audio_sha256", rows::null()),
                ("audio_codec", rows::null()),
                ("audio_sample_rate", rows::null()),
                ("audio_channels", rows::null()),
            ]);
            audio_fields(&mut row);
            master.insert("recording", row);
            id
        };

        if let Some(old_work_id) = old_work_id {
            if Some(old_work_id) != work_id {
                let still = master
                    .rows("recording")
                    .iter()
                    .any(|r| rows::row_int(r, "work_id") == Some(old_work_id));
                if !still {
                    master.delete_where("work_right", |r| {
                        rows::row_int(r, "work_id") == Some(old_work_id)
                    });
                    master.delete_where("work", |r| rows::row_int(r, "id") == Some(old_work_id));
                }
            }
        }

        master.delete_where("recording_credit", |r| {
            rows::row_int(r, "recording_id") == Some(recording_id)
        });
        master.delete_where("recording_tag", |r| {
            rows::row_int(r, "recording_id") == Some(recording_id)
        });
        master.delete_where("recording_featuring", |r| {
            rows::row_int(r, "recording_id") == Some(recording_id)
        });
        for name in &producers {
            master.insert(
                "recording_credit",
                rows::object(vec![
                    ("recording_id", rows::int(recording_id)),
                    ("role", rows::str_value("PRODUCER")),
                    ("name", rows::str_value(name)),
                ]),
            );
        }
        for (pos, name) in featurings.iter().enumerate() {
            let feat_id = get_or_create_artist(master, name);
            master.insert(
                "recording_featuring",
                rows::object(vec![
                    ("recording_id", rows::int(recording_id)),
                    ("pos", rows::int(pos as i64)),
                    ("artist_id", rows::int(feat_id)),
                ]),
            );
        }
        for bucket in ["genres", "styles"] {
            for raw in arr(data, bucket) {
                let tag = match raw {
                    Value::Null => String::new(),
                    other => py_str(other),
                }
                .trim()
                .to_lowercase();
                if !tag.is_empty() {
                    master.insert_or_ignore(
                        "recording_tag",
                        rows::object(vec![
                            ("recording_id", rows::int(recording_id)),
                            ("tag", rows::str_value(&tag)),
                        ]),
                    );
                }
            }
        }
        seen_track_nos.push(i);
        if let Some((rt_id, _)) = old {
            if let Some(found) = master
                .find_index("release_track", |r| rows::row_int(r, "id") == Some(rt_id))
            {
                rows::set(
                    &mut master.rows_mut("release_track")[found],
                    "recording_id",
                    rows::int(recording_id),
                );
            }
        } else {
            let rt_id = master.next_id("release_track");
            master.insert(
                "release_track",
                rows::object(vec![
                    ("id", rows::int(rt_id)),
                    ("release_id", rows::int(release_id)),
                    ("recording_id", rows::int(recording_id)),
                    ("track_no", rows::int(i)),
                ]),
            );
        }
    }

    for (track_no, (rt_id, rec_id)) in old_tracks {
        if !seen_track_nos.contains(&track_no) {
            master.delete_where("release_track", |r| rows::row_int(r, "id") == Some(rt_id));
            gc_recording(master, rec_id);
        }
    }
    Ok(release_id)
}

/// Cover-slug for a fixture file: `seed-<slug>.json` -> `<slug>`.
pub fn fixture_slug(fixture_path: &Path) -> String {
    let stem = fixture_path
        .file_stem()
        .map(|s| s.to_string_lossy().into_owned())
        .unwrap_or_default();
    if let Some(rest) = stem.strip_prefix("seed-") {
        rest.to_string()
    } else {
        stem
    }
}

/// Seed from a recorded Discogs fixture (offline; there is no `--online`).
pub fn seed_fixture(
    master: &mut Master,
    fixture_path: &Path,
    cover_slug: Option<&str>,
) -> Result<i64, String> {
    let text = std::fs::read_to_string(fixture_path)
        .map_err(|error| format!("{}: {error}", fixture_path.display()))?;
    let data = json::parse(text.as_bytes())
        .map_err(|error| format!("{}: {}", fixture_path.display(), error.name()))?;
    let slug = cover_slug
        .map(|s| s.to_string())
        .unwrap_or_else(|| fixture_slug(fixture_path));
    seed_release(master, &data, Some(&slug))
}

/// Seed every `seed-*.json` in `seed_dir` in sorted order (the full catalog).
/// Returns `(slug, release_id)` pairs in seeding order. Offline: no network.
pub fn seed_catalog_dir(
    master: &mut Master,
    seed_dir: &Path,
) -> Result<Vec<(String, i64)>, String> {
    let mut names: Vec<String> = Vec::new();
    let entries = std::fs::read_dir(seed_dir)
        .map_err(|error| format!("{}: {error}", seed_dir.display()))?;
    for entry in entries.flatten() {
        let name = entry.file_name().to_string_lossy().into_owned();
        if name.starts_with("seed-") && name.ends_with(".json") {
            names.push(name);
        }
    }
    names.sort();
    if names.is_empty() {
        return Err(format!(
            "no seed-*.json fixtures in {}",
            seed_dir.display()
        ));
    }
    let mut seeded = Vec::new();
    for name in names {
        let path = seed_dir.join(&name);
        let slug = fixture_slug(&path);
        let release_id = seed_fixture(master, &path, Some(&slug))?;
        seeded.push((slug, release_id));
    }
    Ok(seeded)
}

// --------------------------------------------------------------------------
// Integrity gates (run BEFORE packing; every refusal is named)
// --------------------------------------------------------------------------

fn string_form(value: &Value) -> String {
    match value {
        Value::String(s) => s.clone(),
        other => py_str(other),
    }
}

/// Every pre-pack integrity refusal for the master, in the Python tool's
/// order; `[]` means the master may pack.
pub fn check(master: &Master) -> Vec<String> {
    let mut errors: Vec<String> = Vec::new();

    // 1. duplicate ISRC (case-insensitive), grouped by UPPER(isrc).
    let mut groups: BTreeMap<String, Vec<i64>> = BTreeMap::new();
    for row in master.rows("recording") {
        if let Some(isrc) = rows::row_str(row, "isrc") {
            if !isrc.is_empty() {
                groups
                    .entry(isrc.to_ascii_uppercase())
                    .or_default()
                    .push(rows::row_int(row, "id").unwrap_or(0));
            }
        }
    }
    for (key, ids) in &groups {
        if ids.len() > 1 {
            let joined: Vec<String> = ids.iter().map(|i| i.to_string()).collect();
            errors.push(format!(
                "duplicate ISRC {} on recordings ({})",
                py_repr(key),
                joined.join(",")
            ));
        }
    }

    let release_ids: Vec<i64> = master
        .rows("release")
        .iter()
        .filter_map(|r| rows::row_int(r, "id"))
        .collect();
    let recording_ids: Vec<i64> = master
        .rows("recording")
        .iter()
        .filter_map(|r| rows::row_int(r, "id"))
        .collect();
    let asset_shas: Vec<String> = master
        .rows("asset")
        .iter()
        .filter_map(|r| rows::row_str(r, "sha256"))
        .collect();
    let vocab: Vec<String> = master
        .rows("tag")
        .iter()
        .filter_map(|r| rows::row_str(r, "name"))
        .collect();

    // 2. release_track -> release.
    for rt in master.rows("release_track") {
        let release_id = get(rt, "release_id").unwrap_or(&Value::Null);
        let exists = !matches!(release_id, Value::Null)
            && release_ids.contains(&py_int(release_id).unwrap_or(i64::MIN));
        if !exists {
            errors.push(format!(
                "track {} points at missing release {}",
                rows::row_int(rt, "id").unwrap_or(0),
                repr_value(release_id)
            ));
        }
    }
    // 3. release_track -> recording.
    for rt in master.rows("release_track") {
        let rec_id = get(rt, "recording_id").unwrap_or(&Value::Null);
        let exists = !matches!(rec_id, Value::Null)
            && recording_ids.contains(&py_int(rec_id).unwrap_or(i64::MIN));
        if !exists {
            errors.push(format!(
                "track {} points at missing recording {}",
                rows::row_int(rt, "id").unwrap_or(0),
                repr_value(rec_id)
            ));
        }
    }
    // 4. recording_tag.tag must name a row in tag.
    for row in master.rows("recording_tag") {
        let tag = get(row, "tag").unwrap_or(&Value::Null);
        if matches!(tag, Value::Null) {
            continue; // SQL `NULL NOT IN (...)` is NULL, not true
        }
        let tag_text = string_form(tag);
        if !vocab.contains(&tag_text) {
            errors.push(format!(
                "tag {} on recording {} outside the vocabulary",
                py_repr(&tag_text),
                repr_value(get(row, "recording_id").unwrap_or(&Value::Null))
            ));
        }
    }
    // 5. rights shares per work sum to 100.
    let mut sums: BTreeMap<Option<i64>, Option<i64>> = BTreeMap::new();
    for row in master.rows("work_right") {
        let work_id = rows::row_int(row, "work_id");
        let entry = sums.entry(work_id).or_insert(None);
        if let Some(share) = rows::row_int(row, "share") {
            *entry = Some(entry.unwrap_or(0) + share);
        }
    }
    for (work_id, total) in &sums {
        if let Some(total) = total {
            if *total != 100 {
                errors.push(format!(
                    "rights shares for work {} sum to {}, want 100",
                    repr_value(&rows::opt_int(*work_id)),
                    repr_value(&rows::int(*total))
                ));
            }
        }
    }
    // 6. featuring -> recording.
    for row in master.rows("recording_featuring") {
        let rec_id = get(row, "recording_id").unwrap_or(&Value::Null);
        if matches!(rec_id, Value::Null) {
            continue;
        }
        if !recording_ids.contains(&py_int(rec_id).unwrap_or(i64::MIN)) {
            errors.push(format!(
                "featuring points at missing recording {}",
                repr_value(rec_id)
            ));
        }
    }
    // 7. release_cover -> release.
    for row in master.rows("release_cover") {
        let release_id = get(row, "release_id").unwrap_or(&Value::Null);
        if matches!(release_id, Value::Null) {
            continue;
        }
        if !release_ids.contains(&py_int(release_id).unwrap_or(i64::MIN)) {
            errors.push(format!(
                "cover points at missing release {}",
                repr_value(release_id)
            ));
        }
    }
    // 8. release_cover.cover_sha256 -> asset.
    for row in master.rows("release_cover") {
        let sha = get(row, "cover_sha256").unwrap_or(&Value::Null);
        if matches!(sha, Value::Null) {
            continue;
        }
        let sha_text = string_form(sha);
        if !asset_shas.contains(&sha_text) {
            errors.push(format!(
                "cover asset hash {} on release {} has no row in asset",
                py_repr(&sha_text),
                repr_value(get(row, "release_id").unwrap_or(&Value::Null))
            ));
        }
    }
    // 9. recording.audio_sha256 -> asset.
    for row in master.rows("recording") {
        let Some(sha) = get(row, "audio_sha256") else {
            continue;
        };
        if matches!(sha, Value::Null) {
            continue;
        }
        let sha_text = string_form(sha);
        if !asset_shas.contains(&sha_text) {
            errors.push(format!(
                "asset hash {} on recording {} has no row in asset",
                py_repr(&sha_text),
                repr_value(get(row, "id").unwrap_or(&Value::Null))
            ));
        }
    }
    // 10. audio descriptor: codec, rate, channels, NONE contradiction.
    for row in master.rows("recording") {
        let Some(codec_value) = get(row, "audio_codec") else {
            continue;
        };
        if matches!(codec_value, Value::Null) {
            continue;
        }
        let codec = string_form(codec_value);
        if !AUDIO_CODEC_VALUES.contains(&codec.as_str()) {
            errors.push(format!(
                "audio codec {} on recording {} is not one of {} — those are the only \
                 values the device can decode (minimp3)",
                py_repr(&codec),
                repr_value(get(row, "id").unwrap_or(&Value::Null)),
                AUDIO_CODEC_VALUES.join("/")
            ));
        }
    }
    for row in master.rows("recording") {
        let Some(rate_value) = get(row, "audio_sample_rate") else {
            continue;
        };
        if matches!(rate_value, Value::Null) {
            continue;
        }
        let bad = match py_int(rate_value) {
            Some(rate) => rate <= 0 || rate > 4_294_967_295,
            None => true,
        };
        if bad {
            errors.push(format!(
                "audio sample rate {} on recording {} is not a bare Hz count",
                repr_value(rate_value),
                repr_value(get(row, "id").unwrap_or(&Value::Null))
            ));
        }
    }
    for row in master.rows("recording") {
        let Some(channels_value) = get(row, "audio_channels") else {
            continue;
        };
        if matches!(channels_value, Value::Null) {
            continue;
        }
        let bad = match py_int(channels_value) {
            Some(channels) => channels != 1 && channels != 2,
            None => true,
        };
        if bad {
            errors.push(format!(
                "audio channels {} on recording {} is neither 1 (mono) nor 2 (stereo)",
                repr_value(channels_value),
                repr_value(get(row, "id").unwrap_or(&Value::Null))
            ));
        }
    }
    for row in master.rows("recording") {
        let Some(codec_value) = get(row, "audio_codec") else {
            continue;
        };
        if string_form(codec_value) != "NONE" {
            continue;
        }
        let rate = rows::row_int(row, "audio_sample_rate").unwrap_or(0);
        let channels = rows::row_int(row, "audio_channels").unwrap_or(0);
        if rate != 0 || channels != 0 {
            errors.push(format!(
                "recording {} declares audio codec NONE but carries a rate or a channel \
                 count; NONE states no audio metadata at all",
                repr_value(get(row, "id").unwrap_or(&Value::Null))
            ));
        }
    }

    errors
}

/// `export` counts per table (for the CLI summary line).
pub fn export_master(master: &Master, out_path: &Path) -> Result<usize, String> {
    master.write_jsonl(out_path)?;
    Ok(master.total_rows())
}

/// `import`: merge the rows of `in_path` into `master` by primary key, in
/// dependency order, and write the merged master back to `master_path`.
/// Returns `(rows merged, per-table counts)`.
pub fn import_into(master: &mut Master, in_path: &Path) -> Result<Vec<(&'static str, usize)>, String> {
    let other = Master::load(in_path)?;
    Ok(master.merge(&other))
}
