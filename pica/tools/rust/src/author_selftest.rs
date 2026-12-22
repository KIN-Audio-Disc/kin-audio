//! `picauthor --selftest`: the whole JSONL authoring path, offline.
//!
//! Covers seed idempotency, the JSONL round-trip, every named pre-pack
//! refusal, the pack gate, pack parity against the committed goldens,
//! manifest byte parity, the full catalog pipeline (`seed-all` -> `prune` ->
//! `attach` -> `export` reproduces `fixtures/catalog.seed.jsonl`), the audio
//! descriptor derivation, the art refusals and one passing run of every
//! subcommand. Returns the number of failures.

use std::collections::BTreeMap;
use std::path::{Path, PathBuf};

use json::Value;

use crate::art::{self, ReleaseView};
use crate::audiofetch;
use crate::author::{self, FIXTURE_AUDIO_CHANNELS, FIXTURE_AUDIO_SAMPLE_RATE};
use crate::commands;
use crate::manifest;
use crate::pack::{self, DEFAULT_BUDGET};
use crate::rows::{self, Master};

const SEED_PACK_SHA: &str = "a3b960ea810391a3520a70cfe535839f783cab0448122f60eb827ded7f62d70b";
const SEED_PACK_SIZE: usize = 676_908;
const SYNTH: &str = r#"{
  "id": 424242,
  "title": "Synth Test",
  "artists": [{"name": "Test Band"}],
  "year": 2024,
  "released": "2024-03-01",
  "labels": [{"name": "Test Label"}],
  "identifiers": [{"type": "Barcode", "value": "0 12345-67890-5"}],
  "genres": ["Rock"],
  "styles": ["Test Pop"],
  "images": [{"type": "primary", "uri": "https://example.invalid/cover.jpg"}],
  "tracklist": [
    {"position": "A1", "title": "One", "duration": "3:20",
     "identifiers": [{"type": "ISRC", "value": "USAAA2600001"}],
     "extraartists": [
       {"name": "Ann", "role": "Written-By"},
       {"name": "Bob", "role": "Words By"},
       {"name": "Cyd", "role": "Lyrics By"},
       {"name": "Dan", "role": "Producer"}
     ]},
    {"position": "", "type_": "heading", "title": "Bonus Section", "duration": ""},
    {"position": "Data", "title": "CD-ROM Film", "duration": ""},
    {"position": "B1", "title": "Two", "duration": "4:00",
     "identifiers": [{"type": "ISRC", "value": "USAAA2600002"}],
     "artists": [{"name": "Test Band"}, {"name": "Guest Star"}],
     "extraartists": [{"name": "Eve", "role": "Vocals [Featured]"}]}
  ]
}"#;

fn sha256_hex(bytes: &[u8]) -> String {
    let digest = sha256::digest(bytes);
    digest.iter().map(|b| format!("{b:02x}")).collect()
}

fn tmp_dir(tag: &str) -> PathBuf {
    let dir = std::env::temp_dir().join(format!(
        "picauthor-selftest-{}-{}-{}",
        tag,
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.as_nanos())
            .unwrap_or(0)
    ));
    std::fs::create_dir_all(&dir).expect("create temp dir");
    dir
}

fn check(failures: &mut u32, cond: bool, ok: impl AsRef<str>, fail: impl AsRef<str>) {
    if cond {
        println!("SELFTEST {}", ok.as_ref());
    } else {
        println!("SELFTEST FAILED: {}", fail.as_ref());
        *failures += 1;
    }
}

fn find_row<'a>(master: &'a Master, table: &str, id: i64) -> Option<&'a Value> {
    master.find(table, |r| rows::row_int(r, "id") == Some(id))
}

fn mutate_set(master: &mut Master, table: &str, id: i64, key: &str, value: Value) {
    if let Some(index) = master.find_index(table, |r| rows::row_int(r, "id") == Some(id)) {
        rows::set(&mut master.rows_mut(table)[index], key, value);
    }
}

pub fn selftest() -> i32 {
    let mut failures = 0u32;
    let root = author::pica_root();
    let fixtures = root.join("fixtures");
    let tmp = tmp_dir("run");
    let default_fixture = author::default_fixture();
    let seed_dir = author::seed_dir();

    // 1. seed twice from the fixture: idempotent, deterministic ids.
    let mut master = Master::new();
    let rid = match author::seed_fixture(&mut master, &default_fixture, None) {
        Ok(id) => id,
        Err(error) => {
            println!("SELFTEST FAILED: seed: {error}");
            return 1;
        }
    };
    let c1 = master.counts();
    let _ = author::seed_fixture(&mut master, &default_fixture, None);
    let c2 = master.counts();
    check(
        &mut failures,
        c1 == c2,
        format!("seed: idempotent, second run adds no rows (counts={c1:?})"),
        format!("seed: second run changed row counts {c1:?} -> {c2:?}"),
    );
    let ntracks = master.count("release_track");
    check(
        &mut failures,
        ntracks == 5 && rid == 1,
        "seed: Kind of Blue fixture yields 5 tracks",
        format!("seed: expected 5 tracks, got {ntracks} (release id {rid})"),
    );
    // The committed single-release review surface is exactly this seed.
    let committed_seed = std::fs::read_to_string(fixtures.join("master.seed.jsonl"))
        .unwrap_or_default();
    check(
        &mut failures,
        master.to_jsonl() == committed_seed,
        format!(
            "seed: export reproduces fixtures/master.seed.jsonl ({} rows, {} bytes)",
            master.total_rows(),
            committed_seed.len()
        ),
        "seed: export differs from fixtures/master.seed.jsonl",
    );

    // 2. JSONL round-trip: export, reload into a fresh master, re-export.
    let jl1 = tmp.join("master.seed.jsonl");
    let _ = master.write_jsonl(&jl1);
    let bytes1 = std::fs::read(&jl1).unwrap_or_default();
    let reloaded = Master::load(&jl1).unwrap_or_else(|_| Master::new());
    let jl2 = tmp.join("master.reseed.jsonl");
    let _ = reloaded.write_jsonl(&jl2);
    let bytes2 = std::fs::read(&jl2).unwrap_or_default();
    check(
        &mut failures,
        !bytes1.is_empty() && bytes1 == bytes2,
        format!(
            "round-trip: re-export byte-identical ({} rows, {} bytes)",
            master.total_rows(),
            bytes1.len()
        ),
        format!(
            "round-trip: re-export differs ({} vs {} bytes)",
            bytes1.len(),
            bytes2.len()
        ),
    );

    // 3. Every named refusal, each on a mutated seeded copy.
    let base = reloaded.clone();
    let mut mutants: Vec<(&str, Master)> = Vec::new();
    {
        let mut m = base.clone();
        mutate_set(&mut m, "recording", 1, "isrc", rows::str_value("USAAA2600001"));
        mutate_set(&mut m, "recording", 2, "isrc", rows::str_value("usaaa2600001"));
        mutants.push(("duplicate ISRC", m));
    }
    {
        let mut m = base.clone();
        m.insert(
            "release_track",
            rows::object(vec![
                ("id", rows::int(999)),
                ("release_id", rows::int(9999)),
                ("recording_id", rows::int(1)),
                ("track_no", rows::int(99)),
            ]),
        );
        mutants.push(("missing release", m));
    }
    {
        let mut m = base.clone();
        m.insert(
            "release_track",
            rows::object(vec![
                ("id", rows::int(998)),
                ("release_id", rows::int(1)),
                ("recording_id", rows::int(9999)),
                ("track_no", rows::int(98)),
            ]),
        );
        mutants.push(("missing recording", m));
    }
    {
        let mut m = base.clone();
        m.insert(
            "recording_tag",
            rows::object(vec![
                ("recording_id", rows::int(1)),
                ("tag", rows::str_value("hyperpolka")),
            ]),
        );
        mutants.push(("outside the vocabulary", m));
    }
    {
        let mut m = base.clone();
        let work_id = m
            .rows("work_right")
            .first()
            .and_then(|r| rows::row_int(r, "work_id"))
            .unwrap_or(1);
        m.insert(
            "work_right",
            rows::object(vec![
                ("work_id", rows::int(work_id)),
                ("writer", rows::str_value("Zzzz Surprise")),
                ("share", rows::int(10)),
            ]),
        );
        mutants.push(("rights shares", m));
    }
    {
        let mut m = base.clone();
        mutate_set(&mut m, "recording", 1, "audio_sha256", rows::str_value(&"ff".repeat(32)));
        mutants.push(("asset hash", m));
    }
    {
        let mut m = base.clone();
        mutate_set(&mut m, "recording", 1, "audio_codec", rows::str_value("AAC"));
        mutants.push(("audio codec", m));
    }
    {
        let mut m = base.clone();
        mutate_set(&mut m, "recording", 1, "audio_sample_rate", rows::int(0));
        mutants.push(("audio sample rate", m));
    }
    {
        let mut m = base.clone();
        mutate_set(&mut m, "recording", 1, "audio_channels", rows::int(3));
        mutants.push(("audio channels", m));
    }
    {
        let mut m = base.clone();
        mutate_set(&mut m, "recording", 1, "audio_codec", rows::str_value("NONE"));
        mutants.push(("declares audio codec NONE", m));
    }
    {
        let mut m = base.clone();
        m.insert(
            "recording_featuring",
            rows::object(vec![
                ("recording_id", rows::int(9999)),
                ("pos", rows::int(0)),
                ("artist_id", rows::int(1)),
            ]),
        );
        mutants.push(("featuring points at missing recording", m));
    }
    {
        let mut m = base.clone();
        m.insert(
            "release_cover",
            rows::object(vec![
                ("release_id", rows::int(9999)),
                ("cover_sha256", rows::str_value(&"ab".repeat(32))),
            ]),
        );
        mutants.push(("cover points at missing release", m));
    }
    {
        let mut m = base.clone();
        m.insert_or_replace(
            "release_cover",
            rows::object(vec![
                ("release_id", rows::int(1)),
                ("cover_sha256", rows::str_value(&"cd".repeat(32))),
            ]),
        );
        mutants.push(("cover asset hash", m));
    }
    for (want, mutant) in &mutants {
        let errors = author::check(mutant);
        let hit: Vec<&String> = errors.iter().filter(|e| e.contains(want)).collect();
        check(
            &mut failures,
            !hit.is_empty(),
            format!(
                "refusal OK: {want} ({})",
                hit.first().map(|s| s.as_str()).unwrap_or("no error?!")
            ),
            format!("refusal FAILED: wanted {want:?}, got {errors:?}"),
        );
    }

    // 4. The pack gate runs BEFORE packing: a violating master is refused.
    let mut violating = base.clone();
    mutate_set(&mut violating, "recording", 1, "isrc", rows::str_value("USSM15900102"));
    let gate_refused = matches!(
        commands::check_and_pack(&violating, DEFAULT_BUDGET),
        Err(ref errors) if errors.iter().any(|e| e.contains("duplicate ISRC"))
    );
    check(
        &mut failures,
        gate_refused,
        "pack gate OK: violating master refused before packing",
        "pack gate FAILED: violating master packed",
    );

    // 5. Seeded master and its JSONL export pack to identical bytes.
    let packed_mem = commands::check_and_pack(&master, DEFAULT_BUDGET);
    let packed_file = commands::check_and_pack(&reloaded, DEFAULT_BUDGET);
    match (packed_mem, packed_file) {
        (Ok(Ok((img_a, _))), Ok(Ok((img_b, _)))) if img_a == img_b && img_a.len() > 4 && &img_a[0..4] == b"PICA" => {
            check(
                &mut failures,
                true,
                format!(
                    "pack: identical pack from the seeded master and its JSONL export ({} bytes)",
                    img_a.len()
                ),
                "",
            );
        }
        _ => check(
            &mut failures,
            false,
            "",
            "pack: seeded master and its JSONL export differ",
        ),
    }

    // 5a. The committed catalog golden: pack catalog.seed.jsonl == catalog.seed.pack.
    let catalog_path = fixtures.join("catalog.seed.jsonl");
    let catalog_master = match Master::load(&catalog_path) {
        Ok(m) => m,
        Err(error) => {
            println!("SELFTEST FAILED: load catalog.seed.jsonl: {error}");
            return 1;
        }
    };
    let committed_pack = std::fs::read(fixtures.join("catalog.seed.pack")).unwrap_or_default();
    match commands::check_and_pack(&catalog_master, DEFAULT_BUDGET) {
        Ok(Ok((image, _))) => {
            let sha = sha256_hex(&image);
            check(
                &mut failures,
                image.len() == SEED_PACK_SIZE && sha == SEED_PACK_SHA && image == committed_pack,
                format!(
                    "pack: catalog.seed.jsonl reproduces fixtures/catalog.seed.pack byte-identically ({} B, sha256 {})",
                    image.len(),
                    sha
                ),
                format!(
                    "pack FAILED: catalog.seed.jsonl packed to {} B sha256 {sha}, want {SEED_PACK_SIZE} B {SEED_PACK_SHA}",
                    image.len()
                ),
            );
        }
        _ => check(
            &mut failures,
            false,
            "",
            "pack FAILED: catalog.seed.jsonl refused by the gate",
        ),
    }

    // 5b. Manifest byte parity: the committed manifest regenerates exactly.
    let provenance = manifest::load_provenance(&manifest::provenance_path())
        .unwrap_or_else(|_| Value::Object(vec![]));
    let out_manifest = tmp.join("assets.json");
    let out_art = tmp.join("art");
    match manifest::generate(
        &catalog_master,
        &provenance,
        &out_manifest,
        &out_art,
        true,
        &[],
    ) {
        Ok(outcome) => {
            let got = std::fs::read(&out_manifest).unwrap_or_default();
            let want = std::fs::read(fixtures.join("catalog.assets.json")).unwrap_or_default();
            let mut art_ok = true;
            let committed_art = fixtures.join("art");
            let mut want_names: Vec<String> = std::fs::read_dir(&committed_art)
                .map(|rd| {
                    rd.flatten()
                        .map(|e| e.file_name().to_string_lossy().into_owned())
                        .filter(|n| n.ends_with(".rgb444"))
                        .collect()
                })
                .unwrap_or_default();
            want_names.sort();
            let mut got_names: Vec<String> = std::fs::read_dir(&out_art)
                .map(|rd| {
                    rd.flatten()
                        .map(|e| e.file_name().to_string_lossy().into_owned())
                        .collect()
                })
                .unwrap_or_default();
            got_names.sort();
            if want_names != got_names {
                art_ok = false;
            }
            for name in &want_names {
                if std::fs::read(committed_art.join(name)).ok()
                    != std::fs::read(out_art.join(name)).ok()
                {
                    art_ok = false;
                }
            }
            check(
                &mut failures,
                got == want && !want.is_empty() && art_ok,
                format!(
                    "manifest: reproduces fixtures/catalog.assets.json byte-identically ({} assets, {} art artefacts, {} bytes)",
                    outcome.assets,
                    outcome.art_entries,
                    want.len()
                ),
                format!(
                    "manifest FAILED: regenerated {} B vs committed {} B (art_ok={art_ok})",
                    got.len(),
                    want.len()
                ),
            );
        }
        Err(error) => check(
            &mut failures,
            false,
            "",
            format!("manifest FAILED: {error}"),
        ),
    }

    // 6. Full catalog: seed-all, descriptor derivation, idempotent reseed.
    let mut full = Master::new();
    let seeded = author::seed_catalog_dir(&mut full, &seed_dir);
    let seeded_ok = match &seeded {
        Ok(list) => list.len() == 20,
        Err(_) => false,
    };
    check(
        &mut failures,
        seeded_ok && full.count("recording") == 213 && full.count("release") == 20,
        format!(
            "seed-all: 20 releases, 213 recordings ({} work rows, {} track rows)",
            full.count("work"),
            full.count("release_track")
        ),
        format!(
            "seed-all FAILED: seeded {:?}, {} recordings, {} releases",
            seeded.as_ref().map(|s| s.len()),
            full.count("recording"),
            full.count("release")
        ),
    );
    let mut undeclared = 0usize;
    let mut bad_values = 0usize;
    let mut mono = 0usize;
    for rec in full.rows("recording") {
        let codec = rows::row_str(rec, "audio_codec");
        let rate = rows::row_int(rec, "audio_sample_rate");
        let channels = rows::row_int(rec, "audio_channels");
        if codec.is_none() || rate.is_none() || channels.is_none() {
            undeclared += 1;
            continue;
        }
        if codec.as_deref() != Some("MP3") || rate != Some(FIXTURE_AUDIO_SAMPLE_RATE) {
            bad_values += 1;
        }
        if channels == Some(1) {
            mono += 1;
        }
    }
    let stereo = full.count("recording") - mono;
    check(
        &mut failures,
        undeclared == 0 && bad_values == 0 && mono == 28 && stereo == 185,
        format!(
            "audio: every recording declares MP3/{} Hz ({} rows), channels from the fixture: {} mono / {} stereo",
            FIXTURE_AUDIO_SAMPLE_RATE,
            full.count("recording"),
            mono,
            stereo
        ),
        format!(
            "audio FAILED: {undeclared} undeclared, {bad_values} wrong values, {mono} mono / {stereo} stereo"
        ),
    );
    // Per-release channels match the recorded fixtures.
    let mut channels_match = true;
    for rel in full.rows("release") {
        let Some(discogs_id) = rows::row_int(rel, "discogs_release_id") else {
            continue;
        };
        let Some(fixture) = audiofetch::fixture_for(discogs_id) else {
            continue;
        };
        let want = author::fixture_audio_channels(&fixture).unwrap_or(0);
        let rel_id = rows::row_int(rel, "id").unwrap_or(0);
        for rt in full.rows("release_track") {
            if rows::row_int(rt, "release_id") != Some(rel_id) {
                continue;
            }
            let rec_id = rows::row_int(rt, "recording_id").unwrap_or(0);
            let got = find_row(&full, "recording", rec_id)
                .and_then(|r| rows::row_int(r, "audio_channels"))
                .unwrap_or(0);
            if got != want {
                channels_match = false;
            }
        }
    }
    check(
        &mut failures,
        channels_match,
        "audio: every recording's channels match its fixture's formats[].descriptions",
        "audio FAILED: a recording's channels disagree with its fixture",
    );
    let full_export_1 = full.to_jsonl();
    let _ = author::seed_catalog_dir(&mut full, &seed_dir);
    let full_export_2 = full.to_jsonl();
    check(
        &mut failures,
        full_export_1 == full_export_2,
        format!(
            "seed-all: reseed byte-identical ({} bytes)",
            full_export_1.len()
        ),
        format!(
            "seed-all: reseed drift ({} vs {} bytes)",
            full_export_1.len(),
            full_export_2.len()
        ),
    );
    let mut fresh = Master::new();
    let _ = author::seed_catalog_dir(&mut fresh, &seed_dir);
    check(
        &mut failures,
        fresh.to_jsonl() == full_export_1,
        "seed-all: fresh master byte-identical to the reseeded one",
        "seed-all: fresh master drift",
    );

    // 7. The committed catalog pipeline: seed-all -> prune -> attach -> export.
    let keep = match audiofetch::selection_ids(&audiofetch::selection_path()) {
        Ok(ids) => ids,
        Err(_) => Vec::new(),
    };
    let mut pipeline = fresh.clone();
    let _ = audiofetch::prune_steps(&mut pipeline, &keep, false);
    let attached = audiofetch::attach_recorded(&mut pipeline, &provenance, &manifest::mp3_dir());
    let committed_catalog = std::fs::read(&catalog_path).unwrap_or_default();
    let pipeline_bytes = pipeline.to_jsonl();
    check(
        &mut failures,
        attached.is_ok()
            && pipeline_bytes.as_bytes() == committed_catalog.as_slice()
            && !committed_catalog.is_empty(),
        format!(
            "pipeline: seed-all -> prune -> attach -> export reproduces fixtures/catalog.seed.jsonl ({} bytes)",
            committed_catalog.len()
        ),
        format!(
            "pipeline FAILED: export is {} B vs committed {} B (attached={:?})",
            pipeline_bytes.len(),
            committed_catalog.len(),
            attached
        ),
    );

    // 8. The audio descriptor is DATA in the master on every recording row.
    let reexported: Vec<&Value> = catalog_master.rows("recording").iter().collect();
    let missing: Vec<i64> = reexported
        .iter()
        .filter(|r| {
            rows::row_str(r, "audio_codec").is_none()
                || rows::row_int(r, "audio_sample_rate").is_none()
                || rows::row_int(r, "audio_channels").is_none()
        })
        .map(|r| rows::row_int(r, "id").unwrap_or(0))
        .collect();
    let descriptor_ok = !reexported.is_empty()
        && missing.is_empty()
        && reexported.iter().all(|r| {
            rows::row_str(r, "audio_codec").as_deref() == Some("MP3")
                && rows::row_int(r, "audio_sample_rate") == Some(FIXTURE_AUDIO_SAMPLE_RATE)
        });
    check(
        &mut failures,
        descriptor_ok,
        format!(
            "audio: the committed JSONL declares the descriptor on all {} recording row(s)",
            reexported.len()
        ),
        format!("audio FAILED: recording rows lack the fields ({missing:?})"),
    );

    // 9. Channels come from the fixture: Mono -> 1, unstated -> 2, both refused.
    let mono_fixture = seed_dir.join("seed-blue-train.json");
    let got_mono = std::fs::read_to_string(&mono_fixture)
        .ok()
        .and_then(|text| json::parse(text.as_bytes()).ok())
        .and_then(|data| author::fixture_audio_channels(&data).ok())
        .unwrap_or(0);
    let unstated = json::parse(br#"{"formats": [{"name": "CD", "descriptions": ["Album"]}]}"#)
        .ok()
        .and_then(|data| author::fixture_audio_channels(&data).ok())
        .unwrap_or(0);
    let both_refused = json::parse(br#"{"id": 1, "formats": [{"descriptions": ["Mono", "Stereo"]}]}"#)
        .ok()
        .map(|data| author::fixture_audio_channels(&data).is_err())
        .unwrap_or(false);
    check(
        &mut failures,
        got_mono == 1 && unstated == FIXTURE_AUDIO_CHANNELS && both_refused,
        format!(
            "audio: channels come from the fixture (Mono -> 1, unstated -> {FIXTURE_AUDIO_CHANNELS}, Mono+Stereo refused)"
        ),
        format!(
            "audio FAILED: Mono -> {got_mono}, unstated -> {unstated}, both-refused={both_refused}"
        ),
    );

    // 10. Synthetic release: writer split, featuring, cover, UPC, skipped rows.
    let synth = json::parse(SYNTH.as_bytes()).unwrap_or(Value::Null);
    let mut synth_master = Master::new();
    let synth_rid = author::seed_release(&mut synth_master, &synth, Some("dummy"));
    check(
        &mut failures,
        synth_rid == Ok(1),
        "map: synthetic release seeded",
        format!("map FAILED: synthetic seed returned {synth_rid:?}"),
    );
    let upc = synth_master
        .rows("release")
        .first()
        .map(|r| rows::row_str(r, "upc").unwrap_or_default())
        .unwrap_or_default();
    check(
        &mut failures,
        upc == "012345678905",
        format!("map: Barcode digits become the UPC ({upc})"),
        format!("map: UPC wrong: {upc:?}"),
    );
    let mut shares: Vec<(String, i64)> = synth_master
        .rows("work_right")
        .iter()
        .map(|r| {
            (
                rows::row_str(r, "writer").unwrap_or_default(),
                rows::row_int(r, "share").unwrap_or(0),
            )
        })
        .collect();
    shares.sort();
    let want_shares = vec![
        ("Ann".to_string(), 34),
        ("Bob".to_string(), 33),
        ("Cyd".to_string(), 33),
    ];
    check(
        &mut failures,
        shares == want_shares,
        "map: three writers split 34/33/33",
        format!("map: writer split wrong: {shares:?}"),
    );
    let mut feats: Vec<(i64, String)> = synth_master
        .rows("recording_featuring")
        .iter()
        .filter_map(|f| {
            let pos = rows::row_int(f, "pos")?;
            let aid = rows::row_int(f, "artist_id")?;
            let name = find_row(&synth_master, "artist", aid)
                .and_then(|r| rows::row_str(r, "name"))
                .unwrap_or_default();
            Some((pos, name))
        })
        .collect();
    feats.sort();
    let feat_names: Vec<String> = feats.into_iter().map(|(_, n)| n).collect();
    check(
        &mut failures,
        feat_names == vec!["Guest Star".to_string(), "Eve".to_string()],
        "map: track artists[1:] + Featured role captured",
        format!("map: featurings wrong: {feat_names:?}"),
    );
    let cover_ok = synth_master
        .rows("release_cover")
        .first()
        .and_then(|c| rows::row_str(c, "cover_sha256"))
        .and_then(|sha| {
            synth_master
                .find("asset", |a| rows::row_str(a, "sha256").as_deref() == Some(sha.as_str()))
                .map(|a| {
                    rows::row_str(a, "path")
                        .map(|p| p.ends_with("dummy.jpg"))
                        .unwrap_or(false)
                        && rows::row_int(a, "bytes").unwrap_or(0) > 0
                })
        })
        .unwrap_or(false);
    check(
        &mut failures,
        cover_ok,
        "map: vendored cover asset linked",
        "map: cover link wrong",
    );
    check(
        &mut failures,
        synth_master.count("release_track") == 2,
        "map: heading + Data session skipped (2 tracks)",
        format!(
            "map: expected 2 tracks, got {}",
            synth_master.count("release_track")
        ),
    );
    let synth_errors = author::check(&synth_master);
    check(
        &mut failures,
        synth_errors.is_empty(),
        "map: synthetic master passes check",
        format!("map: check refused: {synth_errors:?}"),
    );
    match commands::check_and_pack(&synth_master, DEFAULT_BUDGET) {
        Ok(Ok((image, _))) => {
            let entries = pack::art_entries(&image);
            let panel = [0u16, 5, 10, 15];
            let mut undithered = !entries.is_empty();
            for (_, kinds) in &entries {
                for (_, w, h, _, payload) in kinds {
                    let mut off = false;
                    for i in 0..((*w as usize) * (*h as usize)) {
                        let v = u16::from_le_bytes([payload[2 * i], payload[2 * i + 1]]);
                        let r = (v >> 8) & 15;
                        let g = (v >> 4) & 15;
                        let b = v & 15;
                        if !panel.contains(&r) || !panel.contains(&g) || !panel.contains(&b) {
                            off = true;
                            break;
                        }
                    }
                    undithered = undithered && off;
                }
            }
            let got_geoms: Vec<(u16, u16)> = if entries.len() == 1 {
                entries[0]
                    .1
                    .iter()
                    .map(|(k, w, _, _, _)| (*k, *w))
                    .collect()
            } else {
                Vec::new()
            };
            let want_geoms = vec![(0u16, 176u16), (1u16, 52u16)];
            let with_art: Vec<u32> = pack::record_frame_ids(&image)
                .into_iter()
                .filter(|(_, ids)| ids.contains(&0x0009))
                .map(|(rid, _)| rid)
                .collect();
            check(
                &mut failures,
                entries.len() == 1 && got_geoms == want_geoms && undithered && with_art.is_empty(),
                format!(
                    "map: vendored cover -> {} art entry (176x176 + 52x52 RGB444, not panel levels) shared by {} record(s)",
                    entries.len(),
                    synth_master.count("release_track")
                ),
                format!(
                    "map FAILED: art wrong (entries={}, geoms={got_geoms:?}, undithered={undithered}, records with art={with_art:?})",
                    entries.len()
                ),
            );
        }
        _ => check(
            &mut failures,
            false,
            "",
            "map FAILED: synthetic master did not pack",
        ),
    }
    let synth_export_1 = synth_master.to_jsonl();
    let mut synth_again = Master::new();
    let _ = author::seed_release(&mut synth_again, &synth, Some("dummy"));
    let synth_export_2 = synth_again.to_jsonl();
    check(
        &mut failures,
        synth_export_1 == synth_export_2,
        "map: synthetic reseed byte-identical",
        format!(
            "map: synthetic reseed drift ({} vs {} bytes)",
            synth_export_1.len(),
            synth_export_2.len()
        ),
    );

    // 11. Art refusals: ART_MISSING / ART_MALFORMED / ART_SIZE / ART_DIGEST_MISMATCH.
    let no_cover = vec![ReleaseView {
        release_id: 42,
        release: "No Sleeve".to_string(),
        cover_sha256: None,
    }];
    let empty = BTreeMap::new();
    match art::build_pairs(&no_cover, &empty, &[]) {
        Err(refusal)
            if refusal.code == art::ART_MISSING
                && refusal.release_id == Some(42)
                && refusal.describe().contains("No Sleeve")
                && refusal.describe().contains("42") =>
        {
            check(
                &mut failures,
                true,
                format!("refusal OK: ART_MISSING ({})", refusal.describe()),
                "",
            );
        }
        other => check(
            &mut failures,
            false,
            "",
            format!("refusal FAILED: ART_MISSING, got {other:?}"),
        ),
    }
    check(
        &mut failures,
        art::build_pairs(&no_cover, &empty, &[42])
            .map(|p| p.is_empty())
            .unwrap_or(false),
        "refusal OK: allow_missing skips a declared-artless release",
        "refusal FAILED: allow_missing did not skip release 42",
    );
    let mut malformed_ok = true;
    for bad_hash in ["not-hex", &"A".repeat(64), &"0".repeat(63), &"ab".repeat(31)] {
        let rels = vec![ReleaseView {
            release_id: 7,
            release: "Bad Hash".to_string(),
            cover_sha256: Some(rows::str_value(bad_hash)),
        }];
        match art::build_pairs(&rels, &empty, &[]) {
            Err(refusal) if refusal.code == art::ART_MALFORMED && refusal.release_id == Some(7) => {}
            _ => malformed_ok = false,
        }
    }
    check(
        &mut failures,
        malformed_ok,
        "refusal OK: ART_MALFORMED on a non-lowercase-64-hex cover hash",
        "refusal FAILED: malformed cover hash accepted",
    );
    let short_rels = vec![ReleaseView {
        release_id: 3,
        release: "Short".to_string(),
        cover_sha256: Some(rows::str_value(&"ab".repeat(32))),
    }];
    let short_payloads = |_sha: &str| -> Result<Vec<(u16, u32, Vec<u8>)>, String> {
        Ok(vec![
            (0, 176, vec![0u8; 16]),
            (1, 52, vec![0u8; 2 * 52 * 52]),
        ])
    };
    match art::build_pairs_with(&short_rels, &empty, &[], short_payloads) {
        Err(refusal) if refusal.code == art::ART_SIZE && refusal.describe().contains("61952") => {
            check(
                &mut failures,
                true,
                format!("refusal OK: ART_SIZE ({})", refusal.describe()),
                "",
            );
        }
        other => check(
            &mut failures,
            false,
            "",
            format!("refusal FAILED: ART_SIZE, got {other:?}"),
        ),
    }
    let half_payloads = |_sha: &str| -> Result<Vec<(u16, u32, Vec<u8>)>, String> {
        Ok(vec![(0, 176, vec![0u8; 2 * 176 * 176])])
    };
    let half_rels = vec![ReleaseView {
        release_id: 4,
        release: "Half".to_string(),
        cover_sha256: Some(rows::str_value(&"cd".repeat(32))),
    }];
    match art::build_pairs_with(&half_rels, &empty, &[], half_payloads) {
        Err(refusal) if refusal.code == art::ART_MALFORMED => check(
            &mut failures,
            true,
            format!("refusal OK: a missing kind is ART_MALFORMED ({})", refusal.describe()),
            "",
        ),
        other => check(
            &mut failures,
            false,
            "",
            format!("refusal FAILED: missing kind, got {other:?}"),
        ),
    }
    let claimed_rels = vec![ReleaseView {
        release_id: 5,
        release: "Claimed".to_string(),
        cover_sha256: Some(rows::str_value(&"ab".repeat(32))),
    }];
    let good_payloads = |_s: &str| -> Result<Vec<(u16, u32, Vec<u8>)>, String> {
        Ok(vec![
            (0, 176, vec![1u8; 2 * 176 * 176]),
            (1, 52, vec![2u8; 2 * 52 * 52]),
        ])
    };
    let mut declared = BTreeMap::new();
    declared.insert((5i64, 0u16), "0".repeat(64));
    match art::build_pairs_with(&claimed_rels, &declared, &[], good_payloads) {
        Err(refusal)
            if refusal.code == art::ART_DIGEST_MISMATCH
                && refusal.describe().contains("refused rather than copied") =>
        {
            check(
                &mut failures,
                true,
                format!("refusal OK: ART_DIGEST_MISMATCH ({})", refusal.describe()),
                "",
            );
        }
        other => check(
            &mut failures,
            false,
            "",
            format!("refusal FAILED: ART_DIGEST_MISMATCH, got {other:?}"),
        ),
    }
    let good_declared: BTreeMap<(i64, u16), String> = {
        let pairs = art::build_pairs_with(&claimed_rels, &empty, &[], good_payloads);
        let mut map = BTreeMap::new();
        if let Ok(pairs) = pairs {
            for (entry, _) in pairs {
                if let (Some(rid), Some(kind), Some(sha)) = (
                    rows::row_int(&entry, "release_id"),
                    rows::row_int(&entry, "kind_id"),
                    rows::row_str(&entry, "sha256"),
                ) {
                    map.insert((rid, kind as u16), sha);
                }
            }
        }
        map
    };
    check(
        &mut failures,
        art::build_pairs_with(&claimed_rels, &good_declared, &[], good_payloads)
            .map(|p| p.len() == 2)
            .unwrap_or(false),
        "refusal OK: an honest declared digest passes",
        "refusal FAILED: an honest declared digest was refused",
    );
    {
        let dir = tmp.join("publish-bad");
        let _ = std::fs::create_dir_all(&dir);
        let fake_sha = "ee".repeat(32);
        let _ = std::fs::write(dir.join(format!("{fake_sha}.rgb444")), b"junk");
        let pairs = vec![(
            rows::object(vec![
                ("sha256", rows::str_value(&fake_sha)),
                ("release_id", rows::int(6)),
                ("release", rows::str_value("Served")),
                ("bytes", rows::int(4)),
            ]),
            b"good".to_vec(),
        )];
        match art::publish(&pairs, &dir) {
            Err(refusal) if refusal.code == art::ART_DIGEST_MISMATCH => check(
                &mut failures,
                true,
                "refusal OK: publish refuses a file that belies its name (ART_DIGEST_MISMATCH)",
                "",
            ),
            other => check(
                &mut failures,
                false,
                "",
                format!("refusal FAILED: publish existing-file mismatch, got {other:?}"),
            ),
        }
    }

    // 12. One passing run of every subcommand (temp masters, no fixed paths).
    let cli_master = tmp.join("cli.jsonl");
    let rc = commands::cmd_seed(&cli_master, &default_fixture, None);
    check(&mut failures, rc == 0, "cmd OK: seed", "cmd FAILED: seed");
    let cli_export = tmp.join("cli-export.jsonl");
    let rc = commands::cmd_export(&cli_master, &cli_export);
    check(&mut failures, rc == 0, "cmd OK: export", "cmd FAILED: export");
    let cli2 = tmp.join("cli2.jsonl");
    let rc = commands::cmd_import(&cli2, &cli_export);
    check(&mut failures, rc == 0, "cmd OK: import", "cmd FAILED: import");
    let rc = commands::cmd_check(&cli_master);
    check(&mut failures, rc == 0, "cmd OK: check", "cmd FAILED: check");
    let cli_pack = tmp.join("cli.pica");
    let rc = commands::cmd_pack(&cli_master, &cli_pack, DEFAULT_BUDGET);
    check(&mut failures, rc == 0, "cmd OK: pack", "cmd FAILED: pack");
    let cli_sel = tmp.join("selection.json");
    let rc = commands::cmd_select(&catalog_path, 10, Some(&cli_sel));
    check(&mut failures, rc == 0, "cmd OK: select", "cmd FAILED: select");
    let rc = commands::cmd_report(&catalog_path);
    check(&mut failures, rc == 0, "cmd OK: report", "cmd FAILED: report");

    // 13. select on the committed master: ten songs; nine entries equal the
    // committed selection (release 903450 carries the operator-supplied URL
    // override, which a fresh offline select cannot invent).
    let (entries, skipped) = audiofetch::select_entries(&catalog_master, 10);
    let committed_sel = std::fs::read_to_string(audiofetch::selection_path())
        .ok()
        .and_then(|t| json::parse(t.as_bytes()).ok())
        .unwrap_or(Value::Null);
    let committed_entries = crate::jsonutil::as_array(Some(&committed_sel));
    let mut equal = 0usize;
    let mut override_seen = false;
    if entries.len() == committed_entries.len() {
        for (got, want) in entries.iter().zip(committed_entries.iter()) {
            if crate::pyjson::dumps(got, false, None) == crate::pyjson::dumps(want, false, None) {
                equal += 1;
            } else if rows::row_int(got, "release_id") == Some(903450)
                && get_uri(want).as_deref() == Some("https://www.youtube.com/watch?v=TV-lb8tDzHA")
            {
                override_seen = true;
            }
        }
    }
    check(
        &mut failures,
        entries.len() == 10 && skipped.is_empty() && equal == 9 && override_seen,
        "select: 10 songs; 9 entries reproduce fixtures/audio/selection.json (release 903450 is the operator-supplied URL override)",
        format!(
            "select FAILED: {} entries, {} equal, override_seen={override_seen}, skipped={}",
            entries.len(),
            equal,
            skipped.len()
        ),
    );

    // 14. report: the committed master carries audio on all ten recordings.
    let report_text = manifest::report(&catalog_master);
    check(
        &mut failures,
        report_text.starts_with("audio: 10 of 10 recordings carry audio, 56683742 B (54.1 MiB) total"),
        "report: 10 of 10 recordings carry audio, 56683742 B (54.1 MiB)",
        format!("report FAILED: {}", report_text.lines().next().unwrap_or("")),
    );

    let _ = std::fs::remove_dir_all(&tmp);

    if failures > 0 {
        println!("SELFTEST: {failures} failure(s)");
        return 1;
    }
    println!("SELFTEST: all green");
    0
}

fn get_uri(entry: &Value) -> Option<String> {
    rows::row_str(entry, "youtube_uri")
}

#[allow(dead_code)]
fn path_exists(path: &Path) -> bool {
    path.exists()
}
