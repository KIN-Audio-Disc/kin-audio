//! ID3 → canonical `kin-release-song/1` mapper.
//!
//! Port of the retired `catalog/src/ingest.py`. Identity comes only from the
//! caller's explicit `release_id`/`track_no` pins: never from TRCK, a path, a
//! digest, an ISRC or an ID3v1 track ordinal. Every source datum that cannot
//! be projected safely is reported as a named loss; a document that still
//! fails the authority refuses as a whole with named refusals.

use crate::fold::fold;
use crate::project::release_song_schema;
use crate::validate::validate;
use crate::value::{py_eq_int, py_truthy, J};

const V1_IDS: &[&str] = &["VTI2", "VTP1", "VALB", "VYER", "VCOM", "VTRK", "VGEN"];

#[derive(Clone, Debug, Default)]
pub struct IngestParams {
    pub release_id: Option<i64>,
    pub track_no: Option<i64>,
    pub duration_s: Option<i64>,
    pub channels: Option<i64>,
    pub sample_rate_hz: Option<i64>,
    pub allow_v1: bool,
    pub cover_art_json: Option<J>,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct IngestRefusal {
    pub refusals: Vec<String>,
    pub codes: Vec<String>,
}

impl IngestRefusal {
    pub fn new(refusals: Vec<String>) -> Self {
        let mut codes: Vec<String> = Vec::new();
        for row in &refusals {
            let token = row
                .split(' ')
                .next()
                .unwrap_or(row)
                .trim_end_matches(':');
            if !codes.iter().any(|code| code == token) {
                codes.push(token.to_string());
            }
        }
        Self { refusals, codes }
    }
}

impl std::fmt::Display for IngestRefusal {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "{}", self.codes.join(", "))
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum IngestError {
    Id3(id3::Refusal),
    Refusal(IngestRefusal),
}

impl IngestError {
    /// The code string the CLI prints after `REFUSAL <path>: `.
    pub fn refusal_codes(&self) -> String {
        match self {
            IngestError::Id3(refusal) => refusal.code_str().to_string(),
            IngestError::Refusal(refusal) => refusal.codes.join(", "),
        }
    }
}

impl std::fmt::Display for IngestError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            IngestError::Id3(refusal) => write!(f, "{}", refusal.code_str()),
            IngestError::Refusal(refusal) => write!(f, "{}", refusal.codes.join(", ")),
        }
    }
}

impl std::error::Error for IngestError {}

fn add_loss(losses: &mut Vec<String>, code: &str) {
    if !losses.iter().any(|item| item == code) {
        losses.push(code.to_string());
    }
}

fn hex_lower(bytes: &[u8]) -> String {
    let mut out = String::with_capacity(bytes.len() * 2);
    for byte in bytes {
        out.push_str(&format!("{byte:02x}"));
    }
    out
}

fn base64_text(bytes: &[u8]) -> String {
    let mut out = vec![0u8; base64::encode_len(bytes.len())];
    match base64::encode(bytes, &mut out) {
        Ok(written) => {
            out.truncate(written);
            String::from_utf8(out).unwrap_or_default()
        }
        Err(_) => String::new(),
    }
}

fn is_py_space(ch: char) -> bool {
    ch.is_whitespace() || matches!(ch, '\u{001C}'..='\u{001F}')
}

fn py_strip(text: &str) -> &str {
    text.trim_matches(is_py_space)
}

fn missing_pin(message: &str) -> IngestError {
    IngestError::Refusal(IngestRefusal::new(vec![format!("MISSING_PIN: {message}")]))
}

fn text_object(canon: &str) -> Result<J, IngestError> {
    match fold(canon) {
        Ok(folded) => Ok(J::object(vec![
            ("canon", J::str(canon)),
            ("fold", J::str(folded)),
        ])),
        Err(refusal) => Err(IngestError::Refusal(IngestRefusal::new(vec![format!(
            "{} $.text: {}",
            refusal.code, refusal.detail
        )]))),
    }
}

fn values(frame: &id3::Frame) -> Result<Vec<String>, IngestError> {
    let parts = id3::text_split(&frame.value, frame.encoding).map_err(IngestError::Id3)?;
    let mut out = Vec::new();
    for raw in parts {
        let text = id3::decode_text(raw, frame.encoding).map_err(IngestError::Id3)?;
        if !text.is_empty() {
            out.push(text);
        }
    }
    Ok(out)
}

fn first_value(frames: &[id3::Frame], ids: &[&str]) -> Result<Option<String>, IngestError> {
    for frame in frames {
        if ids.contains(&frame.id.as_str()) {
            let decoded = values(frame)?;
            if let Some(first) = decoded.into_iter().next() {
                return Ok(Some(first));
            }
        }
    }
    Ok(None)
}

fn all_values(frames: &[id3::Frame], ids: &[&str]) -> Result<Vec<String>, IngestError> {
    let mut out = Vec::new();
    for frame in frames {
        if ids.contains(&frame.id.as_str()) {
            out.extend(values(frame)?);
        }
    }
    Ok(out)
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct DateValue {
    y: i64,
    m: i64,
    d: i64,
}

impl DateValue {
    fn to_json(self) -> J {
        J::object(vec![
            ("y", J::int(self.y)),
            ("m", J::int(self.m)),
            ("d", J::int(self.d)),
        ])
    }
}

/// Only a full YYYY-MM-DD date is authoritative; never invent m/d.
fn parse_date(raw: Option<&str>) -> Option<DateValue> {
    let raw = raw?;
    if raw.is_empty() {
        return None;
    }
    let stripped = py_strip(raw);
    let chars: Vec<char> = stripped.chars().collect();
    if chars.len() != 10 || chars[4] != '-' || chars[7] != '-' {
        return None;
    }
    let digits = [0usize, 1, 2, 3, 5, 6, 8, 9];
    for index in digits {
        if !chars[index].is_ascii_digit() {
            return None;
        }
    }
    let part = |start: usize, end: usize| -> Option<i64> {
        let text: String = chars[start..end].iter().collect();
        text.parse::<i64>().ok()
    };
    let year = part(0, 4)?;
    let month = part(5, 7)?;
    let day = part(8, 10)?;
    if !(1..=12).contains(&month) || !(1..=31).contains(&day) {
        return None;
    }
    Some(DateValue {
        y: year,
        m: month,
        d: day,
    })
}

fn bad_art(message: &str) -> IngestError {
    IngestError::Refusal(IngestRefusal::new(vec![format!(
        "BAD_ART_DESCRIPTOR: {message}"
    )]))
}

fn positive_int(value: Option<&J>) -> Option<i128> {
    match value {
        Some(value) if value.is_integer() => value.as_i128().filter(|n| *n > 0),
        _ => None,
    }
}

/// Build `release.cover` from caller-supplied RGB444 descriptors. Returns
/// `(cover, unmapped)` where `unmapped` is true when no usable descriptor was
/// supplied.
fn cover(art_json: Option<&J>, image: &[u8]) -> Result<(Option<J>, bool), IngestError> {
    let art_object = match art_json {
        Some(value) if value.is_object() => value,
        _ => return Ok((None, true)),
    };
    if art_object
        .as_object()
        .map(|entries| entries.is_empty())
        .unwrap_or(true)
    {
        return Ok((None, true));
    }
    let rows = art_object.get("art").and_then(J::as_array);
    let descriptors: Vec<&J> = match rows {
        Some(items) if !items.is_empty() => items.iter().collect(),
        _ => vec![art_object],
    };
    let mut art = Vec::new();
    for descriptor in descriptors {
        if !descriptor.is_object() {
            return Err(bad_art("cover descriptor must be an object"));
        }
        let width = positive_int(descriptor.get("w"));
        let height = positive_int(descriptor.get("h"));
        let (width, height) = match (width, height) {
            (Some(w), Some(h)) => (w, h),
            _ => return Err(bad_art("positive integer w and h are required")),
        };
        let expected = 2i128
            .checked_mul(width)
            .and_then(|value| value.checked_mul(height))
            .unwrap_or(i128::MAX);
        if let Some(bytes) = descriptor.get("bytes") {
            if !py_eq_int(bytes, expected) {
                return Err(bad_art(&format!("bytes must be {expected}")));
            }
        }
        if let Some(fmt) = descriptor.get("fmt") {
            if !py_eq_int(fmt, 1) {
                return Err(bad_art("fmt must be 1 (RGB444)"));
            }
        }
        art.push(J::object(vec![
            (
                "kind",
                descriptor.get("kind").cloned().unwrap_or(J::Null),
            ),
            (
                "sha256",
                descriptor.get("sha256").cloned().unwrap_or(J::Null),
            ),
            ("w", J::Number(width.to_string())),
            ("h", J::Number(height.to_string())),
            ("fmt", J::int(1)),
            ("bytes", J::Number(expected.to_string())),
        ]));
    }
    let digest = sha256::digest(image);
    Ok((
        Some(J::object(vec![
            ("sha256", J::str(hex_lower(&digest))),
            ("art", J::Array(art)),
        ])),
        false,
    ))
}

/// Return `(canonical_document, loss_report)` or an `IngestError`.
pub fn ingest(data: &[u8], params: &IngestParams) -> Result<(J, Vec<String>), IngestError> {
    let release_id = match params.release_id {
        Some(value) if value >= 1 => value,
        _ => return Err(missing_pin("release_id must be a positive integer pin")),
    };
    let track_no = match params.track_no {
        Some(value) if value >= 1 => value,
        _ => return Err(missing_pin("track_no must be a positive integer pin")),
    };
    let duration_s = match params.duration_s {
        Some(value) if value >= 1 => value,
        _ => return Err(missing_pin("duration_s must be a positive integer pin")),
    };
    let (channels, sample_rate_hz) = match (params.channels, params.sample_rate_hz) {
        (Some(channels), Some(rate)) => (channels, rate),
        _ => {
            return Err(missing_pin(
                "channels and sample_rate_hz must be integers",
            ))
        }
    };

    let document = id3::parse_id3(data).map_err(IngestError::Id3)?;
    let end = if document.v1 {
        data.len().saturating_sub(128)
    } else {
        data.len()
    };
    let audio = data.get(document.v2_end..end).unwrap_or(&[]);
    let digest = sha256::digest(audio);
    let digest_hex = hex_lower(&digest);
    let asset_id = u32::from_be_bytes([digest[0], digest[1], digest[2], digest[3]]);

    let mut losses: Vec<String> = Vec::new();
    let v2_frames: Vec<id3::Frame> = document
        .frames
        .iter()
        .filter(|frame| !V1_IDS.contains(&frame.id.as_str()))
        .cloned()
        .collect();
    let v1_frames: Vec<id3::Frame> = document
        .frames
        .iter()
        .filter(|frame| V1_IDS.contains(&frame.id.as_str()))
        .cloned()
        .collect();
    if document.v1 && !params.allow_v1 {
        add_loss(&mut losses, "UNMAPPED_ID3V1");
    }
    let mut usable = v2_frames.clone();
    if params.allow_v1 {
        usable.extend(v1_frames.iter().cloned());
    }

    let mut release = J::object(vec![("release_id", J::int(release_id))]);
    let mut song = J::object(vec![
        ("release_id", J::int(release_id)),
        ("track_no", J::int(track_no)),
        ("credits", J::Array(Vec::new())),
        ("duration_s", J::int(duration_s)),
        (
            "audio",
            J::object(vec![
                ("codec", J::str("MP3")),
                ("channels", J::int(channels)),
                ("sample_rate_hz", J::int(sample_rate_hz)),
                ("asset_id", J::uint(asset_id as u64)),
                ("sha256", J::str(digest_hex.clone())),
                ("key", J::str(format!("audio/{digest_hex}.mp3"))),
                ("bytes", J::uint(audio.len() as u64)),
            ]),
        ),
    ]);

    if let Some(title) = first_value(&usable, &["TIT2", "TT2", "VTI2"])? {
        song.set("title", text_object(&title)?);
    }
    if let Some(album) = first_value(&usable, &["TALB", "TAL", "VALB"])? {
        release.set("title", text_object(&album)?);
    }
    let artists = all_values(&usable, &["TPE1", "TP1", "VTP1"])?;
    if !artists.is_empty() {
        let mut rows = Vec::new();
        for (index, name) in artists.iter().enumerate() {
            rows.push(J::object(vec![
                ("name", text_object(name)?),
                ("order", J::int(index as i64)),
            ]));
        }
        song.set("artists", J::Array(rows));
        song.set("line", text_object(&artists[0])?);
    }
    let mut display_artist = first_value(&v2_frames, &["TPE2", "TP2"])?;
    if display_artist.is_none() && !artists.is_empty() {
        display_artist = Some(artists[0].clone());
        add_loss(&mut losses, "UNMAPPED_TPE2");
    }
    if let Some(display_artist) = display_artist {
        release.set("display_artist", text_object(&display_artist)?);
    }

    let tdrc_raw = first_value(&v2_frames, &["TDRC"])?;
    let year_raw = first_value(&usable, &["TYER", "TYE", "VYER"])?;
    let tdrc = parse_date(tdrc_raw.as_deref());
    let year = parse_date(year_raw.as_deref());
    if let (Some(tdrc), Some(year)) = (tdrc, year) {
        if tdrc.y != year.y {
            return Err(IngestError::Refusal(IngestRefusal::new(vec![format!(
                "AMBIGUOUS_DATE TDRC year {} disagrees with TYER year {}",
                tdrc.y, year.y
            )])));
        }
    }
    let released = tdrc.or(year);
    if let Some(date) = released {
        release.set("released", date.to_json());
    } else {
        for raw in [&tdrc_raw, &year_raw] {
            if let Some(text) = raw {
                if py_truthy(&J::String(text.clone())) {
                    add_loss(&mut losses, "UNMAPPED_TDRC");
                }
            }
        }
    }

    let mut tags: Vec<String> = Vec::new();
    for term in all_values(&usable, &["TCON", "TCO", "VGEN"])? {
        match fold(&term) {
            Ok(folded) => {
                if !folded.is_empty() && !tags.contains(&folded) {
                    tags.push(folded);
                }
            }
            Err(_) => add_loss(&mut losses, "UNMAPPED_TAG"),
        }
    }
    song.set(
        "tags",
        J::Array(tags.into_iter().map(J::String).collect()),
    );

    let mut identifiers = J::object(Vec::new());
    if let Some(isrc) = first_value(&v2_frames, &["TSRC", "TRC"])? {
        identifiers.set("isrc", J::str(py_strip(&isrc)));
    }
    song.set("identifiers", identifiers);

    let mut id3_rows = Vec::new();
    for frame in &v2_frames {
        id3_rows.push(J::object(vec![
            ("id", J::str(&frame.id)),
            ("encoding", J::int(frame.encoding as i64)),
            ("language", J::str(&frame.language)),
            ("description", J::str(&frame.description)),
            ("flags", J::int(frame.flags as i64)),
            ("value_base64", J::str(base64_text(&frame.value))),
        ]));
    }
    song.set(
        "provenance",
        J::object(vec![
            (
                "source_refs",
                J::Array(vec![
                    J::object(vec![
                        ("system", J::str("pin")),
                        ("key", J::str(format!("release_id={release_id}"))),
                    ]),
                    J::object(vec![
                        ("system", J::str("pin")),
                        ("key", J::str(format!("track_no={track_no}"))),
                    ]),
                ]),
            ),
            ("id3", J::Array(id3_rows)),
        ]),
    );

    let mut custom_rows = Vec::new();
    for frame in &v2_frames {
        if frame.id != "TXXX" && frame.id != "TXX" {
            continue;
        }
        let name = match fold(&frame.description) {
            Ok(name) => name,
            Err(_) => {
                add_loss(&mut losses, "UNMAPPED_TXXX");
                continue;
            }
        };
        let value = id3::decode_text(&frame.value, frame.encoding).map_err(IngestError::Id3)?;
        custom_rows.push(J::object(vec![
            ("name", J::str(name)),
            ("value", J::str(value)),
        ]));
    }
    if !custom_rows.is_empty() {
        song.set("custom", J::Array(custom_rows));
    }

    for frame in &usable {
        match frame.id.as_str() {
            "COMM" | "COM" | "VCOM" => add_loss(&mut losses, "UNMAPPED_COMM"),
            "POPM" | "POP" => add_loss(&mut losses, "UNMAPPED_POPM"),
            "TRCK" | "TRK" | "VTRK" => add_loss(&mut losses, "AMBIGUOUS_TRACK_KEY"),
            _ => {}
        }
    }

    let apic_frames: Vec<&id3::Frame> = v2_frames
        .iter()
        .filter(|frame| matches!(frame.id.as_str(), "APIC" | "PIC"))
        .collect();
    if !apic_frames.is_empty() {
        let (cover_value, unmapped) = cover(params.cover_art_json.as_ref(), &apic_frames[0].value)?;
        if unmapped || cover_value.is_none() {
            add_loss(&mut losses, "UNMAPPED_APIC");
        } else if let Some(cover_value) = cover_value {
            release.set("cover", cover_value);
        }
        if apic_frames.len() > 1 {
            add_loss(&mut losses, "UNMAPPED_APIC");
        }
    }

    let doc = J::object(vec![
        ("schema", J::str("kin-release-song/1")),
        ("release", release),
        ("songs", J::Array(vec![song])),
    ]);
    let refusals = validate(release_song_schema(), &doc, None).map_err(|error| {
        IngestError::Refusal(IngestRefusal::new(vec![error.to_string()]))
    })?;
    if !refusals.is_empty() {
        return Err(IngestError::Refusal(IngestRefusal::new(refusals)));
    }
    Ok((doc, losses))
}
