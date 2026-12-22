//! Canonical → Pica projection tests — ports of
//! `catalog/tests/test_project_pica.py`. The packer is the Rust `picapack`
//! binary in `pica/tools/rust` (the retired Python packer is gone); the
//! pack-wire parity tests invoke it as a subprocess and inspect the resulting
//! wire bytes independently.

mod common;

use std::fs;
use std::path::PathBuf;
use std::process::Command;

use common::{bin_path, catalog_root};
use kin_catalog::value::{
    canonical_json, compact_sorted, json_eq, parse_json_bytes, J,
};
use kin_catalog::validate::validate;
use kin_catalog::{project, ProjectionError};

const F_TAGS: u16 = 0x0007;
const F_AUDIO: u16 = 0x000A;
const CORE_SIZE: usize = 36;
const AUDIO_SHA: &str = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

fn golden() -> J {
    parse_json_bytes(
        &fs::read(catalog_root().join("fixtures/golden/canonical-1.json")).unwrap(),
    )
    .unwrap()
}

fn schema() -> J {
    parse_json_bytes(
        &fs::read(catalog_root().join("schema/kin-release-song-1.json")).unwrap(),
    )
    .unwrap()
}

fn get<'a>(value: &'a J, key: &str) -> &'a J {
    value.get(key).expect("master member exists")
}

fn text<'a>(value: &'a J, key: &str) -> &'a str {
    get(value, key).as_str().expect("string member")
}

fn int(value: &J) -> i128 {
    value.as_i128().expect("integer member")
}

fn assert_json_eq(actual: &J, expected: &J) {
    assert!(
        json_eq(actual, expected),
        "actual {} != expected {}",
        compact_sorted(actual),
        compact_sorted(expected)
    );
}

/// Golden document, cover-free, with a 17-term controlled vocabulary.
fn canonical() -> J {
    let mut doc = golden();
    doc.get_mut("release").unwrap().remove("cover");
    let tags = doc
        .get_mut("songs")
        .unwrap()
        .as_array_mut()
        .unwrap()[0]
        .get_mut("tags")
        .unwrap()
        .as_array_mut()
        .unwrap();
    for n in 1..=15 {
        tags.push(J::String(format!("fill-{n:02}")));
    }
    doc
}

fn temp_dir(name: &str) -> PathBuf {
    let dir = std::env::temp_dir().join(format!("kin-catalog-{name}-{}", std::process::id()));
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).unwrap();
    dir
}

#[test]
fn golden_master_fields_and_losses() {
    let doc = canonical();
    assert_eq!(validate(&schema(), &doc, None).unwrap(), Vec::<String>::new());
    let before = doc.clone();
    let (master, losses) = project(&doc).unwrap();

    assert_eq!(doc, before);
    assert_eq!(losses, vec!["UNMAPPED_CREDIT_ROLE"]);
    assert_eq!(int(get(&master, "format_version")), 2);
    assert_json_eq(
        get(&master, "roles"),
        &J::Array(vec![J::str("PRODUCER"), J::str("WRITER")]),
    );
    assert_json_eq(
        get(&master, "releases"),
        &J::Array(vec![J::object(vec![
            ("id", J::int(1030)),
            ("title", J::str("Nocturnes")),
        ])]),
    );
    let vocabulary = get(&master, "vocabulary").as_array().unwrap();
    assert_eq!(vocabulary.len(), 17);
    let mut expected_set: std::collections::BTreeSet<String> = std::collections::BTreeSet::new();
    for song in get(&doc, "songs").as_array().unwrap() {
        for tag in get(song, "tags").as_array().unwrap() {
            expected_set.insert(tag.as_str().unwrap().to_string());
        }
    }
    let expected_vocab: Vec<J> = expected_set.into_iter().map(J::String).collect();
    assert_json_eq(get(&master, "vocabulary"), &J::Array(expected_vocab));
    assert_json_eq(
        get(&master, "assets"),
        &J::Array(vec![J::str(AUDIO_SHA)]),
    );

    let tracks = get(&master, "tracks").as_array().unwrap();
    assert_eq!(int(get(&tracks[0], "id")), 1);
    assert_eq!(int(get(&tracks[1], "id")), 2);

    let first = &tracks[0];
    let second = &tracks[1];
    assert_eq!(
        (int(get(first, "album_id")), int(get(first, "track_no"))),
        (1030, 1)
    );
    assert_eq!(
        (int(get(second, "album_id")), int(get(second, "track_no"))),
        (1030, 2)
    );
    assert_eq!(text(first, "title"), "Nuit blanche");
    assert_eq!(text(first, "line"), "Ada Étoile");
    assert_eq!(int(get(first, "duration_s")), 223);
    assert_json_eq(
        get(first, "artists"),
        &J::Array(vec![J::str("Ada Étoile")]),
    );
    assert_json_eq(
        get(first, "credits"),
        &J::Array(vec![
            J::object(vec![
                ("role", J::str("PRODUCER")),
                ("name", J::str("Ada Étoile")),
            ]),
            J::object(vec![
                ("role", J::str("WRITER")),
                ("name", J::str("Ada Étoile")),
            ]),
        ]),
    );
    assert_eq!(text(first, "label"), "Spike Records");
    assert_json_eq(
        get(first, "released"),
        &J::object(vec![
            ("y", J::int(2026)),
            ("m", J::int(3)),
            ("d", J::int(14)),
        ]),
    );
    assert_eq!(text(first, "isrc"), "USAAA2600001");
    assert_eq!(text(first, "iswc"), "T0123456789");
    let mut first_tags: Vec<String> = get(&doc, "songs").as_array().unwrap()[0]
        .get("tags")
        .unwrap()
        .as_array()
        .unwrap()
        .iter()
        .map(|tag| tag.as_str().unwrap().to_string())
        .collect();
    first_tags.sort();
    assert_json_eq(
        get(first, "tags"),
        &J::Array(first_tags.into_iter().map(J::String).collect()),
    );
    assert_json_eq(
        get(first, "custom"),
        &J::object(vec![
            ("mood", J::str("nocturne")),
            ("source_note", J::str("fixture seed")),
            ("credit:featuring", J::str("M. Sable")),
        ]),
    );
    assert_eq!(int(get(first, "artist_id")), 0);
    assert_eq!(int(get(first, "art")), 0);
    assert_eq!(int(get(first, "audio")), 19088743);
    assert_eq!(text(first, "audio_codec"), "MP3");
    assert_eq!(int(get(first, "audio_channels")), 2);
    assert_eq!(int(get(first, "audio_sample_rate")), 44100);
    assert_eq!(int(get(first, "audio_bits_per_sample")), 16);
    assert_eq!(text(first, "audio_sha256"), AUDIO_SHA);

    assert_json_eq(
        get(second, "credits"),
        &J::Array(vec![J::object(vec![
            ("role", J::str("WRITER")),
            ("name", J::str("Ada Étoile")),
        ])]),
    );
    assert_eq!(int(get(second, "audio")), 0);
    assert_eq!(text(second, "audio_codec"), "NONE");
    assert_eq!(int(get(second, "audio_channels")), 0);
    assert_eq!(int(get(second, "audio_sample_rate")), 0);
    assert!(!second.has("audio_bits_per_sample"));
    assert!(!second.has("audio_sha256"));
    assert!(!second.has("custom"));
    assert!(!second.has("isrc"));
    assert!(!second.has("iswc"));
}

#[test]
fn cover_hash_and_source_loss() {
    let mut doc = canonical();
    let original = golden();
    let cover = original
        .get("release")
        .and_then(|release| release.get("cover"))
        .cloned()
        .unwrap();
    let cover_sha = text(&cover, "sha256").to_string();
    doc.get_mut("release").unwrap().set("cover", cover);
    let (master, losses) = project(&doc).unwrap();
    assert!(losses.iter().any(|loss| loss == "ART_SOURCE_REQUIRED"));
    let releases = get(&master, "releases").as_array().unwrap();
    assert_eq!(text(&releases[0], "cover_sha256"), cover_sha);
    let assets = get(&master, "assets").as_array().unwrap();
    assert!(assets.iter().any(|asset| asset.as_str() == Some(cover_sha.as_str())));
}

#[test]
fn projected_custom_name_collision_refuses() {
    let mut doc = canonical();
    doc.get_mut("songs").unwrap().as_array_mut().unwrap()[0]
        .get_mut("custom")
        .unwrap()
        .as_array_mut()
        .unwrap()
        .push(J::object(vec![
            ("name", J::str("credit:featuring")),
            ("value", J::str("x")),
        ]));
    let error = project(&doc).unwrap_err();
    assert!(error.codes.iter().any(|code| code == "DUPLICATE_PROJECTED_CUSTOM_NAME"));
    assert_eq!(error.codes, vec!["DUPLICATE_PROJECTED_CUSTOM_NAME"]);

    let mut doc = canonical();
    let credits = doc.get_mut("songs").unwrap().as_array_mut().unwrap()[0]
        .get_mut("credits")
        .unwrap()
        .as_array_mut()
        .unwrap();
    let duplicate = credits[2].clone();
    credits.push(duplicate);
    let error = project(&doc).unwrap_err();
    assert!(error.codes.iter().any(|code| code == "DUPLICATE_PROJECTED_CUSTOM_NAME"));
}

#[test]
fn invalid_canonical_document_refuses() {
    let mut doc = canonical();
    doc.set("schema", J::str("kin-release-song/2"));
    let error: ProjectionError = project(&doc).unwrap_err();
    assert!(error.codes.iter().any(|code| code == "CONST"), "{:?}", error.codes);
}

// ── Wire checks against the Rust picapack ──────────────────────────────────

fn pack_with_rust(master: &J, dir: &PathBuf) -> (Vec<u8>, J) {
    let master_path = dir.join("master.json");
    fs::write(&master_path, compact_sorted(master)).unwrap();
    let packer = catalog_root()
        .parent()
        .unwrap()
        .join("pica/build/rust/debug/picapack");
    assert!(
        packer.is_file(),
        "picapack binary is missing at {}; build the pica Rust workspace first",
        packer.display()
    );
    let mut images = Vec::new();
    for name in ["first.pica", "second.pica"] {
        let image_path = dir.join(name);
        let output = Command::new(&packer)
            .arg("pack")
            .arg(&master_path)
            .arg("-o")
            .arg(&image_path)
            .output()
            .unwrap();
        assert!(
            output.status.success(),
            "picapack pack failed: {}",
            String::from_utf8_lossy(&output.stderr)
        );
        images.push(fs::read(&image_path).unwrap());
    }
    assert_eq!(images[0], images[1], "picapack pack is not pure");
    let image = images.remove(0);

    // Art section sits between the strings table and the records table.
    let strings_off = u32_at(&image, 28) as usize;
    let records_off = u32_at(&image, 32) as usize;
    let mut at = strings_off + 4;
    let strings = u32_at(&image, strings_off) as usize;
    for _ in 0..strings {
        let cl = u16_at(&image, at) as usize;
        at += 2 + cl;
        let fl = u16_at(&image, at) as usize;
        at += 2 + fl;
    }
    let (art_releases, art_entries) = if at < records_off {
        let count = u32_at(&image, at) as usize;
        // Each art entry: release id (u32) + two 16-byte descriptors.
        let entries = (0..count)
            .map(|i| J::int(i64::from(u32_at(&image, at + 4 + i * 36))))
            .collect();
        (count as i64, J::Array(entries))
    } else {
        (0, J::Array(Vec::new()))
    };

    let record_audio = wire_rows(&image)
        .iter()
        .map(|row| {
            let frames = audio_payloads(row, F_AUDIO)
                .iter()
                .map(|p| {
                    J::Array(vec![
                        J::int(i64::from(u16_at(p, 0))),
                        J::int(i64::from(p[2])),
                        J::int(i64::from(p[3])),
                        J::int(i64::from(u32_at(p, 4))),
                        J::int(i64::from(u32_at(p, 8))),
                    ])
                })
                .collect();
            J::Array(vec![
                J::int(i64::from(row.0)),
                J::int(i64::from(row.1)),
                J::Array(frames),
            ])
        })
        .collect();

    let meta = J::object(vec![
        ("pure", J::Bool(true)),
        ("art_releases", J::int(art_releases)),
        ("art_entries", art_entries),
        ("record_audio", J::Array(record_audio)),
    ]);
    (image, meta)
}

fn u16_at(image: &[u8], offset: usize) -> u16 {
    u16::from_le_bytes([image[offset], image[offset + 1]])
}

fn u32_at(image: &[u8], offset: usize) -> u32 {
    u32::from_le_bytes([
        image[offset],
        image[offset + 1],
        image[offset + 2],
        image[offset + 3],
    ])
}

type WireRows = Vec<(u32, u32, Vec<(u16, Vec<Vec<u8>>)>)>;

/// Independent record/frame walk: (record id, core asset, frames by id).
fn wire_rows(image: &[u8]) -> WireRows {
    let nrec = u32_at(image, 16);
    let mut at = u32_at(image, 32) as usize;
    let mut rows = Vec::new();
    for _ in 0..nrec {
        let rid = u32_at(image, at);
        let core_asset = u32_at(image, at + 30);
        let nframes = u16_at(image, at + 34);
        at += CORE_SIZE;
        let mut frames: Vec<(u16, Vec<Vec<u8>>)> = Vec::new();
        for _ in 0..nframes {
            let fid = u16_at(image, at);
            let size = u16_at(image, at + 2) as usize;
            let payload = image[at + 4..at + 4 + size].to_vec();
            at += 4 + size;
            if let Some((_, list)) = frames.iter_mut().find(|(id, _)| *id == fid) {
                list.push(payload);
            } else {
                frames.push((fid, vec![payload]));
            }
        }
        rows.push((rid, core_asset, frames));
    }
    rows
}

fn audio_payloads<'a>(row: &'a (u32, u32, Vec<(u16, Vec<Vec<u8>>)>), fid: u16) -> &'a [Vec<u8>] {
    row.2
        .iter()
        .find(|(id, _)| *id == fid)
        .map(|(_, payloads)| payloads.as_slice())
        .unwrap_or(&[])
}

#[test]
fn pack_is_pure_and_wire_matches_master() {
    let doc = canonical();
    let (master, losses) = project(&doc).unwrap();
    assert_eq!(losses, vec!["UNMAPPED_CREDIT_ROLE"]);
    let before = master.clone();

    let dir = temp_dir("project-pack");
    let (image, meta) = pack_with_rust(&master, &dir);
    assert_eq!(master, before);
    assert_eq!(meta.get("pure"), Some(&J::Bool(true)));
    assert_eq!(meta.get("art_releases").and_then(J::as_i128), Some(0));
    assert_json_eq(meta.get("art_entries").unwrap(), &J::Array(Vec::new()));

    let rows = wire_rows(&image);
    assert_eq!(
        rows.iter().map(|(rid, _, _)| *rid).collect::<Vec<_>>(),
        vec![1, 2]
    );

    let mut parsed_audio: Vec<(u32, u32, Vec<(u16, u8, u8, u32, u32)>)> = Vec::new();
    for row in &rows {
        let (rid, core_asset, _) = row;
        let audio_payload = audio_payloads(row, F_AUDIO);
        assert_eq!(audio_payload.len(), 1);
        let payload = &audio_payload[0];
        assert_eq!(payload.len(), 12);
        let tags = audio_payloads(row, F_TAGS);
        assert_eq!(tags.len(), 1);
        assert_eq!(tags[0].len(), 3);
        let codec = u16_at(payload, 0);
        let channels = payload[2];
        let bits = payload[3];
        let rate = u32_at(payload, 4);
        let asset = u32_at(payload, 8);
        assert_eq!(*core_asset, asset);
        parsed_audio.push((
            *rid,
            *core_asset,
            vec![(codec, channels, bits, rate, asset)],
        ));
        for (fid, _) in &row.2 {
            assert!(
                [0x0001, 0x0002, 0x0003, 0x0004, 0x0005, 0x0006, 0x0007, 0x0008, F_AUDIO]
                    .contains(fid),
                "unexpected frame {fid:#06x}"
            );
        }
    }

    let expected_meta = J::Array(vec![
        J::Array(vec![
            J::int(1),
            J::int(19088743),
            J::Array(vec![J::Array(vec![
                J::int(1),
                J::int(2),
                J::int(16),
                J::int(44100),
                J::int(19088743),
            ])]),
        ]),
        J::Array(vec![
            J::int(2),
            J::int(0),
            J::Array(vec![J::Array(vec![
                J::int(0),
                J::int(0),
                J::int(0),
                J::int(0),
                J::int(0),
            ])]),
        ]),
    ]);
    assert_json_eq(meta.get("record_audio").unwrap(), &expected_meta);
    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn wav_projection_carries_bits_in_the_one_audio_frame() {
    let mut doc = canonical();
    let audio = doc.get_mut("songs").unwrap().as_array_mut().unwrap()[0]
        .get_mut("audio")
        .unwrap();
    audio.set("codec", J::str("WAV"));
    audio.set("channels", J::int(1));
    audio.set("sample_rate_hz", J::int(48000));
    audio.set("bits_per_sample", J::int(24));
    audio.set("key", J::str(format!("audio/{AUDIO_SHA}.wav")));
    assert_eq!(validate(&schema(), &doc, None).unwrap(), Vec::<String>::new());

    let (master, _losses) = project(&doc).unwrap();
    let first = &get(&master, "tracks").as_array().unwrap()[0];
    assert_eq!(text(first, "audio_codec"), "WAV");
    assert_eq!(int(get(first, "audio_bits_per_sample")), 24);

    let dir = temp_dir("project-wav");
    let (image, _meta) = pack_with_rust(&master, &dir);
    let rows = wire_rows(&image);
    let row1 = rows.iter().find(|(rid, _, _)| *rid == 1).unwrap();
    let row2 = rows.iter().find(|(rid, _, _)| *rid == 2).unwrap();
    let audio1 = audio_payloads(row1, F_AUDIO);
    assert_eq!(audio1.len(), 1);
    let payload1 = &audio1[0];
    assert_eq!(payload1.len(), 12);
    assert_eq!(
        (
            u16_at(payload1, 0),
            payload1[2],
            payload1[3],
            u32_at(payload1, 4),
            u32_at(payload1, 8)
        ),
        (2, 1, 24, 48000, 19088743)
    );
    let audio2 = audio_payloads(row2, F_AUDIO);
    let payload2 = &audio2[0];
    assert_eq!(
        (
            u16_at(payload2, 0),
            payload2[2],
            payload2[3],
            u32_at(payload2, 4),
            u32_at(payload2, 8)
        ),
        (0, 0, 0, 0, 0)
    );
    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn cli_bytes_are_identical_and_refusal_writes_nothing() {
    let doc = canonical();
    let root = temp_dir("project-cli");
    let source = root.join("canonical.json");
    fs::write(&source, canonical_json(&doc)).unwrap();
    let mut outputs = Vec::new();
    let mut loss_files = Vec::new();
    for name in ["first.json", "second.json"] {
        let out = root.join(name);
        let loss_out = root.join(format!("{name}.losses"));
        let result = Command::new(bin_path())
            .arg("project")
            .arg(&source)
            .arg("-o")
            .arg(&out)
            .arg("--loss-out")
            .arg(&loss_out)
            .current_dir(catalog_root())
            .output()
            .unwrap();
        assert_eq!(result.status.code(), Some(0), "{}", String::from_utf8_lossy(&result.stderr));
        let stdout = String::from_utf8_lossy(&result.stdout);
        assert!(stdout.starts_with(&format!("OK {}\n", source.display())), "{stdout}");
        assert!(stdout.contains("LOSS UNMAPPED_CREDIT_ROLE\n"), "{stdout}");
        outputs.push(fs::read(&out).unwrap());
        loss_files.push(fs::read(&loss_out).unwrap());
    }
    assert_eq!(outputs[0], outputs[1]);
    assert_eq!(loss_files[0], loss_files[1]);
    assert!(outputs[0].ends_with(b"\n"));
    let parsed = parse_json_bytes(&outputs[0]).unwrap();
    let (expected, _) = project(&doc).unwrap();
    assert!(json_eq(&parsed, &expected));

    let bad = root.join("bad.json");
    let mut bad_doc = doc.clone();
    bad_doc.set("schema", J::str("kin-release-song/2"));
    fs::write(&bad, compact_sorted(&bad_doc)).unwrap();
    let refused = root.join("refused.json");
    let refused_losses = root.join("refused.losses");
    let result = Command::new(bin_path())
        .arg("project")
        .arg(&bad)
        .arg("-o")
        .arg(&refused)
        .arg("--loss-out")
        .arg(&refused_losses)
        .current_dir(catalog_root())
        .output()
        .unwrap();
    assert_eq!(result.status.code(), Some(1), "{}", String::from_utf8_lossy(&result.stderr));
    let stdout = String::from_utf8_lossy(&result.stdout);
    assert!(stdout.starts_with(&format!("REFUSAL {}: ", bad.display())), "{stdout}");
    assert!(stdout.contains("CONST"), "{stdout}");
    assert!(!refused.exists());
    assert!(!refused_losses.exists());
    let _ = fs::remove_dir_all(&root);
}
