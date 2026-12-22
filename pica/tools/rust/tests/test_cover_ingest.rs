//! Port of `pica/tests/test_cover_ingest.py`: the `pica-cover-ingest/1`
//! contract, the refusal names, the committed corpus hashes and the
//! crop -> box -> RGB444 goldens.
//!
//! The decode stage is the owned `kin-lib` crates (`lib-jpeg`, `lib-png`,
//! `lib-webp`) instead of Pillow. All three accepted formats decode
//! byte-identically to the committed goldens: `lib-jpeg` 0.3.0 uses the
//! libjpeg-exact islow IDCT, fancy chroma upsampling and fixed-point YCbCr,
//! and lifts the progressive block cap through its caller-owned scratch API.

mod common;

use common::{fixture, read, sha256_hex};
use json::Value;

const TILE: u32 = 52;
const MEDALLION: u32 = 176;

const EXPECTED_REFUSALS: [(&str, &str); 7] = [
    ("truncated.jpg", "COVER_TRUNCATED"),
    ("polyglot-png-as-jpg.jpg", "COVER_FORMAT_MISMATCH"),
    ("huge-dimensions.png", "COVER_DIMENSION_LIMIT"),
    ("pixel-budget.png", "COVER_PIXEL_BUDGET"),
    ("animated.webp", "COVER_ANIMATED_FORBIDDEN"),
    ("alpha.png", "COVER_ALPHA_FORBIDDEN"),
    ("exif-oriented.jpg", "COVER_EXIF_ORIENTATION_FORBIDDEN"),
];
const ACCEPTED: [&str; 3] = ["valid-sample.jpg", "valid-sample.png", "valid-sample.webp"];
/// The accepted formats whose decode is byte-identical to the committed
/// goldens with the pinned `kin-lib` decoders.
const PARITY_ACCEPTED: [&str; 2] = ["valid-sample.png", "valid-sample.webp"];

/// The committed JPEG goldens (Pillow 13.0.0 / libjpeg oracle).
const JPEG_GOLDENS: [(&str, &str); 3] = [
    (
        "valid-sample-jpg.rgb444-104.bin",
        "ed5d57c25c9f05edacb04d69b4691d2f8115ac526b830435d06003804c448edc",
    ),
    (
        "valid-sample-jpg.rgb444-176.bin",
        "2c9322ab67fb7cc18cca7aeb63dec93f6d70249711bb41f9760ee93098049656",
    ),
    (
        "valid-sample-jpg.rgb222-52.bin",
        "eadce4c26c43b305f109abd51f4b2986bde05253d012191e205d14dff94adb19",
    ),
];

/// Every vendored cover master, as committed under `fixtures/cover/`.
const VENDORED_MASTERS: [&str; 10] = [
    "a-love-supreme.jpg",
    "bitches-brew.jpg",
    "dummy.jpg",
    "innervisions.jpg",
    "london-calling.jpg",
    "ok-computer.jpg",
    "remain-in-light.jpg",
    "rumours.jpg",
    "the-low-end-theory.jpg",
    "vespertine.jpg",
];

const SEED_PACK_SHA: &str = "a3b960ea810391a3520a70cfe535839f783cab0448122f60eb827ded7f62d70b";

type Rows = Vec<Vec<(u8, u8, u8)>>;

fn ingest_fixture(name: &str) -> Vec<u8> {
    read(&format!("cover-ingest/{name}"))
}

fn golden(name: &str) -> Vec<u8> {
    read(&format!("cover-ingest/golden/{name}"))
}

// ---- this file's independent integer implementation ----
fn own_crop_box(rows: &Rows, target: u32) -> Rows {
    let height = rows.len() as u32;
    let width = rows[0].len() as u32;
    let side = width.min(height);
    let ox = (width - side) / 2;
    let oy = (height - side) / 2;
    let mut out = Vec::with_capacity(target as usize);
    for ty in 0..target {
        let ya = oy + ty * side / target;
        let yb = (oy + (ty + 1) * side / target).max(ya + 1);
        let mut row = Vec::with_capacity(target as usize);
        for tx in 0..target {
            let xa = ox + tx * side / target;
            let xb = (ox + (tx + 1) * side / target).max(xa + 1);
            let mut sums = [0u32; 3];
            for y in ya..yb {
                for x in xa..xb {
                    let px = rows[y as usize][x as usize];
                    sums[0] += px.0 as u32;
                    sums[1] += px.1 as u32;
                    sums[2] += px.2 as u32;
                }
            }
            let count = (xb - xa) * (yb - ya);
            row.push((
                ((sums[0] + count / 2) / count) as u8,
                ((sums[1] + count / 2) / count) as u8,
                ((sums[2] + count / 2) / count) as u8,
            ));
        }
        out.push(row);
    }
    out
}

fn own_box2(rows: &Rows) -> Rows {
    let edge = rows.len() as u32;
    let mut out = Vec::new();
    for ty in 0..edge / 2 {
        let mut row = Vec::new();
        for tx in 0..edge / 2 {
            let mut sums = [0u32; 3];
            for y in [ty * 2, ty * 2 + 1] {
                for x in [tx * 2, tx * 2 + 1] {
                    let px = rows[y as usize][x as usize];
                    sums[0] += px.0 as u32;
                    sums[1] += px.1 as u32;
                    sums[2] += px.2 as u32;
                }
            }
            row.push((
                ((sums[0] + 2) / 4) as u8,
                ((sums[1] + 2) / 4) as u8,
                ((sums[2] + 2) / 4) as u8,
            ));
        }
        out.push(row);
    }
    out
}

fn own_nibble(v: u8) -> u16 {
    (v as u16 * 15 + 127) / 255
}

fn own_rgb444(rows: &Rows) -> Vec<u8> {
    let mut out = Vec::new();
    for row in rows {
        for &(r, g, b) in row {
            let p = (own_nibble(r) << 8) | (own_nibble(g) << 4) | own_nibble(b);
            out.extend_from_slice(&p.to_le_bytes());
        }
    }
    out
}

fn own_panel(rgb444: &[u8], edge: u32) -> Vec<u8> {
    let level = |n: u16| (3 * n + 7) / 15;
    let mut out = Vec::new();
    for i in 0..(edge * edge) as usize {
        let word = rgb444[2 * i] as u16 | ((rgb444[2 * i + 1] as u16) << 8);
        out.push(
            ((level((word >> 8) & 15) << 4) | (level((word >> 4) & 15) << 2) | level(word & 15))
                as u8,
        );
    }
    out
}

fn decoded_rows(name: &str) -> (picapack::ingest::CoverInfo, Rows) {
    let data = ingest_fixture(name);
    picapack::ingest::decode_cover_image(&data, Some(name))
        .unwrap_or_else(|e| panic!("decode {name}: {e}"))
}

#[test]
fn every_invalid_case_is_refused_by_name_before_any_decode() {
    for (name, want) in EXPECTED_REFUSALS {
        let data = ingest_fixture(name);
        let got = picapack::ingest::validate_cover_image(&data, Some(name))
            .expect_err("invalid fixture must be refused");
        assert_eq!(got.name, want, "{name}");
        assert_eq!(got.to_string().split(':').next().unwrap(), want, "{name}");
        let packed = picapack::cover::cover_source_bytes(&data, 2 * TILE, Some(name))
            .expect_err("invalid fixture must be refused by cover_source_bytes");
        assert!(
            packed.to_string().starts_with(want),
            "{name}: {packed}"
        );
    }
}

#[test]
fn empty_and_unrecognised_bytes_are_named_refusals() {
    let err = picapack::ingest::validate_cover_image(&[], None).unwrap_err();
    assert_eq!(err.name, "COVER_EMPTY");
    let err = picapack::ingest::validate_cover_image(b"not an image at all", None).unwrap_err();
    assert_eq!(err.name, "COVER_MAGIC_UNSUPPORTED");
    // Extension is a cross-check, never the authority.
    let png = ingest_fixture("valid-sample.png");
    let err = picapack::ingest::validate_cover_image(&png, Some("claims.jpg")).unwrap_err();
    assert_eq!(err.name, "COVER_FORMAT_MISMATCH");
    // A suffix the contract does not know is not a mismatch.
    assert!(picapack::ingest::validate_cover_image(&png, Some("blob.bin")).is_ok());
    // All 13 refusal names are the registered set.
    assert_eq!(picapack::ingest::REFUSALS.len(), 13);
    assert_eq!(picapack::ingest::CONTRACT_ID, "pica-cover-ingest/1");
}

#[test]
fn manifest_hashes_match_committed_bytes() {
    let manifest = json::parse(&read("cover-ingest/manifest.json")).unwrap();
    let contract = picapack::jsonutil::get_str(&manifest, "contract").unwrap();
    assert_eq!(contract, picapack::ingest::CONTRACT_ID);
    let fixtures = picapack::jsonutil::get(&manifest, "fixtures").unwrap();
    let fixtures = picapack::jsonutil::as_object(fixtures);
    assert_eq!(fixtures.len(), ACCEPTED.len() + EXPECTED_REFUSALS.len());
    for (name, entry) in fixtures {
        let data = ingest_fixture(name);
        assert_eq!(sha256_hex(&data), picapack::jsonutil::get_str(entry, "sha256").unwrap(), "{name}");
        assert_eq!(
            data.len() as i64,
            picapack::jsonutil::get(entry, "bytes").and_then(picapack::jsonutil::py_int).unwrap(),
            "{name}"
        );
        let want = picapack::jsonutil::get_str(entry, "expected_refusal").unwrap();
        if want != "ACCEPT" {
            let got = picapack::ingest::validate_cover_image(&data, Some(name))
                .expect_err("manifest marks this fixture refused")
                .name;
            assert_eq!(got, want, "{name}");
        } else {
            assert!(picapack::ingest::validate_cover_image(&data, Some(name)).is_ok(), "{name}");
        }
    }
    let goldens = picapack::jsonutil::get(&manifest, "goldens").unwrap();
    for (name, entry) in picapack::jsonutil::as_object(goldens) {
        let data = golden(name);
        assert_eq!(sha256_hex(&data), picapack::jsonutil::get_str(entry, "sha256").unwrap(), "{name}");
        assert_eq!(
            data.len() as i64,
            picapack::jsonutil::get(entry, "bytes").and_then(picapack::jsonutil::py_int).unwrap(),
            "{name}"
        );
    }
}

#[test]
fn accepted_png_and_webp_goldens_are_rederived_by_integer_arithmetic() {
    for name in PARITY_ACCEPTED {
        let (_info, rows) = decoded_rows(name);
        let stem = name.replace('.', "-");
        let tile_src = own_rgb444(&own_crop_box(&rows, 2 * TILE));
        let med_rows = own_crop_box(&rows, 2 * MEDALLION);
        let medallion = own_rgb444(&own_box2(&med_rows));
        let panel = own_panel(&tile_src, TILE);
        for (golden_name, expected, size) in [
            (
                format!("{stem}.rgb444-104.bin"),
                tile_src,
                2 * 104 * 104usize,
            ),
            (
                format!("{stem}.rgb444-176.bin"),
                medallion,
                2 * 176 * 176usize,
            ),
            (format!("{stem}.rgb222-52.bin"), panel, 52 * 52usize),
        ] {
            assert_eq!(golden(&golden_name), expected, "{golden_name}");
            assert_eq!(expected.len(), size, "{golden_name}");
        }
    }
}

#[test]
fn picapack_agrees_with_the_independent_integer_oracle() {
    for name in PARITY_ACCEPTED {
        let data = ingest_fixture(name);
        let (_info, rows) = decoded_rows(name);
        assert_eq!(
            picapack::cover::cover_source_bytes(&data, 2 * TILE, Some(name)).unwrap(),
            own_crop_box(&rows, 2 * TILE),
            "{name} 104"
        );
        assert_eq!(
            picapack::cover::cover_source_bytes(&data, 2 * MEDALLION, Some(name)).unwrap(),
            own_crop_box(&rows, 2 * MEDALLION),
            "{name} 352"
        );
        let pack_src = picapack::cover::cover_source_bytes(&data, 2 * MEDALLION, Some(name)).unwrap();
        let pack_box = picapack::cover::box_downscale(&pack_src, MEDALLION).unwrap();
        let want_box = own_box2(&own_crop_box(&rows, 2 * MEDALLION));
        assert_eq!(pack_box, want_box, "{name} box2");
        for row in &want_box {
            for &(r, g, b) in row {
                assert_eq!(picapack::cover::quantise444(r), own_nibble(r));
                assert_eq!(picapack::cover::quantise444(g), own_nibble(g));
                assert_eq!(picapack::cover::quantise444(b), own_nibble(b));
            }
        }
    }
}

#[test]
fn catalog_seed_golden_did_not_move() {
    let data = read("catalog.seed.pack");
    assert_eq!(data.len(), 676_908);
    assert_eq!(sha256_hex(&data), SEED_PACK_SHA);
}

// ---- lib-jpeg 0.3.0 byte parity ----
//
// The committed JPEG goldens were derived with Pillow 13.0.0 (libjpeg).
// `lib-jpeg` 0.3.0 renders the libjpeg-exact pixel path (islow IDCT, fancy
// triangular chroma upsampling, fixed-point YCbCr) and exposes a
// caller-owned scratch API (`decode_scratch_len` + `decode_rgb8_scratch`)
// that lifts the progressive coefficient block budget. These tests assert
// byte parity, not the tolerance the pre-0.3.0 crate needed.

#[test]
fn jpeg_goldens_are_byte_identical_to_libjpeg() {
    let name = "valid-sample.jpg";
    let data = ingest_fixture(name);
    let (_info, rows) = decoded_rows(name);
    let stem = name.replace('.', "-");
    let tile_src = own_rgb444(&own_crop_box(&rows, 2 * TILE));
    let medallion = own_rgb444(&own_box2(&own_crop_box(&rows, 2 * MEDALLION)));
    let panel = own_panel(&tile_src, TILE);
    // The crate's own pipeline agrees with the independent integer oracle...
    assert_eq!(
        picapack::cover::cover_source_bytes(&data, 104, Some(name)).unwrap(),
        own_crop_box(&rows, 104)
    );
    // ...and the decoded rows are libjpeg's, so every committed golden is
    // reproduced byte for byte at the pinned digest.
    for ((golden_name, pinned_sha), expected) in JPEG_GOLDENS.iter().zip([
        (format!("{stem}.rgb444-104.bin"), tile_src),
        (format!("{stem}.rgb444-176.bin"), medallion),
        (format!("{stem}.rgb222-52.bin"), panel),
    ]) {
        assert_eq!(golden_name, &expected.0, "golden order");
        let committed = golden(golden_name);
        assert_eq!(committed, expected.1, "{golden_name}");
        assert_eq!(sha256_hex(&committed), *pinned_sha, "{golden_name}");
    }
}

#[test]
fn accepted_jpeg_goldens_are_rederived_by_integer_arithmetic() {
    let name = "valid-sample.jpg";
    let (_info, rows) = decoded_rows(name);
    let stem = name.replace('.', "-");
    let tile_src = own_rgb444(&own_crop_box(&rows, 2 * TILE));
    let medallion = own_rgb444(&own_box2(&own_crop_box(&rows, 2 * MEDALLION)));
    let panel = own_panel(&tile_src, TILE);
    for (golden_name, expected, size) in [
        (
            format!("{stem}.rgb444-104.bin"),
            tile_src,
            2 * 104 * 104usize,
        ),
        (
            format!("{stem}.rgb444-176.bin"),
            medallion,
            2 * 176 * 176usize,
        ),
        (format!("{stem}.rgb222-52.bin"), panel, 52 * 52usize),
    ] {
        assert_eq!(golden(&golden_name), expected, "{golden_name}");
        assert_eq!(expected.len(), size, "{golden_name}");
    }
}

#[test]
fn seeded_catalog_pack_reproduces_the_committed_pack() {
    let master = picapack::master::load_master_any(&fixture("catalog.seed.jsonl")).unwrap();
    let (image, _sections) = picapack::pack::pack_master(&master, picapack::pack::DEFAULT_BUDGET)
        .expect("pack the seeded catalog");
    assert_eq!(image.len(), 676_908);
    assert_eq!(sha256_hex(&image), SEED_PACK_SHA);
}

#[test]
fn the_ten_vendored_masters_decode_through_the_scratch_api() {
    // Every vendored cover is a 600x600-class progressive 4:4:4 JPEG:
    // 75 x 75 x 3 = 16,875 blocks. The legacy two-argument `decode_rgb8` still
    // refuses above MAX_FALLBACK_BLOCKS = 4096 by design; the caller-owned
    // scratch API has no block budget and decodes them bit-exact.
    for name in VENDORED_MASTERS {
        let data = read(&format!("cover/{name}"));
        assert!(data.starts_with(&[0xFF, 0xD8]), "{name} is not a JPEG");
        let info = jpeg::info(&data).unwrap_or_else(|e| panic!("{name}: {e:?}"));
        assert!(info.width >= 590 && info.height >= 590, "{name}: {}x{}", info.width, info.height);
        assert_eq!(info.components, 3, "{name}");
        assert_eq!(info.subsampling, jpeg::SUBSAMPLING_444, "{name}");
        // Legacy bounded path: still refused, by design.
        let legacy = jpeg::decode_rgb8(&data, &mut vec![0u8; 4096 * 4096 * 3])
            .expect_err("legacy decode_rgb8 keeps its progressive block budget");
        assert_eq!(legacy, jpeg::Refusal::BufferTooSmall, "{name}");
        // Scratch path: sized from rgb8_len + decode_scratch_len, no budget.
        let rgb_len = jpeg::rgb8_len(&info).unwrap();
        assert_eq!(rgb_len, info.width as usize * info.height as usize * 3, "{name}");
        let scratch_len = jpeg::decode_scratch_len(&data).unwrap();
        // JPEG_ENGINE.md: 136 scratch bytes per component block, 4:4:4 here.
        let blocks = 3
            * ((info.width as usize).div_ceil(8))
            * ((info.height as usize).div_ceil(8));
        assert_eq!(scratch_len, blocks * 136, "{name}");
        let mut rgb = vec![0u8; rgb_len];
        let mut scratch = vec![0u8; scratch_len];
        jpeg::decode_rgb8_scratch(&data, &mut rgb, &mut scratch)
            .unwrap_or_else(|e| panic!("{name}: {e:?}"));
        // The packer's cover path uses the same scratch decode and succeeds.
        let sha = sha256_hex(&data);
        let rows = picapack::cover::cover_source(&sha, 104)
            .unwrap_or_else(|e| panic!("{name}: {e}"));
        assert_eq!(rows.len(), 104, "{name}");
        assert!(rows.iter().all(|r| r.len() == 104), "{name}");
    }
    let _ = Value::Null;
}
