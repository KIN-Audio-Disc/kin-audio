//! Tests for `kin-release-song/1` — ports of `catalog/tests/test_validate.py`.
//! Every instance under test is a deep copy of the golden fixture with one
//! targeted mutation.

mod common;

use std::collections::BTreeSet;
use std::fs;
use std::path::PathBuf;
use std::process::Command;

use common::{bin_path, catalog_root};
use kin_catalog::value::{compact_sorted, parse_json_bytes, J};
use kin_catalog::validate::{
    validate, UnsupportedKeywordError, DOCUMENT_CHECKS, SUPPORTED_KEYWORDS,
};

fn schema_path() -> PathBuf {
    catalog_root().join("schema/kin-release-song-1.json")
}

fn golden_path() -> PathBuf {
    catalog_root().join("fixtures/golden/canonical-1.json")
}

fn load(path: &PathBuf) -> J {
    let bytes = fs::read(path).unwrap();
    parse_json_bytes(&bytes).unwrap()
}

trait JExt {
    fn m(&mut self, key: &str) -> &mut J;
    fn i(&mut self, index: usize) -> &mut J;
}

impl JExt for J {
    fn m(&mut self, key: &str) -> &mut J {
        self.get_mut(key).expect("fixture member exists")
    }

    fn i(&mut self, index: usize) -> &mut J {
        &mut self.as_array_mut().expect("fixture is array")[index]
    }
}

fn add_int(value: &mut J, delta: i128) {
    let current = value.as_i128().expect("fixture is integer");
    *value = J::Number((current + delta).to_string());
}

fn schema_keywords(node: &J, found: &mut BTreeSet<String>) {
    match node {
        J::Array(items) => {
            for item in items {
                schema_keywords(item, found);
            }
        }
        J::Object(entries) => {
            for (key, _) in entries {
                found.insert(key.clone());
            }
            if let Some(properties) = node.get("properties").and_then(J::as_object) {
                for (_, subschema) in properties {
                    schema_keywords(subschema, found);
                }
            }
            if let Some(items) = node.get("items") {
                schema_keywords(items, found);
            }
        }
        _ => {}
    }
}

fn assert_refusal(got: &[String], code: &str) -> Vec<String> {
    assert!(
        got.iter().any(|row| row.starts_with(&format!("{code} "))),
        "expected {code}, got {got:?}"
    );
    for row in got {
        let code_part = row.split(' ').next().unwrap_or("");
        assert!(
            !code_part.is_empty()
                && code_part
                    .chars()
                    .all(|c| c.is_ascii_uppercase() || c.is_ascii_digit() || c == '_'),
            "refusal code malformed: {row:?}"
        );
        assert!(row.contains(" $"), "refusal path missing: {row:?}");
    }
    got.to_vec()
}

struct Fixture {
    schema: J,
    golden: J,
}

impl Fixture {
    fn new() -> Self {
        Self {
            schema: load(&schema_path()),
            golden: load(&golden_path()),
        }
    }

    fn doc(&self) -> J {
        self.golden.clone()
    }

    fn check(&self, doc: &J) -> Vec<String> {
        validate(&self.schema, doc, None).unwrap()
    }
}

#[test]
fn golden_validates() {
    let fixture = Fixture::new();
    assert_eq!(fixture.check(&fixture.doc()), Vec::<String>::new());
}

#[test]
fn schema_keyword_subset() {
    let fixture = Fixture::new();
    let mut found = BTreeSet::new();
    schema_keywords(&fixture.schema, &mut found);
    for keyword in &found {
        assert!(
            SUPPORTED_KEYWORDS.contains(&keyword.as_str()),
            "unsupported schema keyword {keyword}"
        );
    }

    // The two supported keywords the authority does not need must still work.
    let mut widened = fixture.schema.clone();
    widened
        .m("properties")
        .m("release")
        .m("properties")
        .m("title")
        .m("properties")
        .m("canon")
        .set("maxLength", J::int(1000));
    widened
        .m("properties")
        .m("songs")
        .set("maxItems", J::int(100));
    assert_eq!(validate(&widened, &fixture.doc(), None).unwrap(), Vec::<String>::new());

    // Anything outside the subset fails loudly, with a JSON path, anywhere.
    let mut nested = fixture.schema.clone();
    nested
        .m("properties")
        .m("release")
        .set("minProperties", J::int(1));
    let error = validate(&nested, &fixture.doc(), None).unwrap_err();
    let message = format!("{error}");
    assert!(message.contains("$.properties.release.minProperties"), "{message}");

    let mut array_nested = fixture.schema.clone();
    array_nested
        .m("properties")
        .m("songs")
        .m("items")
        .set("minContains", J::int(1));
    let error = validate(&array_nested, &fixture.doc(), None).unwrap_err();
    let message = format!("{error}");
    assert!(message.contains("$.properties.songs.items.minContains"), "{message}");
}

#[test]
fn missing_schema() {
    let fixture = Fixture::new();
    let mut doc = fixture.doc();
    doc.remove("schema");
    assert_refusal(&fixture.check(&doc), "MISSING_SCHEMA");
}

#[test]
fn extra_property() {
    let fixture = Fixture::new();
    let mut doc = fixture.doc();
    doc.m("songs")
        .i(1)
        .m("identifiers")
        .set("mbid", J::str("not-in-the-contract"));
    assert_refusal(&fixture.check(&doc), "ADDITIONAL_PROPERTY");
}

#[test]
fn bad_fold() {
    let fixture = Fixture::new();
    let mut doc = fixture.doc();
    doc.m("release")
        .m("display_artist")
        .set("fold", J::str("Ada Étoile"));
    let got = assert_refusal(&fixture.check(&doc), "BAD_FOLD");
    assert!(
        got.iter().any(|row| row.contains("$.release.display_artist.fold")),
        "{got:?}"
    );
}

#[test]
fn duplicate_track_key() {
    let fixture = Fixture::new();
    let mut doc = fixture.doc();
    let first_track = doc.m("songs").i(0).m("track_no").clone();
    doc.m("songs").i(1).set("track_no", first_track);
    assert_refusal(&fixture.check(&doc), "DUPLICATE_TRACK_KEY");
}

#[test]
fn asset_id_mismatch() {
    let fixture = Fixture::new();
    let mut doc = fixture.doc();
    add_int(doc.m("songs").i(0).m("audio").m("asset_id"), 1);
    assert_refusal(&fixture.check(&doc), "AUDIO_ASSET_ID_MISMATCH");
}

#[test]
fn audio_key_mismatch() {
    let fixture = Fixture::new();
    let mut doc = fixture.doc();
    doc.m("songs")
        .i(0)
        .m("audio")
        .set(
            "key",
            J::str("audio/0000000000000000000000000000000000000000000000000000000000000000.mp3"),
        );
    assert_refusal(&fixture.check(&doc), "AUDIO_KEY_MISMATCH");
}

#[test]
fn new_audio_codecs_and_extensions() {
    let fixture = Fixture::new();
    for (codec, ext, bits) in [
        ("MP3", "mp3", 16),
        ("WAV", "wav", 24),
        ("FLAC", "flac", 16),
        ("AAC", "aac", 16),
        ("OPUS", "opus", 16),
        ("VORBIS", "ogg", 16),
        ("ALAC", "m4a", 24),
    ] {
        let mut doc = fixture.doc();
        let audio = doc.m("songs").i(0).m("audio");
        let sha = audio
            .get("sha256")
            .and_then(J::as_str)
            .unwrap()
            .to_string();
        audio.set("codec", J::str(codec));
        audio.set("bits_per_sample", J::int(bits));
        audio.set("key", J::str(format!("audio/{sha}.{ext}")));
        assert_eq!(fixture.check(&doc), Vec::<String>::new(), "codec {codec}");
    }
}

#[test]
fn audio_codec_extension_disagreement() {
    let fixture = Fixture::new();
    let mut doc = fixture.doc();
    let audio = doc.m("songs").i(0).m("audio");
    audio.set("codec", J::str("WAV"));
    audio.set("bits_per_sample", J::int(16));
    assert_refusal(&fixture.check(&doc), "AUDIO_KEY_MISMATCH");
}

#[test]
fn audio_bits_illegal_for_codec() {
    let fixture = Fixture::new();
    let mut doc = fixture.doc();
    doc.m("songs")
        .i(0)
        .m("audio")
        .set("bits_per_sample", J::int(8));
    assert_refusal(&fixture.check(&doc), "AUDIO_BITS_ILLEGAL");

    let mut doc = fixture.doc();
    let audio = doc.m("songs").i(0).m("audio");
    let sha = audio
        .get("sha256")
        .and_then(J::as_str)
        .unwrap()
        .to_string();
    audio.set("codec", J::str("FLAC"));
    audio.set("bits_per_sample", J::int(32));
    audio.set("key", J::str(format!("audio/{sha}.flac")));
    assert_refusal(&fixture.check(&doc), "AUDIO_BITS_ILLEGAL");
}

#[test]
fn audio_bits_required_for_non_mp3() {
    let fixture = Fixture::new();
    let mut doc = fixture.doc();
    let audio = doc.m("songs").i(0).m("audio");
    let sha = audio
        .get("sha256")
        .and_then(J::as_str)
        .unwrap()
        .to_string();
    audio.set("codec", J::str("WAV"));
    audio.set("key", J::str(format!("audio/{sha}.wav")));
    audio.remove("bits_per_sample");
    assert_refusal(&fixture.check(&doc), "AUDIO_MISSING_PARAMETERS");
}

#[test]
fn audio_bits_schema_enum() {
    let fixture = Fixture::new();
    let mut doc = fixture.doc();
    doc.m("songs")
        .i(0)
        .m("audio")
        .set("bits_per_sample", J::int(12));
    assert_refusal(&fixture.check(&doc), "ENUM");
}

#[test]
fn non_mp3_parameters_are_checked() {
    let fixture = Fixture::new();
    let mut doc = fixture.doc();
    let audio = doc.m("songs").i(0).m("audio");
    let sha = audio
        .get("sha256")
        .and_then(J::as_str)
        .unwrap()
        .to_string();
    audio.set("codec", J::str("WAV"));
    audio.set("bits_per_sample", J::int(16));
    audio.set("channels", J::int(0));
    audio.set("key", J::str(format!("audio/{sha}.wav")));
    assert_refusal(&fixture.check(&doc), "AUDIO_MISSING_PARAMETERS");

    let mut doc = fixture.doc();
    let audio = doc.m("songs").i(0).m("audio");
    let sha = audio
        .get("sha256")
        .and_then(J::as_str)
        .unwrap()
        .to_string();
    audio.set("codec", J::str("WAV"));
    audio.set("bits_per_sample", J::int(16));
    audio.set("sample_rate_hz", J::int(0));
    audio.set("key", J::str(format!("audio/{sha}.wav")));
    assert_refusal(&fixture.check(&doc), "AUDIO_MISSING_PARAMETERS");
}

#[test]
fn audio_key_extension_pattern_and_hex() {
    let fixture = Fixture::new();
    let mut doc = fixture.doc();
    let audio = doc.m("songs").i(0).m("audio");
    let sha = audio
        .get("sha256")
        .and_then(J::as_str)
        .unwrap()
        .to_string();
    audio.set("key", J::str(format!("audio/{sha}.mp4")));
    assert_refusal(&fixture.check(&doc), "PATTERN");

    let mut doc = fixture.doc();
    doc.m("songs").i(0).m("audio").set(
        "sha256",
        J::str(format!("ABCDEF{}", "0".repeat(58))),
    );
    assert_refusal(&fixture.check(&doc), "PATTERN");
}

#[test]
fn unknown_audio_codec_refused() {
    let fixture = Fixture::new();
    let mut doc = fixture.doc();
    doc.m("songs")
        .i(0)
        .m("audio")
        .set("codec", J::str("WMA"));
    assert_refusal(&fixture.check(&doc), "ENUM");
}

#[test]
fn none_with_parameters() {
    let fixture = Fixture::new();
    let mut doc = fixture.doc();
    doc.m("songs")
        .i(1)
        .m("audio")
        .set("channels", J::int(2));
    assert_refusal(&fixture.check(&doc), "NONE_WITH_PARAMETERS");
}

#[test]
fn mp3_without_parameters() {
    let fixture = Fixture::new();
    let mut doc = fixture.doc();
    doc.m("songs")
        .i(0)
        .m("audio")
        .set("sample_rate_hz", J::int(0));
    assert_refusal(&fixture.check(&doc), "MP3_MISSING_PARAMETERS");
}

#[test]
fn user_credit_without_role_name() {
    let fixture = Fixture::new();
    let mut doc = fixture.doc();
    let credits = doc
        .m("songs")
        .i(0)
        .m("credits")
        .as_array_mut()
        .unwrap();
    let mut found = false;
    for credit in credits.iter_mut() {
        if credit.get("role").and_then(J::as_str) == Some("USER") {
            credit.remove("role_name");
            found = true;
            break;
        }
    }
    assert!(found, "golden has no USER credit");
    assert_refusal(&fixture.check(&doc), "USER_CREDIT_ROLE_NAME_REQUIRED");
}

#[test]
fn producer_credit_with_role_name() {
    let fixture = Fixture::new();
    let mut doc = fixture.doc();
    let role_name = doc
        .m("songs")
        .i(0)
        .m("credits")
        .i(2)
        .get("role_name")
        .cloned()
        .unwrap();
    doc.m("songs")
        .i(0)
        .m("credits")
        .i(0)
        .set("role_name", role_name);
    assert_refusal(&fixture.check(&doc), "CREDIT_ROLE_NAME_FORBIDDEN");
}

#[test]
fn duplicate_custom_name() {
    let fixture = Fixture::new();
    let mut doc = fixture.doc();
    let first_name = doc
        .m("songs")
        .i(0)
        .m("custom")
        .i(0)
        .get("name")
        .cloned()
        .unwrap();
    doc.m("songs")
        .i(0)
        .m("custom")
        .i(1)
        .set("name", first_name);
    assert_refusal(&fixture.check(&doc), "DUPLICATE_CUSTOM_NAME");
}

#[test]
fn art_byte_mismatch() {
    let fixture = Fixture::new();
    let mut doc = fixture.doc();
    add_int(
        doc.m("release")
            .m("cover")
            .m("art")
            .i(0)
            .m("bytes"),
        1,
    );
    assert_refusal(&fixture.check(&doc), "ART_BYTES_MISMATCH");
}

#[test]
fn release_id_mismatch() {
    let fixture = Fixture::new();
    let mut doc = fixture.doc();
    add_int(doc.m("songs").i(1).m("release_id"), 1);
    assert_refusal(&fixture.check(&doc), "RELEASE_ID_MISMATCH");
}

#[test]
fn cli_ok_and_refusal() {
    let fixture = Fixture::new();
    let ok = Command::new(bin_path())
        .arg("validate")
        .arg(schema_path())
        .arg(golden_path())
        .output()
        .unwrap();
    assert_eq!(ok.status.code(), Some(0), "{}", String::from_utf8_lossy(&ok.stderr));
    assert_eq!(
        String::from_utf8_lossy(&ok.stdout),
        format!("OK {}\n", golden_path().display())
    );

    let mut doc = fixture.doc();
    add_int(doc.m("songs").i(0).m("audio").m("asset_id"), 1);
    let temp_dir = std::env::temp_dir().join(format!("kin-catalog-test-{}", std::process::id()));
    fs::create_dir_all(&temp_dir).unwrap();
    let refused_path = temp_dir.join("mutated.json");
    fs::write(&refused_path, compact_sorted(&doc)).unwrap();
    let bad = Command::new(bin_path())
        .arg("validate")
        .arg(schema_path())
        .arg(&refused_path)
        .output()
        .unwrap();
    let stdout = String::from_utf8_lossy(&bad.stdout);
    assert_eq!(bad.status.code(), Some(1), "{}", String::from_utf8_lossy(&bad.stderr));
    let expected_prefix = format!(
        "REFUSAL {}: AUDIO_ASSET_ID_MISMATCH $.songs[0].audio.asset_id: ",
        refused_path.display()
    );
    assert!(stdout.starts_with(&expected_prefix), "{stdout}");
    let _ = fs::remove_dir_all(&temp_dir);
}

#[test]
fn document_checks_include_release_song() {
    assert!(DOCUMENT_CHECKS.contains(&"kin-release-song/1"));
    assert!(DOCUMENT_CHECKS.contains(&"kin-playlist/1"));
    assert!(DOCUMENT_CHECKS.contains(&"kin-work-rights/1"));
}

#[test]
fn unsupported_keyword_type_is_named() {
    let fixture = Fixture::new();
    let mut schema = fixture.schema.clone();
    schema
        .m("properties")
        .m("release")
        .m("properties")
        .m("release_id")
        .set("type", J::str("bogus"));
    let error: UnsupportedKeywordError = validate(&schema, &fixture.doc(), None).unwrap_err();
    assert!(format!("{error}").contains("type 'bogus' is not supported"));
}
