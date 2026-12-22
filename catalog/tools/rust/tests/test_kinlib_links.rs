//! Proves the workspace links every owned `kin-lib` rlib it declares
//! (`lib-id3`, `lib-json`, `lib-sha256`, `lib-base64`, `lib-utf`,
//! `lib-deflate`) with one deterministic vector each.

#[test]
fn links_all_owned_kin_lib_rlibs() {
    // lib-id3 (strict mode): an empty tag parses to version (0, 0) and strips.
    let doc = id3::parse_id3(b"audio").unwrap();
    assert_eq!(doc.version, (0, 0));
    assert_eq!(id3::strip_id3(b"audio").unwrap(), b"audio");
    assert_eq!(id3::RefusalCode::BadHeader.as_str(), "BAD_HEADER");

    // lib-json (strict RFC 8259 core + alloc DOM).
    assert!(json::validate(b"{\"a\":[1,true,null]}").is_ok());
    let value = json::parse(b"{\"a\":1}").unwrap();
    assert_eq!(json::to_string(&value), "{\"a\":1}");

    // lib-sha256: FIPS 180-4 "abc" vector.
    let digest = sha256::digest(b"abc");
    let hex: String = digest.iter().map(|byte| format!("{byte:02x}")).collect();
    assert_eq!(
        hex,
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
    );

    // lib-base64: RFC 4648 "(abc)" encode/decode round-trip.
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

    // lib-deflate: deterministic raw DEFLATE round-trip and IEEE CRC-32.
    let input = b"kin-catalog deflate link check";
    let mut compressed = vec![0u8; deflate::deflate_max_size(input.len())];
    let written = deflate::deflate_raw(input, &mut compressed).unwrap();
    compressed.truncate(written);
    let mut restored = vec![0u8; input.len()];
    let written = deflate::inflate_raw(&compressed, &mut restored).unwrap();
    restored.truncate(written);
    assert_eq!(restored, input);
    assert_eq!(deflate::crc32(b"123456789"), 0xCBF4_3926);
}
