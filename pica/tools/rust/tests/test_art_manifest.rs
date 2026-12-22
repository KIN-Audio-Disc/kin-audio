//! Port of the wire-art half of `pica/tests/test_art_manifest.py`: the art
//! ADDRESS (`fixtures/catalog.assets.json`) against the bytes the committed
//! pack carries, and the published artefacts on disk.
//!
//! No packer code: the section is walked from the header alone, exactly as
//! `src/catalog.c` does at open (`CATALOG.md` §7.5, §13.5).

mod common;

use common::{pica_root, read, sha256_hex, u16le, u32le};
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
