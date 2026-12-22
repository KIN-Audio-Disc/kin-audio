//! Port of `pica/tests/test_pack.py`: the pack layout, the selftest markers,
//! the AUDIO frame rules, the named refusals, the art section helper, the
//! fold vectors and the committed-pack wire checks.
//!
//! The packer's wire output for `fixtures/master.sample.json`, for the
//! cover-less `fixtures/catalog.seed.jsonl` and for the full seeded catalog
//! is pinned by sha256 — every digest verified byte-identical against the
//! retired Python packer, whose last open gap (the JPEG cover decode) is
//! closed by `lib-jpeg` 0.3.0.

mod common;

use common::{bin_path, fixture, pica_root, read, run_cli, sha256_hex, temp_dir, u16le, u32le};
use json::Value;

// ---- constants reimplemented from CATALOG.md (no packer import) ----
const F_AUDIO: u16 = 0x000A;
const AUDIO_CODEC_NONE: u16 = 0;
const AUDIO_CODEC_MP3: u16 = 1;
const AUDIO_CODEC_WAV: u16 = 2;
const AUDIO_PAYLOAD_LEN: usize = 12;
const AUDIO_FRAME_LEN: usize = 4 + AUDIO_PAYLOAD_LEN;
const AUDIO_FIXTURE_RATE: u32 = 44100;
const AUDIO_FIXTURE_BITS: u8 = 16;
const ART_MEDALLION: u16 = 0;
const ART_TILE: u16 = 1;
const ART_FMT_RGB444: u16 = 1;
const ART_DESC_LEN: usize = 16;
const ART_ENTRY_LEN: usize = 36;
const ART_KINDS: [(u16, u32); 2] = [(ART_MEDALLION, 176), (ART_TILE, 52)];
const PANEL_LEVELS: [u16; 4] = [0, 5, 10, 15];

const SAMPLE_PACK_SHA: &str = "6fd0dbc8c1d57bf3d43869a95893a5654144ea4173a715b0a498bb3061625797";
const SEED_PACK_SHA: &str = "a3b960ea810391a3520a70cfe535839f783cab0448122f60eb827ded7f62d70b";
const SEED_PACK_SIZE: usize = 676_908;
const SEED_NOCOVER_PACK_SHA: &str =
    "2112d01b45a47940e4080a86d6bd2443fd02540f4b498c54aeabfdb914ac5655";

// ---- independent wire walkers (no packer code) ----
fn crc32_ieee(data: &[u8]) -> u32 {
    let mut crc = 0xFFFF_FFFFu32;
    for byte in data {
        crc ^= *byte as u32;
        for _ in 0..8 {
            if crc & 1 != 0 {
                crc = (crc >> 1) ^ 0xEDB8_8320;
            } else {
                crc >>= 1;
            }
        }
    }
    crc ^ 0xFFFF_FFFF
}

fn folded_entries(blob: &[u8], off: usize, count: usize) -> (Vec<String>, usize) {
    let n = u16le(blob, off) as usize;
    assert_eq!(n, count);
    let mut at = off + 2;
    let mut names = Vec::new();
    for _ in 0..n {
        let ln = blob[at] as usize;
        at += 1;
        names.push(String::from_utf8(blob[at..at + ln].to_vec()).unwrap());
        at += ln;
    }
    (names, at)
}

fn art_offset_of(img: &[u8]) -> Option<usize> {
    let strings_off = u32le(img, 28) as usize;
    let records_off = u32le(img, 32) as usize;
    let mut at = strings_off;
    let count = u32le(img, at) as usize;
    at += 4;
    for _ in 0..count {
        let cl = u16le(img, at) as usize;
        at += 2 + cl;
        let fl = u16le(img, at) as usize;
        at += 2 + fl;
    }
    if at == records_off {
        None
    } else {
        Some(at)
    }
}

type ArtEntry = (u32, Vec<(u16, u16, u16, u16, Vec<u8>)>);

fn art_entries_of(img: &[u8]) -> Vec<ArtEntry> {
    let Some(at) = art_offset_of(img) else {
        return Vec::new();
    };
    let n = u32le(img, at) as usize;
    let mut out = Vec::new();
    for i in 0..n {
        let e = at + 4 + i * ART_ENTRY_LEN;
        let rid = u32le(img, e);
        let mut kinds = Vec::new();
        for k in 0..ART_KINDS.len() {
            let d = e + 4 + k * ART_DESC_LEN;
            let off = u32le(img, d) as usize;
            let size = u32le(img, d + 4) as usize;
            let w = u16le(img, d + 8);
            let h = u16le(img, d + 10);
            let fmt = u16le(img, d + 12);
            kinds.push((k as u16, w, h, fmt, img[off..off + size].to_vec()));
        }
        out.push((rid, kinds));
    }
    out
}

type RecordFrames = (u32, u32, Vec<(u16, Vec<u8>)>);

fn records_of(img: &[u8]) -> Vec<RecordFrames> {
    let nrec = u32le(img, 16) as usize;
    let mut at = u32le(img, 32) as usize;
    let mut out = Vec::new();
    for _ in 0..nrec {
        let rid = u32le(img, at);
        let album = u32le(img, at + 18);
        let nframes = u16le(img, at + 34) as usize;
        at += 36;
        let mut frames = Vec::new();
        for _ in 0..nframes {
            let fid = u16le(img, at);
            let size = u16le(img, at + 2) as usize;
            frames.push((fid, img[at + 4..at + 4 + size].to_vec()));
            at += 4 + size;
        }
        out.push((rid, album, frames));
    }
    out
}

type AudioRow = (u32, u32, Vec<(u16, u8, u8, u32, u32)>);

fn audio_frames_of(img: &[u8]) -> Vec<AudioRow> {
    let nrec = u32le(img, 16) as usize;
    let mut at = u32le(img, 32) as usize;
    let mut out = Vec::new();
    for _ in 0..nrec {
        let rid = u32le(img, at);
        let core_asset = u32le(img, at + 30);
        let nframes = u16le(img, at + 34) as usize;
        at += 36;
        let mut found = Vec::new();
        for _ in 0..nframes {
            let fid = u16le(img, at);
            let size = u16le(img, at + 2) as usize;
            if fid == F_AUDIO {
                assert_eq!(
                    size, AUDIO_PAYLOAD_LEN,
                    "record {rid} AUDIO size {size}, want {AUDIO_PAYLOAD_LEN}"
                );
                let p = at + 4;
                found.push((
                    u16le(img, p),
                    img[p + 2],
                    img[p + 3],
                    u32le(img, p + 4),
                    u32le(img, p + 8),
                ));
            }
            at += 4 + size;
        }
        out.push((rid, core_asset, found));
    }
    out
}

fn pack_sample() -> Vec<u8> {
    let dir = temp_dir("sample");
    let out = dir.join("sample.pica");
    let master = fixture("master.sample.json");
    let r = run_cli(&[
        "pack",
        master.to_str().unwrap(),
        "-o",
        out.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    let img = std::fs::read(&out).unwrap();
    let _ = std::fs::remove_dir_all(&dir);
    img
}

fn write_master(tag: &str, master: &Value) -> (std::path::PathBuf, std::path::PathBuf) {
    let dir = temp_dir(tag);
    let src = dir.join("master.json");
    std::fs::write(&src, json::to_string(master)).unwrap();
    let out = dir.join("out.pack");
    (src, out)
}

fn sample_master() -> Value {
    json::parse(&read("master.sample.json")).unwrap()
}

// ---- PackTest ----
#[test]
fn selftest_is_green_and_names_every_refusal() {
    let r = run_cli(&["--selftest"]);
    let out = format!("{}{}", r.stdout, r.stderr);
    assert_eq!(r.code, 0, "{out}");
    for marker in [
        "byte-identical",
        "duplicate ISRC",
        "missing release",
        "outside the vocabulary",
        "budget",
        "header",
        "SELFTEST art:",
        "SELFTEST audio:",
        "unknown audio codec",
        "illegal for MP3",
        "requires audio_bits_per_sample",
        "requires a non-zero asset id",
        "SELFTEST: all green",
    ] {
        assert!(out.contains(marker), "selftest output lacks {marker:?}:\n{out}");
    }
    // The lib-jpeg gap is closed: the selftest states the parity and prints no
    // GAP line.
    assert!(
        out.contains("SELFTEST art: all 10 vendored JPEG masters decode"),
        "{out}"
    );
    assert!(!out.contains("GAP"), "{out}");
}

#[test]
fn sample_master_pack_is_byte_identical_to_the_python_golden() {
    let img = pack_sample();
    assert_eq!(img.len(), 729);
    assert_eq!(sha256_hex(&img), SAMPLE_PACK_SHA);
}

#[test]
fn sample_master_has_no_art_section() {
    let img = pack_sample();
    assert_eq!(art_offset_of(&img), None);
    assert!(art_entries_of(&img).is_empty());
}

#[test]
fn header_matches_the_wire_contract() {
    let img = pack_sample();
    assert_eq!(&img[0..4], b"PICA");
    assert_eq!(u16le(&img, 4), 3, "version");
    assert_eq!(u16le(&img, 6), 48, "header_size");
    let nv = u16le(&img, 8);
    let nr = u16le(&img, 10);
    let ns = u32le(&img, 12);
    let nrec = u32le(&img, 16);
    let vo = u32le(&img, 20) as usize;
    let ro = u32le(&img, 24) as usize;
    let so = u32le(&img, 28) as usize;
    let reco = u32le(&img, 32) as usize;
    let total = u32le(&img, 36) as usize;
    assert_eq!((nv, nr, ns, nrec), (8, 2, 7, 3));
    assert_eq!(vo, 48);
    assert!(ro < so && so < reco);
    assert_eq!(total, img.len());
    assert_eq!(u16le(&img, 40), 0, "flags");
    assert_eq!(crc32_ieee(&img[0..44]), u32le(&img, 44));
}

#[test]
fn tables_are_first_use_order_with_ascii_folds() {
    let img = pack_sample();
    let vo = u32le(&img, 20) as usize;
    let ro = u32le(&img, 24) as usize;
    let so = u32le(&img, 28) as usize;
    let reco = u32le(&img, 32) as usize;
    let (vocab, end) = folded_entries(&img, vo, 8);
    assert_eq!(&vocab[..3], &["rock", "pop", "ambient"]);
    assert_eq!(end, ro);
    let (roles, end) = folded_entries(&img, ro, 2);
    assert_eq!(roles, vec!["producer", "writer"]);
    assert_eq!(end, so);
    let count = u32le(&img, so) as usize;
    assert_eq!(count, 7);
    let mut at = so + 4;
    let mut folds = Vec::new();
    for _ in 0..count {
        let cl = u16le(&img, at) as usize;
        assert!(img[at + 2..at + 2 + cl].iter().all(|b| *b != 0));
        at += 2 + cl;
        let fl = u16le(&img, at) as usize;
        let fold = &img[at + 2..at + 2 + fl];
        assert!(fold.iter().all(|c| (0x20..=0x7E).contains(c)));
        folds.push(String::from_utf8(fold.to_vec()).unwrap());
        at += 2 + fl;
    }
    assert_eq!(at, reco);
    assert!(folds.contains(&"night signals".to_string()));
    assert!(folds.contains(&"spike records".to_string()));
}

#[test]
fn records_carry_the_documented_frames_in_order() {
    let img = pack_sample();
    let reco = u32le(&img, 32) as usize;
    let mut at = reco;
    let mut ids = Vec::new();
    for _ in 0..3 {
        let rid = u32le(&img, at);
        let tno = u16le(&img, at + 12);
        let dur = u32le(&img, at + 14);
        let album = u32le(&img, at + 18);
        let nframes = u16le(&img, at + 34) as usize;
        ids.push(rid);
        at += 36;
        let mut frames: Vec<(u16, Vec<u8>)> = Vec::new();
        for _ in 0..nframes {
            let fid = u16le(&img, at);
            let size = u16le(&img, at + 2) as usize;
            frames.push((fid, img[at + 4..at + 4 + size].to_vec()));
            at += 4 + size;
        }
        let with = |fid: u16| -> Vec<&Vec<u8>> {
            frames
                .iter()
                .filter(|(f, _)| *f == fid)
                .map(|(_, p)| p)
                .collect()
        };
        if rid == 1 {
            assert_eq!(with(0x0001).len(), 2, "2 ARTIST frames");
            assert_eq!(with(0x0002).len(), 2, "PRODUCER + WRITER credits");
            let mut roles: Vec<u8> = with(0x0002).iter().map(|p| p[0]).collect();
            roles.sort();
            assert_eq!(roles, vec![0, 1]);
            assert_eq!(with(0x0003).len(), 1, "LABEL");
            let released = with(0x0004)[0];
            assert_eq!(u16le(released, 0), 2025);
            assert_eq!((released[2], released[3]), (3, 14));
            assert_eq!(with(0x0005)[0].as_slice(), b"CHSKR2500001");
            let mask = with(0x0007)[0];
            assert_eq!(mask.len(), 1, "8 vocab entries");
            assert!(mask[0] & 0x01 != 0, "rock");
            assert!(mask[0] & 0x02 == 0, "pop clear");
            let user = with(0x0008)[0];
            let nl = user[0] as usize;
            assert_eq!(&user[1..1 + nl], b"mood-note");
            assert_eq!(&user[1 + nl..], b"first take");
            assert!(dur != 0 && tno != 0 && album != 0);
            // one AUDIO frame, 12 bytes, codec MP3 / 2 ch / 16 bit / 44100 / asset 201
            let audio = with(F_AUDIO);
            assert_eq!(audio.len(), 1);
            assert_eq!(audio[0].len(), AUDIO_PAYLOAD_LEN);
            assert_eq!(
                (
                    u16le(audio[0], 0),
                    audio[0][2],
                    audio[0][3],
                    u32le(audio[0], 4),
                    u32le(audio[0], 8)
                ),
                (
                    AUDIO_CODEC_MP3,
                    2,
                    AUDIO_FIXTURE_BITS,
                    AUDIO_FIXTURE_RATE,
                    201
                )
            );
        }
        if rid == 3 {
            assert_eq!(with(0x0001).len(), 3, "3 featurings");
        }
    }
    assert_eq!(ids, vec![1, 2, 3]);
    assert_eq!(at, img.len());
}

#[test]
fn sample_master_audio_frames_are_the_documented_default() {
    let img = pack_sample();
    let frames = audio_frames_of(&img);
    assert_eq!(
        frames.iter().map(|(r, _, _)| *r).collect::<Vec<_>>(),
        vec![1, 2, 3]
    );
    let want_assets = [(1u32, 201u32), (2, 202), (3, 203)];
    for (rid, core_asset, found) in &frames {
        assert_eq!(found.len(), 1, "record {rid}: {} AUDIO frames", found.len());
        let (codec, channels, bits, rate, asset) = found[0];
        assert_eq!(
            (codec, channels, bits, rate),
            (AUDIO_CODEC_MP3, 2, AUDIO_FIXTURE_BITS, AUDIO_FIXTURE_RATE),
            "record {rid}"
        );
        let want = want_assets.iter().find(|(r, _)| r == rid).unwrap().1;
        assert_eq!(*core_asset, want);
        assert_eq!(asset, *core_asset, "record {rid}: frame asset != core asset");
    }
}

#[test]
fn sample_master_report_prints_the_packer_default_census() {
    let dir = temp_dir("sample-report");
    let out = dir.join("sample.pica");
    let master = fixture("master.sample.json");
    let r = run_cli(&[
        "pack",
        master.to_str().unwrap(),
        "-o",
        out.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    assert!(r.stdout.contains("packer default"), "{}", r.stdout);
    assert!(
        r.stdout
            .contains("3 record(s) x MP3/16-bit/44100 Hz/2 ch (packer default"),
        "{}",
        r.stdout
    );
    let _ = std::fs::remove_dir_all(&dir);
}

// ---- the seeded catalog without its (JPEG) covers ----
fn seed_without_covers() -> String {
    let text = String::from_utf8(read("catalog.seed.jsonl")).unwrap();
    let mut out = String::new();
    for line in text.lines() {
        if line.contains("\"table\": \"release_cover\"") {
            continue;
        }
        out.push_str(line);
        out.push('\n');
    }
    out
}

#[test]
fn seed_without_covers_packs_byte_identically_and_reports_declared_audio() {
    let dir = temp_dir("seed-nocover");
    let src = dir.join("seed.jsonl");
    std::fs::write(&src, seed_without_covers()).unwrap();
    let out = dir.join("seed.pack");
    let r = run_cli(&[
        "pack",
        src.to_str().unwrap(),
        "-o",
        out.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    let img = std::fs::read(&out).unwrap();
    assert_eq!(img.len(), 2944);
    assert_eq!(sha256_hex(&img), SEED_NOCOVER_PACK_SHA);
    assert_eq!(u32le(&img, 16), 10, "10 records");
    assert!(
        r.stdout
            .contains("10 record(s) x MP3/16-bit/44100 Hz/2 ch (declared)"),
        "{}",
        r.stdout
    );
    assert!(!r.stdout.contains("packer default"), "{}", r.stdout);
    // Every record carries exactly one AUDIO frame whose asset is the core's.
    for (rid, core_asset, found) in audio_frames_of(&img) {
        assert_eq!(found.len(), 1, "record {rid}");
        assert_eq!(found[0].4, core_asset, "record {rid}");
        assert_ne!(core_asset, 0, "record {rid}: asset 0 means no audio");
    }
    // `check` accepts the pack it just wrote.
    let c = run_cli(&[
        "check",
        src.to_str().unwrap(),
        out.to_str().unwrap(),
    ]);
    assert_eq!(c.code, 0, "{}{}", c.stdout, c.stderr);
    assert!(c.stdout.contains("OK"), "{}", c.stdout);
    // `--budget 1179648` (the MRAM window) accepts the pack unchanged.
    let inline = dir.join("inline.pack");
    let i = run_cli(&[
        "--budget",
        "1179648",
        "pack",
        src.to_str().unwrap(),
        "-o",
        inline.to_str().unwrap(),
    ]);
    assert_eq!(i.code, 0, "{}{}", i.stdout, i.stderr);
    assert_eq!(std::fs::read(&inline).unwrap(), img, "--budget changed bytes");
    // ...and a budget one byte short refuses with the named reason.
    let short = dir.join("short.pack");
    let s = run_cli(&[
        "--budget",
        "2943",
        "pack",
        src.to_str().unwrap(),
        "-o",
        short.to_str().unwrap(),
    ]);
    assert_eq!(s.code, 1, "{}{}", s.stdout, s.stderr);
    assert!(s.stderr.contains("exceeds budget 2943"), "{}", s.stderr);
    assert!(s.stderr.contains("2944"), "{}", s.stderr);
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn unknown_codec_is_refused_before_packing() {
    let mut master = sample_master();
    if let Value::Object(members) = &mut master {
        if let Some((_, Value::Array(tracks))) = members.iter_mut().find(|(k, _)| k == "tracks") {
            if let Value::Object(t) = &mut tracks[0] {
                t.retain(|(k, _)| k != "audio_codec");
                t.push(("audio_codec".into(), Value::String("WMA".into())));
            }
        }
    }
    let (src, out) = write_master("bad-codec", &master);
    let r = run_cli(&[
        "pack",
        src.to_str().unwrap(),
        "-o",
        out.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 1, "{}{}", r.stdout, r.stderr);
    assert!(r.stderr.contains("unknown audio codec"), "{}", r.stderr);
    assert!(r.stderr.contains("WMA"), "{}", r.stderr);
    let _ = std::fs::remove_dir_all(src.parent().unwrap());
}

#[test]
fn declared_audio_values_are_derived_not_constant() {
    let mut master = sample_master();
    if let Value::Object(members) = &mut master {
        if let Some((_, Value::Array(tracks))) = members.iter_mut().find(|(k, _)| k == "tracks") {
            let set = |track: &mut Value, key: &str, value: Value| {
                if let Value::Object(t) = track {
                    t.retain(|(k, _)| k != key);
                    t.push((key.to_string(), value));
                }
            };
            set(
                &mut tracks[0],
                "audio_sample_rate",
                Value::Number(json::Number::Raw("48000".into())),
            );
            set(
                &mut tracks[0],
                "audio_channels",
                Value::Number(json::Number::Raw("1".into())),
            );
            set(&mut tracks[1], "audio_codec", Value::String("NONE".into()));
            set(
                &mut tracks[1],
                "audio",
                Value::Number(json::Number::Raw("0".into())),
            );
        }
    }
    let (src, out) = write_master("audio-override", &master);
    let r = run_cli(&[
        "pack",
        src.to_str().unwrap(),
        "-o",
        out.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    let img = std::fs::read(&out).unwrap();
    let got: Vec<(u32, (u16, u8, u8, u32, u32))> = audio_frames_of(&img)
        .into_iter()
        .map(|(rid, _core, found)| (rid, found[0]))
        .collect();
    let get = |rid: u32| got.iter().find(|(r, _)| *r == rid).unwrap().1;
    assert_eq!(
        get(1),
        (AUDIO_CODEC_MP3, 1, AUDIO_FIXTURE_BITS, 48000, 201)
    );
    assert_eq!(get(2), (AUDIO_CODEC_NONE, 0, 0, 0, 0));
    assert_eq!(
        get(3),
        (AUDIO_CODEC_MP3, 2, AUDIO_FIXTURE_BITS, AUDIO_FIXTURE_RATE, 203)
    );
    assert_eq!(
        {
            let mut v: Vec<(u16, u8, u8, u32)> = [1u32, 2, 3]
                .iter()
                .map(|rid| {
                    let (c, ch, b, r, _) = get(*rid);
                    (c, ch, b, r)
                })
                .collect();
            v.sort();
            v.dedup();
            v.len()
        },
        3,
        "three tracks must disagree on (codec, channels, bits, rate)"
    );
    let _ = std::fs::remove_dir_all(src.parent().unwrap());
}

#[test]
fn non_mp3_record_carries_the_same_single_audio_frame() {
    let mut master = sample_master();
    if let Value::Object(members) = &mut master {
        if let Some((_, Value::Array(tracks))) = members.iter_mut().find(|(k, _)| k == "tracks") {
            let set = |track: &mut Value, key: &str, value: Value| {
                if let Value::Object(t) = track {
                    t.retain(|(k, _)| k != key);
                    t.push((key.to_string(), value));
                }
            };
            set(&mut tracks[0], "audio_codec", Value::String("WAV".into()));
            set(
                &mut tracks[0],
                "audio_bits_per_sample",
                Value::Number(json::Number::Raw("24".into())),
            );
            set(
                &mut tracks[0],
                "audio_channels",
                Value::Number(json::Number::Raw("1".into())),
            );
            set(
                &mut tracks[0],
                "audio_sample_rate",
                Value::Number(json::Number::Raw("48000".into())),
            );
        }
    }
    let (src, out) = write_master("audio-wav", &master);
    let r = run_cli(&[
        "pack",
        src.to_str().unwrap(),
        "-o",
        out.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    let img = std::fs::read(&out).unwrap();
    let frames = audio_frames_of(&img);
    let record1 = frames.iter().find(|(r, _, _)| *r == 1).unwrap();
    assert_eq!(record1.2, vec![(AUDIO_CODEC_WAV, 1, 24, 48000, 201)]);
    let record2 = frames.iter().find(|(r, _, _)| *r == 2).unwrap();
    let (c, ch, b, rate, _) = record2.2[0];
    assert_eq!(
        (c, ch, b, rate),
        (AUDIO_CODEC_MP3, 2, AUDIO_FIXTURE_BITS, AUDIO_FIXTURE_RATE)
    );
    let ids: Vec<u16> = records_of(&img)
        .iter()
        .find(|(r, _, _)| *r == 1)
        .unwrap()
        .2
        .iter()
        .map(|(f, _)| *f)
        .collect();
    assert_eq!(ids.iter().filter(|f| **f == F_AUDIO).count(), 1);
    let _ = std::fs::remove_dir_all(src.parent().unwrap());
}

// ---- named refusals ----
fn set_track(master: &mut Value, index: usize, key: &str, value: Value) {
    if let Value::Object(members) = master {
        if let Some((_, Value::Array(tracks))) = members.iter_mut().find(|(k, _)| k == "tracks") {
            if let Value::Object(t) = &mut tracks[index] {
                t.retain(|(k, _)| k != key);
                t.push((key.to_string(), value));
            }
        }
    }
}

fn set_root(master: &mut Value, key: &str, value: Value) {
    if let Value::Object(members) = master {
        members.retain(|(k, _)| k != key);
        members.push((key.to_string(), value));
    }
}

fn get_track_str(master: &Value, index: usize, key: &str) -> String {
    let tracks = match master {
        Value::Object(members) => match members.iter().find(|(k, _)| k == "tracks") {
            Some((_, Value::Array(tracks))) => tracks,
            _ => panic!("no tracks"),
        },
        _ => panic!("not an object"),
    };
    match &tracks[index] {
        Value::Object(t) => match t.iter().find(|(k, _)| k == key) {
            Some((_, Value::String(s))) => s.clone(),
            _ => String::new(),
        },
        _ => String::new(),
    }
}

#[test]
fn named_integrity_refusals() {
    let base = sample_master();
    let mut cases: Vec<(&str, Value, &str)> = Vec::new();

    let mut dup = base.clone();
    let isrc0 = get_track_str(&dup, 0, "isrc");
    set_track(&mut dup, 1, "isrc", Value::String(isrc0));
    cases.push(("duplicate-isrc", dup, "duplicate ISRC"));

    let mut missing = base.clone();
    set_track(
        &mut missing,
        0,
        "album_id",
        Value::Number(json::Number::Raw("9999".into())),
    );
    cases.push(("missing-release", missing, "missing release"));

    let mut badtag = base.clone();
    set_track(
        &mut badtag,
        0,
        "tags",
        Value::Array(vec![Value::String("hyperpolka".into())]),
    );
    cases.push(("bad-tag", badtag, "outside the vocabulary"));

    let mut badrights = base.clone();
    set_track(
        &mut badrights,
        0,
        "rights",
        Value::Array(vec![Value::Object(vec![
            ("writer".into(), Value::String("Mara Voss".into())),
            ("share".into(), Value::Number(json::Number::Raw("60".into()))),
        ])]),
    );
    cases.push(("bad-rights", badrights, "rights shares"));

    let mut badasset = base.clone();
    set_root(&mut badasset, "assets", Value::Array(Vec::new()));
    set_track(
        &mut badasset,
        0,
        "audio_sha256",
        Value::String("00".repeat(32)),
    );
    cases.push(("bad-asset", badasset, "asset hash"));

    let mut badisrc = base.clone();
    set_track(&mut badisrc, 0, "isrc", Value::String("SHORT".into()));
    cases.push(("bad-isrc", badisrc, "malformed ISRC"));

    let mut badiswc = base.clone();
    set_track(&mut badiswc, 0, "iswc", Value::String("X1234567890".into()));
    cases.push(("bad-iswc", badiswc, "malformed ISWC"));

    let mut emptydur = base.clone();
    set_track(
        &mut emptydur,
        0,
        "duration_s",
        Value::Number(json::Number::Raw("0".into())),
    );
    cases.push(("empty-duration", emptydur, "empty duration"));

    let mut dupid = base.clone();
    set_track(
        &mut dupid,
        1,
        "id",
        Value::Number(json::Number::Raw("1".into())),
    );
    cases.push(("dup-id", dupid, "track ids not strictly increasing"));

    let mut badcover = base.clone();
    if let Value::Object(members) = &mut badcover {
        if let Some((_, Value::Array(releases))) =
            members.iter_mut().find(|(k, _)| k == "releases")
        {
            if let Value::Object(r) = &mut releases[0] {
                r.push(("cover_sha256".into(), Value::String("not-a-hash".into())));
            }
        }
    }
    cases.push(("bad-cover-hash", badcover, "malformed cover hash"));

    let mut dupvocab = base.clone();
    set_root(
        &mut dupvocab,
        "vocabulary",
        Value::Array(vec![
            Value::String("rock".into()),
            Value::String("rock".into()),
        ]),
    );
    cases.push(("dup-vocab", dupvocab, "duplicate vocabulary entry"));

    let mut badrole = base.clone();
    set_track(
        &mut badrole,
        0,
        "credits",
        Value::Array(vec![Value::Object(vec![
            ("role".into(), Value::String("MIXER".into())),
            ("name".into(), Value::String("Someone".into())),
        ])]),
    );
    cases.push(("bad-role", badrole, "unknown credit role"));

    for (tag, master, want) in cases {
        let (src, out) = write_master(tag, &master);
        let r = run_cli(&[
            "pack",
            src.to_str().unwrap(),
            "-o",
            out.to_str().unwrap(),
        ]);
        assert_eq!(r.code, 1, "{tag}: {}{}", r.stdout, r.stderr);
        assert!(
            r.stderr.contains("picapack: refused:"),
            "{tag}: {}",
            r.stderr
        );
        assert!(r.stderr.contains(want), "{tag}: want {want:?}, got {}", r.stderr);
        assert!(!out.exists(), "{tag}: refused pack must not write output");
        let _ = std::fs::remove_dir_all(src.parent().unwrap());
    }
}

#[test]
fn declared_audio_hash_must_match_the_claimed_asset_id() {
    // A master that declares audio_sha256 must carry the id its hash names:
    // the id is the hash's first four bytes (picauthor.content_asset_id).
    let sha = "b4cb8d14".to_string() + &"00".repeat(28);
    let master = format!(
        r#"{{"format_version":2,"vocabulary":[],"roles":["PRODUCER","WRITER"],
        "releases":[{{"id":1,"title":"R"}}],"assets":["{sha}"],
        "tracks":[{{"id":1,"title":"T","line":"A","track_no":1,"duration_s":90,
        "album_id":1,"artist_id":1,"audio":999,"audio_sha256":"{sha}"}}]}}"#
    );
    let dir = temp_dir("bad-asset-id");
    let src = dir.join("m.json");
    std::fs::write(&src, &master).unwrap();
    let out = dir.join("m.pack");
    let r = run_cli(&["pack", src.to_str().unwrap(), "-o", out.to_str().unwrap()]);
    assert_eq!(r.code, 1, "{}{}", r.stdout, r.stderr);
    assert!(
        r.stderr.contains("the id is the hash's first four bytes"),
        "{}",
        r.stderr
    );
    // The matching id packs, with the AUDIO frame echoing the core.
    let master = master.replace("\"audio\":999", "\"audio\":3033238804");
    std::fs::write(&src, &master).unwrap();
    let r = run_cli(&["pack", src.to_str().unwrap(), "-o", out.to_str().unwrap()]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    let img = std::fs::read(&out).unwrap();
    let rows = audio_frames_of(&img);
    assert_eq!(rows[0].2, vec![(AUDIO_CODEC_MP3, 2, AUDIO_FIXTURE_BITS, AUDIO_FIXTURE_RATE, 3033238804)]);
    assert_eq!(rows[0].1, 3033238804);
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn check_reports_a_mismatch_with_both_sizes() {
    let dir = temp_dir("check-mismatch");
    let src = fixture("master.sample.json");
    let out = dir.join("sample.pica");
    let r = run_cli(&[
        "pack",
        src.to_str().unwrap(),
        "-o",
        out.to_str().unwrap(),
    ]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    // Flip one byte: the repack no longer matches.
    let mut img = std::fs::read(&out).unwrap();
    let last = img.len() - 1;
    img[last] ^= 0xFF;
    std::fs::write(&out, &img).unwrap();
    let c = run_cli(&["check", src.to_str().unwrap(), out.to_str().unwrap()]);
    assert_eq!(c.code, 1, "{}{}", c.stdout, c.stderr);
    assert!(c.stderr.contains("MISMATCH"), "{}", c.stderr);
    assert!(c.stderr.contains("committed 729"), "{}", c.stderr);
    assert!(c.stderr.contains("repacked 729"), "{}", c.stderr);
    let _ = std::fs::remove_dir_all(&dir);
}

// ---- fold ----
#[test]
fn fold_matches_the_python_policy_vectors() {
    for (input, want) in [
        ("Café Lumière", "cafe lumiere"),
        ("Björk", "bjork"),
        ("Straße", "strasse"),
        ("STRASSE", "strasse"),
        ("ﬁle", "file"),
        ("  A\t\nB  ", "a b"),
        ("ÀÉÎÕÜ", "aeiou"),
        ("İstanbul", "istanbul"),
        ("A Love Supreme", "a love supreme"),
        ("Night Signals", "night signals"),
        ("Papiermond", "papiermond"),
        ("Dvořák", "dvorak"),
        ("Ｆｕｌｌｗｉｄｔｈ", "fullwidth"),
        ("Œuvre", "uvre"),
        ("x\u{00A0}y", "x y"),
        ("", ""),
        ("!!!", "!!!"),
    ] {
        assert_eq!(picapack::fold::fold(input).unwrap(), want, "{input:?}");
    }
    assert!(picapack::fold::fold("   ").is_err(), "whitespace folds empty");
    assert!(picapack::fold::fold("日本語").is_err(), "non-ASCII folds empty");
    let err = picapack::fold::fold("日本語").unwrap_err().to_string();
    assert!(err.contains("empty fold for non-empty title"), "{err}");
}

// ---- the art section helper ----
#[test]
fn pack_art_section_owns_the_offsets_the_header_and_crc_depend_on() {
    let mut art = std::collections::BTreeMap::new();
    art.insert(
        7i64,
        vec![
            (ART_MEDALLION, 176u32, b"ABC".to_vec()),
            (ART_TILE, 52u32, b"DE".to_vec()),
        ],
    );
    let start = 100u32;
    let (blob, next) = picapack::pack::pack_art_section(&art, start);
    assert_eq!(next, start + blob.len() as u32);
    assert_eq!(blob.len(), 4 + ART_ENTRY_LEN + 5);
    assert_eq!(u32le(&blob, 0), 1);
    let payload_at = start + 4 + ART_ENTRY_LEN as u32;
    assert_eq!(u32le(&blob, 8), payload_at);
    assert_eq!(u32le(&blob, 12), 3);
    assert_eq!(u16le(&blob, 16), 176);
    assert_eq!(u16le(&blob, 18), 176);
    assert_eq!(u16le(&blob, 20), ART_FMT_RGB444);
    assert_eq!(u16le(&blob, 22), 0);
    let d2 = 4 + 4 + ART_DESC_LEN;
    assert_eq!(u32le(&blob, d2), payload_at + 3);
    assert_eq!(u32le(&blob, d2 + 4), 2);
    assert_eq!(u16le(&blob, d2 + 8), 52);
    assert_eq!(u16le(&blob, d2 + 10), 52);
    assert_eq!(u16le(&blob, d2 + 12), ART_FMT_RGB444);
    assert_eq!(&blob[blob.len() - 5..], b"ABCDE");
}

#[test]
fn no_art_means_no_section() {
    let art: std::collections::BTreeMap<i64, Vec<(u16, u32, Vec<u8>)>> =
        std::collections::BTreeMap::new();
    let (blob, next) = picapack::pack::pack_art_section(&art, 100);
    assert!(blob.is_empty());
    assert_eq!(next, 100);
}

// ---- the committed shipped pack (wire reads only: no decode) ----
fn seeded_rows(table: &str) -> Vec<Value> {
    let text = String::from_utf8(read("catalog.seed.jsonl")).unwrap();
    let mut out = Vec::new();
    for line in text.lines() {
        let line = line.trim();
        if line.is_empty() {
            continue;
        }
        let obj = json::parse(line.as_bytes()).unwrap();
        if let Some(Value::String(t)) = picapack::jsonutil::get(&obj, "table") {
            if t == table {
                if let Some(row) = picapack::jsonutil::get(&obj, "row") {
                    out.push(row.clone());
                }
            }
        }
    }
    out
}

fn get_str(obj: &Value, key: &str) -> Option<String> {
    picapack::jsonutil::get_str(obj, key)
}

fn get_int(obj: &Value, key: &str) -> Option<i64> {
    picapack::jsonutil::get(obj, key).and_then(picapack::jsonutil::py_int)
}

#[test]
fn committed_seed_pack_digest_and_size_did_not_move() {
    let img = read("catalog.seed.pack");
    assert_eq!(img.len(), SEED_PACK_SIZE);
    assert_eq!(sha256_hex(&img), SEED_PACK_SHA);
}

#[test]
fn every_committed_release_holds_a_medallion_and_a_tile_and_no_record_carries_art() {
    let img = read("catalog.seed.pack");
    let art = art_entries_of(&img);
    let covers: Vec<(i64, String)> = seeded_rows("release_cover")
        .iter()
        .map(|r| {
            (
                get_int(r, "release_id").unwrap(),
                get_str(r, "cover_sha256").unwrap(),
            )
        })
        .collect();
    let recs = records_of(&img);
    assert_eq!(recs.len(), seeded_rows("release_track").len());
    assert_eq!(recs.len() as u32, u32le(&img, 16));
    let mut cover_ids: Vec<u32> = covers.iter().map(|(id, _)| *id as u32).collect();
    cover_ids.sort();
    let art_ids: Vec<u32> = art.iter().map(|(id, _)| *id).collect();
    assert_eq!(art_ids, cover_ids);
    let mut med = Vec::new();
    let mut tile = Vec::new();
    for (_, kinds) in &art {
        for (kind, w, h, fmt, pl) in kinds {
            let row = (*w, *h, *fmt, pl.len());
            if *kind == ART_MEDALLION {
                med.push(row);
            } else {
                tile.push(row);
            }
        }
    }
    assert_eq!(med.len(), covers.len());
    assert_eq!(tile.len(), covers.len());
    assert!(med
        .iter()
        .all(|r| *r == (176, 176, ART_FMT_RGB444, 2 * 176 * 176)));
    assert!(tile
        .iter()
        .all(|r| *r == (52, 52, ART_FMT_RGB444, 2 * 52 * 52)));
    for (rid, _album, frames) in &recs {
        assert!(
            !frames.iter().any(|(f, _)| *f == 0x0009),
            "record {rid} still carries art"
        );
    }
    // Off-panel values are present: the pack stores RGB444, not panel levels.
    let (_, kinds) = &art[0];
    for (_, w, h, _, pl) in kinds {
        let px: Vec<u16> = (0..(*w as usize) * (*h as usize))
            .map(|i| pl[2 * i] as u16 | ((pl[2 * i + 1] as u16) << 8))
            .collect();
        assert!(px.iter().all(|v| *v <= 0x0FFF), "channel wider than 4 bits");
        assert!(
            px.iter().any(|v| {
                !PANEL_LEVELS.contains(&((v >> 8) & 15))
                    || !PANEL_LEVELS.contains(&((v >> 4) & 15))
                    || !PANEL_LEVELS.contains(&(v & 15))
            }),
            "every pixel is an RGB222 panel level: the pack was dithered"
        );
    }
}

#[test]
fn the_committed_tile_is_not_derived_from_the_medallion() {
    let img = read("catalog.seed.pack");
    let art = art_entries_of(&img);
    let med_px = ART_KINDS[0].1 as usize;
    let tile_px = ART_KINDS[1].1 as usize;
    let crop0 = (med_px - tile_px) / 2;
    assert_ne!(crop0 * 2 + tile_px, tile_px, "degenerate geometry");
    for (rid, kinds) in &art {
        let med = kinds.iter().find(|k| k.0 == ART_MEDALLION).unwrap();
        let tile = kinds.iter().find(|k| k.0 == ART_TILE).unwrap();
        assert_eq!((med.1 as usize, med.2 as usize), (med_px, med_px));
        assert_eq!((tile.1 as usize, tile.2 as usize), (tile_px, tile_px));
        assert_eq!(med.4.len(), 2 * med_px * med_px);
        assert_eq!(tile.4.len(), 2 * tile_px * tile_px);
        let mp: Vec<u16> = (0..med_px * med_px)
            .map(|i| med.4[2 * i] as u16 | ((med.4[2 * i + 1] as u16) << 8))
            .collect();
        let tp: Vec<u16> = (0..tile_px * tile_px)
            .map(|i| tile.4[2 * i] as u16 | ((tile.4[2 * i + 1] as u16) << 8))
            .collect();
        let mut crop = Vec::new();
        for y in crop0..crop0 + tile_px {
            crop.extend_from_slice(&mp[y * med_px + crop0..y * med_px + crop0 + tile_px]);
        }
        assert_eq!(crop.len(), tp.len());
        assert_ne!(tp, crop, "release {rid}: tile is a crop of the medallion");
        let mut nn = Vec::new();
        for y in 0..tile_px {
            for x in 0..tile_px {
                nn.push(mp[(y * med_px) / tile_px * med_px + (x * med_px) / tile_px]);
            }
        }
        assert_ne!(
            tp, nn,
            "release {rid}: tile is a nearest-neighbour resize of the medallion"
        );
    }
}

#[test]
fn committed_shipped_image_arithmetic_pins_the_budget() {
    let img = read("catalog.seed.pack");
    let nrec = u32le(&img, 16) as usize;
    let nart = art_entries_of(&img).len();
    let art_at = art_offset_of(&img).unwrap();
    let reco = u32le(&img, 32) as usize;
    let sections_other_than_art = art_at + (img.len() - reco);
    let audio_bytes = nrec * AUDIO_FRAME_LEN;
    let med_px = ART_KINDS[0].1 as usize;
    let tile_px = ART_KINDS[1].1 as usize;
    let art_table = 4 + nart * ART_ENTRY_LEN;
    let art_pixels = nart * (2 * med_px * med_px + 2 * tile_px * tile_px);
    const DECLARED_BUDGET: usize = 8_388_608;
    const APP_MAX_SIZE: usize = 1_179_648;
    const SHIPPED_BYTES: usize = 676_908;

    assert_eq!(img.len(), SHIPPED_BYTES);
    assert_eq!(img.len(), sections_other_than_art + art_table + art_pixels);
    assert_eq!(nrec, 10);
    assert_eq!(audio_bytes, 160);
    assert_eq!(art_pixels, nart * 67_360);
    assert_eq!(sections_other_than_art, 2784 + audio_bytes);
    assert!(DECLARED_BUDGET >= img.len());
    assert_eq!(DECLARED_BUDGET - img.len(), 7_711_700);
    assert!(img.len() <= APP_MAX_SIZE);
    assert_eq!(APP_MAX_SIZE - img.len(), 502_740);
    assert_eq!(DECLARED_BUDGET as u64, picapack::pack::DEFAULT_BUDGET);
}

#[test]
fn committed_records_carry_one_audio_frame_each_and_the_census_is_recorded() {
    let img = read("catalog.seed.pack");
    let frames = audio_frames_of(&img);
    assert_eq!(frames.len() as u32, u32le(&img, 16));
    assert_eq!(frames.len(), seeded_rows("release_track").len());
    for (rid, core, found) in &frames {
        assert_eq!(found.len(), 1, "record {rid} has {} AUDIO frames", found.len());
        assert_eq!(found[0].4, *core, "record {rid}: frame asset != core asset");
        assert_ne!(*core, 0, "record {rid}: asset 0 means no audio");
    }
    let assets = json::parse(&read("catalog.assets.json")).unwrap();
    let assets = match picapack::jsonutil::get(&assets, "assets") {
        Some(Value::Array(items)) => items.clone(),
        _ => panic!("assets manifest has no assets array"),
    };
    let want: std::collections::BTreeSet<u32> = assets
        .iter()
        .map(|a| {
            let sha = get_str(a, "sha256").unwrap();
            u32::from_str_radix(&sha[..8], 16).unwrap()
        })
        .collect();
    for a in &assets {
        let sha = get_str(a, "sha256").unwrap();
        let id = get_int(a, "id").unwrap() as u32;
        assert_eq!(id, u32::from_str_radix(&sha[..8], 16).unwrap());
        let key = get_str(a, "key").unwrap();
        assert!(key.starts_with("audio/"), "{key}");
        assert!(key.ends_with(&format!("{sha}.mp3")), "{key}");
    }
    let got: std::collections::BTreeSet<u32> = frames.iter().map(|(_, core, _)| *core).collect();
    assert_eq!(got, want);
    assert!(!want.contains(&0));
    // Census: one row, MP3 / 16-bit / 44100 / 2 ch, ten records.
    let mut census: std::collections::BTreeMap<(u16, u8, u8, u32), usize> =
        std::collections::BTreeMap::new();
    for (_, _, found) in &frames {
        let (codec, ch, bits, rate, _) = found[0];
        *census.entry((codec, ch, bits, rate)).or_insert(0) += 1;
    }
    assert_eq!(
        census,
        std::collections::BTreeMap::from([(
            (AUDIO_CODEC_MP3, 2, AUDIO_FIXTURE_BITS, AUDIO_FIXTURE_RATE),
            10
        )])
    );
    // ...and the recorded bytes agree, per record.
    let prov = json::parse(&read("audio/provenance.json")).unwrap();
    let entries = match &prov {
        Value::Object(members) => members.clone(),
        _ => panic!("provenance is not an object"),
    };
    let mut recorded: std::collections::BTreeMap<u32, (u16, u8, u32, String)> =
        std::collections::BTreeMap::new();
    for (sha, entry) in &entries {
        let enc = picapack::jsonutil::get(entry, "encoded").unwrap();
        let codec = get_str(enc, "codec").unwrap();
        let codec_id = match codec.as_str() {
            "MP3" => AUDIO_CODEC_MP3,
            "NONE" => AUDIO_CODEC_NONE,
            "WAV" => AUDIO_CODEC_WAV,
            "FLAC" => 3,
            other => panic!("unexpected codec {other}"),
        };
        let channels = get_int(enc, "channels").unwrap() as u8;
        let rate = get_int(enc, "sample_rate").unwrap() as u32;
        let rid = get_int(entry, "recording_id").unwrap() as u32;
        recorded.insert(rid, (codec_id, channels, rate, sha.clone()));
    }
    assert_eq!(recorded.len(), frames.len());
    for (rid, _core, found) in &frames {
        let (codec, channels, bits, rate, asset) = found[0];
        let (want_codec, want_channels, want_rate, sha) = &recorded[rid];
        assert_eq!((codec, channels, rate), (*want_codec, *want_channels, *want_rate));
        assert_eq!(bits, AUDIO_FIXTURE_BITS);
        assert_eq!(
            asset,
            u32::from_str_radix(&sha[..8], 16).unwrap(),
            "record {rid} asset id is not its digest"
        );
    }
    // Every seeded recording row declares its audio (no packer default).
    let rows = seeded_rows("recording");
    assert_eq!(rows.len(), frames.len());
    for r in &rows {
        assert!(get_str(r, "audio_codec").is_some(), "recording row without codec");
        assert!(get_int(r, "audio_sample_rate").is_some());
        assert!(get_int(r, "audio_channels").is_some());
        assert_eq!(get_str(r, "audio_codec").unwrap(), "MP3");
        assert_eq!(
            get_int(r, "audio_sample_rate").unwrap() as u32,
            AUDIO_FIXTURE_RATE
        );
        let rid = get_int(r, "id").unwrap() as u32;
        let ch = get_int(r, "audio_channels").unwrap() as u8;
        assert_eq!(ch, recorded[&rid].1, "record {rid}: wire != seeded row");
    }
}

#[test]
fn committed_docs_pin_the_shipped_image() {
    const SHIPPED_SIZE: &str = "676,908";
    const SHIPPED_AUDIO: &str = "56.7 MB";
    const AUDIO_KEY_SHAPE: &str = "audio/<sha256>.mp3";
    const STALE: [&str; 20] = [
        "677,048", "677048", "1,290", "1290", "502,600", "502600", "7711560", "676,888",
        "676888", "1,382,037", "1382037", "1,385,019", "1385019", "202,389", "202389", "205,371",
        "205371", "7006571", "7,003,589", "1,347,924",
    ];
    const RETIRED_SHAS: [&str; 4] = [
        "b08825d6528576afb6810f2fa1d50dcd59a3085d17a33797e24c535faf62d814",
        "9545baa696b7d279db12ca29349082d7bbecdef83a86193ffc6b07c0aded3976",
        "a670d664c9ceaf2cc67f001351307b153eb67931928c115f79b9aff1fe4b3ce9",
        "0220035df81bf2a1f3c526fd5fc1de9af76bf329525cec425ba5f4336b490b4a",
    ];
    let live = sha256_hex(&read("catalog.seed.pack"));
    assert!(!RETIRED_SHAS.contains(&live.as_str()));
    for rel in ["README.md", "docs/BUDGET.md", "docs/CATALOG.md"] {
        let text = std::fs::read_to_string(pica_root().join(rel)).unwrap();
        for literal in STALE {
            assert!(!text.contains(literal), "{rel} still pins retired {literal}");
        }
        for dead in RETIRED_SHAS {
            assert!(!text.contains(dead), "{rel} still prints a retired digest");
        }
        assert!(text.contains(SHIPPED_SIZE), "{rel} does not state the shipped size");
        assert!(text.contains(SHIPPED_AUDIO), "{rel} does not state the audio volume");
        assert!(text.contains(AUDIO_KEY_SHAPE), "{rel} does not state the key shape");
    }
    let catalog = std::fs::read_to_string(pica_root().join("docs/CATALOG.md")).unwrap();
    assert!(catalog.contains(&live), "docs/CATALOG.md lacks the live digest");
    // Nothing else under docs/ may quote a retired figure.
    for entry in std::fs::read_dir(pica_root().join("docs")).unwrap() {
        let path = entry.unwrap().path();
        let name = path.file_name().unwrap().to_string_lossy().into_owned();
        if !name.ends_with(".md") {
            continue;
        }
        let rel = format!("docs/{name}");
        if rel == "docs/BUDGET.md" || rel == "docs/CATALOG.md" {
            continue;
        }
        let text = std::fs::read_to_string(&path).unwrap();
        for literal in STALE {
            assert!(
                !text.contains(literal),
                "{rel} quotes retired figure {literal}"
            );
        }
        for dead in RETIRED_SHAS {
            assert!(!text.contains(&dead[..8]), "{rel} quotes retired digest prefix");
        }
    }
}

#[test]
fn hand_written_master_still_gets_the_documented_default() {
    // test_audio_authoring.py::PackerDefaultTest: a master with no descriptor
    // packs, says so, and states MP3 / 16-bit / 44100 Hz / 2 ch.
    let master = r#"{
      "format_version": 2,
      "vocabulary": [], "roles": ["PRODUCER", "WRITER"],
      "releases": [{"id": 1, "title": "No Descriptor"}],
      "tracks": [{
        "id": 1, "title": "Untitled", "line": "Nobody",
        "track_no": 1, "duration_s": 90, "album_id": 1,
        "artist_id": 1, "audio": 77
      }],
      "assets": []
    }"#;
    let dir = temp_dir("bare-default");
    let src = dir.join("bare.json");
    std::fs::write(&src, master).unwrap();
    let out = dir.join("bare.pack");
    let r = run_cli(&["pack", src.to_str().unwrap(), "-o", out.to_str().unwrap()]);
    assert_eq!(r.code, 0, "{}{}", r.stdout, r.stderr);
    assert!(r.stdout.contains("packer default"), "{}", r.stdout);
    assert!(
        r.stdout
            .contains("MP3/16-bit/44100 Hz/2 ch (packer default"),
        "{}",
        r.stdout
    );
    let img = std::fs::read(&out).unwrap();
    let frames = audio_frames_of(&img);
    assert_eq!(frames.len(), 1);
    assert_eq!(
        frames[0].2,
        vec![(AUDIO_CODEC_MP3, 2, AUDIO_FIXTURE_BITS, AUDIO_FIXTURE_RATE, 77)]
    );
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn sqlite_masters_are_refused_by_name() {
    // Owner decision 2026-12-21 (option C): SQLite is dropped from picauthor;
    // the JSONL master is the one authoring authority. A `.db` argument is
    // refused by name rather than read.
    let dir = temp_dir("sqlite");
    let src = dir.join("master.db");
    std::fs::write(&src, b"not read").unwrap();
    let out = dir.join("out.pack");
    let r = run_cli(&["pack", src.to_str().unwrap(), "-o", out.to_str().unwrap()]);
    assert_eq!(r.code, 1, "{}{}", r.stdout, r.stderr);
    assert!(r.stderr.contains("SQLite masters"), "{}", r.stderr);
    assert!(r.stderr.contains("JSONL master"), "{}", r.stderr);
    assert!(r.stderr.contains("--master M.jsonl"), "{}", r.stderr);
    assert!(!out.exists());
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn cli_usage_and_exit_codes_match_the_python_tool() {
    // No arguments: usage on stderr, exit 2.
    let r = run_cli(&[]);
    assert_eq!(r.code, 2);
    assert!(r.stderr.contains("usage:"), "{}", r.stderr);
    // Unknown subcommand: usage on stderr, exit 2.
    let r = run_cli(&["frobnicate"]);
    assert_eq!(r.code, 2);
    assert!(r.stderr.contains("usage:"), "{}", r.stderr);
    // pack without -o: usage, exit 2.
    let r = run_cli(&["pack", fixture("master.sample.json").to_str().unwrap()]);
    assert_eq!(r.code, 2);
    assert!(r.stderr.contains("usage:"), "{}", r.stderr);
    // check without a pack path: usage, exit 2.
    let r = run_cli(&["check", fixture("master.sample.json").to_str().unwrap()]);
    assert_eq!(r.code, 2);
    assert!(r.stderr.contains("usage:"), "{}", r.stderr);
    let _ = bin_path();
}
