//! Shared test fixtures and CLI helpers (fixtures are built as bytes, never
//! committed binaries; mirrors the retired Python unittest helpers).
#![allow(dead_code)]

use std::path::{Path, PathBuf};

pub fn catalog_root() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR"))
        .parent()
        .expect("rust dir has tools parent")
        .parent()
        .expect("tools dir has catalog parent")
        .to_path_buf()
}

pub fn bin_path() -> &'static str {
    env!("CARGO_BIN_EXE_kin-catalog")
}

pub fn syncsafe(size: usize) -> [u8; 4] {
    [
        ((size >> 21) & 0x7F) as u8,
        ((size >> 14) & 0x7F) as u8,
        ((size >> 7) & 0x7F) as u8,
        (size & 0x7F) as u8,
    ]
}

pub fn frame_bytes(fid: &str, payload: &[u8]) -> Vec<u8> {
    frame_bytes_ex(fid, payload, (2, 3), None, [0, 0])
}

pub fn frame_bytes_ex(
    fid: &str,
    payload: &[u8],
    version: (u8, u8),
    size: Option<usize>,
    flags: [u8; 2],
) -> Vec<u8> {
    let declared = size.unwrap_or(payload.len());
    let mut out = Vec::new();
    out.extend_from_slice(fid.as_bytes());
    if version == (2, 2) {
        out.push(((declared >> 16) & 0xFF) as u8);
        out.push(((declared >> 8) & 0xFF) as u8);
        out.push((declared & 0xFF) as u8);
        out.extend_from_slice(payload);
    } else if version == (2, 4) {
        out.extend_from_slice(&syncsafe(declared));
        out.extend_from_slice(&flags);
        out.extend_from_slice(payload);
    } else {
        out.extend_from_slice(&(declared as u32).to_be_bytes());
        out.extend_from_slice(&flags);
        out.extend_from_slice(payload);
    }
    out
}

pub fn tag(frames: &[Vec<u8>], version: (u8, u8), flags: u8) -> Vec<u8> {
    let mut body = Vec::new();
    for frame in frames {
        body.extend_from_slice(frame);
    }
    let mut out = Vec::new();
    out.extend_from_slice(b"ID3");
    out.push(version.0);
    out.push(version.1);
    out.push(flags);
    out.extend_from_slice(&syncsafe(body.len()));
    out.extend_from_slice(&body);
    out
}

pub fn tag_v23(frames: &[Vec<u8>]) -> Vec<u8> {
    tag(frames, (2, 3), 0)
}

fn latin1_bytes(text: &str) -> Vec<u8> {
    text.chars()
        .map(|ch| {
            let code = ch as u32;
            if code <= 0xFF {
                code as u8
            } else {
                b'?'
            }
        })
        .collect()
}
pub fn utf16le_bytes(text: &str) -> Vec<u8> {
    let mut out = Vec::new();
    for unit in text.encode_utf16() {
        out.extend_from_slice(&unit.to_le_bytes());
    }
    out
}

pub fn latin1(text: &str) -> Vec<u8> {
    latin1_bytes(text)
}

fn utf16be_bytes(text: &str) -> Vec<u8> {
    let mut out = Vec::new();
    for unit in text.encode_utf16() {
        out.extend_from_slice(&unit.to_be_bytes());
    }
    out
}

pub fn text_payload(text: &str, encoding: u8) -> Vec<u8> {
    let mut out = vec![encoding];
    match encoding {
        0 => out.extend_from_slice(&latin1_bytes(text)),
        1 => {
            out.extend_from_slice(&[0xFF, 0xFE]);
            out.extend_from_slice(&utf16le_bytes(text));
        }
        2 => out.extend_from_slice(&utf16be_bytes(text)),
        _ => out.extend_from_slice(text.as_bytes()),
    }
    out
}

fn v1_field(value: &str, width: usize) -> Vec<u8> {
    let mut bytes = latin1_bytes(value);
    bytes.truncate(width);
    bytes.resize(width, 0);
    bytes
}

pub fn v1_block(
    title: &str,
    artist: &str,
    album: &str,
    year: &str,
    comment: &str,
    track: u8,
    genre: u8,
) -> Vec<u8> {
    let mut out = Vec::new();
    out.extend_from_slice(b"TAG");
    out.extend_from_slice(&v1_field(title, 30));
    out.extend_from_slice(&v1_field(artist, 30));
    out.extend_from_slice(&v1_field(album, 30));
    out.extend_from_slice(year.as_bytes()); // ASCII year in the fixtures
    out.extend_from_slice(&v1_field(comment, 28));
    out.push(0);
    out.push(track);
    out.push(genre);
    out
}

pub fn v1_block_default() -> Vec<u8> {
    v1_block(
        "Ada Étoile",
        "Björk",
        "Nocturnes",
        "2026",
        "note",
        1,
        17,
    )
}

pub fn set_member(target: &mut kin_catalog::J, key: &str, value: kin_catalog::J) {
    target.set(key, value);
}

pub fn get_member<'a>(target: &'a kin_catalog::J, key: &str) -> &'a kin_catalog::J {
    target.get(key).expect("member exists in fixture")
}
