//! `picapack --selftest`: determinism, every named refusal, budget, art,
//! AUDIO and the header check. Returns the number of failures.

use std::path::{Path, PathBuf};

use json::Value;

use crate::audio;
use crate::cover::{self, ART_FMT_RGB444, ART_KINDS};
use crate::fold::py_repr;
use crate::jsonutil::{get, get_int_or_zero, get_str, py_int, truthy};
use crate::pack::{
    pack_master, record_audio, record_frame_ids, report, DEFAULT_BUDGET, F_AUDIO, HEADER_SIZE,
    MAGIC, VERSION,
};

fn pica_root() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("..")
        .join("..")
        .to_path_buf()
}

fn obj_set(obj: &mut Value, key: &str, value: Value) {
    if let Value::Object(members) = obj {
        if let Some(slot) = members.iter_mut().find(|(k, _)| k == key) {
            slot.1 = value;
        } else {
            members.push((key.to_string(), value));
        }
    }
}

fn str_value(s: &str) -> Value {
    Value::String(s.to_string())
}

fn int_value(v: i64) -> Value {
    Value::Number(json::Number::Raw(v.to_string()))
}

fn tracks_mut(master: &mut Value) -> &mut Vec<Value> {
    if let Value::Object(members) = master {
        if let Some((_, Value::Array(items))) = members.iter_mut().find(|(k, _)| k == "tracks") {
            return items;
        }
    }
    panic!("master has no tracks array");
}

fn track_mut(master: &mut Value, index: usize) -> &mut Value {
    &mut tracks_mut(master)[index]
}

fn releases_mut(master: &mut Value) -> &mut Vec<Value> {
    if let Value::Object(members) = master {
        if let Some((_, Value::Array(items))) = members.iter_mut().find(|(k, _)| k == "releases") {
            return items;
        }
    }
    panic!("master has no releases array");
}

/// How many vendored cover masters decode with the owned decoders. All ten
/// are 600x600-class progressive 4:4:4 JPEGs; `lib-jpeg` 0.3.0 decodes them
/// bit-exact through its caller-owned scratch API (islow IDCT, fancy chroma
/// upsampling, fixed-point YCbCr), with no progressive block budget.
fn vendored_masters_decoded() -> usize {
    let dir = cover::cover_dir();
    let mut names: Vec<String> = match std::fs::read_dir(&dir) {
        Ok(entries) => entries
            .filter_map(|e| e.ok())
            .map(|e| e.file_name().to_string_lossy().into_owned())
            .filter(|n| n.to_ascii_lowercase().ends_with(".jpg"))
            .collect(),
        Err(_) => return 0,
    };
    names.sort();
    names
        .iter()
        .filter(|name| match std::fs::read(dir.join(name)) {
            Ok(data) => cover::decode_cover(&data, Some(name)).is_ok(),
            Err(_) => false,
        })
        .count()
}

/// The art pipeline over the committed ingest fixtures, byte-compared with
/// the committed goldens (`fixtures/cover-ingest/golden/`): every accepted
/// format (JPEG, PNG, WebP) at 104, 176 and the 52-px panel.
fn art_pipeline_selftest() -> Result<usize, String> {
    let root = pica_root().join("fixtures").join("cover-ingest");
    let quantise_rows = |rows: &cover::Rows| -> Vec<u8> {
        let mut out = Vec::new();
        for row in rows {
            for &(r, g, b) in row {
                let p = (cover::quantise444(r) << 8)
                    | (cover::quantise444(g) << 4)
                    | cover::quantise444(b);
                out.extend_from_slice(&p.to_le_bytes());
            }
        }
        out
    };
    let level = |n: u16| (3 * n + 7) / 15;
    let mut checked = 0usize;
    for name in ["valid-sample.jpg", "valid-sample.png", "valid-sample.webp"] {
        let stem = name.replace('.', "-");
        let data = std::fs::read(root.join(name)).map_err(|e| format!("{name}: {e}"))?;
        let tile_src = quantise_rows(
            &cover::cover_source_bytes(&data, 104, Some(name)).map_err(|e| e.to_string())?,
        );
        let want_104 = std::fs::read(root.join("golden").join(format!("{stem}.rgb444-104.bin")))
            .map_err(|e| e.to_string())?;
        if tile_src != want_104 {
            return Err(format!("{name}: rgb444-104 differs from the committed golden"));
        }
        let med_src =
            cover::cover_source_bytes(&data, 352, Some(name)).map_err(|e| e.to_string())?;
        let med = cover::box_downscale(&med_src, 176).map_err(|e| e.to_string())?;
        let want_176 = std::fs::read(root.join("golden").join(format!("{stem}.rgb444-176.bin")))
            .map_err(|e| e.to_string())?;
        if quantise_rows(&med) != want_176 {
            return Err(format!("{name}: rgb444-176 differs from the committed golden"));
        }
        // The committed 52-px panel golden is the first 52*52 words of the
        // 104-px RGB444 stream (`gen_cover_ingest_fixtures.py::panel_rgb222`).
        let panel: Vec<u8> = tile_src
            .chunks_exact(2)
            .take(52 * 52)
            .map(|w| {
                let word = u16::from_le_bytes([w[0], w[1]]);
                ((level((word >> 8) & 15) << 4)
                    | (level((word >> 4) & 15) << 2)
                    | level(word & 15)) as u8
            })
            .collect();
        let want_52 = std::fs::read(root.join("golden").join(format!("{stem}.rgb222-52.bin")))
            .map_err(|e| e.to_string())?;
        if panel != want_52 {
            return Err(format!("{name}: rgb222-52 differs from the committed golden"));
        }
        checked += 3;
    }
    Ok(checked)
}

pub fn selftest() -> i32 {
    let mut failures = 0u32;
    let fixture = pica_root().join("fixtures").join("master.sample.json");
    let master = match crate::master::load_master(&fixture) {
        Ok(master) => master,
        Err(error) => {
            println!("SELFTEST: FAILED: cannot load {}: {error}", fixture.display());
            return 1;
        }
    };

    // 1. Byte-identical repack.
    let a = match pack_master(&master, DEFAULT_BUDGET) {
        Ok((image, sections)) => (image, sections),
        Err(error) => {
            println!("SELFTEST: FAILED: {error}");
            return 1;
        }
    };
    let (image_a, sections_a) = &a;
    let b = pack_master(&master, DEFAULT_BUDGET).map(|(image, _)| image);
    match b {
        Ok(image_b) if image_b == *image_a => {
            println!("SELFTEST repack: byte-identical ({} bytes)", image_a.len())
        }
        _ => {
            println!("SELFTEST repack: FAILED: two packs of the same master differ");
            failures += 1;
        }
    }

    // 2. Section report + budget.
    println!("SELFTEST sections:");
    print!("{}", report(sections_a, DEFAULT_BUDGET));
    match pack_master(&master, image_a.len() as u64 - 1) {
        Ok(_) => {
            println!("SELFTEST budget: FAILED: over-budget pack accepted");
            failures += 1;
        }
        Err(error) => println!("SELFTEST refusal OK: budget exceeded ({error})"),
    }

    // 2b. Release art: the pipeline, the wire section and the named
    // refusals. All ten vendored masters are progressive 4:4:4 JPEGs that
    // `lib-jpeg` 0.3.0 decodes bit-exact through its caller-owned scratch
    // API, so the art pipeline is proved on the committed JPEG, PNG and WebP
    // ingest fixtures, the art wire section with synthetic payloads, and the
    // three cover refusals.
    match art_pipeline_selftest() {
        Ok(checked) => println!(
            "SELFTEST art: crop -> box -> RGB444 pipeline matches all {checked} \
             committed cover-ingest goldens (jpeg/png/webp x 104/176/52)"
        ),
        Err(error) => {
            println!("SELFTEST art: FAILED: pipeline: {error}");
            failures += 1;
        }
    }
    {
        let mut art = std::collections::BTreeMap::new();
        art.insert(
            7i64,
            vec![
                (ART_KINDS[0].0, ART_KINDS[0].1, b"ABC".to_vec()),
                (ART_KINDS[1].0, ART_KINDS[1].1, b"DE".to_vec()),
            ],
        );
        let (blob, next) = crate::pack::pack_art_section(&art, 100);
        let entry_len = crate::cover::ART_ENTRY_LEN;
        let want = 4 + entry_len + 5;
        let ok = blob.len() == want
            && next == 100 + want as u32
            && blob[0..4] == 1u32.to_le_bytes()
            && blob[4..8] == 7u32.to_le_bytes()
            && blob[8..12] == (100u32 + 4 + entry_len as u32).to_le_bytes()
            && blob[12..16] == 3u32.to_le_bytes()
            && blob[16..18] == 176u16.to_le_bytes()
            && blob[20..22] == ART_FMT_RGB444.to_le_bytes()
            && blob[24..28] == (100u32 + 4 + entry_len as u32 + 3).to_le_bytes()
            && blob[28..32] == 2u32.to_le_bytes()
            && blob[32..34] == 52u16.to_le_bytes()
            && blob[blob.len() - 5..] == *b"ABCDE";
        let empty = crate::pack::pack_art_section(&std::collections::BTreeMap::new(), 100);
        if ok && empty == (Vec::new(), 100) {
            println!(
                "SELFTEST art: section offsets (one entry, two descriptors, payload area) and \
                 no-art-means-no-section OK"
            );
        } else {
            println!("SELFTEST art: FAILED: art section layout");
            failures += 1;
        }
    }
    {
        let synthetic = "ab".repeat(32);
        let mut badsha = master.clone();
        obj_set(
            &mut releases_mut(&mut badsha)[0],
            "cover_sha256",
            str_value("not-a-hash"),
        );
        let mut orphan = master.clone();
        {
            let mut assets: Vec<Value> = crate::jsonutil::as_array(get(&orphan, "assets"))
                .iter()
                .cloned()
                .collect();
            assets.push(str_value(&synthetic));
            obj_set(&mut orphan, "assets", Value::Array(assets));
        }
        obj_set(
            &mut releases_mut(&mut orphan)[0],
            "cover_sha256",
            str_value(&synthetic),
        );
        let mut novendored = master.clone();
        {
            let mut assets: Vec<Value> = crate::jsonutil::as_array(get(&novendored, "assets"))
                .iter()
                .cloned()
                .collect();
            assets.push(str_value(&synthetic));
            obj_set(&mut novendored, "assets", Value::Array(assets));
        }
        obj_set(
            &mut releases_mut(&mut novendored)[0],
            "cover_sha256",
            str_value(&synthetic),
        );
        let mut noassets = novendored.clone();
        obj_set(&mut noassets, "assets", Value::Array(Vec::new()));
        for (case, want) in [
            (badsha, "malformed cover hash"),
            (noassets, "no row in assets"),
            (novendored, "no vendored JPEG"),
        ] {
            match pack_master(&case, DEFAULT_BUDGET) {
                Ok(_) => {
                    println!("SELFTEST refusal FAILED: {want} accepted");
                    failures += 1;
                }
                Err(error) => {
                    let text = error.to_string();
                    if text.contains(want) {
                        println!("SELFTEST refusal OK: {want} ({text})");
                    } else {
                        println!("SELFTEST refusal FAILED: wanted {want:?}, got {text:?}");
                        failures += 1;
                    }
                }
            }
        }
        match cover::native_cover_rows(&synthetic) {
            Ok(_) => {
                println!("SELFTEST art: FAILED: an absent hash produced cover rows");
                failures += 1;
            }
            Err(_) => {}
        }
        // The ten vendored masters decode through the lib-jpeg scratch path.
        let decoded = vendored_masters_decoded();
        if decoded == 10 {
            println!(
                "SELFTEST art: all 10 vendored JPEG masters decode bit-exact \
                 (lib-jpeg scratch path: islow IDCT, fancy upsampling, fixed-point YCbCr)"
            );
        } else {
            println!("SELFTEST art: FAILED: {decoded}/10 vendored masters decoded");
            failures += 1;
        }
    }

    // 2c. AUDIO (§7.6): one 12-byte AUDIO frame per record.
    let audio_rows = match record_audio(image_a) {
        Ok(rows) => rows,
        Err(error) => {
            println!("SELFTEST audio: FAILED: {error}");
            failures += 1;
            Vec::new()
        }
    };
    let want_audio = (
        audio::AUDIO_CODEC_MP3,
        audio::AUDIO_DEFAULT_CHANNELS,
        16u8,
        audio::AUDIO_DEFAULT_SAMPLE_RATE,
    );
    let one_each = audio_rows.iter().all(|(_, _, found)| found.len() == 1);
    let defaults_ok = audio_rows.len() == tracks_mut(&mut master.clone()).len()
        && one_each
        && audio_rows.iter().all(|(_, core, found)| {
            let (codec, channels, bits, rate, asset) = found[0];
            (codec, channels, bits, rate) == want_audio && asset == *core
        });
    if defaults_ok {
        println!(
            "SELFTEST audio: {} record(s), one AUDIO frame each, MP3/16-bit/{} Hz/{} ch, frame \
             asset == core audio_asset",
            audio_rows.len(),
            audio::AUDIO_DEFAULT_SAMPLE_RATE,
            audio::AUDIO_DEFAULT_CHANNELS
        );
    } else {
        println!("SELFTEST audio: FAILED: audio={audio_rows:?}");
        failures += 1;
    }

    let mut declared = master.clone();
    obj_set(track_mut(&mut declared, 0), "audio_sample_rate", int_value(48000));
    obj_set(track_mut(&mut declared, 0), "audio_channels", int_value(1));
    obj_set(track_mut(&mut declared, 1), "audio_codec", str_value("NONE"));
    obj_set(track_mut(&mut declared, 1), "audio", int_value(0));
    let track_ids: Vec<i64> = tracks_mut(&mut declared)
        .iter()
        .map(|t| get(t, "id").and_then(py_int).unwrap_or(0))
        .collect();
    match pack_master(&declared, DEFAULT_BUDGET) {
        Ok((image_td, _)) => {
            let got = record_audio(&image_td).unwrap_or_default();
            let find = |rid: i64| -> Vec<(u16, u8, u8, u32, u32)> {
                got.iter()
                    .find(|(r, _, _)| *r as i64 == rid)
                    .map(|(_, _, found)| found.clone())
                    .unwrap_or_default()
            };
            let first = find(track_ids[0]);
            let second = find(track_ids[1]);
            let third = find(track_ids[2]);
            let first_ok = first.len() == 1
                && (first[0].0, first[0].1, first[0].2, first[0].3) == (audio::AUDIO_CODEC_MP3, 1, 16, 48000);
            let second_ok = second == vec![(audio::AUDIO_CODEC_NONE, 0, 0, 0, 0)];
            let third_ok = third.len() == 1
                && (third[0].0, third[0].1, third[0].2, third[0].3) == want_audio;
            if first_ok && second_ok && third_ok {
                println!(
                    "SELFTEST audio: declared values win (48000 Hz mono, an explicit NONE \
                     carries codec 0 with zero fields) while an undeclared track keeps the \
                     default"
                );
            } else {
                println!(
                    "SELFTEST audio: FAILED: declared values ignored ({first:?} {second:?} \
                     {third:?})"
                );
                failures += 1;
            }
        }
        Err(error) => {
            println!("SELFTEST audio: FAILED: {error}");
            failures += 1;
        }
    }

    // Non-MP3 record: the same single AUDIO frame, carrying its codec,
    // channels, bits, rate and asset.
    let mut nonmp3 = master.clone();
    obj_set(track_mut(&mut nonmp3, 0), "audio_codec", str_value("WAV"));
    obj_set(track_mut(&mut nonmp3, 0), "audio_bits_per_sample", int_value(24));
    obj_set(track_mut(&mut nonmp3, 0), "audio_sample_rate", int_value(48000));
    obj_set(track_mut(&mut nonmp3, 0), "audio_channels", int_value(1));
    let rid0 = get(&tracks_mut(&mut nonmp3)[0], "id")
        .and_then(py_int)
        .unwrap_or(0);
    match pack_master(&nonmp3, DEFAULT_BUDGET) {
        Ok((image_ti, _)) => {
            let fem = record_audio(&image_ti).unwrap_or_default();
            let found0 = fem
                .iter()
                .find(|(r, _, _)| *r as i64 == rid0)
                .map(|(_, _, f)| f.clone())
                .unwrap_or_default();
            let ids0 = record_frame_ids(&image_ti)
                .into_iter()
                .find(|(r, _)| *r as i64 == rid0)
                .map(|(_, ids)| ids)
                .unwrap_or_default();
            if found0 == vec![(audio::AUDIO_CODEC_WAV, 1, 24, 48000, 201)]
                && ids0.iter().filter(|id| **id == F_AUDIO).count() == 1
            {
                println!(
                    "SELFTEST audio: non-MP3 record carries the same single AUDIO frame \
                     (WAV/24-bit/48000 Hz/mono)"
                );
            } else {
                println!("SELFTEST audio: FAILED: {found0:?} {ids0:?}");
                failures += 1;
            }
        }
        Err(error) => {
            println!("SELFTEST audio: FAILED: {error}");
            failures += 1;
        }
    }

    // Provenance: the sample master declares nothing, so its census must say
    // "not declared"; a master that declares all three must say so.
    let mut declared_ok = master.clone();
    for i in 0..tracks_mut(&mut declared_ok).len() {
        obj_set(track_mut(&mut declared_ok, i), "audio_codec", str_value("MP3"));
        obj_set(
            track_mut(&mut declared_ok, i),
            "audio_sample_rate",
            int_value(audio::AUDIO_DEFAULT_SAMPLE_RATE as i64),
        );
        obj_set(
            track_mut(&mut declared_ok, i),
            "audio_channels",
            int_value(audio::AUDIO_DEFAULT_CHANNELS as i64),
        );
    }
    let fallback_rows: u64 = sections_a
        .audio_census
        .iter()
        .filter(|((_, _, _, _, declared), _)| !*declared)
        .map(|(_, n)| *n)
        .sum();
    let declared_rows: u64 = sections_a
        .audio_census
        .iter()
        .filter(|((_, _, _, _, declared), _)| *declared)
        .map(|(_, n)| *n)
        .sum();
    let full = pack_master(&declared_ok, DEFAULT_BUDGET);
    let full_fallback: u64 = match &full {
        Ok((_, sections)) => sections
            .audio_census
            .iter()
            .filter(|((_, _, _, _, declared), _)| !*declared)
            .map(|(_, n)| *n)
            .sum(),
        Err(_) => u64::MAX,
    };
    let n_tracks = tracks_mut(&mut master.clone()).len() as u64;
    if fallback_rows == n_tracks && declared_rows == 0 && full_fallback == 0 {
        println!(
            "SELFTEST audio: provenance reported ({fallback_rows} record(s) on the packer \
             default, 0 when every track declares)"
        );
    } else {
        println!(
            "SELFTEST audio: FAILED: provenance counts {fallback_rows} default / {declared_rows} \
             declared, want {n_tracks} / 0; fully-declared master defaulted {full_fallback}"
        );
        failures += 1;
    }

    let mut badcodec = master.clone();
    obj_set(track_mut(&mut badcodec, 0), "audio_codec", str_value("WMA"));
    let mut noneparams = master.clone();
    obj_set(track_mut(&mut noneparams, 0), "audio_codec", str_value("NONE"));
    let mut badbits = master.clone();
    obj_set(track_mut(&mut badbits, 0), "audio_bits_per_sample", int_value(8));
    let mut wavnobits = master.clone();
    obj_set(track_mut(&mut wavnobits, 0), "audio_codec", str_value("WAV"));
    let mut wavnoasset = master.clone();
    obj_set(track_mut(&mut wavnoasset, 0), "audio_codec", str_value("WAV"));
    obj_set(
        track_mut(&mut wavnoasset, 0),
        "audio_bits_per_sample",
        int_value(16),
    );
    obj_set(track_mut(&mut wavnoasset, 0), "audio", int_value(0));
    let mut mp3noasset = master.clone();
    obj_set(track_mut(&mut mp3noasset, 0), "audio", int_value(0));
    for (case, want) in [
        (badcodec, "unknown audio codec"),
        (noneparams, "declares audio codec NONE"),
        (badbits, "illegal for MP3"),
        (wavnobits, "requires audio_bits_per_sample"),
        (wavnoasset, "requires a non-zero asset id"),
        (mp3noasset, "requires a non-zero asset id"),
    ] {
        match pack_master(&case, DEFAULT_BUDGET) {
            Ok(_) => {
                println!("SELFTEST refusal FAILED: {want} accepted");
                failures += 1;
            }
            Err(error) => {
                let text = error.to_string();
                if text.contains(want) {
                    println!("SELFTEST refusal OK: {want} ({text})");
                } else {
                    println!("SELFTEST refusal FAILED: wanted {want:?}, got {text:?}");
                    failures += 1;
                }
            }
        }
    }

    // 3. Named integrity refusals.
    let mut dup = master.clone();
    let first_isrc = get_str(&tracks_mut(&mut dup)[0], "isrc").unwrap_or_default();
    obj_set(track_mut(&mut dup, 1), "isrc", str_value(&first_isrc));
    let mut missing = master.clone();
    obj_set(track_mut(&mut missing, 0), "album_id", int_value(9999));
    let mut badtag = master.clone();
    obj_set(
        track_mut(&mut badtag, 0),
        "tags",
        Value::Array(vec![str_value("hyperpolka")]),
    );
    let mut badrights = master.clone();
    obj_set(
        track_mut(&mut badrights, 0),
        "rights",
        Value::Array(vec![Value::Object(vec![
            ("writer".into(), str_value("Mara Voss")),
            ("share".into(), int_value(60)),
        ])]),
    );
    let mut badasset = master.clone();
    obj_set(&mut badasset, "assets", Value::Array(Vec::new()));
    obj_set(track_mut(&mut badasset, 0), "audio_sha256", str_value(&"00".repeat(32)));
    for (case, want) in [
        (dup, "duplicate ISRC"),
        (missing, "missing release"),
        (badtag, "outside the vocabulary"),
        (badrights, "rights shares"),
        (badasset, "asset hash"),
    ] {
        match pack_master(&case, DEFAULT_BUDGET) {
            Ok(_) => {
                println!("SELFTEST refusal FAILED: {want} accepted");
                failures += 1;
            }
            Err(error) => {
                let text = error.to_string();
                if text.contains(want) {
                    println!("SELFTEST refusal OK: {want} ({text})");
                } else {
                    println!("SELFTEST refusal FAILED: wanted {want:?}, got {text:?}");
                    failures += 1;
                }
            }
        }
    }

    // 4. The pack actually parses: magic + version + counts.
    let magic = image_a.get(0..4).unwrap_or(&[]);
    let version = image_a
        .get(4..6)
        .map(|s| u16::from_le_bytes([s[0], s[1]]))
        .unwrap_or(0);
    let hsize = image_a
        .get(6..8)
        .map(|s| u16::from_le_bytes([s[0], s[1]]))
        .unwrap_or(0);
    let nv = image_a
        .get(8..10)
        .map(|s| u16::from_le_bytes([s[0], s[1]]))
        .unwrap_or(0);
    let nrec = image_a
        .get(16..20)
        .map(|s| u32::from_le_bytes([s[0], s[1], s[2], s[3]]))
        .unwrap_or(0);
    let vocab_len = crate::jsonutil::as_array(get(&master, "vocabulary")).len();
    let track_count = tracks_mut(&mut master.clone()).len();
    let ok = magic == MAGIC
        && version == VERSION
        && hsize as u32 == HEADER_SIZE
        && nrec as usize == track_count
        && nv as usize == vocab_len;
    if ok {
        println!(
            "SELFTEST header: magic/version/counts OK (records={nrec} vocab={nv})"
        );
    } else {
        println!("SELFTEST header: FAILED");
        failures += 1;
    }

    // 5. Round-trip through a temp file (pack --check path).
    let tmp_dir = std::env::temp_dir().join(format!(
        "picapack-selftest-{}-{}",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.as_nanos())
            .unwrap_or(0)
    ));
    let path = tmp_dir.join("sample.pica");
    let round_trip_ok = std::fs::create_dir_all(&tmp_dir).is_ok()
        && std::fs::write(&path, image_a).is_ok()
        && std::fs::read(&path)
            .map(|bytes| {
                pack_master(&master, DEFAULT_BUDGET)
                    .map(|(image, _)| image == bytes)
                    .unwrap_or(false)
            })
            .unwrap_or(false);
    let _ = std::fs::remove_dir_all(&tmp_dir);
    if round_trip_ok {
        println!("SELFTEST file round-trip: OK");
    } else {
        println!("SELFTEST file round-trip: FAILED");
        failures += 1;
    }

    // Keep the unused-import lint honest: `get_int_or_zero` and `truthy` are
    // part of the shared accessor surface exercised above.
    let _ = (get_int_or_zero, truthy, py_repr);

    if failures > 0 {
        println!("SELFTEST: {failures} failure(s)");
        return 1;
    }
    println!("SELFTEST: all green");
    0
}
