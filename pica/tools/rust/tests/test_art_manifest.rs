//! Port of the wire-art half of `pica/tests/test_art_manifest.py`: the art
//! ADDRESS (`fixtures/catalog.assets.json`) against the bytes the committed
//! pack carries, and the published artefacts on disk.
//!
//! No packer code: the section is walked from the header alone, exactly as
//! `src/catalog.c` does at open (`CATALOG.md` §7.5, §13.5).

mod common;

use common::{fixture, pica_root, read, run_picauthor, sha256_hex, temp_dir, u16le, u32le};
use json::Value;

const ART_KINDS: [(u32, &str, u32); 2] = [(0, "MEDALLION", 176), (1, "TILE", 52)];
const ART_DESC_LEN: usize = 16;
const ART_ENTRY_LEN: usize = 36;
const ART_FMT_RGB444: u16 = 1;

fn art_section(img: &[u8]) -> (usize, usize) {
    let mut at = u32le(img, 28) as usize; // strings_off
    let end = u32le(img, 32) as usize; // records_off
    let count = u32le(img, at) as usize;
    at += 4;
    for _ in 0..count {
        let clen = u16le(img, at) as usize;
        at += 2 + clen;
        let flen = u16le(img, at) as usize;
        at += 2 + flen;
    }
    assert_ne!(at, end, "the pack carries no art section");
    (at, end)
}

struct WireArt {
    w: u16,
    h: u16,
    fmt: u16,
    payload: Vec<u8>,
}

/// `(release_id, kind) -> WireArt` straight off the bytes.
fn wire_art(img: &[u8]) -> Vec<((u32, u32), WireArt)> {
    let (lo, hi) = art_section(img);
    let count = u32le(img, lo) as usize;
    let mut out = Vec::new();
    for i in 0..count {
        let entry = lo + 4 + i * ART_ENTRY_LEN;
        let rid = u32le(img, entry);
        for (kind, _name, _edge) in ART_KINDS {
            let at = entry + 4 + kind as usize * ART_DESC_LEN;
            let off = u32le(img, at) as usize;
            let size = u32le(img, at + 4) as usize;
            let w = u16le(img, at + 8);
            let h = u16le(img, at + 10);
            let fmt = u16le(img, at + 12);
            let rsv = u16le(img, at + 14);
            assert_eq!(rsv, 0, "release {rid} kind {kind}: rsv = {rsv}");
            assert_eq!(
                size,
                2 * w as usize * h as usize,
                "release {rid} kind {kind}: size {size} != 2*{w}x{h}"
            );
            assert!(
                off + size <= hi,
                "release {rid} kind {kind}: payload outside the art section"
            );
            out.push((
                (rid, kind),
                WireArt {
                    w,
                    h,
                    fmt,
                    payload: img[off..off + size].to_vec(),
                },
            ));
        }
    }
    out
}

fn committed_manifest() -> Value {
    json::parse(&read("catalog.assets.json")).unwrap()
}

fn manifest_art() -> Vec<Value> {
    match picapack::jsonutil::get(&committed_manifest(), "art") {
        Some(Value::Array(items)) => items.clone(),
        _ => panic!("manifest has no art array"),
    }
}

fn master_rows() -> (Vec<(i64, String)>, Vec<(i64, String)>) {
    let text = String::from_utf8(read("catalog.seed.jsonl")).unwrap();
    let mut titles = Vec::new();
    let mut covers = Vec::new();
    for line in text.lines() {
        let line = line.trim();
        if line.is_empty() {
            continue;
        }
        let obj = json::parse(line.as_bytes()).unwrap();
        let table = picapack::jsonutil::get_str(&obj, "table").unwrap_or_default();
        let row = match picapack::jsonutil::get(&obj, "row") {
            Some(row) => row,
            None => continue,
        };
        if table == "release" {
            titles.push((
                picapack::jsonutil::get(row, "id")
                    .and_then(picapack::jsonutil::py_int)
                    .unwrap(),
                picapack::jsonutil::get_str(row, "title").unwrap_or_default(),
            ));
        } else if table == "release_cover" {
            covers.push((
                picapack::jsonutil::get(row, "release_id")
                    .and_then(picapack::jsonutil::py_int)
                    .unwrap(),
                picapack::jsonutil::get_str(row, "cover_sha256").unwrap(),
            ));
        }
    }
    (titles, covers)
}


fn wire_for<'a>(wire: &'a [((u32, u32), WireArt)], release_id: u32, kind: u32) -> &'a WireArt {
    &wire
        .iter()
        .find(|((rid, k), _)| *rid == release_id && *k == kind)
        .unwrap_or_else(|| panic!("no wire art ({release_id}, {kind})"))
        .1
}

#[test]
fn one_entry_per_release_and_kind_and_nothing_else() {
    let img = read("catalog.seed.pack");
    let wire = wire_art(&img);
    let art = manifest_art();
    let mut wire_keys: Vec<(u32, u32)> = wire.iter().map(|(k, _)| *k).collect();
    wire_keys.sort();
    let mut manifest_keys: Vec<(u32, u32)> = art
        .iter()
        .map(|e| {
            (
                picapack::jsonutil::get(e, "release_id")
                    .and_then(picapack::jsonutil::py_int)
                    .unwrap() as u32,
                picapack::jsonutil::get(e, "kind_id")
                    .and_then(picapack::jsonutil::py_int)
                    .unwrap() as u32,
            )
        })
        .collect();
    manifest_keys.sort();
    assert_eq!(manifest_keys, wire_keys);
    assert_eq!(art.len(), wire.len());
    let (titles, _covers) = master_rows();
    assert_eq!(art.len(), titles.len() * ART_KINDS.len());
}

#[test]
fn every_entry_hashes_to_the_bytes_in_the_pack() {
    let img = read("catalog.seed.pack");
    let wire = wire_art(&img);
    for e in manifest_art() {
        let rid = picapack::jsonutil::get(&e, "release_id")
            .and_then(picapack::jsonutil::py_int)
            .unwrap() as u32;
        let kind = picapack::jsonutil::get(&e, "kind_id")
            .and_then(picapack::jsonutil::py_int)
            .unwrap() as u32;
        let art = wire_for(&wire, rid, kind);
        assert_eq!(
            picapack::jsonutil::get_str(&e, "sha256").unwrap(),
            sha256_hex(&art.payload),
            "({rid}, {kind})"
        );
        assert_eq!(
            picapack::jsonutil::get(&e, "bytes")
                .and_then(picapack::jsonutil::py_int)
                .unwrap() as usize,
            art.payload.len()
        );
        assert_eq!(
            picapack::jsonutil::get(&e, "w")
                .and_then(picapack::jsonutil::py_int)
                .unwrap() as u16,
            art.w
        );
        assert_eq!(
            picapack::jsonutil::get(&e, "h")
                .and_then(picapack::jsonutil::py_int)
                .unwrap() as u16,
            art.h
        );
        assert_eq!(
            picapack::jsonutil::get(&e, "fmt")
                .and_then(picapack::jsonutil::py_int)
                .unwrap() as u16,
            art.fmt
        );
        assert_eq!(art.fmt, ART_FMT_RGB444);
    }
}

#[test]
fn key_and_id_are_both_derived_from_the_digest() {
    for e in manifest_art() {
        let sha = picapack::jsonutil::get_str(&e, "sha256").unwrap();
        assert_eq!(
            picapack::jsonutil::get_str(&e, "key").unwrap(),
            format!("art/{sha}.rgb444")
        );
        let id = picapack::jsonutil::get(&e, "id")
            .and_then(picapack::jsonutil::py_int)
            .unwrap();
        assert_eq!(id, u32::from_str_radix(&sha[..8], 16).unwrap() as i64);
        assert_ne!(id, 0, "0 means none: it cannot name art");
    }
}

#[test]
fn kind_carries_the_doc_name_and_the_pack_geometry() {
    let img = read("catalog.seed.pack");
    let wire = wire_art(&img);
    let names: Vec<(i64, &str, u32)> = ART_KINDS
        .iter()
        .map(|(k, n, e)| (*k as i64, *n, *e))
        .collect();
    let mut sizes: std::collections::BTreeMap<String, i64> = std::collections::BTreeMap::new();
    for e in manifest_art() {
        let kind = picapack::jsonutil::get(&e, "kind_id")
            .and_then(picapack::jsonutil::py_int)
            .unwrap();
        let rid = picapack::jsonutil::get(&e, "release_id")
            .and_then(picapack::jsonutil::py_int)
            .unwrap() as u32;
        let name = names.iter().find(|(k, _, _)| *k == kind).unwrap().1;
        assert_eq!(picapack::jsonutil::get_str(&e, "kind").unwrap(), name);
        let art = wire_for(&wire, rid, kind as u32);
        assert_eq!(
            picapack::jsonutil::get(&e, "w")
                .and_then(picapack::jsonutil::py_int)
                .unwrap() as u16,
            art.w
        );
        assert_eq!(
            picapack::jsonutil::get(&e, "h")
                .and_then(picapack::jsonutil::py_int)
                .unwrap() as u16,
            art.h
        );
        sizes.insert(
            name.to_string(),
            picapack::jsonutil::get(&e, "bytes")
                .and_then(picapack::jsonutil::py_int)
                .unwrap(),
        );
    }
    assert_eq!(
        sizes,
        std::collections::BTreeMap::from([
            ("MEDALLION".to_string(), 61952),
            ("TILE".to_string(), 5408),
        ])
    );
}

#[test]
fn entry_names_the_release_and_the_source_cover() {
    let (titles, covers) = master_rows();
    for e in manifest_art() {
        let rid = picapack::jsonutil::get(&e, "release_id")
            .and_then(picapack::jsonutil::py_int)
            .unwrap();
        let title = &titles.iter().find(|(id, _)| *id == rid).unwrap().1;
        assert_eq!(picapack::jsonutil::get_str(&e, "release").unwrap(), *title);
        let source = picapack::jsonutil::get_str(&e, "source_sha256").unwrap();
        let cover = &covers.iter().find(|(id, _)| *id == rid).unwrap().1;
        assert_eq!(source, *cover, "source_sha256 is the cover master");
        assert_ne!(
            source,
            picapack::jsonutil::get_str(&e, "sha256").unwrap(),
            "the source hash is never the address"
        );
    }
}

#[test]
fn art_is_a_separate_section_from_audio() {
    let doc = committed_manifest();
    let assets = match picapack::jsonutil::get(&doc, "assets") {
        Some(Value::Array(items)) => items.clone(),
        _ => panic!("manifest has no assets array"),
    };
    for row in &assets {
        assert!(picapack::jsonutil::get_str(row, "key")
            .unwrap()
            .starts_with("audio/"));
        assert!(picapack::jsonutil::get(row, "kind").is_none());
    }
    for row in manifest_art() {
        assert!(picapack::jsonutil::get_str(&row, "key")
            .unwrap()
            .starts_with("art/"));
    }
}

#[test]
fn published_artefacts_are_the_pack_bytes() {
    let img = read("catalog.seed.pack");
    let wire = wire_art(&img);
    let art_dir = pica_root().join("fixtures").join("art");
    let mut want_names: std::collections::BTreeSet<String> = std::collections::BTreeSet::new();
    for e in manifest_art() {
        let sha = picapack::jsonutil::get_str(&e, "sha256").unwrap();
        let bytes = picapack::jsonutil::get(&e, "bytes")
            .and_then(picapack::jsonutil::py_int)
            .unwrap() as usize;
        let rid = picapack::jsonutil::get(&e, "release_id")
            .and_then(picapack::jsonutil::py_int)
            .unwrap() as u32;
        let kind = picapack::jsonutil::get(&e, "kind_id")
            .and_then(picapack::jsonutil::py_int)
            .unwrap() as u32;
        let path = art_dir.join(format!("{sha}.rgb444"));
        let data = std::fs::read(&path).unwrap_or_else(|_| panic!("missing {}", path.display()));
        assert_eq!(data.len(), bytes, "{}", path.display());
        assert_eq!(sha256_hex(&data), sha, "{}", path.display());
        let payload = &wire_for(&wire, rid, kind).payload;
        assert_eq!(
            &data,
            payload,
            "published bytes must equal the pack bytes (no re-quantise, no resize, no dither)"
        );
        want_names.insert(format!("{sha}.rgb444"));
    }
    let have: std::collections::BTreeSet<String> = std::fs::read_dir(&art_dir)
        .unwrap()
        .filter_map(|e| e.ok())
        .map(|e| e.file_name().to_string_lossy().into_owned())
        .filter(|n| n.ends_with(".rgb444"))
        .collect();
    assert_eq!(have, want_names, "orphan or missing published artefacts");
}

// ---- generator parity and refusals (port of the rest of test_art_manifest.py) ----

fn fixture_path(rel: &str) -> String {
    fixture(rel).to_string_lossy().into_owned()
}

#[test]
fn committed_manifest_reproduces_byte_identically_from_the_committed_master() {
    let dir = temp_dir("art-manifest");
    let out1 = dir.join("assets1.json");
    let out2 = dir.join("assets2.json");
    let art1 = dir.join("art1");
    let art2 = dir.join("art2");
    for (out, art) in [(&out1, &art1), (&out2, &art2)] {
        let r = run_picauthor(&[
            "manifest",
            "--master",
            &fixture_path("catalog.seed.jsonl"),
            "--out",
            out.to_str().unwrap(),
            "--art-dir",
            art.to_str().unwrap(),
        ]);
        assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
        assert!(
            r.stdout
                .contains("picauthor: manifest written for 10 asset(s), 56683742 B (54.1 MiB)"),
            "{}",
            r.stdout
        );
        assert!(
            r.stdout.contains("art section: 20 artefact(s) over 10 release(s), 673600 B"),
            "{}",
            r.stdout
        );
    }
    let want = read("catalog.assets.json");
    let got1 = std::fs::read(&out1).unwrap();
    let got2 = std::fs::read(&out2).unwrap();
    assert_eq!(got1, want, "the committed manifest must regenerate byte for byte");
    assert_eq!(got2, want, "a second run must be the same bytes");
    // The regenerated artefacts equal the committed ones, with no orphans.
    let committed_dir = pica_root().join("fixtures").join("art");
    let mut want_names: Vec<String> = std::fs::read_dir(&committed_dir)
        .unwrap()
        .flatten()
        .map(|e| e.file_name().to_string_lossy().into_owned())
        .filter(|n| n.ends_with(".rgb444"))
        .collect();
    want_names.sort();
    for art in [&art1, &art2] {
        let mut got_names: Vec<String> = std::fs::read_dir(art)
            .unwrap()
            .flatten()
            .map(|e| e.file_name().to_string_lossy().into_owned())
            .collect();
        got_names.sort();
        assert_eq!(got_names, want_names);
        for name in &want_names {
            assert_eq!(
                std::fs::read(art.join(name)).unwrap(),
                std::fs::read(committed_dir.join(name)).unwrap(),
                "{name} regenerated differently"
            );
        }
    }
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn art_publish_json_equals_the_committed_art_section() {
    let r = run_picauthor(&[
        "art-publish",
        "--master",
        &fixture_path("catalog.seed.jsonl"),
        "--no-write",
        "--json",
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    let section = json::parse(r.stdout.as_bytes()).expect("art-publish --json output");
    let committed = manifest_art();
    assert_eq!(
        picapack::pyjson::dumps(&section, false, None),
        picapack::pyjson::dumps(&Value::Array(committed), false, None),
        "art-publish --json must equal the committed manifest's art array"
    );
    // Non-JSON output names the kinds and the totals.
    let r = run_picauthor(&[
        "art-publish",
        "--master",
        &fixture_path("catalog.seed.jsonl"),
        "--no-write",
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    assert!(r.stdout.contains("MEDALLION"), "{}", r.stdout);
    assert!(r.stdout.contains("TILE"), "{}", r.stdout);
    assert!(
        r.stdout.contains("20 artefact(s) over 10 release(s), 673600 B (MEDALLION 619520, TILE 54080) -> (not written)"),
        "{}",
        r.stdout
    );
}

#[test]
fn manifest_cli_refuses_a_missing_cover_and_writes_nothing() {
    let dir = temp_dir("art-refuse");
    // A master with release 3's release_cover row gone.
    let text = String::from_utf8(read("catalog.seed.jsonl")).unwrap();
    let mut patched = String::new();
    for line in text.lines() {
        let trimmed = line.trim();
        if trimmed.is_empty() {
            continue;
        }
        let obj = json::parse(trimmed.as_bytes()).unwrap();
        if picapack::jsonutil::get_str(&obj, "table").as_deref() == Some("release_cover") {
            if let Some(row) = picapack::jsonutil::get(&obj, "row") {
                if picapack::jsonutil::get(row, "release_id")
                    .and_then(picapack::jsonutil::py_int)
                    == Some(3)
                {
                    continue;
                }
            }
        }
        patched.push_str(trimmed);
        patched.push('\n');
    }
    let no_cover = dir.join("no-cover.jsonl");
    std::fs::write(&no_cover, patched).unwrap();
    let out = dir.join("assets.json");
    let art = dir.join("art");
    let r = run_picauthor(&[
        "manifest",
        "--master",
        no_cover.to_str().unwrap(),
        "--out",
        out.to_str().unwrap(),
        "--art-dir",
        art.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 1, "{}{}", r.stdout, r.stderr);
    assert!(r.stderr.contains("ART_MISSING"), "{}", r.stderr);
    assert!(r.stderr.contains("'Bitches Brew'"), "{}", r.stderr);
    assert!(r.stderr.contains("release 3"), "{}", r.stderr);
    assert!(
        !out.exists(),
        "a refused run must not leave a manifest behind"
    );
    // Unless the absence is declared: --allow-missing-art 3 skips it.
    let r = run_picauthor(&[
        "manifest",
        "--master",
        no_cover.to_str().unwrap(),
        "--out",
        out.to_str().unwrap(),
        "--art-dir",
        art.to_str().unwrap(),
        "--allow-missing-art",
        "3",
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    let doc = json::parse(&std::fs::read(&out).unwrap()).unwrap();
    let art_items = match picapack::jsonutil::get(&doc, "art") {
        Some(Value::Array(items)) => items.clone(),
        other => panic!("art: {other:?}"),
    };
    let mut ids: Vec<i64> = art_items
        .iter()
        .filter_map(|e| {
            picapack::jsonutil::get(e, "release_id").and_then(picapack::jsonutil::py_int)
        })
        .collect();
    ids.sort();
    ids.dedup();
    assert_eq!(ids, vec![1, 6, 9, 11, 13, 15, 16, 18, 19]);
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn art_refusals_are_named() {
    use picapack::art::{
        build_pairs, build_pairs_with, publish, ReleaseView, ART_DIGEST_MISMATCH, ART_MALFORMED,
        ART_MISSING, ART_SIZE,
    };
    use std::collections::BTreeMap;

    let empty = BTreeMap::new();

    // ART_MISSING: no cover row -> named, with the release spelled out.
    let no_cover = vec![ReleaseView {
        release_id: 42,
        release: "No Sleeve".to_string(),
        cover_sha256: None,
    }];
    let bad = build_pairs(&no_cover, &empty, &[]).unwrap_err();
    assert_eq!(bad.code, ART_MISSING);
    assert_eq!(bad.release_id, Some(42));
    assert!(bad.describe().contains("No Sleeve"), "{}", bad.describe());
    assert!(bad.describe().contains("42"), "{}", bad.describe());
    // A declared-artless release is skipped, not refused.
    assert!(build_pairs(&no_cover, &empty, &[42]).unwrap().is_empty());

    // ART_MALFORMED: not 64 lowercase hex (empty is ART_MISSING, not malformed).
    for bad_hash in ["not-hex", &"A".repeat(64), &"0".repeat(63), &"ab".repeat(31)] {
        let rels = vec![ReleaseView {
            release_id: 7,
            release: "Bad Hash".to_string(),
            cover_sha256: Some(Value::String(bad_hash.to_string())),
        }];
        let refusal = build_pairs(&rels, &empty, &[]).unwrap_err();
        assert_eq!(refusal.code, ART_MALFORMED, "{bad_hash}");
        assert_eq!(refusal.release_id, Some(7));
    }

    // ART_SIZE: a payload that is not 2*w*h for its kind.
    let short_rels = vec![ReleaseView {
        release_id: 3,
        release: "Short".to_string(),
        cover_sha256: Some(Value::String("ab".repeat(32))),
    }];
    let short = |_sha: &str| -> Result<Vec<(u16, u32, Vec<u8>)>, String> {
        Ok(vec![
            (0, 176, vec![0u8; 16]),
            (1, 52, vec![0u8; 2 * 52 * 52]),
        ])
    };
    let refusal = build_pairs_with(&short_rels, &empty, &[], short).unwrap_err();
    assert_eq!(refusal.code, ART_SIZE);
    assert!(refusal.describe().contains("61952"), "{}", refusal.describe());

    // A missing kind is ART_MALFORMED.
    let half_rels = vec![ReleaseView {
        release_id: 4,
        release: "Half".to_string(),
        cover_sha256: Some(Value::String("cd".repeat(32))),
    }];
    let half = |_sha: &str| -> Result<Vec<(u16, u32, Vec<u8>)>, String> {
        Ok(vec![(0, 176, vec![0u8; 2 * 176 * 176])])
    };
    assert_eq!(
        build_pairs_with(&half_rels, &empty, &[], half)
            .unwrap_err()
            .code,
        ART_MALFORMED
    );

    // ART_DIGEST_MISMATCH: a declared digest is verified, never copied.
    let claimed_rels = vec![ReleaseView {
        release_id: 5,
        release: "Claimed".to_string(),
        cover_sha256: Some(Value::String("ab".repeat(32))),
    }];
    let good = |_s: &str| -> Result<Vec<(u16, u32, Vec<u8>)>, String> {
        Ok(vec![
            (0, 176, vec![1u8; 2 * 176 * 176]),
            (1, 52, vec![2u8; 2 * 52 * 52]),
        ])
    };
    let pairs = build_pairs_with(&claimed_rels, &empty, &[], good).unwrap();
    let mut real: BTreeMap<u16, String> = BTreeMap::new();
    for (entry, _) in &pairs {
        real.insert(
            picapack::jsonutil::get(entry, "kind_id")
                .and_then(picapack::jsonutil::py_int)
                .unwrap() as u16,
            picapack::jsonutil::get_str(entry, "sha256").unwrap(),
        );
    }
    let mut declared = BTreeMap::new();
    declared.insert((5i64, 0u16), real[&0].clone());
    declared.insert((5i64, 1u16), real[&1].clone());
    assert_eq!(
        build_pairs_with(&claimed_rels, &declared, &[], good)
            .unwrap()
            .len(),
        2,
        "an honest claim passes"
    );
    let mut lying = BTreeMap::new();
    lying.insert((5i64, 0u16), "0".repeat(64));
    let refusal = build_pairs_with(&claimed_rels, &lying, &[], good).unwrap_err();
    assert_eq!(refusal.code, ART_DIGEST_MISMATCH);
    assert!(
        refusal.describe().contains("refused rather than copied"),
        "{}",
        refusal.describe()
    );

    // publish refuses an existing file that belies its own name.
    let dir = temp_dir("art-publish-bad");
    let fake_sha = "ee".repeat(32);
    std::fs::write(dir.join(format!("{fake_sha}.rgb444")), b"junk").unwrap();
    let entry = Value::Object(vec![
        ("sha256".to_string(), Value::String(fake_sha)),
        ("release_id".to_string(), Value::Number(json::Number::Raw("6".into()))),
        ("release".to_string(), Value::String("Served".into())),
        ("bytes".to_string(), Value::Number(json::Number::Raw("4".into()))),
    ]);
    let refusal = publish(&[(entry, b"good".to_vec())], &dir).unwrap_err();
    assert_eq!(refusal.code, ART_DIGEST_MISMATCH);
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn manifest_cli_refuses_a_non_integer_allow_missing_art() {
    let r = run_picauthor(&[
        "manifest",
        "--master",
        &fixture_path("catalog.seed.jsonl"),
        "--out",
        "/dev/null",
        "--no-art-write",
        "--allow-missing-art",
        "not-a-release",
    ]);
    assert_eq!(r.code, 1, "{}{}", r.stdout, r.stderr);
    assert!(r.stderr.contains("--allow-missing-art"), "{}", r.stderr);
}
