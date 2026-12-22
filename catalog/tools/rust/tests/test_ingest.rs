//! Ingest, digest, loss-report and CLI tests — ports of
//! `catalog/tests/test_ingest.py`. Fixtures are bytes built here.

mod common;

use std::fs;
use std::path::PathBuf;
use std::process::Command;

use common::*;
use kin_catalog::value::{compact_sorted, json_eq, parse_json_bytes, J};
use kin_catalog::validate::validate;
use kin_catalog::{ingest, parse_id3, strip_id3, IngestError, IngestParams, IngestRefusal};

fn audio_bytes() -> Vec<u8> {
    let mut out = vec![0xff, 0xfb, 0x90, 0x00];
    out.extend(0u8..64);
    out
}

fn image_bytes() -> &'static [u8] {
    b"\x89PNG\r\n\x1a\nimage-bytes"
}

fn art() -> J {
    J::object(vec![
        ("kind", J::str("TILE")),
        ("w", J::int(2)),
        ("h", J::int(2)),
        ("sha256", J::str("11".repeat(32))),
    ])
}

fn art_sha256() -> String {
    "11".repeat(32)
}

fn apic_payload(image: &[u8]) -> Vec<u8> {
    let mut out = b"\x03image/png\x00\x03front\x00".to_vec();
    out.extend_from_slice(image);
    out
}

fn hex(bytes: &[u8]) -> String {
    let mut out = String::new();
    for byte in bytes {
        out.push_str(&format!("{byte:02x}"));
    }
    out
}

fn sha256_hex(bytes: &[u8]) -> String {
    hex(&sha256::digest(bytes))
}

struct FrameOpts {
    title: String,
    artists: Vec<String>,
    date: String,
    year: String,
    track: String,
}

impl Default for FrameOpts {
    fn default() -> Self {
        Self {
            title: "Nuit blanche".to_string(),
            artists: vec!["Ada Étoile".to_string(), "Björk".to_string()],
            date: "2026-03-14".to_string(),
            year: "2026".to_string(),
            track: "9".to_string(),
        }
    }
}

fn frames_with(opts: FrameOpts) -> Vec<Vec<u8>> {
    let artists = opts.artists.join("\x00");
    let first_artist = opts.artists.first().cloned().unwrap_or_default();
    let mut popm = b"user@example.com\x00\xfa".to_vec();
    popm.extend_from_slice(&10u32.to_be_bytes());
    vec![
        frame_bytes("TIT2", &text_payload(&opts.title, 3)),
        frame_bytes("TPE1", &text_payload(&artists, 3)),
        frame_bytes("TPE2", &text_payload(&first_artist, 3)),
        frame_bytes("TALB", &text_payload("Nocturnes", 3)),
        frame_bytes("TDRC", &text_payload(&opts.date, 3)),
        frame_bytes("TYER", &text_payload(&opts.year, 3)),
        frame_bytes("TCON", &text_payload("ambient\x00nuit", 3)),
        frame_bytes("TSRC", &text_payload("USAAA2600001", 3)),
        frame_bytes("TXXX", b"\x03mood\x00nocturne"),
        frame_bytes("COMM", b"\x03engnote\x00text"),
        frame_bytes("POPM", &popm),
        frame_bytes("APIC", &apic_payload(image_bytes())),
        frame_bytes("TRCK", &text_payload(&opts.track, 3)),
    ]
}

fn frames() -> Vec<Vec<u8>> {
    frames_with(FrameOpts::default())
}

fn good_data() -> Vec<u8> {
    let mut out = tag_v23(&frames());
    out.extend_from_slice(&audio_bytes());
    out
}

fn default_params() -> IngestParams {
    IngestParams {
        release_id: Some(1030),
        track_no: Some(1),
        duration_s: Some(223),
        channels: Some(2),
        sample_rate_hz: Some(44100),
        allow_v1: false,
        cover_art_json: None,
    }
}

fn schema() -> J {
    parse_json_bytes(&fs::read(catalog_root().join("schema/kin-release-song-1.json")).unwrap())
        .unwrap()
}

fn loss_contains(losses: &[String], code: &str) -> bool {
    losses.iter().any(|item| item == code)
}

fn refusal(result: Result<(J, Vec<String>), IngestError>) -> IngestRefusal {
    match result {
        Err(IngestError::Refusal(refusal)) => refusal,
        Err(IngestError::Id3(error)) => panic!("unexpected id3 refusal: {error:?}"),
        Ok((doc, _)) => panic!("expected refusal, got {doc:?}"),
    }
}

fn get<'a>(value: &'a J, key: &str) -> &'a J {
    value.get(key).expect("member exists")
}

fn text<'a>(value: &'a J, key: &str) -> &'a str {
    get(value, key).as_str().expect("string member")
}

#[test]
fn golden_ingest_validates() {
    let data = good_data();
    let mut params = default_params();
    params.cover_art_json = Some(art());
    let (document, losses) = ingest(&data, &params).unwrap();
    assert_eq!(validate(&schema(), &document, None).unwrap(), Vec::<String>::new());
    let song = &get(&document, "songs").as_array().unwrap()[0];
    let release = get(&document, "release");
    assert!(json_eq(
        get(song, "title"),
        &J::object(vec![
            ("canon", J::str("Nuit blanche")),
            ("fold", J::str("Nuit blanche"))
        ])
    ));
    let artist_folds: Vec<&str> = get(song, "artists")
        .as_array()
        .unwrap()
        .iter()
        .map(|artist| text(get(artist, "name"), "fold"))
        .collect();
    assert_eq!(artist_folds, vec!["Ada Etoile", "Bjork"]);
    assert_eq!(text(get(song, "line"), "canon"), "Ada Étoile");
    assert_eq!(
        text(get(release, "display_artist"), "fold"),
        "Ada Etoile"
    );
    assert!(json_eq(
        get(release, "released"),
        &J::object(vec![
            ("y", J::int(2026)),
            ("m", J::int(3)),
            ("d", J::int(14))
        ])
    ));
    let tags: Vec<&str> = get(song, "tags")
        .as_array()
        .unwrap()
        .iter()
        .map(|tag| tag.as_str().unwrap())
        .collect();
    assert_eq!(tags, vec!["ambient", "nuit"]);
    assert_eq!(text(get(song, "identifiers"), "isrc"), "USAAA2600001");
    assert!(json_eq(
        &get(song, "custom").as_array().unwrap()[0],
        &J::object(vec![
            ("name", J::str("mood")),
            ("value", J::str("nocturne"))
        ])
    ));
    assert!(loss_contains(&losses, "UNMAPPED_COMM"));
    assert!(loss_contains(&losses, "UNMAPPED_POPM"));
    assert!(!loss_contains(&losses, "UNMAPPED_APIC"));
    let cover = get(release, "cover");
    assert_eq!(text(cover, "sha256"), sha256_hex(image_bytes()));
    assert_eq!(
        get(cover, "art").as_array().unwrap()[0]
            .get("bytes")
            .unwrap()
            .as_i128(),
        Some(8)
    );
}

#[test]
fn provenance_rows_and_pins() {
    let data = good_data();
    let mut params = default_params();
    params.cover_art_json = Some(art());
    let (document, losses) = ingest(&data, &params).unwrap();
    let song = &get(&document, "songs").as_array().unwrap()[0];
    let provenance = get(song, "provenance");
    let source_refs = get(provenance, "source_refs").as_array().unwrap();
    assert!(json_eq(
        &source_refs[0],
        &J::object(vec![
            ("system", J::str("pin")),
            ("key", J::str("release_id=1030"))
        ])
    ));
    assert!(json_eq(
        &source_refs[1],
        &J::object(vec![
            ("system", J::str("pin")),
            ("key", J::str("track_no=1"))
        ])
    ));
    let parsed = parse_id3(&data).unwrap();
    let expected_ids: Vec<&str> = parsed.frames.iter().map(|f| f.id.as_str()).collect();
    let actual_ids: Vec<&str> = get(provenance, "id3")
        .as_array()
        .unwrap()
        .iter()
        .map(|row| text(row, "id"))
        .collect();
    assert_eq!(actual_ids, expected_ids);
    assert!(loss_contains(&losses, "AMBIGUOUS_TRACK_KEY"));
    assert_eq!(get(song, "track_no").as_i128(), Some(1));
}

#[test]
fn digest_is_over_stripped_audio() {
    let data = good_data();
    let mut other_frames = frames_with(FrameOpts {
        title: "Different title".to_string(),
        ..FrameOpts::default()
    });
    other_frames.retain(|_| true);
    let mut other = tag_v23(&other_frames);
    other.extend_from_slice(&audio_bytes());
    let mut params = default_params();
    params.cover_art_json = Some(art());
    let (first, _) = ingest(&data, &params).unwrap();
    let (second, _) = ingest(&other, &params).unwrap();
    let first_sha = text(get(&get(&first, "songs").as_array().unwrap()[0], "audio"), "sha256");
    let second_sha = text(get(&get(&second, "songs").as_array().unwrap()[0], "audio"), "sha256");
    assert_eq!(first_sha, second_sha);
    assert_eq!(first_sha, sha256_hex(&audio_bytes()));
    assert_ne!(first_sha, sha256_hex(&data));
    assert_eq!(strip_id3(&data).unwrap(), audio_bytes().as_slice());
    let mut changed_data = tag_v23(&frames());
    changed_data.extend_from_slice(&audio_bytes());
    changed_data.push(b'x');
    let (changed, _) = ingest(&changed_data, &params).unwrap();
    let changed_sha = text(
        get(&get(&changed, "songs").as_array().unwrap()[0], "audio"),
        "sha256",
    );
    assert_ne!(changed_sha, first_sha);
}

#[test]
fn identity_pins_required() {
    let data = good_data();
    let mut params = default_params();
    params.cover_art_json = Some(art());
    params.release_id = None;
    assert!(refusal(ingest(&data, &params)).codes.contains(&"MISSING_PIN".to_string()));

    let mut params = default_params();
    params.cover_art_json = Some(art());
    params.track_no = Some(0);
    assert!(refusal(ingest(&data, &params)).codes.contains(&"MISSING_PIN".to_string()));

    let mut params = default_params();
    params.cover_art_json = Some(art());
    params.duration_s = Some(0);
    assert!(refusal(ingest(&data, &params)).codes.contains(&"MISSING_PIN".to_string()));
}

#[test]
fn missing_required_reaches_validator() {
    let stripped = tag_v23(&[
        frame_bytes("TDRC", &text_payload("2026-03-14", 3)),
        frame_bytes("TYER", &text_payload("2026", 3)),
    ]);
    let mut data = stripped;
    data.extend_from_slice(&audio_bytes());
    assert!(refusal(ingest(&data, &default_params()))
        .codes
        .contains(&"REQUIRED".to_string()));
}

#[test]
fn date_conflict_refuses() {
    let mut raw = tag_v23(&frames_with(FrameOpts {
        date: "2020-01-01".to_string(),
        year: "2026-01-01".to_string(),
        ..FrameOpts::default()
    }));
    raw.extend_from_slice(&audio_bytes());
    let mut params = default_params();
    params.cover_art_json = Some(art());
    assert!(refusal(ingest(&raw, &params))
        .codes
        .contains(&"AMBIGUOUS_DATE".to_string()));
}

#[test]
fn apic_loss_unless_art_supplied() {
    let data = good_data();
    let (without, losses) = ingest(&data, &default_params()).unwrap();
    assert!(loss_contains(&losses, "UNMAPPED_APIC"));
    assert!(!get(&without, "release").has("cover"));
    let mut params = default_params();
    params.cover_art_json = Some(J::object(vec![("art", J::Array(vec![art()]))]));
    let (with_art, _) = ingest(&data, &params).unwrap();
    assert_eq!(validate(&schema(), &with_art, None).unwrap(), Vec::<String>::new());
    assert_eq!(
        text(
            &get(get(&with_art, "release"), "cover")
                .get("art")
                .unwrap()
                .as_array()
                .unwrap()[0],
            "sha256"
        ),
        art_sha256()
    );
}

#[test]
fn losses_for_empty_tag_and_v1() {
    let mut raw = tag_v23(&frames());
    raw.extend_from_slice(&audio_bytes());
    raw.extend_from_slice(&v1_block_default());
    let mut params = default_params();
    params.cover_art_json = Some(art());
    let (denied, denied_losses) = ingest(&raw, &params).unwrap();
    assert!(loss_contains(&denied_losses, "UNMAPPED_ID3V1"));
    let mut params_allowed = params.clone();
    params_allowed.allow_v1 = true;
    let (allowed, allowed_losses) = ingest(&raw, &params_allowed).unwrap();
    assert!(!loss_contains(&allowed_losses, "UNMAPPED_ID3V1"));
    assert_eq!(
        text(get(&get(&denied, "songs").as_array().unwrap()[0], "title"), "canon"),
        "Nuit blanche"
    );
    assert_eq!(
        text(get(&get(&denied, "songs").as_array().unwrap()[0], "audio"), "sha256"),
        text(get(&get(&allowed, "songs").as_array().unwrap()[0], "audio"), "sha256")
    );

    let mut v1_only = audio_bytes();
    v1_only.extend_from_slice(&v1_block(
        "Ada Étoile",
        "Björk",
        "Nocturnes",
        "2026",
        "note",
        7,
        17,
    ));
    let mut v1_params = default_params();
    v1_params.allow_v1 = true;
    let (v1_doc, v1_losses) = ingest(&v1_only, &v1_params).unwrap();
    assert_eq!(validate(&schema(), &v1_doc, None).unwrap(), Vec::<String>::new());
    let v1_song = &get(&v1_doc, "songs").as_array().unwrap()[0];
    assert_eq!(text(get(v1_song, "title"), "canon"), "Ada Étoile");
    assert_eq!(text(get(get(&v1_doc, "release"), "title"), "canon"), "Nocturnes");
    assert!(!get(&v1_doc, "release").has("released"));
    assert!(loss_contains(&v1_losses, "UNMAPPED_TDRC"));
    assert!(loss_contains(&v1_losses, "AMBIGUOUS_TRACK_KEY"));
}

#[test]
fn empty_genre_loss_not_refusal() {
    let mut raw = tag_v23(&[
        frame_bytes("TIT2", &text_payload("Nuit blanche", 3)),
        frame_bytes("TPE1", &text_payload("Ada Étoile", 3)),
        frame_bytes("TPE2", &text_payload("Ada Étoile", 3)),
        frame_bytes("TALB", &text_payload("Nocturnes", 3)),
        frame_bytes("TCON", &text_payload("ambient\x00歌", 3)),
    ]);
    raw.extend_from_slice(&audio_bytes());
    let (document, losses) = ingest(&raw, &default_params()).unwrap();
    assert!(loss_contains(&losses, "UNMAPPED_TAG"));
    let song = &get(&document, "songs").as_array().unwrap()[0];
    let tags: Vec<&str> = get(song, "tags")
        .as_array()
        .unwrap()
        .iter()
        .map(|tag| tag.as_str().unwrap())
        .collect();
    assert_eq!(tags, vec!["ambient"]);
    assert_eq!(validate(&schema(), &document, None).unwrap(), Vec::<String>::new());
}

fn temp_dir(name: &str) -> PathBuf {
    let dir = std::env::temp_dir().join(format!("kin-catalog-{name}-{}", std::process::id()));
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).unwrap();
    dir
}

#[test]
fn cli_ok_is_byte_identical_and_refusal_writes_nothing() {
    let root = temp_dir("ingest-cli");
    let audio_path = root.join("song.mp3");
    fs::write(&audio_path, good_data()).unwrap();
    let art_path = root.join("art.json");
    fs::write(&art_path, compact_sorted(&art())).unwrap();
    let mut outputs = Vec::new();
    for name in ["first.json", "second.json"] {
        let out = root.join(name);
        let result = Command::new(bin_path())
            .arg("ingest")
            .arg(&audio_path)
            .args(["--release-id", "1030", "--track-no", "1"])
            .args(["--duration-s", "223", "--channels", "2", "--sample-rate", "44100"])
            .arg("--art-json")
            .arg(&art_path)
            .arg("--out")
            .arg(&out)
            .output()
            .unwrap();
        assert_eq!(result.status.code(), Some(0), "{}", String::from_utf8_lossy(&result.stderr));
        let stdout = String::from_utf8_lossy(&result.stdout);
        assert!(
            stdout.starts_with(&format!("OK {}\n", audio_path.display())),
            "{stdout}"
        );
        outputs.push(fs::read(&out).unwrap());
    }
    assert_eq!(outputs[0], outputs[1]);
    assert!(outputs[0].ends_with(b"\n"));
    let parsed = parse_json_bytes(&outputs[0]).unwrap();
    assert_eq!(text(&parsed, "schema"), "kin-release-song/1");

    let bad = root.join("bad.mp3");
    let mut bad_bytes = b"ID3\x05\x00\x00".to_vec();
    bad_bytes.extend_from_slice(&[0u8; 4]);
    fs::write(&bad, bad_bytes).unwrap();
    let refused = root.join("refused.json");
    let result = Command::new(bin_path())
        .arg("ingest")
        .arg(&bad)
        .args(["--release-id", "1030", "--track-no", "1"])
        .args(["--duration-s", "223", "--channels", "2", "--sample-rate", "44100"])
        .arg("--out")
        .arg(&refused)
        .output()
        .unwrap();
    assert_eq!(result.status.code(), Some(1), "{}", String::from_utf8_lossy(&result.stderr));
    let stdout = String::from_utf8_lossy(&result.stdout);
    assert!(
        stdout.starts_with(&format!("REFUSAL {}: UNSUPPORTED_VERSION", bad.display())),
        "{stdout}"
    );
    assert!(!refused.exists());
    let _ = fs::remove_dir_all(&root);
}
