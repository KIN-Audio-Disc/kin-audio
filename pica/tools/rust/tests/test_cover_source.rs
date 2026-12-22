//! Port of `pica/tools/picapack/test_cover_source.py`: the cover master lookup
//! by sha256, the crop/resample contract, the pinned 104-px digests and the
//! named refusals.
//!
//! The ten vendored masters are progressive 4:4:4 JPEGs; `lib-jpeg` 0.3.0
//! decodes them bit-exact through its caller-owned scratch API, so the pinned
//! 104-px digests below are re-derivable from the packed pixels.

mod common;

use common::{read, sha256_hex};

const SLUGS: [&str; 10] = [
    "a-love-supreme",
    "bitches-brew",
    "dummy",
    "innervisions",
    "london-calling",
    "ok-computer",
    "remain-in-light",
    "rumours",
    "the-low-end-theory",
    "vespertine",
];

/// Pinned digests of `cover_source(slug, 104)`: sha256 of the RGB bytes in
/// row-major order, re-derived from the declared Pillow/libjpeg oracle before
/// the port. `cover_source_output_is_pinned` asserts the Rust cover pipeline
/// reproduces every one of them.
const PINNED_104: [(&str, &str); 10] = [
    (
        "a-love-supreme",
        "8cf74a19e7137b21ccfed18a481407ddfb122252e02f71f882b447ecb28a48fc",
    ),
    (
        "bitches-brew",
        "2950fe448f439355c3bfe80032b32b52fba3ef85e6c50e0efd47773d153f1f01",
    ),
    (
        "dummy",
        "5d1634783625da6f37d5ed2a4d6e01547f7ed542539273b59da57436364f9348",
    ),
    (
        "innervisions",
        "5ddff2d3c0e0756e6186b8d216eda77a138e1b9b17e3a69bbe8073cee07d33be",
    ),
    (
        "london-calling",
        "ea4901c3eca300459dba2c020f78ee10f4403a568ddd4e5b504c7f5227351dc7",
    ),
    (
        "ok-computer",
        "c6b4cc819f99ce7916ae2d4adfdb0f13458451afd921ef2b38a4d24fe6a6146f",
    ),
    (
        "remain-in-light",
        "37b5f782abd86542f6b795adf4635746b0297f05fe906fec2fed65e105a333c9",
    ),
    (
        "rumours",
        "43ea9224ae6cbc7cddca5b456c4c3fb89fab1c854e3ddda6e6b4157e2d74ee8d",
    ),
    (
        "the-low-end-theory",
        "a0ba88b6c22e365542b914db647da026c93c64d6c531ad4ca6c020774c66ba50",
    ),
    (
        "vespertine",
        "0dc53b192a81dd20b4610e615a00dec0131bca40cae7720a155c2f864926f456",
    ),
];

fn sha_of(slug: &str) -> String {
    sha256_hex(&read(&format!("cover/{slug}.jpg")))
}

type Rows = Vec<Vec<(u8, u8, u8)>>;

fn rows_sha(rows: &Rows) -> String {
    let mut flat = Vec::new();
    for row in rows {
        for &(r, g, b) in row {
            flat.push(r);
            flat.push(g);
            flat.push(b);
        }
    }
    sha256_hex(&flat)
}

#[test]
fn ten_vendored_masters_exist_and_are_jpegs() {
    for slug in SLUGS {
        let data = read(&format!("cover/{slug}.jpg"));
        assert!(data.starts_with(&[0xFF, 0xD8]), "{slug}");
    }
}

#[test]
fn malformed_and_unknown_hashes_are_refused() {
    let err = picapack::cover::cover_source("not-a-hash", 32).unwrap_err();
    assert!(
        err.to_string().contains("malformed cover hash"),
        "{err}"
    );
    let err = picapack::cover::cover_source("zz".repeat(32).as_str(), 32).unwrap_err();
    assert!(
        err.to_string().contains("not hexadecimal"),
        "{err}"
    );
    let err = picapack::cover::cover_source(&"ab".repeat(32), 32).unwrap_err();
    assert!(
        err.to_string().contains("no vendored JPEG"),
        "{err}"
    );
    // A size of zero is refused before any lookup.
    let err = picapack::cover::cover_source(&"ab".repeat(32), 0).unwrap_err();
    assert!(err.to_string().contains("is not positive"), "{err}");
}

#[test]
fn cover_source_bytes_returns_square_rgb_rows() {
    let data = read("cover-ingest/valid-sample.png");
    for src_px in [32u32, 104] {
        let rows = picapack::cover::cover_source_bytes(&data, src_px, Some("valid-sample.png")).unwrap();
        assert_eq!(rows.len(), src_px as usize);
        for row in &rows {
            assert_eq!(row.len(), src_px as usize);
        }
    }
}

#[test]
fn cover_source_bytes_is_deterministic() {
    let data = read("cover-ingest/valid-sample.webp");
    let a = picapack::cover::cover_source_bytes(&data, 32, Some("valid-sample.webp")).unwrap();
    let b = picapack::cover::cover_source_bytes(&data, 32, Some("valid-sample.webp")).unwrap();
    assert_eq!(a, b);
}

#[test]
fn cover_source_is_not_the_hash_band_standin() {
    // The old stand-in produced at most 4 distinct colours. A real sleeve
    // produces hundreds at 104 px; a collapse to a palette means the decoder
    // was replaced by the stand-in again.
    let data = read("cover-ingest/valid-sample.webp");
    let rows = picapack::cover::cover_source_bytes(&data, 104, Some("valid-sample.webp")).unwrap();
    let distinct: std::collections::BTreeSet<(u8, u8, u8)> =
        rows.iter().flat_map(|r| r.iter().copied()).collect();
    assert!(distinct.len() > 100, "{} distinct colours", distinct.len());
}

#[test]
fn different_covers_give_different_rows() {
    let png = read("cover-ingest/valid-sample.png");
    let webp = read("cover-ingest/valid-sample.webp");
    let a = picapack::cover::cover_source_bytes(&png, 32, Some("valid-sample.png")).unwrap();
    let b = picapack::cover::cover_source_bytes(&webp, 32, Some("valid-sample.webp")).unwrap();
    assert_ne!(a, b);
}

#[test]
fn art_payload_is_box_and_quantise_of_cover_source() {
    // The pipeline after cover_source is unchanged, exactly: the medallion
    // artefact is box_downscale(cover_source(edge * 2), edge) quantised.
    let data = read("cover-ingest/valid-sample.png");
    let name = Some("valid-sample.png");
    for edge in [52u32, 176] {
        let want = picapack::cover::box_downscale(
            &picapack::cover::cover_source_bytes(&data, edge * 2, name).unwrap(),
            edge,
        )
        .unwrap();
        let mut payload = Vec::new();
        for row in &want {
            for &(r, g, b) in row {
                let p = (picapack::cover::quantise444(r) << 8)
                    | (picapack::cover::quantise444(g) << 4)
                    | picapack::cover::quantise444(b);
                payload.extend_from_slice(&p.to_le_bytes());
            }
        }
        assert_eq!(payload.len(), 2 * (edge * edge) as usize);
        // The 176 medallion is the committed golden byte for byte.
        if edge == 176 {
            assert_eq!(
                payload,
                read("cover-ingest/golden/valid-sample-png.rgb444-176.bin")
            );
        }
    }
}

#[test]
fn the_ten_vendored_masters_decode_to_square_rgb_rows() {
    // Every vendored master is a 600x600-class progressive 4:4:4 JPEG. Before
    // lib-jpeg 0.3.0 each one refused with COVER_DECODE_FAILED (legacy
    // decode_rgb8 above MAX_FALLBACK_BLOCKS); the scratch path now yields the
    // full native grid and a 104x104 cover_source crop.
    for slug in SLUGS {
        let sha = sha_of(slug);
        let native = picapack::cover::native_cover_rows(&sha)
            .unwrap_or_else(|e| panic!("{slug}: {e}"));
        assert!(native.len() >= 590, "{slug}: {} rows", native.len());
        assert!(
            native.iter().all(|r| r.len() == native[0].len()),
            "{slug}: ragged rows"
        );
        assert!(native[0].len() >= 590, "{slug}: {} cols", native[0].len());
        let rows = picapack::cover::cover_source(&sha, 104)
            .unwrap_or_else(|e| panic!("{slug}: {e}"));
        assert_eq!(rows.len(), 104, "{slug}");
        assert!(rows.iter().all(|r| r.len() == 104), "{slug}");
        let distinct: std::collections::BTreeSet<(u8, u8, u8)> =
            rows.iter().flat_map(|r| r.iter().copied()).collect();
        assert!(distinct.len() > 100, "{slug}: {} distinct colours", distinct.len());
    }
}

#[test]
fn cover_source_output_is_pinned() {
    for (slug, want) in PINNED_104 {
        let rows = picapack::cover::cover_source(&sha_of(slug), 104).unwrap();
        assert_eq!(rows_sha(&rows), want, "{slug}");
    }
    // The pinned digests are present and distinct: ten masters, ten digests.
    let digests: std::collections::BTreeSet<&str> = PINNED_104.iter().map(|(_, d)| *d).collect();
    assert_eq!(digests.len(), 10);
    for slug in SLUGS {
        assert!(PINNED_104.iter().any(|(s, _)| *s == slug), "{slug}");
    }
}
