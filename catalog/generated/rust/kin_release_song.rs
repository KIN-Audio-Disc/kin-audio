// Generated from catalog/schema/kin-release-song-1.json; do not edit.
// Authority: catalog/schema/kin-release-song-1.json ($id kin-release-song/1).
// no_std-compatible: no allocator, no std imports, borrowed data only.
#![allow(dead_code)]

pub const SCHEMA_ID: &str = "kin-release-song/1";

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum AudioCodec {
    None,
    Mp3,
    Wav,
    Flac,
    Aac,
    Opus,
    Vorbis,
    Alac,
}

impl AudioCodec {
    pub const fn as_str(self) -> &'static str {
        match self {
            AudioCodec::None => "NONE",
            AudioCodec::Mp3 => "MP3",
            AudioCodec::Wav => "WAV",
            AudioCodec::Flac => "FLAC",
            AudioCodec::Aac => "AAC",
            AudioCodec::Opus => "OPUS",
            AudioCodec::Vorbis => "VORBIS",
            AudioCodec::Alac => "ALAC",
        }
    }

    pub fn from_str(value: &str) -> Option<Self> {
        match value {
            "NONE" => Some(AudioCodec::None),
            "MP3" => Some(AudioCodec::Mp3),
            "WAV" => Some(AudioCodec::Wav),
            "FLAC" => Some(AudioCodec::Flac),
            "AAC" => Some(AudioCodec::Aac),
            "OPUS" => Some(AudioCodec::Opus),
            "VORBIS" => Some(AudioCodec::Vorbis),
            "ALAC" => Some(AudioCodec::Alac),
            _ => None,
        }
    }
}

#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum BitsPerSample {
    Bits8 = 8,
    Bits16 = 16,
    Bits24 = 24,
    Bits32 = 32,
}

impl BitsPerSample {
    pub const fn as_value(self) -> u8 {
        self as u8
    }

    pub const fn from_value(value: u8) -> Option<Self> {
        match value {
            8 => Some(BitsPerSample::Bits8),
            16 => Some(BitsPerSample::Bits16),
            24 => Some(BitsPerSample::Bits24),
            32 => Some(BitsPerSample::Bits32),
            _ => None,
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum CreditRole {
    Producer,
    Writer,
    User,
}

impl CreditRole {
    pub const fn as_str(self) -> &'static str {
        match self {
            CreditRole::Producer => "PRODUCER",
            CreditRole::Writer => "WRITER",
            CreditRole::User => "USER",
        }
    }

    pub fn from_str(value: &str) -> Option<Self> {
        match value {
            "PRODUCER" => Some(CreditRole::Producer),
            "WRITER" => Some(CreditRole::Writer),
            "USER" => Some(CreditRole::User),
            _ => None,
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum CoverArtKind {
    Medallion,
    Tile,
}

impl CoverArtKind {
    pub const fn as_str(self) -> &'static str {
        match self {
            CoverArtKind::Medallion => "MEDALLION",
            CoverArtKind::Tile => "TILE",
        }
    }

    pub fn from_str(value: &str) -> Option<Self> {
        match value {
            "MEDALLION" => Some(CoverArtKind::Medallion),
            "TILE" => Some(CoverArtKind::Tile),
            _ => None,
        }
    }
}

pub const CANON_COVER_ART_FMT: u8 = 1;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CanonText<'a> {
    pub canon: &'a str,
    pub fold: &'a str,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CanonCoverArt<'a> {
    pub kind: CoverArtKind,
    pub sha256: &'a str,
    pub w: i64,
    pub h: i64,
    pub fmt: u8,
    pub bytes: i64,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CanonReleased {
    pub y: u16,
    pub m: u8,
    pub d: u8,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CanonCover<'a> {
    pub sha256: &'a str,
    pub art: &'a [CanonCoverArt<'a>],
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CanonArtist<'a> {
    pub name: CanonText<'a>,
    pub order: u64,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CanonCredit<'a> {
    pub role: CreditRole,
    pub role_name: Option<CanonText<'a>>,
    pub name: CanonText<'a>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CanonIdentifiers<'a> {
    pub isrc: Option<&'a str>,
    pub iswc: Option<&'a str>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CanonAudio<'a> {
    pub codec: AudioCodec,
    pub channels: u8,
    pub sample_rate_hz: u32,
    pub bits_per_sample: Option<BitsPerSample>,
    pub asset_id: u32,
    pub sha256: Option<&'a str>,
    pub key: Option<&'a str>,
    pub bytes: Option<u64>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CanonSourceRef<'a> {
    pub system: &'a str,
    pub key: &'a str,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CanonId3<'a> {
    pub id: &'a str,
    pub encoding: u8,
    pub language: &'a str,
    pub description: &'a str,
    pub flags: u8,
    pub value_base64: &'a str,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CanonProvenance<'a> {
    pub source_refs: &'a [CanonSourceRef<'a>],
    pub id3: &'a [CanonId3<'a>],
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CanonCustom<'a> {
    pub name: &'a str,
    pub value: &'a str,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct KinSong<'a> {
    pub release_id: u32,
    pub track_no: u16,
    pub title: CanonText<'a>,
    pub line: CanonText<'a>,
    pub duration_s: u64,
    pub artists: &'a [CanonArtist<'a>],
    pub credits: &'a [CanonCredit<'a>],
    pub tags: &'a [&'a str],
    pub identifiers: CanonIdentifiers<'a>,
    pub audio: CanonAudio<'a>,
    pub provenance: CanonProvenance<'a>,
    pub custom: Option<&'a [CanonCustom<'a>]>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct KinRelease<'a> {
    pub release_id: u32,
    pub title: CanonText<'a>,
    pub display_artist: CanonText<'a>,
    pub label: Option<CanonText<'a>>,
    pub released: Option<CanonReleased>,
    pub cover: Option<CanonCover<'a>>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct KinReleaseSong<'a> {
    pub schema: &'a str,
    pub release: KinRelease<'a>,
    pub songs: &'a [KinSong<'a>],
}
