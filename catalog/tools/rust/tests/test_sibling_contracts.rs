//! Sibling contracts — ports of `catalog/tests/test_sibling_contracts.py`
//! (kin-playlist/1, kin-work-rights/1 against the canonical golden fixture).

mod common;

use std::fs;

use common::catalog_root;
use kin_catalog::value::{json_eq, parse_json_bytes, J};
use kin_catalog::validate::validate;

fn load(relative: &str) -> J {
    parse_json_bytes(&fs::read(catalog_root().join(relative)).unwrap()).unwrap()
}

fn assert_refusal(refusals: &[String], code: &str) {
    assert!(
        refusals.iter().any(|row| row.starts_with(&format!("{code} "))),
        "expected {code}, got {refusals:?}"
    );
}

fn validate_doc(schema: &J, doc: &J, reference: Option<&J>) -> Vec<String> {
    validate(schema, doc, reference).unwrap()
}

fn get<'a>(value: &'a J, key: &str) -> &'a J {
    value.get(key).expect("member exists")
}

fn entry_mut(doc: &mut J, index: usize) -> &mut J {
    let playlist = doc.get_mut("playlist").expect("playlist");
    let entries = playlist
        .get_mut("entries")
        .expect("entries")
        .as_array_mut()
        .expect("entries array");
    &mut entries[index]
}

#[test]
fn playlist_fixture_resolves_against_canonical() {
    let canonical = load("fixtures/golden/canonical-1.json");
    let schema = load("schema/kin-playlist-1.json");
    let playlist = load("fixtures/golden/playlist-1.json");
    assert_eq!(
        validate_doc(&schema, &playlist, Some(&canonical)),
        Vec::<String>::new()
    );
}

#[test]
fn playlist_standalone_has_no_resolution_claim() {
    let schema = load("schema/kin-playlist-1.json");
    let playlist = load("fixtures/golden/playlist-1.json");
    assert_eq!(validate_doc(&schema, &playlist, None), Vec::<String>::new());
}

#[test]
fn playlist_duplicate_entry_is_named() {
    let canonical = load("fixtures/golden/canonical-1.json");
    let schema = load("schema/kin-playlist-1.json");
    let mut doc = load("fixtures/golden/playlist-1.json");
    let first = entry_mut(&mut doc, 0).clone();
    *entry_mut(&mut doc, 1) = first;
    assert_refusal(
        &validate_doc(&schema, &doc, Some(&canonical)),
        "PLAYLIST_DUPLICATE_ENTRY",
    );
}

#[test]
fn playlist_unresolved_pair_is_named() {
    let canonical = load("fixtures/golden/canonical-1.json");
    let schema = load("schema/kin-playlist-1.json");
    let mut doc = load("fixtures/golden/playlist-1.json");
    entry_mut(&mut doc, 0).set("track_no", J::int(99));
    assert_refusal(
        &validate_doc(&schema, &doc, Some(&canonical)),
        "PLAYLIST_UNRESOLVED_PAIR",
    );
}

#[test]
fn playlist_out_of_range_is_named() {
    let canonical = load("fixtures/golden/canonical-1.json");
    let schema = load("schema/kin-playlist-1.json");
    let mut doc = load("fixtures/golden/playlist-1.json");
    entry_mut(&mut doc, 0).set("track_no", J::int(70000));
    let refusals = validate_doc(&schema, &doc, Some(&canonical));
    assert_refusal(&refusals, "PLAYLIST_OUT_OF_RANGE");
    assert_refusal(&refusals, "PLAYLIST_UNRESOLVED_PAIR");

    let mut doc = load("fixtures/golden/playlist-1.json");
    let first = entry_mut(&mut doc, 0).clone();
    let playlist = doc.get_mut("playlist").expect("playlist");
    let entries = playlist
        .get_mut("entries")
        .expect("entries")
        .as_array_mut()
        .expect("entries array");
    *entries = vec![first; 65];
    assert_refusal(
        &validate_doc(&schema, &doc, Some(&canonical)),
        "PLAYLIST_OUT_OF_RANGE",
    );
}

#[test]
fn playlist_name_and_time_limits_are_named() {
    let schema = load("schema/kin-playlist-1.json");
    let mut doc = load("fixtures/golden/playlist-1.json");
    get(get(&doc, "playlist"), "name");
    doc.get_mut("playlist")
        .unwrap()
        .get_mut("name")
        .unwrap()
        .set("canon", J::str("é".repeat(9)));
    assert_refusal(&validate_doc(&schema, &doc, None), "PLAYLIST_NAME_TOO_LONG");

    let mut doc = load("fixtures/golden/playlist-1.json");
    doc.get_mut("playlist")
        .unwrap()
        .set("updated_at_tick", J::int(1));
    assert_refusal(&validate_doc(&schema, &doc, None), "PLAYLIST_TIME_MISMATCH");
}

#[test]
fn playlist_keeps_order_and_has_no_id_field() {
    let canonical = load("fixtures/golden/canonical-1.json");
    let schema = load("schema/kin-playlist-1.json");
    let doc = load("fixtures/golden/playlist-1.json");
    let playlist = get(&doc, "playlist");
    let pairs: Vec<(i128, i128)> = get(playlist, "entries")
        .as_array()
        .unwrap()
        .iter()
        .map(|row| {
            (
                get(row, "release_id").as_i128().unwrap(),
                get(row, "track_no").as_i128().unwrap(),
            )
        })
        .collect();
    assert_eq!(pairs, vec![(1030, 2), (1030, 1)]);
    assert!(!playlist.has("id"));

    let mut bad = doc.clone();
    bad.get_mut("playlist").unwrap().set("id", J::str("uuid"));
    assert_refusal(
        &validate_doc(&schema, &bad, Some(&canonical)),
        "ADDITIONAL_PROPERTY",
    );
}

#[test]
fn work_rights_fixture_resolves_against_canonical() {
    let canonical = load("fixtures/golden/canonical-1.json");
    let schema = load("schema/kin-work-rights-1.json");
    let rights = load("fixtures/golden/work-rights-1.json");
    assert_eq!(
        validate_doc(&schema, &rights, Some(&canonical)),
        Vec::<String>::new()
    );
}

#[test]
fn work_rights_named_refusals() {
    let canonical = load("fixtures/golden/canonical-1.json");
    let schema = load("schema/kin-work-rights-1.json");
    let rights = load("fixtures/golden/work-rights-1.json");

    let mut doc = rights.clone();
    let work = doc.get_mut("work").unwrap();
    work.remove("isrc");
    work.remove("iswc");
    assert_refusal(&validate_doc(&schema, &doc, None), "WORK_IDENTIFIER_REQUIRED");

    let mut doc = rights.clone();
    doc.get_mut("work")
        .unwrap()
        .get_mut("writers")
        .unwrap()
        .as_array_mut()
        .unwrap()[0]
        .set("percentage", J::int(40));
    assert_refusal(&validate_doc(&schema, &doc, None), "WORK_SHARE_SUM");

    let mut doc = rights.clone();
    let writers = doc
        .get_mut("work")
        .unwrap()
        .get_mut("writers")
        .unwrap()
        .as_array_mut()
        .unwrap();
    let duplicate = writers[0].clone();
    writers.push(duplicate);
    writers[1].set("percentage", J::int(0));
    assert_refusal(&validate_doc(&schema, &doc, None), "WORK_DUPLICATE_WRITER");

    let mut doc = rights.clone();
    doc.get_mut("work")
        .unwrap()
        .set("track_no", J::int(7));
    assert_refusal(
        &validate_doc(&schema, &doc, Some(&canonical)),
        "WORK_PAIR_UNRESOLVED",
    );

    let mut doc = rights.clone();
    let payee = get(get(get(&doc, "work"), "producer_royalty"), "payee").clone();
    doc.get_mut("work").unwrap().set(
        "producer_royalty",
        J::object(vec![
            ("kind", J::str("NONE")),
            ("percentage", J::int(3)),
            ("payee", payee),
        ]),
    );
    assert_refusal(&validate_doc(&schema, &doc, None), "WORK_ROYALTY_MISMATCH");
}

#[test]
fn work_rights_carries_date_signature_and_no_global_id() {
    let rights = load("fixtures/golden/work-rights-1.json");
    let work = get(&rights, "work");
    assert!(json_eq(
        get(work, "as_of"),
        &J::object(vec![
            ("y", J::int(2026)),
            ("m", J::int(3)),
            ("d", J::int(14)),
        ])
    ));
    assert!(json_eq(
        get(work, "signature"),
        &J::object(vec![
            (
                "reference",
                J::str("split-sheets/kin-release-1030-track-1.pdf")
            ),
            ("method", J::str("SPLIT_SHEET")),
        ])
    ));
    assert!(!work.has("id"));
}
