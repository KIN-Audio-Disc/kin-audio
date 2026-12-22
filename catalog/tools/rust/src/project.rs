//! Pica packer-master projection of a validated `kin-release-song/1` document.
//!
//! Port of the retired `catalog/src/project_pica.py`. Pica is a projection, not
//! an authority: this module never edits the frozen wire. It reads the
//! canonical document, verifies it with the canonical validator, and returns a
//! master tree plus named losses. Track ids are pack-local row ids (1..n),
//! never canonical identity; identity remains `(release_id, track_no)`,
//! projected as `(album_id, track_no)`.

use std::collections::BTreeSet;
use std::sync::OnceLock;

use crate::validate::validate;
use crate::value::{parse_json_str, py_repr, J};

const RELEASE_SONG_SCHEMA: &str = include_str!("../../../schema/kin-release-song-1.json");
const ROLES: &[&str] = &["PRODUCER", "WRITER"];

static SCHEMA_VALUE: OnceLock<J> = OnceLock::new();

pub fn release_song_schema() -> &'static J {
    SCHEMA_VALUE.get_or_init(|| {
        parse_json_str(RELEASE_SONG_SCHEMA).expect("embedded kin-release-song/1 schema is valid JSON")
    })
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ProjectionError {
    pub refusals: Vec<String>,
    pub codes: Vec<String>,
}

impl ProjectionError {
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

impl std::fmt::Display for ProjectionError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "{}", self.refusals.join(", "))
    }
}

impl std::error::Error for ProjectionError {}

static NULL_VALUE: J = J::Null;

fn field<'a>(value: &'a J, key: &str) -> &'a J {
    value.get(key).unwrap_or(&NULL_VALUE)
}

fn text_field<'a>(value: &'a J, key: &str) -> &'a str {
    field(value, key).as_str().unwrap_or("")
}

fn add_loss(losses: &mut Vec<String>, code: &str) {
    if !losses.iter().any(|item| item == code) {
        losses.push(code.to_string());
    }
}

fn custom_has(custom: &[(String, String)], key: &str) -> bool {
    custom.iter().any(|(name, _)| name == key)
}

fn custom_set(custom: &mut Vec<(String, String)>, key: String, value: String) {
    if let Some((_, slot)) = custom.iter_mut().find(|(name, _)| name == &key) {
        *slot = value;
    } else {
        custom.push((key, value));
    }
}

fn int_sort_key(value: &J) -> i128 {
    value.as_i128().unwrap_or(i128::MIN)
}

/// Return `(pica_packer_master, losses)` or a `ProjectionError`.
///
/// The input is verified first; a single refusal prevents any projection.
/// Losses are unique, deterministic names for data that has no lossless place
/// in the frozen packer master.
pub fn project(doc: &J) -> Result<(J, Vec<String>), ProjectionError> {
    let refusals = match validate(release_song_schema(), doc, None) {
        Ok(refusals) => refusals,
        Err(error) => return Err(ProjectionError::new(vec![error.to_string()])),
    };
    if !refusals.is_empty() {
        return Err(ProjectionError::new(refusals));
    }

    let release = field(doc, "release");
    let songs = field(doc, "songs").as_array().unwrap_or(&[]);
    let cover = match release.get("cover") {
        Some(value) if !matches!(value, J::Null) => Some(value),
        _ => None,
    };
    let mut losses: Vec<String> = Vec::new();
    let mut assets: BTreeSet<String> = BTreeSet::new();
    if let Some(cover) = cover {
        if let Some(sha256) = cover.get("sha256").and_then(J::as_str) {
            assets.insert(sha256.to_string());
        }
        // The packer derives art from a vendored RGB444 source keyed by this
        // hash. The hash is not the source image, so say so explicitly.
        add_loss(&mut losses, "ART_SOURCE_REQUIRED");
    }

    let mut vocabulary_set: BTreeSet<String> = BTreeSet::new();
    for song in songs {
        if let Some(tags) = song.get("tags").and_then(J::as_array) {
            for tag in tags {
                if let Some(text) = tag.as_str() {
                    vocabulary_set.insert(text.to_string());
                }
            }
        }
    }
    let vocabulary: Vec<J> = vocabulary_set.into_iter().map(J::String).collect();

    let mut ordered: Vec<(usize, &J)> = songs.iter().enumerate().collect();
    ordered.sort_by_key(|(_, song)| {
        (
            int_sort_key(field(song, "release_id")),
            int_sort_key(field(song, "track_no")),
        )
    });

    let mut tracks: Vec<J> = Vec::new();
    for (pack_index, (song_index, song)) in ordered.iter().enumerate() {
        let pack_id = pack_index + 1;
        let audio = field(song, "audio");
        let sha256 = audio.get("sha256").and_then(J::as_str);
        if let Some(sha256) = sha256 {
            assets.insert(sha256.to_string());
        }

        let mut custom: Vec<(String, String)> = Vec::new();
        if let Some(rows) = song.get("custom").and_then(J::as_array) {
            for row in rows {
                if let (Some(name), Some(value)) = (
                    field(row, "name").as_str(),
                    field(row, "value").as_str(),
                ) {
                    custom_set(&mut custom, name.to_string(), value.to_string());
                }
            }
        }

        let mut credits: Vec<J> = Vec::new();
        if let Some(rows) = song.get("credits").and_then(J::as_array) {
            for (index, credit) in rows.iter().enumerate() {
                let role = text_field(credit, "role");
                let name = text_field(field(credit, "name"), "canon");
                if ROLES.contains(&role) {
                    credits.push(J::object(vec![
                        ("role", J::str(role)),
                        ("name", J::str(name)),
                    ]));
                    continue;
                }
                let key = format!(
                    "credit:{}",
                    text_field(field(credit, "role_name"), "fold")
                );
                if custom_has(&custom, &key) {
                    return Err(ProjectionError::new(vec![format!(
                        "DUPLICATE_PROJECTED_CUSTOM_NAME $.songs[{song_index}].credits[{index}].role_name: custom name {} already exists",
                        py_repr(&J::String(key))
                    )]));
                }
                custom_set(&mut custom, key, name.to_string());
                add_loss(&mut losses, "UNMAPPED_CREDIT_ROLE");
            }
        }

        let identifiers = field(song, "identifiers");
        let mut artists: Vec<(i128, usize, String)> = Vec::new();
        if let Some(rows) = song.get("artists").and_then(J::as_array) {
            for (index, row) in rows.iter().enumerate() {
                artists.push((
                    int_sort_key(field(row, "order")),
                    index,
                    text_field(field(row, "name"), "canon").to_string(),
                ));
            }
        }
        artists.sort_by_key(|(order, index, _)| (*order, *index));
        let artist_names: Vec<J> = artists.into_iter().map(|(_, _, name)| J::String(name)).collect();

        let mut tags: Vec<String> = Vec::new();
        if let Some(rows) = song.get("tags").and_then(J::as_array) {
            for tag in rows {
                if let Some(text) = tag.as_str() {
                    tags.push(text.to_string());
                }
            }
        }
        tags.sort();
        let tag_values: Vec<J> = tags.into_iter().map(J::String).collect();

        let mut entries: Vec<(&str, J)> = vec![
            ("id", J::int(pack_id as i64)),
            ("title", J::str(text_field(field(song, "title"), "canon"))),
            ("line", J::str(text_field(field(song, "line"), "canon"))),
            ("track_no", field(song, "track_no").clone()),
            ("duration_s", field(song, "duration_s").clone()),
            ("album_id", field(song, "release_id").clone()),
            ("artist_id", J::int(0)),
            ("art", J::int(0)),
            ("audio", field(audio, "asset_id").clone()),
            ("artists", J::Array(artist_names)),
            ("credits", J::Array(credits)),
            (
                "label",
                J::str(
                    release
                        .get("label")
                        .map(|label| text_field(label, "canon"))
                        .unwrap_or(""),
                ),
            ),
            ("tags", J::Array(tag_values)),
            ("audio_codec", field(audio, "codec").clone()),
            ("audio_channels", field(audio, "channels").clone()),
            ("audio_sample_rate", field(audio, "sample_rate_hz").clone()),
        ];
        if let Some(bits) = audio.get("bits_per_sample") {
            entries.push(("audio_bits_per_sample", bits.clone()));
        }
        if let Some(released) = release.get("released") {
            entries.push(("released", released.clone()));
        }
        if let Some(isrc) = identifiers.get("isrc") {
            entries.push(("isrc", isrc.clone()));
        }
        if let Some(iswc) = identifiers.get("iswc") {
            entries.push(("iswc", iswc.clone()));
        }
        if !custom.is_empty() {
            entries.push((
                "custom",
                J::Object(
                    custom
                        .into_iter()
                        .map(|(key, value)| (key, J::String(value)))
                        .collect(),
                ),
            ));
        }
        if let Some(sha256) = sha256 {
            entries.push(("audio_sha256", J::str(sha256)));
        }
        tracks.push(J::object(entries));
    }

    let mut release_entry: Vec<(&str, J)> = vec![
        ("id", field(release, "release_id").clone()),
        ("title", J::str(text_field(field(release, "title"), "canon"))),
    ];
    if let Some(cover) = cover {
        if let Some(sha256) = cover.get("sha256").and_then(J::as_str) {
            release_entry.push(("cover_sha256", J::str(sha256)));
        }
    }

    let master = J::object(vec![
        ("format_version", J::int(2)),
        ("vocabulary", J::Array(vocabulary)),
        (
            "roles",
            J::Array(ROLES.iter().map(|role| J::str(*role)).collect()),
        ),
        ("releases", J::Array(vec![J::object(release_entry)])),
        ("tracks", J::Array(tracks)),
        (
            "assets",
            J::Array(assets.into_iter().map(J::String).collect()),
        ),
    ]);
    Ok((master, losses))
}
