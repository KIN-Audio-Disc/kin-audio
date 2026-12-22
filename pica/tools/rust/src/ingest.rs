//! `pica-cover-ingest/1` — the named cover-image admission contract.
//!
//! Port of the Python `tools/picapack/cover_ingest.py`: byte-level magic
//! sniff, header geometry, dimension/pixel caps, alpha/animation/EXIF
//! orientation refusals, and only THEN a pixel decode — now through the
//! owned `kin-lib` decoders (`lib-jpeg`, `lib-png`, `lib-webp`) instead of
//! Pillow. Authority: `pica/docs/COVER-INGEST.md`.
//!
//! The policy is KIN's and stays here; the commodity decode is `kin-lib`'s.
//! Every refusal is a stable `COVER_*` name, never an ad-hoc string.

/// Contract id, carried in the committed fixture manifest.
pub const CONTRACT_ID: &str = "pica-cover-ingest/1";

/// Accepted formats by magic bytes.
pub const SUPPORTED_FORMATS: [&str; 3] = ["JPEG", "PNG", "WEBP"];

/// Maximum accepted width or height, in pixels.
pub const MAX_EDGE_PX: u32 = 4096;

/// Maximum accepted decoded pixel count.
pub const MAX_PIXEL_BUDGET: u64 = 4_000_000;

/// Minimum centred-crop edge: 2 x the 176-px MEDALLION (no authoring upscale).
pub const MIN_SOURCE_EDGE_PX: u32 = 352;

/// Every stable refusal name, in one place. A caller branches on these and
/// the tests pin each one against a fixture.
pub const REFUSALS: [&str; 13] = [
    "COVER_EMPTY",
    "COVER_MAGIC_UNSUPPORTED",
    "COVER_FORMAT_MISMATCH",
    "COVER_TRUNCATED",
    "COVER_DIMENSION_UNREADABLE",
    "COVER_DIMENSION_LIMIT",
    "COVER_PIXEL_BUDGET",
    "COVER_SOURCE_TOO_SMALL",
    "COVER_ALPHA_FORBIDDEN",
    "COVER_ANIMATED_FORBIDDEN",
    "COVER_EXIF_ORIENTATION_FORBIDDEN",
    "COVER_EXIF_UNREADABLE",
    "COVER_DECODE_FAILED",
];

/// A named refusal. `name` is always one of [`REFUSALS`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CoverIngestRefusal {
    pub name: &'static str,
    pub detail: String,
}

impl CoverIngestRefusal {
    fn new(name: &'static str, detail: impl Into<String>) -> Self {
        debug_assert!(REFUSALS.contains(&name), "unregistered cover refusal");
        Self {
            name,
            detail: detail.into(),
        }
    }
}

impl std::fmt::Display for CoverIngestRefusal {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        if self.detail.is_empty() {
            write!(f, "{}", self.name)
        } else {
            write!(f, "{}: {}", self.name, self.detail)
        }
    }
}

/// Header facts, read without decoding the image.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CoverInfo {
    pub format: &'static str,
    pub width: u32,
    pub height: u32,
    pub orientation: u32,
}

type Res<T> = Result<T, CoverIngestRefusal>;

fn refuse<T>(name: &'static str, detail: impl Into<String>) -> Res<T> {
    Err(CoverIngestRefusal::new(name, detail))
}

fn u16be(b: &[u8], at: usize) -> Option<u16> {
    let s = b.get(at..at + 2)?;
    Some(u16::from_be_bytes([s[0], s[1]]))
}

fn u32be(b: &[u8], at: usize) -> Option<u32> {
    let s = b.get(at..at + 4)?;
    Some(u32::from_be_bytes([s[0], s[1], s[2], s[3]]))
}

fn u32le(b: &[u8], at: usize) -> Option<u32> {
    let s = b.get(at..at + 4)?;
    Some(u32::from_le_bytes([s[0], s[1], s[2], s[3]]))
}

/// Format named by the MAGIC BYTES, never by the filename.
///
/// A filename, when supplied, is only a cross-check: disagreement is
/// `COVER_FORMAT_MISMATCH`, and no recognised magic is
/// `COVER_MAGIC_UNSUPPORTED`.
pub fn sniff_format(data: &[u8], filename: Option<&str>) -> Res<&'static str> {
    if data.is_empty() {
        return refuse("COVER_EMPTY", "no bytes");
    }
    let fmt = if data.starts_with(b"\xff\xd8\xff") {
        "JPEG"
    } else if data.starts_with(b"\x89PNG\r\n\x1a\n") {
        "PNG"
    } else if data.len() >= 12 && &data[..4] == b"RIFF" && &data[8..12] == b"WEBP" {
        "WEBP"
    } else {
        return refuse("COVER_MAGIC_UNSUPPORTED", hex_lower(&data[..data.len().min(8)]));
    };
    if let Some(name) = filename {
        let lower = name.to_ascii_lowercase();
        let ext = match lower.rfind('.') {
            Some(at) if !lower[at..].contains(std::path::MAIN_SEPARATOR) => &lower[at..],
            _ => "",
        };
        let expected = match ext {
            ".jpg" | ".jpeg" => Some("JPEG"),
            ".png" => Some("PNG"),
            ".webp" => Some("WEBP"),
            _ => None,
        };
        if let Some(expected) = expected {
            if expected != fmt {
                return refuse(
                    "COVER_FORMAT_MISMATCH",
                    format!("{name} claims {expected}, magic says {fmt}"),
                );
            }
        }
    }
    Ok(fmt)
}

fn hex_lower(bytes: &[u8]) -> String {
    let mut out = String::with_capacity(bytes.len() * 2);
    for b in bytes {
        out.push_str(&format!("{b:02x}"));
    }
    out
}

fn geometry(width: u32, height: u32) -> Res<()> {
    if width == 0 || height == 0 {
        return refuse(
            "COVER_DIMENSION_UNREADABLE",
            format!("declared {width}x{height}"),
        );
    }
    if width > MAX_EDGE_PX || height > MAX_EDGE_PX {
        return refuse(
            "COVER_DIMENSION_LIMIT",
            format!("{width}x{height} exceeds {MAX_EDGE_PX} px edge"),
        );
    }
    let pixels = width as u64 * height as u64;
    if pixels > MAX_PIXEL_BUDGET {
        return refuse(
            "COVER_PIXEL_BUDGET",
            format!("{width}x{height} = {pixels} px > {MAX_PIXEL_BUDGET}"),
        );
    }
    let short = width.min(height);
    if short < MIN_SOURCE_EDGE_PX {
        return refuse(
            "COVER_SOURCE_TOO_SMALL",
            format!("crop edge {short} < {MIN_SOURCE_EDGE_PX}"),
        );
    }
    Ok(())
}

/// Read EXIF IFD0 tag 0x0112 from an APP1 payload. Absent means 1.
fn exif_orientation(payload: &[u8]) -> Res<u32> {
    if !payload.starts_with(b"Exif\x00\x00") {
        return Ok(1);
    }
    let tiff = &payload[6..];
    if tiff.len() < 8 {
        return refuse("COVER_EXIF_UNREADABLE", "short TIFF header");
    }
    let little = if &tiff[..2] == b"II" {
        true
    } else if &tiff[..2] == b"MM" {
        false
    } else {
        return refuse("COVER_EXIF_UNREADABLE", "bad TIFF endian/magic");
    };
    let rd16 = |at: usize| -> Option<u16> {
        let s = tiff.get(at..at + 2)?;
        Some(if little {
            u16::from_le_bytes([s[0], s[1]])
        } else {
            u16::from_be_bytes([s[0], s[1]])
        })
    };
    let rd32 = |at: usize| -> Option<u32> {
        let s = tiff.get(at..at + 4)?;
        Some(if little {
            u32::from_le_bytes([s[0], s[1], s[2], s[3]])
        } else {
            u32::from_be_bytes([s[0], s[1], s[2], s[3]])
        })
    };
    if rd16(2) != Some(42) {
        return refuse("COVER_EXIF_UNREADABLE", "bad TIFF endian/magic");
    }
    let ifd = match rd32(4) {
        Some(v) => v as usize,
        None => return refuse("COVER_EXIF_UNREADABLE", "short TIFF header"),
    };
    if ifd + 2 > tiff.len() {
        return refuse("COVER_EXIF_UNREADABLE", "IFD outside APP1");
    }
    let count = rd16(ifd).unwrap_or(0);
    for i in 0..count as usize {
        let at = ifd + 2 + 12 * i;
        if at + 12 > tiff.len() {
            return refuse("COVER_EXIF_UNREADABLE", "IFD entry outside APP1");
        }
        let tag = rd16(at).unwrap_or(0);
        let typ = rd16(at + 2).unwrap_or(0);
        let n = rd32(at + 4).unwrap_or(0);
        if tag == 0x0112 {
            if typ != 3 || n != 1 {
                return refuse("COVER_EXIF_UNREADABLE", "orientation not one SHORT");
            }
            return Ok(rd16(at + 8).unwrap_or(1) as u32);
        }
    }
    Ok(1)
}

/// Walk JPEG segments: SOF geometry and APP1 EXIF, no pixel decode.
fn jpeg_info(data: &[u8]) -> Res<CoverInfo> {
    let mut at = 2usize;
    let mut width = 0u32;
    let mut height = 0u32;
    let mut orientation = 1u32;
    while at < data.len() {
        while at < data.len() && data[at] == 0xFF {
            at += 1;
        }
        if at >= data.len() {
            break;
        }
        let marker = data[at];
        at += 1;
        if marker == 0x01 || marker == 0xD8 || (0xD0..=0xD7).contains(&marker) {
            continue;
        }
        if marker == 0xD9 {
            break;
        }
        if at + 2 > data.len() {
            return refuse("COVER_TRUNCATED", format!("segment length at {at}"));
        }
        let seglen = u16be(data, at).unwrap_or(0) as usize;
        if seglen < 2 || at + seglen > data.len() {
            return refuse(
                "COVER_TRUNCATED",
                format!("segment {marker:02x} claims {seglen} B"),
            );
        }
        let payload = &data[at + 2..at + seglen];
        if marker == 0xE1 {
            orientation = exif_orientation(payload)?;
        }
        if (0xC0..=0xCF).contains(&marker)
            && marker != 0xC4
            && marker != 0xC8
            && marker != 0xCC
            && payload.len() >= 5
        {
            let h = u16be(payload, 1).unwrap_or(0) as u32;
            let w = u16be(payload, 3).unwrap_or(0) as u32;
            if w != 0 && h != 0 {
                width = w;
                height = h;
            }
        }
        at += seglen;
        if marker == 0xDA {
            if !has_eoi(data) {
                return refuse("COVER_TRUNCATED", "no EOI after SOS");
            }
            break;
        }
    }
    if width == 0 || height == 0 {
        return refuse("COVER_DIMENSION_UNREADABLE", "no SOF marker");
    }
    geometry(width, height)?;
    if orientation != 1 {
        return refuse(
            "COVER_EXIF_ORIENTATION_FORBIDDEN",
            format!("EXIF orientation {orientation} (identity only)"),
        );
    }
    Ok(CoverInfo {
        format: "JPEG",
        width,
        height,
        orientation,
    })
}

fn has_eoi(data: &[u8]) -> bool {
    data.windows(2).any(|w| w == [0xFF, 0xD9])
}

/// Parse PNG chunk headers: IHDR geometry, tRNS alpha, acTL animation.
fn png_info(data: &[u8]) -> Res<CoverInfo> {
    let mut pos = 8usize;
    let mut width = 0u32;
    let mut height = 0u32;
    let mut alpha = false;
    let mut animated = false;
    let mut ended = false;
    while pos + 8 <= data.len() {
        let length = u32be(data, pos).unwrap_or(0) as usize;
        let kind = &data[pos + 4..pos + 8];
        let body = pos + 8;
        if body + length > data.len() {
            return refuse(
                "COVER_TRUNCATED",
                format!("{:?} claims {} B", String::from_utf8_lossy(kind), length),
            );
        }
        if kind == b"IHDR" && length >= 13 {
            width = u32be(data, body).unwrap_or(0);
            height = u32be(data, body + 4).unwrap_or(0);
            let colortype = data[body + 9];
            alpha = colortype == 4 || colortype == 6;
        } else if kind == b"tRNS" {
            alpha = true;
        } else if kind == b"acTL" {
            animated = true;
        } else if kind == b"IEND" {
            ended = true;
        }
        pos = body + length + 4; // skip the CRC
    }
    if width == 0 || height == 0 {
        return refuse("COVER_DIMENSION_UNREADABLE", "no IHDR");
    }
    geometry(width, height)?;
    if alpha {
        return refuse("COVER_ALPHA_FORBIDDEN", "PNG alpha/tRNS channel");
    }
    if animated {
        return refuse("COVER_ANIMATED_FORBIDDEN", "PNG acTL (APNG)");
    }
    if !ended {
        return refuse("COVER_TRUNCATED", "no IEND");
    }
    Ok(CoverInfo {
        format: "PNG",
        width,
        height,
        orientation: 1,
    })
}

fn find_sub(haystack: &[u8], needle: &[u8]) -> Option<usize> {
    haystack.windows(needle.len()).position(|w| w == needle)
}

/// Parse the RIFF chunk chain: VP8/VP8L/VP8X geometry and policy bits.
fn webp_info(data: &[u8]) -> Res<CoverInfo> {
    let mut pos = 12usize;
    let mut found = false;
    let mut width = 0u32;
    let mut height = 0u32;
    while pos + 8 <= data.len() {
        let kind = &data[pos..pos + 4];
        let length = u32le(data, pos + 4).unwrap_or(0) as usize;
        let body = pos + 8;
        if body + length > data.len() {
            return refuse(
                "COVER_TRUNCATED",
                format!("{:?} claims {} B", String::from_utf8_lossy(kind), length),
            );
        }
        let payload = &data[body..body + length];
        if kind == b"VP8X" && payload.len() >= 10 {
            let flags = payload[0];
            if flags & 0x02 != 0 {
                return refuse("COVER_ANIMATED_FORBIDDEN", "VP8X animation flag");
            }
            if flags & 0x10 != 0 {
                return refuse("COVER_ALPHA_FORBIDDEN", "VP8X alpha flag");
            }
            width = 1 + (payload[4] as u32 | (payload[5] as u32) << 8 | (payload[6] as u32) << 16);
            height =
                1 + (payload[7] as u32 | (payload[8] as u32) << 8 | (payload[9] as u32) << 16);
            found = true;
        } else if kind == b"VP8 " && payload.len() >= 10 {
            let at = match find_sub(payload, &[0x9D, 0x01, 0x2A]) {
                Some(at) => at,
                None => return refuse("COVER_DIMENSION_UNREADABLE", "VP8 start code"),
            };
            if at + 7 > payload.len() {
                return refuse("COVER_DIMENSION_UNREADABLE", "VP8 start code");
            }
            width = (payload[at + 3] as u32 | (payload[at + 4] as u32) << 8) & 0x3FFF;
            height = (payload[at + 5] as u32 | (payload[at + 6] as u32) << 8) & 0x3FFF;
            found = true;
        } else if kind == b"VP8L" && payload.len() >= 5 && payload[0] == 0x2F {
            let (b1, b2, b3, b4) = (
                payload[1] as u32,
                payload[2] as u32,
                payload[3] as u32,
                payload[4] as u32,
            );
            width = 1 + ((b1 | (b2 << 8)) & 0x3FFF);
            height = 1 + (((b2 >> 6) | (b3 << 2) | (b4 << 10)) & 0x3FFF);
            found = true;
        }
        if found {
            break;
        }
        pos = body + length + (length & 1);
    }
    if !found {
        return refuse("COVER_DIMENSION_UNREADABLE", "no VP8/VP8L/VP8X chunk");
    }
    geometry(width, height)?;
    Ok(CoverInfo {
        format: "WEBP",
        width,
        height,
        orientation: 1,
    })
}

/// Validate bytes and return [`CoverInfo`], or refuse by name.
///
/// Every check here is a header/byte check; no decoder is asked to open the
/// file until [`decode_cover_image`] has accepted it.
pub fn validate_cover_image(data: &[u8], filename: Option<&str>) -> Res<CoverInfo> {
    let fmt = sniff_format(data, filename)?;
    match fmt {
        "JPEG" => jpeg_info(data),
        "PNG" => png_info(data),
        _ => webp_info(data),
    }
}

/// Validate, then decode to native RGB rows (`rows[y][x] == (r, g, b)`).
///
/// The decoder is the owned `kin-lib` crate for the format (`lib-jpeg`,
/// `lib-png`, `lib-webp`); a decoder error is a named `COVER_DECODE_FAILED`
/// refusal, never partial rows.
pub fn decode_cover_image(
    data: &[u8],
    filename: Option<&str>,
) -> Res<(CoverInfo, Vec<Vec<(u8, u8, u8)>>)> {
    let info = validate_cover_image(data, filename)?;
    let width = info.width as usize;
    let height = info.height as usize;
    let pixels = width * height;
    let mut rgb = vec![0u8; pixels * 3];
    match info.format {
        "JPEG" => {
            // lib-jpeg 0.3.0 exact path: `info` + `rgb8_len` size the
            // caller-owned buffers, `decode_scratch_len` sizes the
            // coefficient scratch (no progressive block budget), and
            // `decode_rgb8_scratch` renders bit-exact libjpeg pixels.
            let jinfo = match jpeg::info(data) {
                Ok(jinfo) => jinfo,
                Err(error) => return refuse("COVER_DECODE_FAILED", format!("jpeg: {error:?}")),
            };
            let need = match jpeg::rgb8_len(&jinfo) {
                Some(need) => need,
                None => return refuse("COVER_DECODE_FAILED", "jpeg: bad dimensions"),
            };
            if need != rgb.len() {
                return refuse(
                    "COVER_DECODE_FAILED",
                    format!("jpeg: rgb8_len {need} disagrees with header {}", rgb.len()),
                );
            }
            let scratch_len = match jpeg::decode_scratch_len(data) {
                Ok(len) => len,
                Err(error) => return refuse("COVER_DECODE_FAILED", format!("jpeg: {error:?}")),
            };
            let mut scratch = vec![0u8; scratch_len];
            if let Err(error) = jpeg::decode_rgb8_scratch(data, &mut rgb, &mut scratch) {
                return refuse("COVER_DECODE_FAILED", format!("jpeg: {error:?}"));
            }
        }
        "PNG" => {
            let scratch_len = match png::decode_scratch_len(data) {
                Ok(len) => len,
                Err(error) => return refuse("COVER_DECODE_FAILED", format!("png: {error:?}")),
            };
            let mut rgba = vec![0u8; pixels * 4];
            let mut scratch = vec![0u8; scratch_len];
            if let Err(error) = png::decode_rgba8(data, &mut rgba, &mut scratch) {
                return refuse("COVER_DECODE_FAILED", format!("png: {error:?}"));
            }
            for i in 0..pixels {
                rgb[i * 3] = rgba[i * 4];
                rgb[i * 3 + 1] = rgba[i * 4 + 1];
                rgb[i * 3 + 2] = rgba[i * 4 + 2];
            }
        }
        _ => {
            let scratch_len = match webp::info(data) {
                Ok(wi) => match webp::scratch_len(&wi) {
                    Some(len) => len,
                    None => return refuse("COVER_DECODE_FAILED", "webp: bad dimensions"),
                },
                Err(error) => return refuse("COVER_DECODE_FAILED", format!("webp: {error:?}")),
            };
            let mut scratch = vec![0u8; scratch_len];
            if let Err(error) = webp::decode_rgb8(data, &mut rgb, &mut scratch) {
                return refuse("COVER_DECODE_FAILED", format!("webp: {error:?}"));
            }
        }
    }
    let mut rows = Vec::with_capacity(height);
    for y in 0..height {
        let mut row = Vec::with_capacity(width);
        for x in 0..width {
            let at = (y * width + x) * 3;
            row.push((rgb[at], rgb[at + 1], rgb[at + 2]));
        }
        rows.push(row);
    }
    if rows.len() != height || rows.iter().any(|r| r.len() != width) {
        return refuse("COVER_DECODE_FAILED", "decoded size disagrees with header");
    }
    Ok((info, rows))
}
