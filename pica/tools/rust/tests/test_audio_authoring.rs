//! Port of `pica/tests/test_audio_authoring.py`: the AUDIO frame carries
//! DATA, not a default.
//!
//! Pins the authoring end of CATALOG.md §7.6/§14.6 over the JSONL master:
//!
//! * `seed-all` writes `audio_codec`, `audio_sample_rate` and `audio_channels`
//!   on EVERY recording row, the channel count from the recorded fixture's
//!   `formats[].descriptions` (28 mono / 185 stereo for the 20 fixtures);
//! * a re-exported master carries them on every `recording` row and
//!   `rows_to_master` hands them to the packer;
//! * the packer's census reports zero records on the fallback for the seed
//!   while the documented default still applies to a master that declares
//!   nothing (`test_pack.rs::hand_written_master_still_gets_the_documented_default`);
//! * the committed master is the pipeline's output (`test_author.rs`), and
//!   the offline audio workflow (`select`, `prune`, `attach`, `fetch
//!   --dry-run`, `report`) behaves as recorded.

mod common;

use common::{fixture, pica_root, read, run_picauthor, temp_dir};
use json::Value;

const FIXTURE_AUDIO_RATE: i64 = 44100;
const SAMPLED_SHA: &str = "b2e7330a1d44c60b8192af1b584675b0e734e798670b35f9e765ee30cb7115ba";

fn get<'a>(obj: &'a Value, key: &str) -> Option<&'a Value> {
    match obj {
        Value::Object(members) => members.iter().find(|(k, _)| k == key).map(|(_, v)| v),
        _ => None,
    }
}

fn get_str(obj: &Value, key: &str) -> Option<String> {
    match get(obj, key) {
        Some(Value::String(s)) => Some(s.clone()),
        _ => None,
    }
}

fn get_int(obj: &Value, key: &str) -> Option<i64> {
    match get(obj, key) {
        Some(Value::Number(n)) => n.as_str().parse::<i64>().ok(),
        _ => None,
    }
}

fn parse_jsonl(bytes: &[u8]) -> Vec<Value> {
    let text = String::from_utf8_lossy(bytes);
    let mut rows = Vec::new();
    for line in text.lines() {
        let line = line.trim();
        if line.is_empty() {
            continue;
        }
        let value = json::parse(line.as_bytes()).expect("jsonl line");
        if get(&value, "format").is_some() {
            continue;
        }
        rows.push(value);
    }
    rows
}

fn rows_of_table(rows: &[Value], table: &str) -> Vec<Value> {
    rows.iter()
        .filter(|o| get_str(o, "table").as_deref() == Some(table))
        .filter_map(|o| get(o, "row").cloned())
        .collect()
}

fn fixture_path(rel: &str) -> String {
    fixture(rel).to_string_lossy().into_owned()
}

/// `{discogs_release_id: (codec, rate, channels)}` from the recorded fixtures.
fn fixture_descriptors() -> Vec<(i64, (String, i64, i64))> {
    let dir = fixture("discogs");
    let mut names: Vec<String> = std::fs::read_dir(&dir)
        .unwrap()
        .flatten()
        .map(|e| e.file_name().to_string_lossy().into_owned())
        .filter(|n| n.starts_with("seed-") && n.ends_with(".json"))
        .collect();
    names.sort();
    let mut out = Vec::new();
    for name in names {
        let data = json::parse(&std::fs::read(dir.join(&name)).unwrap()).unwrap();
        let id = get_int(&data, "id").unwrap();
        let mut mono = false;
        if let Some(Value::Array(formats)) = get(&data, "formats") {
            for fmt in formats {
                if let Some(Value::Array(descs)) = get(fmt, "descriptions") {
                    for desc in descs {
                        if let Value::String(s) = desc {
                            if s.trim().eq_ignore_ascii_case("mono") {
                                mono = true;
                            }
                        }
                    }
                }
            }
        }
        out.push((
            id,
            ("MP3".to_string(), FIXTURE_AUDIO_RATE, if mono { 1 } else { 2 }),
        ));
    }
    out
}

#[test]
fn seed_all_declares_the_descriptor_on_every_recording_and_channels_match_the_fixtures() {
    let dir = temp_dir("audio-seed-all");
    let master = dir.join("full.jsonl");
    let r = run_picauthor(&[
        "seed-all",
        "--dir",
        &fixture("discogs").to_string_lossy(),
        "--master",
        master.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    let exported = dir.join("full-export.jsonl");
    let r = run_picauthor(&[
        "export",
        "--master",
        master.to_str().unwrap(),
        "-o",
        exported.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    let rows = parse_jsonl(&std::fs::read(&exported).unwrap());
    let recordings = rows_of_table(&rows, "recording");
    assert_eq!(recordings.len(), 213);
    let mut undeclared = Vec::new();
    let mut channels_seen: Vec<i64> = Vec::new();
    for row in &recordings {
        let codec = get_str(row, "audio_codec");
        let rate = get_int(row, "audio_sample_rate");
        let channels = get_int(row, "audio_channels");
        if codec.is_none() || rate.is_none() || channels.is_none() {
            undeclared.push(get_int(row, "id").unwrap_or(0));
            continue;
        }
        assert_eq!(codec.as_deref(), Some("MP3"));
        assert_eq!(rate, Some(FIXTURE_AUDIO_RATE));
        assert!(matches!(channels, Some(1) | Some(2)));
        channels_seen.push(channels.unwrap());
    }
    assert!(undeclared.is_empty(), "undeclared rows: {undeclared:?}");
    let mono = channels_seen.iter().filter(|c| **c == 1).count();
    assert_eq!((mono, channels_seen.len() - mono), (28, 185));

    // Every recording's descriptor matches its release's recorded fixture.
    let want = fixture_descriptors();
    assert_eq!(want.len(), 20);
    let releases = rows_of_table(&rows, "release");
    let tracks = rows_of_table(&rows, "release_track");
    let mut checked = 0usize;
    for rel in &releases {
        let rel_id = get_int(rel, "id").unwrap();
        let discogs = get_int(rel, "discogs_release_id").unwrap();
        let expected = want
            .iter()
            .find(|(id, _)| *id == discogs)
            .unwrap_or_else(|| panic!("no fixture for discogs release {discogs}"))
            .1
            .clone();
        for rt in &tracks {
            if get_int(rt, "release_id") != Some(rel_id) {
                continue;
            }
            let rec_id = get_int(rt, "recording_id").unwrap();
            let rec = recordings
                .iter()
                .find(|r| get_int(r, "id") == Some(rec_id))
                .unwrap();
            let got = (
                get_str(rec, "audio_codec").unwrap_or_default(),
                get_int(rec, "audio_sample_rate").unwrap_or(0),
                get_int(rec, "audio_channels").unwrap_or(0),
            );
            assert_eq!(got, expected, "recording {rec_id} of release {discogs}");
            checked += 1;
        }
    }
    assert_eq!(checked, 213);
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn mapping_hands_the_descriptor_to_the_packer() {
    let dir = temp_dir("audio-mapping");
    let master = dir.join("full.jsonl");
    let r = run_picauthor(&[
        "seed-all",
        "--dir",
        &fixture("discogs").to_string_lossy(),
        "--master",
        master.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    // `rows_to_master` is the single JSONL -> master mapping.
    let value = picapack::master::master_from_jsonl(&master).expect("rows_to_master");
    let tracks = match get(&value, "tracks") {
        Some(Value::Array(items)) => items.clone(),
        other => panic!("tracks: {other:?}"),
    };
    assert_eq!(tracks.len(), 213);
    let mut seen: Vec<(String, i64, i64)> = Vec::new();
    for track in &tracks {
        let triple = (
            get_str(track, "audio_codec").unwrap_or_default(),
            get_int(track, "audio_sample_rate").unwrap_or(0),
            get_int(track, "audio_channels").unwrap_or(0),
        );
        if !seen.contains(&triple) {
            seen.push(triple);
        }
    }
    seen.sort();
    assert_eq!(
        seen,
        vec![
            ("MP3".to_string(), FIXTURE_AUDIO_RATE, 1),
            ("MP3".to_string(), FIXTURE_AUDIO_RATE, 2),
        ]
    );
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn committed_catalog_packs_with_zero_records_on_the_packer_default() {
    let dir = temp_dir("audio-census");
    let out = dir.join("seed.pack");
    let r = run_picauthor(&[
        "pack",
        "--master",
        &fixture_path("catalog.seed.jsonl"),
        "-o",
        out.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    // One census line per distinct (codec, channels, rate) among the seeded
    // rows, DERIVED from the committed master.
    let rows = parse_jsonl(&read("catalog.seed.jsonl"));
    let mut distinct: Vec<(String, i64, i64)> = Vec::new();
    for rec in rows_of_table(&rows, "recording") {
        let triple = (
            get_str(&rec, "audio_codec").unwrap_or_default(),
            get_int(&rec, "audio_channels").unwrap_or(0),
            get_int(&rec, "audio_sample_rate").unwrap_or(0),
        );
        if !distinct.contains(&triple) {
            distinct.push(triple);
        }
    }
    assert!(!distinct.is_empty());
    let audio_lines: Vec<&str> = r
        .stdout
        .lines()
        .filter(|ln| ln.trim_start().starts_with("audio"))
        .collect();
    assert_eq!(audio_lines.len(), distinct.len(), "{}", r.stdout);
    for line in &audio_lines {
        assert!(line.contains("(declared)"), "{}", r.stdout);
    }
    assert!(!r.stdout.contains("packer default"), "{}", r.stdout);
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn select_is_offline_deterministic_and_matches_the_committed_selection() {
    let dir = temp_dir("audio-select");
    let one = dir.join("sel1.json");
    let two = dir.join("sel2.json");
    for out in [&one, &two] {
        let r = run_picauthor(&[
            "select",
            "--master",
            &fixture_path("catalog.seed.jsonl"),
            "--limit",
            "10",
            "--out",
            out.to_str().unwrap(),
        ]);
        assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
        assert!(r.stdout.contains("picauthor: selected 10 song(s)"), "{}", r.stdout);
    }
    let bytes_one = std::fs::read(&one).unwrap();
    assert_eq!(bytes_one, std::fs::read(&two).unwrap(), "select must be deterministic");
    let got = json::parse(&bytes_one).unwrap();
    let committed = json::parse(&read("audio/selection.json")).unwrap();
    let got_items = match &got {
        Value::Array(items) => items.clone(),
        other => panic!("selection: {other:?}"),
    };
    let committed_items = match &committed {
        Value::Array(items) => items.clone(),
        other => panic!("committed selection: {other:?}"),
    };
    assert_eq!(got_items.len(), 10);
    assert_eq!(committed_items.len(), 10);
    let mut equal = 0usize;
    let mut override_seen = false;
    for (a, b) in got_items.iter().zip(committed_items.iter()) {
        if picapack::pyjson::dumps(a, false, None) == picapack::pyjson::dumps(b, false, None) {
            equal += 1;
        } else if get_int(a, "release_id") == Some(903450)
            && get_str(b, "youtube_uri").as_deref()
                == Some("https://www.youtube.com/watch?v=TV-lb8tDzHA")
        {
            override_seen = true;
        }
    }
    // Nine entries reproduce the committed selection byte for byte; the
    // Vespertine entry is the operator-supplied URL override recorded when the
    // fixture video was dead, which an offline select cannot invent.
    assert_eq!(equal, 9, "select parity: {equal}/10");
    assert!(override_seen, "the documented Vespertine override moved");
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn prune_dry_run_writes_nothing_and_prune_keeps_only_the_selection() {
    let dir = temp_dir("audio-prune");
    let master = dir.join("full.jsonl");
    let r = run_picauthor(&[
        "seed-all",
        "--dir",
        &fixture("discogs").to_string_lossy(),
        "--master",
        master.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    let before = std::fs::read(&master).unwrap();
    let r = run_picauthor(&[
        "prune",
        "--master",
        master.to_str().unwrap(),
        "--selection",
        &fixture_path("audio/selection.json"),
        "--dry-run",
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    assert!(r.stdout.contains("would prune"), "{}", r.stdout);
    assert!(r.stdout.contains("(dry run)"), "{}", r.stdout);
    assert_eq!(std::fs::read(&master).unwrap(), before, "dry run must not write");
    let r = run_picauthor(&[
        "prune",
        "--master",
        master.to_str().unwrap(),
        "--selection",
        &fixture_path("audio/selection.json"),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    assert!(
        r.stdout.contains("catalog is now 10 release(s), 10 recording(s), 10 track row(s), 0 with audio"),
        "{}",
        r.stdout
    );
    let rows = parse_jsonl(&std::fs::read(&master).unwrap());
    assert_eq!(rows_of_table(&rows, "release").len(), 10);
    assert_eq!(rows_of_table(&rows, "recording").len(), 10);
    assert_eq!(rows_of_table(&rows, "release_track").len(), 10);
    assert_eq!(rows_of_table(&rows, "work").len(), 10);
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn fetch_dry_run_lists_the_selection_without_downloading() {
    let dir = temp_dir("audio-fetch-dry");
    let master = dir.join("catalog.jsonl");
    std::fs::write(&master, read("catalog.seed.jsonl")).unwrap();
    let before = std::fs::read(&master).unwrap();
    let r = run_picauthor(&[
        "fetch",
        "--master",
        master.to_str().unwrap(),
        "--selection",
        &fixture_path("audio/selection.json"),
        "--dry-run",
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    assert!(r.stdout.contains("would fetch:"), "{}", r.stdout);
    assert!(
        r.stdout.contains("9 fetched, 1 already present, 0 failed"),
        "{}",
        r.stdout
    );
    assert_eq!(std::fs::read(&master).unwrap(), before, "dry run must not write");
    // The vendored sample is the one already present.
    assert!(fixture(&format!("audio/mp3/{SAMPLED_SHA}.mp3")).is_file());
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn report_names_the_vendored_audio_and_the_fixture_constant_is_shared() {
    let r = run_picauthor(&["report", "--master", &fixture_path("catalog.seed.jsonl")]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    assert!(r.stdout.contains("MP3/44100/2ch"), "{}", r.stdout);
    assert!(
        r.stdout.contains(&format!("{} B", 13_461_255)),
        "{}",
        r.stdout
    );
    // The seeder's descriptor constants are the packer's documented defaults.
    let (codec, rate, channels, values) = picapack::commands::descriptor_constants();
    assert_eq!(codec, "MP3");
    assert_eq!(rate, FIXTURE_AUDIO_RATE);
    assert_eq!(channels, 2);
    assert_eq!(values, ["MP3", "NONE"]);
    // pica_root() is the crate's `../..`.
    assert!(pica_root().join("fixtures").join("catalog.seed.jsonl").is_file());
}
