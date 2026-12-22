//! The pica v3 wire packer (`CATALOG.md` §6-§7.6).
//!
//! Port of the retired `picapack.pack_master`: deterministic pack, byte-identical
//! output for the same master, every refusal named. The wire is v3: one 12-byte
//! `AUDIO` frame `0x000A` per record (no `0x000B`), explicit `NONE` emits codec 0
//! with all-zero fields.

use std::collections::BTreeMap;

use json::Value;

use crate::audio;
use crate::cover::{self, pack_error, PackError, ART_ENTRY_LEN, ART_FMT_RGB444, ART_KINDS};
use crate::fold::{fold, py_repr};
use crate::jsonutil::{
    as_array, as_object, get, get_int_or_zero, get_str, py_int, py_str, truthy,
};

/// Wire magic.
pub const MAGIC: &[u8; 4] = b"PICA";
/// Wire version (v3).
pub const VERSION: u16 = 3;
/// Header size in bytes (44 + 4-byte CRC).
pub const HEADER_SIZE: u32 = 48;
/// Fixed record core size.
pub const CORE_SIZE: usize = 36;

/// Frame ids (`CATALOG.md` §7).
pub const F_ARTIST: u16 = 0x0001;
pub const F_CREDIT: u16 = 0x0002;
pub const F_LABEL: u16 = 0x0003;
pub const F_RELEASED: u16 = 0x0004;
pub const F_ISRC: u16 = 0x0005;
pub const F_ISWC: u16 = 0x0006;
pub const F_TAGS: u16 = 0x0007;
pub const F_USER: u16 = 0x0008;
/// `0x0009` (THUMB) is BURNED; `AUDIO` takes the next free id.
pub const F_AUDIO: u16 = 0x000A;

/// Default credit roles.
pub const DEFAULT_ROLES: [&str; 2] = ["PRODUCER", "WRITER"];

/// Default pack budget: 8 MiB storage policy cap (`docs/BUDGET.md` §1).
pub const DEFAULT_BUDGET: u64 = 8_388_608;

pub fn u16le(v: u16) -> [u8; 2] {
    v.to_le_bytes()
}

pub fn u32le(v: u32) -> [u8; 4] {
    v.to_le_bytes()
}

/// IEEE CRC-32 over the header (through `lib-deflate`).
pub fn crc32_ieee(data: &[u8]) -> u32 {
    deflate::crc32(data)
}

/// First-use order over records sorted by id (deterministic).
#[derive(Default)]
pub struct StringTable {
    pub items: Vec<String>,
    index: BTreeMap<String, u32>,
}

impl StringTable {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn intern(&mut self, s: &str) -> u32 {
        if let Some(&at) = self.index.get(s) {
            return at;
        }
        let at = self.items.len() as u32;
        self.index.insert(s.to_string(), at);
        self.items.push(s.to_string());
        at
    }

    pub fn emit(&self) -> Result<Vec<u8>, PackError> {
        let mut out = Vec::new();
        out.extend_from_slice(&u32le(self.items.len() as u32));
        for s in &self.items {
            let canon = s.as_bytes();
            let f = fold(s)?;
            if canon.len() > 0xFFFF || f.len() > 0xFFFF {
                return pack_error(format!("string too long: {}", py_repr(s)));
            }
            out.extend_from_slice(&u16le(canon.len() as u16));
            out.extend_from_slice(canon);
            out.extend_from_slice(&u16le(f.len() as u16));
            out.extend_from_slice(f.as_bytes());
        }
        Ok(out)
    }
}

/// ISRC: 12 alphanumeric characters (ISO 3901).
pub fn valid_isrc(v: &str) -> bool {
    v.len() == 12
        && v.bytes()
            .all(|c| c.is_ascii_digit() || c.is_ascii_uppercase() || c.is_ascii_lowercase())
}

/// ISWC: `T` (or `t`) followed by 10 digits.
pub fn valid_iswc(v: &str) -> bool {
    v.len() == 11
        && (v.as_bytes()[0] == b'T' || v.as_bytes()[0] == b't')
        && v.as_bytes()[1..].iter().all(|c| c.is_ascii_digit())
}

/// Pack the release-art section at `start`; return `(blob, next offset)`.
///
/// The table's length is fixed by the release count, so payload offsets are
/// computable before a descriptor is written. No art means no section at all
/// (not an empty table): the next offset is then `start`.
pub fn pack_art_section(
    art_by_release: &BTreeMap<i64, Vec<(u16, u32, Vec<u8>)>>,
    start: u32,
) -> (Vec<u8>, u32) {
    let ids: Vec<i64> = art_by_release.keys().copied().collect();
    let mut payload_at = start + 4 + (ART_ENTRY_LEN as u32) * (ids.len() as u32);
    let mut art_blob: Vec<u8> = Vec::new();
    if !ids.is_empty() {
        art_blob.extend_from_slice(&u32le(ids.len() as u32));
        let mut body: Vec<u8> = Vec::new();
        for rid in &ids {
            let mut entry: Vec<u8> = Vec::new();
            entry.extend_from_slice(&u32le(*rid as u32));
            for (kind, edge, payload) in &art_by_release[rid] {
                let _ = kind;
                entry.extend_from_slice(&u32le(payload_at));
                entry.extend_from_slice(&u32le(payload.len() as u32));
                entry.extend_from_slice(&u16le(*edge as u16));
                entry.extend_from_slice(&u16le(*edge as u16));
                entry.extend_from_slice(&u16le(ART_FMT_RGB444));
                entry.extend_from_slice(&u16le(0));
                payload_at += payload.len() as u32;
                body.extend_from_slice(payload);
            }
            debug_assert_eq!(entry.len(), ART_ENTRY_LEN);
            art_blob.extend_from_slice(&entry);
        }
        art_blob.extend_from_slice(&body);
    }
    let next = start + art_blob.len() as u32;
    (art_blob, next)
}

/// Section sizes and census of one pack (the `report()` input).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Sections {
    pub header: u64,
    pub vocabulary: u64,
    pub roles: u64,
    pub strings: u64,
    pub art: u64,
    pub records_frames: u64,
    pub total: u64,
    /// `((codec, channels, bits, rate, declared), records)`, sorted.
    pub audio_census: Vec<((u16, u8, u8, u32, bool), u64)>,
    pub art_releases: u64,
    pub art_payload: u64,
    pub art_medallion: u64,
    pub art_tile: u64,
}

fn ascii_bytes(s: &str) -> Vec<u8> {
    s.as_bytes().to_vec()
}

/// Pack one master into a v3 wire image.
pub fn pack_master(master: &Value, budget: u64) -> Result<(Vec<u8>, Sections), PackError> {
    let vocab: Vec<String> = as_array(get(master, "vocabulary"))
        .iter()
        .map(|v| match v {
            Value::String(s) => s.clone(),
            other => py_str(other),
        })
        .collect();
    let roles: Vec<String> = match get(master, "roles") {
        Some(Value::Array(items)) => items
            .iter()
            .map(|v| match v {
                Value::String(s) => s.clone(),
                other => py_str(other),
            })
            .collect(),
        _ => DEFAULT_ROLES.iter().map(|s| s.to_string()).collect(),
    };
    let mut releases: BTreeMap<i64, &Value> = BTreeMap::new();
    for r in as_array(get(master, "releases")) {
        let id = get(r, "id").and_then(py_int).unwrap_or(0);
        releases.insert(id, r);
    }
    let mut tracks: Vec<&Value> = as_array(get(master, "tracks")).iter().collect();
    tracks.sort_by_key(|t| get(t, "id").and_then(py_int).unwrap_or(0));

    // Content-addressed covers, one per release.
    let mut art_by_release: BTreeMap<i64, Vec<(u16, u32, Vec<u8>)>> = BTreeMap::new();
    let assets_value = get(master, "assets");
    let assets_present = !matches!(assets_value, None | Some(Value::Null));
    let asset_strings: Vec<String> = match assets_value {
        Some(Value::Array(items)) => items
            .iter()
            .filter_map(|v| match v {
                Value::String(s) => Some(s.clone()),
                _ => None,
            })
            .collect(),
        _ => Vec::new(),
    };
    for (rid, release) in &releases {
        let sha = match get(release, "cover_sha256") {
            Some(Value::String(s)) if !s.is_empty() => s.clone(),
            _ => continue,
        };
        cover::validate_cover_hash(&sha)?;
        if assets_present && !asset_strings.iter().any(|a| a == &sha) {
            return pack_error(format!(
                "cover asset hash {} on release {} has no row in assets",
                py_repr(&sha),
                rid
            ));
        }
        art_by_release.insert(*rid, cover::art_payloads(&sha)?);
    }

    if vocab.len() > 0xFFFF || roles.len() > 0xFFFF {
        return pack_error("vocabulary/role table too large");
    }
    {
        let mut seen: Vec<&String> = vocab.iter().collect();
        seen.sort();
        seen.dedup();
        if seen.len() != vocab.len() {
            return pack_error("duplicate vocabulary entry");
        }
    }
    for v in &vocab {
        fold(v)?;
    }

    let mut last_id: Option<i64> = None;
    for t in &tracks {
        let id = get(t, "id").and_then(py_int).unwrap_or(0);
        if let Some(last) = last_id {
            if id <= last {
                return pack_error(format!("track ids not strictly increasing at {id}"));
            }
        }
        last_id = Some(id);
    }

    // Duplicate ISRC detection (uppercased).
    let mut seen_isrc: Vec<(String, i64)> = Vec::new();
    for t in &tracks {
        if let Some(isrc) = get_str(t, "isrc") {
            if !isrc.is_empty() {
                let key = isrc.to_ascii_uppercase();
                if let Some((_, other)) = seen_isrc.iter().find(|(k, _)| k == &key) {
                    let tid = get(t, "id").and_then(py_int).unwrap_or(0);
                    return pack_error(format!(
                        "duplicate ISRC {} (tracks {} and {})",
                        py_repr(&isrc),
                        other,
                        tid
                    ));
                }
                let tid = get(t, "id").and_then(py_int).unwrap_or(0);
                seen_isrc.push((key, tid));
            }
        }
    }

    let mut strings = StringTable::new();
    let mut prepared: Vec<([u8; CORE_SIZE], Vec<u8>)> = Vec::new();
    let mut audio_census: BTreeMap<(u16, u8, u8, u32, bool), u64> = BTreeMap::new();

    for t in &tracks {
        let tid = get(t, "id").and_then(py_int).unwrap_or(0);
        // Integrity: release resolution, duration, identifiers, tags, roles.
        let album_id = get(t, "album_id").and_then(py_int).unwrap_or(0);
        if !releases.contains_key(&album_id) {
            return pack_error(format!(
                "track {} points at missing release {}",
                tid, album_id
            ));
        }
        if !truthy(get(t, "duration_s")) {
            return pack_error(format!("track {tid} has empty duration"));
        }
        if let Some(isrc) = get_str(t, "isrc") {
            if !isrc.is_empty() && !valid_isrc(&isrc) {
                return pack_error(format!(
                    "malformed ISRC {} on track {tid}",
                    py_repr(&isrc)
                ));
            }
        }
        if let Some(iswc) = get_str(t, "iswc") {
            if !iswc.is_empty() && !valid_iswc(&iswc) {
                return pack_error(format!(
                    "malformed ISWC {} on track {tid}",
                    py_repr(&iswc)
                ));
            }
        }
        for tag in as_array(get(t, "tags")) {
            let tag = match tag {
                Value::String(s) => s.clone(),
                other => py_str(other),
            };
            if !vocab.iter().any(|v| v == &tag) {
                return pack_error(format!(
                    "tag {} on track {tid} outside the vocabulary",
                    py_repr(&tag)
                ));
            }
        }
        let mut credits: Vec<(String, String)> = Vec::new();
        for c in as_array(get(t, "credits")) {
            let role = get_str(c, "role").unwrap_or_default();
            let name = get_str(c, "name").unwrap_or_default();
            if !roles.iter().any(|r| r == &role) {
                return pack_error(format!(
                    "unknown credit role {} on track {tid}",
                    py_repr(&role)
                ));
            }
            credits.push((role, name));
        }
        // Authoring-path gates: rights shares and asset membership.
        let rights = as_array(get(t, "rights"));
        if !rights.is_empty() {
            let mut total = 0i64;
            for r in rights {
                total += get(r, "share").and_then(py_int).unwrap_or(0);
            }
            if total != 100 {
                return pack_error(format!(
                    "rights shares on track {tid} sum to {total}, want 100"
                ));
            }
        }
        let audio_sha = get_str(t, "audio_sha256").filter(|s| !s.is_empty());
        if let Some(sha) = &audio_sha {
            let in_assets = match assets_value {
                Some(Value::Array(items)) => items
                    .iter()
                    .any(|a| matches!(a, Value::String(s) if s == sha)),
                _ => false,
            };
            if !in_assets {
                return pack_error(format!(
                    "asset hash {} on track {tid} has no row in assets",
                    py_repr(sha)
                ));
            }
            let expected = u32::from_str_radix(&sha[..8], 16).unwrap_or(0);
            if expected == 0 {
                return pack_error(format!(
                    "asset hash {} on track {tid} begins 00000000: it cannot name a \
                     non-zero asset id",
                    py_repr(sha)
                ));
            }
            let claimed = get_int_or_zero(t, "audio") as u32;
            if claimed != expected {
                return pack_error(format!(
                    "track {tid} carries audio asset id {claimed} but its hash {} names {expected} \
                     (the id is the hash's first four bytes)",
                    format!("{}...", &sha[..8])
                ));
            }
        }

        let title = get_str(t, "title").unwrap_or_default();
        let title_sid = strings.intern(&title);
        let line = get_str(t, "line").unwrap_or_default();
        let line_sid = strings.intern(&line);
        let mut artist_sids: Vec<u32> = Vec::new();
        for a in as_array(get(t, "artists")) {
            let name = match a {
                Value::String(s) => s.clone(),
                other => py_str(other),
            };
            artist_sids.push(strings.intern(&name));
        }
        let mut credit_list: Vec<(u8, u32)> = Vec::new();
        for (role, name) in &credits {
            let role_index = roles.iter().position(|r| r == role).unwrap_or(0) as u8;
            credit_list.push((role_index, strings.intern(name)));
        }
        let label_sid = match get(t, "label") {
            Some(v) if truthy(Some(v)) => Some(strings.intern(&get_str(t, "label").unwrap_or_default())),
            _ => None,
        };

        let mut frames: Vec<u8> = Vec::new();
        let mut nframes: u16 = 0;
        let mut add_frame = |fid: u16, payload: &[u8]| {
            frames.extend_from_slice(&u16le(fid));
            frames.extend_from_slice(&u16le(payload.len() as u16));
            frames.extend_from_slice(payload);
            nframes += 1;
        };

        for sid in &artist_sids {
            add_frame(F_ARTIST, &u32le(*sid));
        }
        for (role, sid) in &credit_list {
            let mut payload = vec![*role, 0u8];
            payload.extend_from_slice(&u32le(*sid));
            add_frame(F_CREDIT, &payload);
        }
        if let Some(sid) = label_sid {
            add_frame(F_LABEL, &u32le(sid));
        }
        if truthy(get(t, "released")) {
            let r = get(t, "released").unwrap();
            let y = get(r, "y").and_then(py_int).unwrap_or(0) as u16;
            let m = get(r, "m").and_then(py_int).unwrap_or(0) as u8;
            let d = get(r, "d").and_then(py_int).unwrap_or(0) as u8;
            let mut payload = Vec::new();
            payload.extend_from_slice(&u16le(y));
            payload.push(m);
            payload.push(d);
            add_frame(F_RELEASED, &payload);
        }
        if let Some(isrc) = get_str(t, "isrc") {
            if !isrc.is_empty() {
                add_frame(F_ISRC, &ascii_bytes(&isrc.to_ascii_uppercase()));
            }
        }
        if let Some(iswc) = get_str(t, "iswc") {
            if !iswc.is_empty() {
                add_frame(F_ISWC, &ascii_bytes(&iswc.to_ascii_uppercase()));
            }
        }
        let tags: Vec<String> = as_array(get(t, "tags"))
            .iter()
            .map(|v| match v {
                Value::String(s) => s.clone(),
                other => py_str(other),
            })
            .collect();
        if !tags.is_empty() {
            let mask_len = (vocab.len() + 7) / 8;
            let mut mask = vec![0u8; mask_len];
            for tag in &tags {
                if let Some(i) = vocab.iter().position(|v| v == tag) {
                    mask[i / 8] |= 1 << (i % 8);
                }
            }
            add_frame(F_TAGS, &mask);
        }
        if let Some(custom) = get(t, "custom") {
            let mut keys: Vec<String> = as_object(custom)
                .iter()
                .map(|(k, _)| k.clone())
                .collect();
            keys.sort();
            for key in keys {
                let name = fold(&key)?;
                let value = py_str(get(custom, &key).unwrap_or(&Value::Null));
                if name.is_empty() || name.len() > 255 {
                    return pack_error(format!("custom field name out of range on track {tid}"));
                }
                let mut payload = vec![name.len() as u8];
                payload.extend_from_slice(name.as_bytes());
                payload.extend_from_slice(value.as_bytes());
                add_frame(F_USER, &payload);
            }
        }

        // AUDIO (§7.6): one non-repeatable 12-byte frame per record.
        let descriptor = audio::audio_descriptor(t)?;
        add_frame(F_AUDIO, &audio::audio_payload(&descriptor));
        *audio_census
            .entry((
                descriptor.codec,
                descriptor.channels,
                descriptor.bits,
                descriptor.rate,
                descriptor.declared,
            ))
            .or_insert(0) += 1;

        let track_no = get_int_or_zero(t, "track_no") as u16;
        let duration_s = get(t, "duration_s").and_then(py_int).unwrap_or(0) as u32;
        let artist_id = get_int_or_zero(t, "artist_id") as u32;
        let art = get_int_or_zero(t, "art") as u32;
        let audio_asset = get_int_or_zero(t, "audio") as u32;

        let mut core = Vec::with_capacity(CORE_SIZE);
        core.extend_from_slice(&u32le(tid as u32));
        core.extend_from_slice(&u32le(title_sid));
        core.extend_from_slice(&u32le(line_sid));
        core.extend_from_slice(&u16le(track_no));
        core.extend_from_slice(&u32le(duration_s));
        core.extend_from_slice(&u32le(album_id as u32));
        core.extend_from_slice(&u32le(artist_id));
        core.extend_from_slice(&u32le(art));
        core.extend_from_slice(&u32le(audio_asset));
        core.extend_from_slice(&u16le(nframes));
        let core: [u8; CORE_SIZE] = core.try_into().expect("core is CORE_SIZE bytes");
        prepared.push((core, frames));
    }

    let mut vocab_blob: Vec<u8> = Vec::new();
    vocab_blob.extend_from_slice(&u16le(vocab.len() as u16));
    for v in &vocab {
        let f = fold(v)?;
        if f.len() > 255 {
            return pack_error(format!("vocabulary entry too long: {}", py_repr(v)));
        }
        vocab_blob.push(f.len() as u8);
        vocab_blob.extend_from_slice(f.as_bytes());
    }
    let mut roles_blob: Vec<u8> = Vec::new();
    roles_blob.extend_from_slice(&u16le(roles.len() as u16));
    for r in &roles {
        let f = fold(r)?;
        if f.len() > 255 {
            return pack_error(format!("role name too long: {}", py_repr(r)));
        }
        roles_blob.push(f.len() as u8);
        roles_blob.extend_from_slice(f.as_bytes());
    }
    let strings_blob = strings.emit()?;
    let mut records_blob: Vec<u8> = Vec::new();
    for (core, frames) in &prepared {
        records_blob.extend_from_slice(core);
        records_blob.extend_from_slice(frames);
    }

    let vocab_off = HEADER_SIZE;
    let roles_off = vocab_off + vocab_blob.len() as u32;
    let strings_off = roles_off + roles_blob.len() as u32;

    let art_off = strings_off + strings_blob.len() as u32;
    let (art_blob, records_off) = pack_art_section(&art_by_release, art_off);

    let mut art_payload_bytes: u64 = 0;
    let mut art_kind_bytes: [u64; 2] = [0, 0];
    for payloads in art_by_release.values() {
        for (kind, _edge, payload) in payloads {
            art_payload_bytes += payload.len() as u64;
            let slot = if *kind == ART_KINDS[0].0 { 0 } else { 1 };
            art_kind_bytes[slot] += payload.len() as u64;
        }
    }

    let total = records_off as u64 + records_blob.len() as u64;

    let sections = Sections {
        header: HEADER_SIZE as u64,
        vocabulary: vocab_blob.len() as u64,
        roles: roles_blob.len() as u64,
        strings: strings_blob.len() as u64,
        art: art_blob.len() as u64,
        records_frames: records_blob.len() as u64,
        total,
        audio_census: audio_census.into_iter().collect(),
        art_releases: art_by_release.len() as u64,
        art_payload: art_payload_bytes,
        art_medallion: art_kind_bytes[0],
        art_tile: art_kind_bytes[1],
    };
    if total > budget {
        return pack_error(format!("pack {total} bytes exceeds budget {budget} bytes"));
    }

    let mut head: Vec<u8> = Vec::with_capacity(HEADER_SIZE as usize);
    head.extend_from_slice(MAGIC);
    head.extend_from_slice(&u16le(VERSION));
    head.extend_from_slice(&u16le(HEADER_SIZE as u16));
    head.extend_from_slice(&u16le(vocab.len() as u16));
    head.extend_from_slice(&u16le(roles.len() as u16));
    head.extend_from_slice(&u32le(strings.items.len() as u32));
    head.extend_from_slice(&u32le(prepared.len() as u32));
    head.extend_from_slice(&u32le(vocab_off));
    head.extend_from_slice(&u32le(roles_off));
    head.extend_from_slice(&u32le(strings_off));
    head.extend_from_slice(&u32le(records_off));
    head.extend_from_slice(&u32le(total as u32));
    head.extend_from_slice(&u16le(0));
    head.extend_from_slice(&u16le(0));
    debug_assert_eq!(head.len(), 44);
    let crc = crc32_ieee(&head);
    head.extend_from_slice(&u32le(crc));

    let mut image = head;
    image.extend_from_slice(&vocab_blob);
    image.extend_from_slice(&roles_blob);
    image.extend_from_slice(&strings_blob);
    image.extend_from_slice(&art_blob);
    image.extend_from_slice(&records_blob);
    debug_assert_eq!(image.len() as u64, total);
    Ok((image, sections))
}

/// The `report()` text `picapack pack` prints.
pub fn report(sections: &Sections, budget: u64) -> String {
    let mut out = String::new();
    out.push_str("pica pack section sizes (bytes):\n");
    let rows: [(&str, u64); 7] = [
        ("header", sections.header),
        ("vocabulary", sections.vocabulary),
        ("roles", sections.roles),
        ("strings", sections.strings),
        ("art", sections.art),
        ("records+frames", sections.records_frames),
        ("total", sections.total),
    ];
    for (name, value) in rows {
        out.push_str(&format!("  {name:<14} {value}\n"));
    }
    out.push_str(&format!("  {:<14} {}\n", "budget", budget));
    out.push_str(&format!(
        "  {:<14} {} release(s), {} B of pixels\n",
        "art", sections.art_releases, sections.art_payload
    ));
    for (name, bytes, edge) in [
        ("art medallion", sections.art_medallion, ART_KINDS[0].1),
        ("art tile", sections.art_tile, ART_KINDS[1].1),
    ] {
        let unit = 2 * (edge as u64) * (edge as u64);
        out.push_str(&format!(
            "  {name:<14} {bytes} B ({} x {edge}x{edge})\n",
            bytes / unit
        ));
    }
    for ((codec, channels, bits, rate, declared), count) in &sections.audio_census {
        out.push_str(&format!(
            "  {:<14} {} record(s) x {}/{}-bit/{} Hz/{} ch ({})\n",
            "audio",
            count,
            audio::AUDIO_CODEC_NAMES
                .iter()
                .find(|(c, _)| c == codec)
                .map(|(_, n)| *n)
                .unwrap_or("?"),
            bits,
            rate,
            channels,
            if *declared {
                "declared"
            } else {
                "packer default: the master declares nothing"
            }
        ));
    }
    out
}

fn u16_at(image: &[u8], at: usize) -> Option<u16> {
    let s = image.get(at..at + 2)?;
    Some(u16::from_le_bytes([s[0], s[1]]))
}

fn u32_at(image: &[u8], at: usize) -> Option<u32> {
    let s = image.get(at..at + 4)?;
    Some(u32::from_le_bytes([s[0], s[1], s[2], s[3]]))
}

/// Absolute offset of the release art section, or `None` if there is none.
///
/// The section sits between the string table and the record section, so its
/// start is arithmetic: walk the string table. No header field, no packer
/// state — the same rule `src/catalog.c` applies at open.
pub fn art_offset_at(image: &[u8]) -> Option<usize> {
    let strings_off = u32_at(image, 28)? as usize;
    let records_off = u32_at(image, 32)? as usize;
    let mut at = strings_off;
    let count = u32_at(image, at)? as usize;
    at += 4;
    for _ in 0..count {
        let cl = u16_at(image, at)? as usize;
        at += 2 + cl;
        let fl = u16_at(image, at)? as usize;
        at += 2 + fl;
    }
    if at == records_off {
        None
    } else {
        Some(at)
    }
}

/// `(release_id, [(kind, w, h, fmt, payload), ...])` from the wire.
pub fn art_entries(image: &[u8]) -> Vec<(u32, Vec<(u16, u16, u16, u16, Vec<u8>)>)> {
    let Some(at) = art_offset_at(image) else {
        return Vec::new();
    };
    let n = u32_at(image, at).unwrap_or(0) as usize;
    let mut out = Vec::new();
    for i in 0..n {
        let e = at + 4 + i * ART_ENTRY_LEN;
        let rid = u32_at(image, e).unwrap_or(0);
        let mut kinds = Vec::new();
        for k in 0..ART_KINDS.len() {
            let d = e + 4 + k * cover::ART_DESC_LEN;
            let off = u32_at(image, d).unwrap_or(0) as usize;
            let size = u32_at(image, d + 4).unwrap_or(0) as usize;
            let w = u16_at(image, d + 8).unwrap_or(0);
            let h = u16_at(image, d + 10).unwrap_or(0);
            let fmt = u16_at(image, d + 12).unwrap_or(0);
            let payload = image
                .get(off..off + size)
                .map(|s| s.to_vec())
                .unwrap_or_default();
            kinds.push((k as u16, w, h, fmt, payload));
        }
        out.push((rid, kinds));
    }
    out
}

/// `(record_id, [frame_id, ...])` in pack order.
pub fn record_frame_ids(image: &[u8]) -> Vec<(u32, Vec<u16>)> {
    let nrec = u32_at(image, 16).unwrap_or(0) as usize;
    let mut at = u32_at(image, 32).unwrap_or(0) as usize;
    let mut out = Vec::new();
    for _ in 0..nrec {
        let rid = u32_at(image, at).unwrap_or(0);
        let nframes = u16_at(image, at + 34).unwrap_or(0) as usize;
        at += CORE_SIZE;
        let mut ids = Vec::new();
        for _ in 0..nframes {
            let fid = u16_at(image, at).unwrap_or(0);
            let size = u16_at(image, at + 2).unwrap_or(0) as usize;
            ids.push(fid);
            at += 4 + size;
        }
        out.push((rid, ids));
    }
    out
}

/// `(record_id, core_asset, [(codec, channels, bits, rate, asset), ...])`.
pub fn record_audio(
    image: &[u8],
) -> Result<Vec<(u32, u32, Vec<(u16, u8, u8, u32, u32)>)>, PackError> {
    let nrec = u32_at(image, 16).unwrap_or(0) as usize;
    let mut at = u32_at(image, 32).unwrap_or(0) as usize;
    let mut out = Vec::new();
    for _ in 0..nrec {
        let rid = u32_at(image, at).unwrap_or(0);
        let core_asset = u32_at(image, at + 30).unwrap_or(0);
        let nframes = u16_at(image, at + 34).unwrap_or(0) as usize;
        at += CORE_SIZE;
        let mut found = Vec::new();
        for _ in 0..nframes {
            let fid = u16_at(image, at).unwrap_or(0);
            let size = u16_at(image, at + 2).unwrap_or(0) as usize;
            let payload_at = at + 4;
            if fid == F_AUDIO {
                if size != audio::AUDIO_PAYLOAD_LEN as usize {
                    return pack_error(format!(
                        "record {rid} carries an AUDIO frame of {size} payload bytes, want {}",
                        audio::AUDIO_PAYLOAD_LEN
                    ));
                }
                let codec = u16_at(image, payload_at).unwrap_or(0);
                let channels = *image.get(payload_at + 2).unwrap_or(&0);
                let bits = *image.get(payload_at + 3).unwrap_or(&0);
                let rate = u32_at(image, payload_at + 4).unwrap_or(0);
                let asset = u32_at(image, payload_at + 8).unwrap_or(0);
                found.push((codec, channels, bits, rate, asset));
            }
            at += 4 + size;
        }
        out.push((rid, core_asset, found));
    }
    Ok(out)
}
