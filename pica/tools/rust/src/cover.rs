//! Cover master → release art pipeline (CATALOG.md §7.5, §13.4).
//!
//! Port of the retired `tools/picapack/picapack.py` cover section:
//! `cover_source`, `cover_source_bytes`, `box_downscale`, `quantise444`,
//! `art_payload`, `art_payloads`. The decode stage is the shared ingest
//! contract ([`crate::ingest`]); the crop → box → RGB444 arithmetic is
//! KIN policy and stays here. Integer only: no float, no RNG, no clock, no
//! dither inside the pack.

use crate::ingest;
use std::path::{Path, PathBuf};

/// A refused cover or pack operation, carrying the retired tool's message.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct PackError(pub String);

impl std::fmt::Display for PackError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(&self.0)
    }
}

impl std::error::Error for PackError {}

pub(crate) fn pack_error<T>(message: impl Into<String>) -> Result<T, PackError> {
    Err(PackError(message.into()))
}

/// Source master sampling multiple of the target edge (the box ratio is an
/// exact integer 2x).
pub const COVER_SRC_MULT: u32 = 2;

/// RGB444 artefact format id on the wire.
pub const ART_FMT_RGB444: u16 = 1;
/// MEDALLION kind (detail face).
pub const ART_MEDALLION: u16 = 0;
/// TILE kind (BROWSE grid).
pub const ART_TILE: u16 = 1;

/// The two artefacts per release, in kind order, with their target edges.
pub const ART_KINDS: [(u16, u32); 2] = [(ART_MEDALLION, 176), (ART_TILE, 52)];

/// One art descriptor: off u32, size u32, w u16, h u16, fmt u16, rsv u16.
pub const ART_DESC_LEN: usize = 16;
/// release_id u32 + two descriptors = 36 bytes.
pub const ART_ENTRY_LEN: usize = 4 + 2 * ART_DESC_LEN;

/// RGB rows of one decoded cover (`rows[y][x] == (r, g, b)`).
pub type Rows = Vec<Vec<(u8, u8, u8)>>;

/// A cover hash must be 64 hex chars; returns it lower-cased.
pub fn validate_cover_hash(sha_hex: &str) -> Result<String, PackError> {
    if sha_hex.len() != 64 || !sha_hex.bytes().all(|b| b.is_ascii_hexdigit()) {
        if sha_hex.len() != 64 {
            return pack_error(format!(
                "malformed cover hash {} (want 64 hex chars)",
                crate::fold::py_repr(sha_hex)
            ));
        }
        return pack_error(format!(
            "malformed cover hash {} (not hexadecimal)",
            crate::fold::py_repr(sha_hex)
        ));
    }
    Ok(sha_hex.to_ascii_lowercase())
}

/// `fixtures/cover/` beside the crate: `pica/tools/rust` → `pica/fixtures/cover`.
pub fn cover_dir() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("..")
        .join("..")
        .join("fixtures")
        .join("cover")
}

/// `(bytes, name)` of the vendored cover whose sha256 is `sha_lower`.
///
/// The shipped set is JPEG, but the contract admits JPEG/PNG/WebP by magic
/// bytes, so the lookup does not exclude a valid PNG or WebP by suffix. The
/// refusal text keeps the historical phrase `no vendored JPEG`.
pub fn find_cover_bytes(sha_lower: &str) -> Result<(Vec<u8>, String), PackError> {
    let dir = cover_dir();
    let mut names: Vec<String> = match std::fs::read_dir(&dir) {
        Ok(entries) => entries
            .filter_map(|e| e.ok())
            .map(|e| e.file_name().to_string_lossy().into_owned())
            .collect(),
        Err(_) => Vec::new(),
    };
    names.sort();
    for name in names {
        let lower = name.to_ascii_lowercase();
        if !(lower.ends_with(".jpg")
            || lower.ends_with(".jpeg")
            || lower.ends_with(".png")
            || lower.ends_with(".webp"))
        {
            continue;
        }
        let path = dir.join(&name);
        let Ok(data) = std::fs::read(&path) else {
            continue;
        };
        let digest = sha256::digest(&data);
        let hex: String = digest.iter().map(|b| format!("{b:02x}")).collect();
        if hex == sha_lower {
            return Ok((data, name));
        }
    }
    pack_error(format!(
        "cover asset hash {} has no vendored JPEG in fixtures/cover/",
        crate::fold::py_repr(sha_lower)
    ))
}

/// Validate a user/vendored cover, THEN decode it to native RGB rows.
///
/// The validator runs first by construction; a rejection is a `PackError`
/// carrying the stable `COVER_*` name so the CLI already prints it via
/// `picapack: refused:`.
pub fn decode_cover(data: &[u8], filename: Option<&str>) -> Result<Rows, PackError> {
    match ingest::decode_cover_image(data, filename) {
        Ok((_info, rows)) => Ok(rows),
        Err(refusal) => pack_error(refusal.to_string()),
    }
}

/// Decoded RGB rows of the vendored master for `sha_lower`.
pub fn native_cover_rows(sha_lower: &str) -> Result<Rows, PackError> {
    let (data, name) = find_cover_bytes(sha_lower)?;
    decode_cover(&data, Some(&name))
}

/// The cover master: `src_px` square, rows of `(r, g, b)`.
pub fn cover_source(sha_hex: &str, src_px: u32) -> Result<Rows, PackError> {
    let sha_lower = validate_cover_hash(sha_hex)?;
    if src_px == 0 {
        return pack_error(format!("cover source size {src_px} is not positive"));
    }
    let native = native_cover_rows(&sha_lower)?;
    Ok(cover_grid(&native, src_px))
}

/// The same cover grid from arbitrary user bytes (validated first).
pub fn cover_source_bytes(data: &[u8], src_px: u32, filename: Option<&str>) -> Result<Rows, PackError> {
    if src_px == 0 {
        return pack_error(format!("cover source size {src_px} is not positive"));
    }
    let native = decode_cover(data, filename)?;
    Ok(cover_grid(&native, src_px))
}

/// Centre-crop to the largest square, then integer-box to `src_px`.
pub fn cover_grid(native: &Rows, src_px: u32) -> Rows {
    let nh = native.len() as u32;
    let nw = native[0].len() as u32;
    let side = nw.min(nh);
    let x0 = (nw - side) / 2;
    let y0 = (nh - side) / 2;
    if src_px == side {
        return (0..side as usize)
            .map(|y| {
                (0..side as usize)
                    .map(|x| native[(y0 as usize) + y][(x0 as usize) + x])
                    .collect()
            })
            .collect();
    }
    if src_px > side {
        return (0..src_px as usize)
            .map(|ty| {
                (0..src_px as usize)
                    .map(|tx| {
                        let sy = y0 as usize + (ty as u32 * side / src_px) as usize;
                        let sx = x0 as usize + (tx as u32 * side / src_px) as usize;
                        native[sy][sx]
                    })
                    .collect()
            })
            .collect();
    }
    let mut rows = Vec::with_capacity(src_px as usize);
    for ty in 0..src_px {
        let mut ya = y0 + ty * side / src_px;
        let mut yb = y0 + (ty + 1) * side / src_px;
        if yb <= ya {
            yb = ya + 1;
        }
        if ya >= nh {
            ya = nh - 1;
            yb = nh;
        }
        let mut row = Vec::with_capacity(src_px as usize);
        for tx in 0..src_px {
            let mut xa = x0 + tx * side / src_px;
            let mut xb = x0 + (tx + 1) * side / src_px;
            if xb <= xa {
                xb = xa + 1;
            }
            if xa >= nw {
                xa = nw - 1;
                xb = nw;
            }
            let (mut rs, mut gs, mut bs) = (0u32, 0u32, 0u32);
            for y in ya..yb {
                let srow = &native[y as usize];
                for x in xa..xb {
                    let (r, g, b) = srow[x as usize];
                    rs += r as u32;
                    gs += g as u32;
                    bs += b as u32;
                }
            }
            let n = (xb - xa) * (yb - ya);
            row.push((
                ((rs + n / 2) / n) as u8,
                ((gs + n / 2) / n) as u8,
                ((bs + n / 2) / n) as u8,
            ));
        }
        rows.push(row);
    }
    rows
}

/// Exact-integer box downscale to `dst_px` square (round half up).
///
/// Every target pixel is the mean of its `(src_px/dst_px)^2` source block.
/// No interpolation, no ringing, no float.
pub fn box_downscale(src: &Rows, dst_px: u32) -> Result<Rows, PackError> {
    let src_px = src.len() as u32;
    if src_px % dst_px != 0 {
        return pack_error(format!(
            "cover downscale {src_px} -> {dst_px} is not an integer box"
        ));
    }
    let step = src_px / dst_px;
    let n = step * step;
    let mut out = Vec::with_capacity(dst_px as usize);
    for ty in 0..dst_px {
        let mut row = Vec::with_capacity(dst_px as usize);
        for tx in 0..dst_px {
            let (mut rs, mut gs, mut bs) = (0u32, 0u32, 0u32);
            for y in ty * step..ty * step + step {
                let srow = &src[y as usize];
                for x in tx * step..tx * step + step {
                    let (r, g, b) = srow[x as usize];
                    rs += r as u32;
                    gs += g as u32;
                    bs += b as u32;
                }
            }
            row.push((
                ((rs + n / 2) / n) as u8,
                ((gs + n / 2) / n) as u8,
                ((bs + n / 2) / n) as u8,
            ));
        }
        out.push(row);
    }
    Ok(out)
}

/// 8-bit channel -> 4-bit nibble, round half up. Integer only.
pub fn quantise444(v: u8) -> u16 {
    (v as u16 * 15 + 127) / 255
}

/// Art pixels for one artefact: `2 * edge * edge` bytes, nothing else.
pub fn art_payload(sha_hex: &str, edge: u32) -> Result<Vec<u8>, PackError> {
    let src = cover_source(sha_hex, edge * COVER_SRC_MULT)?;
    let px = box_downscale(&src, edge)?;
    let mut out = Vec::with_capacity(2 * (edge * edge) as usize);
    for row in &px {
        for &(r, g, b) in row {
            let p = (quantise444(r) << 8) | (quantise444(g) << 4) | quantise444(b);
            out.extend_from_slice(&p.to_le_bytes());
        }
    }
    debug_assert_eq!(out.len(), 2 * (edge * edge) as usize);
    Ok(out)
}

/// `[(kind, edge, payload)]` for one release's cover, in kind order.
pub fn art_payloads(sha_hex: &str) -> Result<Vec<(u16, u32, Vec<u8>)>, PackError> {
    let mut out = Vec::with_capacity(ART_KINDS.len());
    for (kind, edge) in ART_KINDS {
        out.push((kind, edge, art_payload(sha_hex, edge)?));
    }
    Ok(out)
}
