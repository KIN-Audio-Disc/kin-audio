//! Port of `pica/tests/test_author.py`: the JSONL authoring path.
//!
//! Owner decision 2026-12-21 (option C): SQLite is dropped from picauthor.
//! The committed `pica-master-jsonl` master (`fixtures/catalog.seed.jsonl`)
//! is the one authoring authority; `picauthor` is the Rust binary over the
//! same `kin-lib` rlibs as `picapack`. This suite pins the whole path: the
//! selftest markers, the recorded fixture shape, seed/export byte parity with
//! `fixtures/master.seed.jsonl`, import merge, every named refusal, the pack
//! gate, the golden pack, and the SQLite refusals by name.

mod common;

use common::{fixture, pica_root, read, run_picauthor, sha256_hex, temp_dir};
use json::Value;

const SEED_PACK_SHA: &str = "a3b960ea810391a3520a70cfe535839f783cab0448122f60eb827ded7f62d70b";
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

#[test]
fn selftest_is_green_and_names_every_gate_and_subcommand() {
    let r = run_picauthor(&["--selftest"]);
    let out = format!("{}{}", r.stdout, r.stderr);
    assert_eq!(r.code, 0, "{out}");
    for marker in [
        "duplicate ISRC",
        "missing release",
        "missing recording",
        "outside the vocabulary",
        "rights shares",
        "asset hash",
        "audio codec",
        "audio sample rate",
        "audio channels",
        "featuring points at missing recording",
        "cover points at missing release",
        "cover asset hash",
        "round-trip",
        "identical pack",
        "ART_MISSING",
        "ART_MALFORMED",
        "ART_SIZE",
        "ART_DIGEST_MISMATCH",
        "SELFTEST: all green",
    ] {
        assert!(out.contains(marker), "selftest output lacks {marker:?}:\n{out}");
    }
    for cmd in ["seed", "export", "import", "check", "pack", "select", "report"] {
        assert!(
            out.contains(&format!("cmd OK: {cmd}")),
            "selftest lacks cmd OK: {cmd}\n{out}"
        );
    }
}

#[test]
fn fixture_is_recorded_discogs_shape() {
    let data = json::parse(&read("discogs/kind-of-blue.json")).unwrap();
    assert_eq!(get_str(&data, "title").as_deref(), Some("Kind Of Blue"));
    assert!(get_int(&data, "id").is_some());
    let tracklist = match get(&data, "tracklist") {
        Some(Value::Array(items)) => items.clone(),
        other => panic!("tracklist: {other:?}"),
    };
    assert_eq!(tracklist.len(), 5);
    let mut isrcs = Vec::new();
    for track in &tracklist {
        let identifiers = match get(track, "identifiers") {
            Some(Value::Array(items)) => items.clone(),
            other => panic!("identifiers: {other:?}"),
        };
        let mut isrc = String::new();
        let mut iswc = String::new();
        for ident in identifiers {
            let kind = get_str(&ident, "type").unwrap_or_default();
            let value = get_str(&ident, "value").unwrap_or_default();
            if kind == "ISRC" {
                isrc = value;
            } else if kind == "ISWC" {
                iswc = value;
            }
        }
        assert_eq!(isrc.len(), 12, "ISRC {isrc:?}");
        assert!(iswc.starts_with('T'), "ISWC {iswc:?}");
        isrcs.push(isrc);
    }
    isrcs.sort();
    isrcs.dedup();
    assert_eq!(isrcs.len(), 5);
}

#[test]
fn seed_then_export_reproduces_the_committed_single_release_master() {
    let dir = temp_dir("author-seed");
    let master = dir.join("one.jsonl");
    let r = run_picauthor(&[
        "seed",
        &fixture_path("discogs/kind-of-blue.json"),
        "--master",
        master.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    assert!(
        r.stdout.contains("picauthor: seeded release 1 from fixture"),
        "{}",
        r.stdout
    );
    let out = dir.join("out.jsonl");
    let r = run_picauthor(&[
        "export",
        "--master",
        master.to_str().unwrap(),
        "-o",
        out.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    let got = std::fs::read(&out).unwrap();
    let committed = read("master.seed.jsonl");
    assert_eq!(got, committed, "seed -> export must reproduce master.seed.jsonl");
    // Re-seeding is idempotent: a second seed leaves the export unchanged.
    let r = run_picauthor(&[
        "seed",
        &fixture_path("discogs/kind-of-blue.json"),
        "--master",
        master.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    let out2 = dir.join("out2.jsonl");
    let r = run_picauthor(&[
        "export",
        "--master",
        master.to_str().unwrap(),
        "-o",
        out2.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    assert_eq!(std::fs::read(&out2).unwrap(), committed);
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn committed_catalog_reimports_reexports_and_repacks_identically() {
    let dir = temp_dir("author-import");
    let merged = dir.join("merged.jsonl");
    let r = run_picauthor(&[
        "import",
        &fixture_path("catalog.seed.jsonl"),
        "--master",
        merged.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    let reexport = dir.join("reexport.jsonl");
    let r = run_picauthor(&[
        "export",
        "--master",
        merged.to_str().unwrap(),
        "-o",
        reexport.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    let committed = read("catalog.seed.jsonl");
    assert_eq!(std::fs::read(&reexport).unwrap(), committed);
    // Importing the same file again is idempotent (merge by primary key).
    let r = run_picauthor(&[
        "import",
        &fixture_path("catalog.seed.jsonl"),
        "--master",
        merged.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    let r = run_picauthor(&[
        "export",
        "--master",
        merged.to_str().unwrap(),
        "-o",
        reexport.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    assert_eq!(std::fs::read(&reexport).unwrap(), committed);

    // Packing the imported master and packing the JSONL master are identical.
    let from_master = dir.join("from_master.pica");
    let from_jsonl = dir.join("from_jsonl.pica");
    let r = run_picauthor(&[
        "pack",
        "--master",
        merged.to_str().unwrap(),
        "-o",
        from_master.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    let r = run_picauthor(&[
        "pack",
        "--master",
        &fixture_path("catalog.seed.jsonl"),
        "-o",
        from_jsonl.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    let img_master = std::fs::read(&from_master).unwrap();
    let img_jsonl = std::fs::read(&from_jsonl).unwrap();
    assert_eq!(img_master, img_jsonl);
    assert_eq!(&img_master[0..4], b"PICA");
    assert_eq!(img_master.len(), 676_908);
    assert_eq!(sha256_hex(&img_master), SEED_PACK_SHA);
    assert_eq!(img_master, read("catalog.seed.pack"));
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn check_reports_ok_and_pack_refuses_an_orphan_track() {
    let dir = temp_dir("author-orphan");
    let clean = read("catalog.seed.jsonl");
    let bad = dir.join("bad.jsonl");
    let mut bytes = clean.clone();
    bytes.extend_from_slice(
        br#"{"row": {"id": 999, "recording_id": 1, "release_id": 9999, "track_no": 99}, "table": "release_track"}"#,
    );
    bytes.push(b'\n');
    std::fs::write(&bad, &bytes).unwrap();
    let r = run_picauthor(&["check", "--master", bad.to_str().unwrap()]);
    assert_eq!(r.code, 1, "{}{}", r.stdout, r.stderr);
    assert!(r.stderr.contains("missing release"), "{}", r.stderr);
    assert!(r.stderr.contains("track 999"), "{}", r.stderr);
    let out = dir.join("bad.pica");
    let r = run_picauthor(&[
        "pack",
        "--master",
        bad.to_str().unwrap(),
        "-o",
        out.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 1, "{}{}", r.stdout, r.stderr);
    assert!(r.stderr.contains("missing release"), "{}", r.stderr);
    assert!(!out.exists(), "a refused pack must not write an image");
    // The committed master passes the gates.
    let r = run_picauthor(&["check", "--master", &fixture_path("catalog.seed.jsonl")]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    assert!(r.stdout.contains("picauthor: check OK: master may pack"), "{}", r.stdout);
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn import_merges_rows_by_primary_key() {
    let dir = temp_dir("author-merge");
    let master = dir.join("one.jsonl");
    let r = run_picauthor(&[
        "seed",
        &fixture_path("discogs/kind-of-blue.json"),
        "--master",
        master.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    // A one-row patch renaming the artist (same primary key id 1).
    let patch = dir.join("patch.jsonl");
    std::fs::write(
        &patch,
        "{\"format\": \"pica-master-jsonl\", \"version\": 1}\n{\"row\": {\"id\": 1, \"name\": \"Miles Davis Quintet\"}, \"table\": \"artist\"}\n",
    )
    .unwrap();
    let r = run_picauthor(&[
        "import",
        patch.to_str().unwrap(),
        "--master",
        master.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    assert!(r.stdout.contains("imported 1 rows"), "{}", r.stdout);
    let out = dir.join("out.jsonl");
    let r = run_picauthor(&[
        "export",
        "--master",
        master.to_str().unwrap(),
        "-o",
        out.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    let rows = parse_jsonl(&std::fs::read(&out).unwrap());
    let artists = rows_of_table(&rows, "artist");
    assert_eq!(artists.len(), 1, "merge must replace, not append");
    assert_eq!(
        get_str(&artists[0], "name").as_deref(),
        Some("Miles Davis Quintet")
    );
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn seed_all_reseed_is_idempotent_and_pipeline_reproduces_the_committed_catalog() {
    let dir = temp_dir("author-seed-all");
    let master = dir.join("full.jsonl");
    let r = run_picauthor(&[
        "seed-all",
        "--dir",
        &fixture("discogs").to_string_lossy(),
        "--master",
        master.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    assert!(
        r.stdout.contains("seeded catalog: 20 releases"),
        "{}",
        r.stdout
    );
    let out1 = dir.join("full1.jsonl");
    let r = run_picauthor(&[
        "export",
        "--master",
        master.to_str().unwrap(),
        "-o",
        out1.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    let bytes1 = std::fs::read(&out1).unwrap();
    // Reseed the same master: byte-identical.
    let r = run_picauthor(&[
        "seed-all",
        "--dir",
        &fixture("discogs").to_string_lossy(),
        "--master",
        master.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    let out2 = dir.join("full2.jsonl");
    let r = run_picauthor(&[
        "export",
        "--master",
        master.to_str().unwrap(),
        "-o",
        out2.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    assert_eq!(std::fs::read(&out2).unwrap(), bytes1, "reseed drift");
    // A fresh master seeds to the same bytes.
    let fresh = dir.join("fresh.jsonl");
    let r = run_picauthor(&[
        "seed-all",
        "--dir",
        &fixture("discogs").to_string_lossy(),
        "--master",
        fresh.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    let out3 = dir.join("full3.jsonl");
    let r = run_picauthor(&[
        "export",
        "--master",
        fresh.to_str().unwrap(),
        "-o",
        out3.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    assert_eq!(std::fs::read(&out3).unwrap(), bytes1, "fresh master drift");

    // The committed catalog is the pipeline's output, not a hand edit:
    // seed-all -> prune -> attach recorded audio -> export.
    let r = run_picauthor(&[
        "prune",
        "--master",
        fresh.to_str().unwrap(),
        "--selection",
        &fixture_path("audio/selection.json"),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    let r = run_picauthor(&["attach", "--master", fresh.to_str().unwrap()]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    let pipeline_out = dir.join("pipeline.jsonl");
    let r = run_picauthor(&[
        "export",
        "--master",
        fresh.to_str().unwrap(),
        "-o",
        pipeline_out.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    let got = std::fs::read(&pipeline_out).unwrap();
    let committed = read("catalog.seed.jsonl");
    assert_eq!(
        got, committed,
        "the committed catalog.seed.jsonl must be reproduced by the pipeline"
    );
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn committed_master_carries_the_vendored_audio() {
    let provenance = json::parse(&read("audio/provenance.json")).unwrap();
    let rows = parse_jsonl(&read("catalog.seed.jsonl"));
    let recordings = rows_of_table(&rows, "recording");
    let prov_entries = match &provenance {
        Value::Object(members) => members.len(),
        _ => 0,
    };
    assert_eq!(recordings.len(), prov_entries);
    let mut missing = Vec::new();
    let mut shas = Vec::new();
    for row in &recordings {
        let sha = get_str(row, "audio_sha256").expect("recording carries audio_sha256");
        let id = get_int(row, "id").unwrap();
        let entry = get(&provenance, &sha).unwrap_or_else(|| panic!("recording {id} has no provenance entry"));
        assert_eq!(get_int(entry, "recording_id"), Some(id));
        shas.push(sha.clone());
        let path = fixture(&format!("audio/mp3/{sha}.mp3"));
        if !path.is_file() {
            missing.push(sha.clone());
            continue;
        }
        let data = std::fs::read(&path).unwrap();
        assert_eq!(sha256_hex(&data), sha, "{} is not its own name", path.display());
        assert_eq!(
            data.len() as i64,
            get_int(entry, "bytes").unwrap_or(-1),
            "{} size disagrees with provenance",
            path.display()
        );
    }
    assert!(
        shas.iter().any(|s| s == SAMPLED_SHA),
        "the vendored sample is not referenced by the master"
    );
    assert!(
        fixture(&format!("audio/mp3/{SAMPLED_SHA}.mp3")).is_file(),
        "the vendored sample must be committed"
    );
    assert!(recordings.len() - missing.len() >= 1);
    // Every recording row declares its descriptor.
    for row in &recordings {
        assert_eq!(get_str(row, "audio_codec").as_deref(), Some("MP3"));
        assert_eq!(get_int(row, "audio_sample_rate"), Some(44100));
        assert!(matches!(get_int(row, "audio_channels"), Some(1) | Some(2)));
    }
}

#[test]
fn report_and_check_on_the_committed_master() {
    let r = run_picauthor(&["report", "--master", &fixture_path("catalog.seed.jsonl")]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    assert!(
        r.stdout
            .starts_with("audio: 10 of 10 recordings carry audio, 56683742 B (54.1 MiB) total"),
        "{}",
        r.stdout
    );
    let r = run_picauthor(&["check", "--master", &fixture_path("catalog.seed.jsonl")]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
}

#[test]
fn sqlite_and_the_online_flags_are_refused_by_name() {
    // `--db` is gone: refused by name, exit 2.
    let r = run_picauthor(&["--db", "master.db", "check"]);
    assert_eq!(r.code, 2, "{}{}", r.stdout, r.stderr);
    assert!(r.stderr.contains("--db is gone"), "{}", r.stderr);
    assert!(r.stderr.contains("SQLite"), "{}", r.stderr);
    // `migrate` is gone: refused by name.
    let r = run_picauthor(&["migrate"]);
    assert_eq!(r.code, 2, "{}{}", r.stdout, r.stderr);
    assert!(r.stderr.contains("migrate is gone"), "{}", r.stderr);
    // A `.db`/`.sqlite` master path is refused by name.
    let dir = temp_dir("author-sqlite");
    for name in ["master.db", "master.sqlite", "master.sqlite3"] {
        let path = dir.join(name);
        std::fs::write(&path, b"not read").unwrap();
        let r = run_picauthor(&["check", "--master", path.to_str().unwrap()]);
        assert_eq!(r.code, 1, "{}{}", r.stdout, r.stderr);
        assert!(r.stderr.contains("SQLite masters"), "{}", r.stderr);
        assert!(r.stderr.contains("JSONL master"), "{}", r.stderr);
    }
    let _ = std::fs::remove_dir_all(&dir);
    // The Python `--online` fetch is dropped: the host tool is offline only.
    let r = run_picauthor(&["seed-all", "--online"]);
    assert_eq!(r.code, 2, "{}{}", r.stdout, r.stderr);
    assert!(r.stderr.contains("--online is gone"), "{}", r.stderr);
    assert!(r.stderr.contains("offline only"), "{}", r.stderr);
    let r = run_picauthor(&["seed", "--release-id", "123"]);
    assert_eq!(r.code, 2, "{}{}", r.stdout, r.stderr);
    assert!(r.stderr.contains("--release-id is gone"), "{}", r.stderr);
    // Usage on no/unknown command.
    let r = run_picauthor(&[]);
    assert_eq!(r.code, 2);
    assert!(r.stderr.contains("usage:"), "{}", r.stderr);
    let r = run_picauthor(&["frobnicate"]);
    assert_eq!(r.code, 2);
    assert!(r.stderr.contains("usage:"), "{}", r.stderr);
    // The `--master` default is `master.jsonl` in the current directory.
    assert!(pica_root().join("fixtures").join("catalog.seed.jsonl").is_file());
}
