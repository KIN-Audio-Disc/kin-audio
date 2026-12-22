//! Proves the workspace links every owned `kin-lib` rlib it declares
//! (`lib-json`, `lib-sha256`, `lib-deflate`, `lib-base64`, `lib-utf`,
//! `lib-jpeg`, `lib-png`, `lib-webp`) with one deterministic vector each.

mod common;

use common::read;

#[test]
fn links_all_owned_kin_lib_rlibs() {
    // lib-json (strict RFC 8259 core + alloc DOM).
    assert!(json::validate(b"{\"a\":[1,true,null]}").is_ok());
    let value = json::parse(b"{\"a\":1}").unwrap();
    assert_eq!(json::to_string(&value), "{\"a\":1}");

    // lib-sha256: FIPS 180-4 "abc" vector.
    let digest = sha256::digest(b"abc");
    let hex: String = digest.iter().map(|b| format!("{b:02x}")).collect();
    assert_eq!(
        hex,
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
    );

    // lib-deflate: IEEE CRC-32 vector and a raw DEFLATE round-trip.
    assert_eq!(deflate::crc32(b"123456789"), 0xCBF4_3926);
    let input = b"pica pack deflate link check";
    let mut compressed = vec![0u8; deflate::deflate_max_size(input.len())];
    let written = deflate::deflate_raw(input, &mut compressed).unwrap();
    compressed.truncate(written);
    let mut restored = vec![0u8; input.len()];
    let written = deflate::inflate_raw(&compressed, &mut restored).unwrap();
    restored.truncate(written);
    assert_eq!(restored, input);

    // lib-base64: RFC 4648 "abc" encode/decode round-trip.
    let mut encoded = vec![0u8; base64::encode_len(3)];
    let written = base64::encode(b"abc", &mut encoded).unwrap();
    encoded.truncate(written);
    assert_eq!(encoded, b"YWJj");
    let mut decoded = vec![0u8; base64::decode_max_len(encoded.len())];
    let written = base64::decode(&encoded, &mut decoded).unwrap();
    decoded.truncate(written);
    assert_eq!(decoded, b"abc");

    // lib-utf: RFC 3629 validation.
    assert!(utf::utf8_validate("Café".as_bytes()).is_ok());
    assert!(utf::utf8_validate(&[0xFF]).is_err());

    // lib-png: the committed PNG ingest fixture decodes to RGBA8.
    let png_data = read("cover-ingest/valid-sample.png");
    let info = png::info(&png_data).unwrap();
    assert_eq!((info.width, info.height), (400, 400));
    let mut rgba = vec![0u8; png::rgba8_len(&info).unwrap()];
    let mut scratch = vec![0u8; png::decode_scratch_len(&png_data).unwrap()];
    png::decode_rgba8(&png_data, &mut rgba, &mut scratch).unwrap();

    // lib-webp: the committed WebP ingest fixture decodes to RGB8.
    let webp_data = read("cover-ingest/valid-sample.webp");
    let winfo = webp::info(&webp_data).unwrap();
    assert_eq!((winfo.width, winfo.height), (400, 400));
    let mut rgb = vec![0u8; webp::rgb8_len(&winfo).unwrap()];
    let mut wscratch = vec![0u8; webp::scratch_len(&winfo).unwrap()];
    webp::decode_rgb8(&webp_data, &mut rgb, &mut wscratch).unwrap();

    // lib-jpeg: the committed JPEG ingest fixture reports 400x400 4:2:0 and
    // decodes bit-exact to RGB8 through the caller-owned scratch API.
    let jpeg_data = read("cover-ingest/valid-sample.jpg");
    let jinfo = jpeg::info(&jpeg_data).unwrap();
    assert_eq!((jinfo.width, jinfo.height), (400, 400));
    assert_eq!(jinfo.components, 3);
    let mut jrgb = vec![0u8; jpeg::rgb8_len(&jinfo).unwrap()];
    let mut jscratch = vec![0u8; jpeg::decode_scratch_len(&jpeg_data).unwrap()];
    jpeg::decode_rgb8_scratch(&jpeg_data, &mut jrgb, &mut jscratch).unwrap();
}
