//! Parser and fold tests — ports of `catalog/tests/test_id3.py`.

mod common;

use common::*;
use kin_catalog::{decode_text, fold, parse_id3, strip_id3};

fn assert_refusal(data: &[u8], code: &str) -> kin_catalog::Id3Refusal {
    match parse_id3(data) {
        Ok(document) => panic!("expected {code}, parsed {document:?}"),
        Err(refusal) => {
            assert_eq!(refusal.code_str(), code);
            refusal
        }
    }
}

#[test]
fn pinned_pairs() {
    assert_eq!(fold("Ada Étoile").unwrap(), "Ada Etoile");
    assert_eq!(fold("Björk").unwrap(), "Bjork");
    assert_eq!(fold("  Nocturnes \t blanche ").unwrap(), "Nocturnes blanche");
    assert_eq!(fold("").unwrap(), "");
}

#[test]
fn empty_fold_refuses() {
    let error = fold("歌").unwrap_err();
    assert_eq!(error.code, "EMPTY_FOLD");
}

#[test]
fn v23_fields() {
    let payloads = vec![
        frame_bytes("TIT2", &text_payload("Nuit blanche", 3)),
        frame_bytes("TPE1", &text_payload("Ada Étoile\0Björk", 3)),
        frame_bytes("COMM", b"\x03engnote\x00hello"),
        frame_bytes("TXXX", b"\x03mood\x00nocturne"),
    ];
    let mut raw = tag(&payloads, (2, 3), 0);
    let audio = b"\xff\xfb\x90\x00audio";
    raw.extend_from_slice(audio);
    let doc = parse_id3(&raw).unwrap();
    assert_eq!(doc.version, (2, 3));
    assert!(!doc.v1);
    assert_eq!(
        doc.frames.iter().map(|f| f.id.as_str()).collect::<Vec<_>>(),
        vec!["TIT2", "TPE1", "COMM", "TXXX"]
    );
    assert_eq!(doc.frames[1].value, "Ada Étoile\0Björk".as_bytes());
    assert_eq!(doc.frames[2].language, "eng");
    assert_eq!(doc.frames[2].description, "note");
    assert_eq!(doc.frames[3].description, "mood");
    let value = &doc.frames[0].value;
    let mut out = vec![0u8; base64::encode_len(value.len())];
    let written = base64::encode(value, &mut out).unwrap();
    out.truncate(written);
    assert_eq!(doc.frames[0].base64, String::from_utf8(out).unwrap());
    assert_eq!(doc.v2_end, raw.len() - audio.len());
    assert_eq!(strip_id3(&raw).unwrap(), audio);
}

#[test]
fn v24_syncsafe_frame_size() {
    let long_value = "x".repeat(200);
    let mut payload = vec![0x03];
    payload.extend_from_slice(b"long\x00");
    payload.extend_from_slice(long_value.as_bytes());
    let raw = tag(
        &[frame_bytes_ex("TXXX", &payload, (2, 4), None, [0, 0])],
        (2, 4),
        0,
    );
    let doc = parse_id3(&raw).unwrap();
    assert_eq!(doc.version, (2, 4));
    assert_eq!(decode_text(&doc.frames[0].value, 3).unwrap(), long_value);
}

#[test]
fn v22_frames() {
    let raw = tag(
        &[
            frame_bytes_ex("TT2", &text_payload("Nocturnes", 0), (2, 2), None, [0, 0]),
            frame_bytes_ex(
                "PIC",
                b"\x00PNG\x03front\x00\x89PNG",
                (2, 2),
                None,
                [0, 0],
            ),
        ],
        (2, 2),
        0,
    );
    let doc = parse_id3(&raw).unwrap();
    assert_eq!(doc.version, (2, 2));
    assert_eq!(
        doc.frames.iter().map(|f| f.id.as_str()).collect::<Vec<_>>(),
        vec!["TT2", "PIC"]
    );
    assert_eq!(decode_text(&doc.frames[0].value, 0).unwrap(), "Nocturnes");
    assert_eq!(doc.frames[1].description, "front");
    assert_eq!(doc.frames[1].value, b"\x89PNG");
}

#[test]
fn all_text_encodings() {
    let expected = "Café";
    let frames: Vec<Vec<u8>> = (0u8..=3)
        .map(|encoding| frame_bytes("TIT2", &text_payload(expected, encoding)))
        .collect();
    let doc = parse_id3(&tag(&frames, (2, 3), 0)).unwrap();
    for frame in &doc.frames {
        assert_eq!(
            decode_text(&frame.value, frame.encoding).unwrap(),
            expected
        );
    }
    assert_eq!(
        doc.frames.iter().map(|f| f.encoding).collect::<Vec<_>>(),
        vec![0, 1, 2, 3]
    );
}

#[test]
fn special_payloads() {
    let image = b"\x89PNG\r\n\x1a\n";
    let mut comm_payload = b"\x01eng\xff\xfe".to_vec();
    for unit in "cover".encode_utf16() {
        comm_payload.extend_from_slice(&unit.to_le_bytes());
    }
    comm_payload.extend_from_slice(b"\x00\x00\xff\xfe");
    for unit in "note".encode_utf16() {
        comm_payload.extend_from_slice(&unit.to_le_bytes());
    }
    let mut apic_payload = b"\x03image/png\x00\x03front\x00".to_vec();
    apic_payload.extend_from_slice(image);
    let mut popm_payload = b"user@example.com\x00\xfa".to_vec();
    popm_payload.extend_from_slice(&10u32.to_be_bytes());

    let frames = vec![
        frame_bytes("TXXX", b"\x03source_ref\x00pica:core:0:1"),
        frame_bytes("COMM", &comm_payload),
        frame_bytes("APIC", &apic_payload),
        frame_bytes("POPM", &popm_payload),
    ];
    let doc = parse_id3(&tag(&frames, (2, 3), 0)).unwrap();
    let (txxx, comm, apic, popm) = (&doc.frames[0], &doc.frames[1], &doc.frames[2], &doc.frames[3]);
    assert_eq!(txxx.description, "source_ref");
    assert_eq!(decode_text(&txxx.value, 3).unwrap(), "pica:core:0:1");
    assert_eq!(comm.language, "eng");
    assert_eq!(comm.description, "cover");
    assert_eq!(decode_text(&comm.value, 1).unwrap(), "note");
    assert_eq!(apic.description, "front");
    assert_eq!(apic.value, image);
    let mut out = vec![0u8; base64::encode_len(image.len())];
    let written = base64::encode(image, &mut out).unwrap();
    out.truncate(written);
    assert_eq!(apic.base64, String::from_utf8(out).unwrap());
    assert_eq!(popm.description, "user@example.com");
    let mut expected_popm = vec![0xfa];
    expected_popm.extend_from_slice(&10u32.to_be_bytes());
    assert_eq!(popm.value, expected_popm);
}

#[test]
fn id3v1_synthetic_frames_and_stripping() {
    let mut raw = vec![0xff, 0xfb];
    raw.extend_from_slice(&[0u8; 8]);
    raw.extend_from_slice(&v1_block_default());
    let doc = parse_id3(&raw).unwrap();
    assert!(doc.v1);
    assert_eq!(doc.version, (0, 0));
    assert_eq!(
        doc.frames.iter().map(|f| f.id.as_str()).collect::<Vec<_>>(),
        vec!["VTI2", "VTP1", "VALB", "VYER", "VCOM", "VTRK", "VGEN"]
    );
    assert_eq!(doc.frames[0].value, latin1("Ada Étoile"));
    assert_eq!(doc.frames[4].value, b"note");
    assert_eq!(doc.frames[6].value, b"Rock");
    let mut stripped = vec![0xff, 0xfb];
    stripped.extend_from_slice(&[0u8; 8]);
    assert_eq!(strip_id3(&raw).unwrap(), stripped.as_slice());
}

#[test]
fn bad_header() {
    assert_refusal(b"ID3", "BAD_HEADER");
    let mut second = b"ID3\x02\x03\x00".to_vec();
    second.extend_from_slice(&[0x80, 0x00, 0x00, 0x00]);
    assert_refusal(&second, "BAD_HEADER");
    let mut third = b"ID3\x02\x03\x08".to_vec();
    third.extend_from_slice(&syncsafe(0));
    assert_refusal(&third, "BAD_HEADER");
}

#[test]
fn unsupported_version() {
    let mut raw = b"ID3\x05\x00\x00".to_vec();
    raw.extend_from_slice(&syncsafe(0));
    assert_refusal(&raw, "UNSUPPORTED_VERSION");
}

#[test]
fn unsupported_flags() {
    for (bit, name) in [
        (0x80u8, "unsynchronisation"),
        (0x40, "extended header"),
        (0x20, "experimental"),
        (0x10, "footer"),
    ] {
        let raw = tag(&[], (2, 3), bit);
        let refusal = assert_refusal(&raw, "UNSUPPORTED_FLAGS");
        assert!(refusal.detail.contains(name), "detail {:?}", refusal.detail);
    }
    assert_refusal(
        &tag(
            &[frame_bytes_ex(
                "TIT2",
                &text_payload("x", 3),
                (2, 3),
                None,
                [0x00, 0x80],
            )],
            (2, 3),
            0,
        ),
        "UNSUPPORTED_FLAGS",
    );
    assert_refusal(
        &tag(
            &[frame_bytes_ex(
                "TIT2",
                &text_payload("x", 3),
                (2, 4),
                None,
                [0x00, 0x08],
            )],
            (2, 4),
            0,
        ),
        "UNSUPPORTED_FLAGS",
    );
}

#[test]
fn bad_frame_size() {
    assert_refusal(
        &tag(
            &[frame_bytes_ex("TIT2", b"\x03x", (2, 3), Some(0), [0, 0])],
            (2, 3),
            0,
        ),
        "BAD_FRAME_SIZE",
    );
    let mut raw = b"ID3\x02\x04\x00".to_vec();
    raw.extend_from_slice(&syncsafe(10));
    raw.extend_from_slice(&frame_bytes_ex(
        "TIT2",
        b"\x03x",
        (2, 4),
        Some(200),
        [0, 0],
    ));
    assert_refusal(&raw, "BAD_FRAME_SIZE");
}

#[test]
fn bad_text_encoding() {
    assert_refusal(
        &tag(&[frame_bytes("TIT2", b"\x09x")], (2, 3), 0),
        "BAD_TEXT_ENCODING",
    );
    assert_refusal(
        &tag(&[frame_bytes("TIT2", b"\x01x")], (2, 3), 0),
        "BAD_TEXT_ENCODING",
    );
    assert_refusal(
        &tag(&[frame_bytes("TIT2", b"\x03\xff")], (2, 3), 0),
        "BAD_TEXT_ENCODING",
    );
}

#[test]
fn truncated_frame() {
    assert_refusal(
        &tag(
            &[frame_bytes("TXXX", b"\x03moodnocturne")],
            (2, 3),
            0,
        ),
        "TRUNCATED_FRAME",
    );
    let mut raw = b"ID3\x02\x03\x00".to_vec();
    raw.extend_from_slice(&syncsafe(100));
    raw.extend_from_slice(&frame_bytes("TIT2", &text_payload("x", 3)));
    assert_refusal(&raw, "TRUNCATED_FRAME");
}

#[test]
fn bad_frame_id() {
    assert_refusal(
        &tag(&[frame_bytes("tit2", &text_payload("x", 3))], (2, 3), 0),
        "BAD_FRAME_ID",
    );
    let mut frame = b"AB\x00".to_vec();
    frame.extend_from_slice(&1u32.to_be_bytes());
    frame.extend_from_slice(b"\x00\x00x");
    assert_refusal(&tag(&[frame], (2, 3), 0), "BAD_FRAME_ID");
}
