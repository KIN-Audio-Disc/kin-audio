//! Release art as a content-addressed artefact (port of
//! `tools/picauthor/art_publish.py`).
//!
//! The published bytes ARE the pack's bytes: they come from
//! [`crate::cover::art_payloads`], the same function that writes the art
//! section of the pack — no re-quantisation, no resize, no dither. One entry
//! per release per SIZE, addressed by the digest of the bytes themselves:
//!
//! ```text
//! art/<sha256>.rgb444   MEDALLION 176x176  61,952 B
//! art/<sha256>.rgb444   TILE       52x52    5,408 B
//! ```
//!
//! Refusals are by name, with the release spelled out: `ART_MISSING`,
//! `ART_MALFORMED`, `ART_SIZE`, `ART_DIGEST_MISMATCH`.

use std::collections::BTreeMap;
use std::path::{Path, PathBuf};

use json::Value;

use crate::cover::{self, ART_FMT_RGB444, ART_KINDS};
use crate::fold::py_repr;
use crate::master::content_asset_id;
use crate::rows::{self, Master};

/// The key shape of the artefact: one key, two media.
pub const KEY_PREFIX: &str = "art/";
pub const KEY_EXT: &str = ".rgb444";

/// The names in CATALOG.md §13.2's table, keyed by wire kind id.
pub const KIND_NAMES: [(u16, &str); 2] = [(0, "MEDALLION"), (1, "TILE")];

/// Refusal codes: the same situations `src/art.c` refuses at read time.
pub const ART_MISSING: &str = "ART_MISSING";
pub const ART_MALFORMED: &str = "ART_MALFORMED";
pub const ART_SIZE: &str = "ART_SIZE";
pub const ART_DIGEST_MISMATCH: &str = "ART_DIGEST_MISMATCH";

/// The phrase the manifest carries for every art entry (frozen: the committed
/// `fixtures/catalog.assets.json` prints it).
pub const RESOLVED_VIA: &str = "picapack cover_source: vendored JPEG decoded to RGB rows";

/// A named refusal about a named release. Never raised bare.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ArtRefusal {
    pub code: &'static str,
    pub release_id: Option<i64>,
    pub release: Option<String>,
    pub reason: String,
}

impl ArtRefusal {
    pub fn new(
        code: &'static str,
        release_id: Option<i64>,
        release: Option<&str>,
        reason: impl Into<String>,
    ) -> Self {
        ArtRefusal {
            code,
            release_id,
            release: release.map(|s| s.to_string()),
            reason: reason.into(),
        }
    }

    pub fn describe(&self) -> String {
        let mut who = match self.release_id {
            Some(id) => format!("release {id}"),
            None => "the master".to_string(),
        };
        if let Some(release) = &self.release {
            if !release.is_empty() {
                who.push_str(&format!(" {}", py_repr(release)));
            }
        }
        format!("{} on {}: {}", self.code, who, self.reason)
    }
}

impl std::fmt::Display for ArtRefusal {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(&self.describe())
    }
}

impl std::error::Error for ArtRefusal {}

/// `MEDALLION` / `TILE` for a wire kind id; a refusal for anything else.
pub fn kind_name(kind: u16) -> Result<&'static str, ArtRefusal> {
    KIND_NAMES
        .iter()
        .find(|(k, _)| *k == kind)
        .map(|(_, name)| *name)
        .ok_or_else(|| {
            let names: Vec<u16> = KIND_NAMES.iter().map(|(k, _)| *k).collect();
            ArtRefusal::new(
                ART_MALFORMED,
                None,
                None,
                format!(
                    "art kind {kind} has no name (CATALOG.md §13.2 names {names:?})"
                ),
            )
        })
}

/// A cover master hash must be 64 lowercase hex digits.
pub fn check_cover_hash(value: &Value, release_id: i64, release: &str) -> Result<String, ArtRefusal> {
    let text = match value {
        Value::String(s) => Some(s.clone()),
        _ => None,
    };
    let valid = match &text {
        Some(s) => {
            s.len() == 64 && s.bytes().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f'))
        }
        None => false,
    };
    if !valid {
        return Err(ArtRefusal::new(
            ART_MALFORMED,
            Some(release_id),
            Some(release),
            format!("cover hash {} is not 64 lowercase hex digits", repr(value)),
        ));
    }
    Ok(text.unwrap())
}

fn repr(value: &Value) -> String {
    crate::author::repr_value(value)
}

/// One manifest entry, addressed by the digest OF THE BYTES.
pub fn entry_for(
    release_id: i64,
    release: &str,
    kind: u16,
    edge: u32,
    payload: &[u8],
    cover_sha256: &str,
) -> Result<Value, ArtRefusal> {
    let name = kind_name(kind)?;
    let want = 2 * (edge as usize) * (edge as usize);
    if payload.len() != want {
        return Err(ArtRefusal::new(
            ART_SIZE,
            Some(release_id),
            Some(release),
            format!(
                "{name} payload is {} B, want 2*{edge}*{edge} = {want} B (CATALOG.md §7.5)",
                payload.len()
            ),
        ));
    }
    let digest = sha256::digest(payload);
    let sha: String = digest.iter().map(|b| format!("{b:02x}")).collect();
    let id = content_asset_id(&sha).map_err(|error| {
        ArtRefusal::new(ART_MALFORMED, Some(release_id), Some(release), error.0)
    })?;
    Ok(rows::object(vec![
        ("id", rows::int(id as i64)),
        ("sha256", rows::str_value(&sha)),
        ("key", rows::str_value(&format!("{KEY_PREFIX}{sha}{KEY_EXT}"))),
        ("bytes", rows::int(payload.len() as i64)),
        ("release", rows::str_value(release)),
        ("release_id", rows::int(release_id)),
        ("kind", rows::str_value(name)),
        ("kind_id", rows::int(kind as i64)),
        ("w", rows::int(edge as i64)),
        ("h", rows::int(edge as i64)),
        ("fmt", rows::int(ART_FMT_RGB444 as i64)),
        ("fmt_name", rows::str_value("RGB444")),
        ("source_sha256", rows::str_value(cover_sha256)),
        ("resolved_via", rows::str_value(RESOLVED_VIA)),
    ]))
}

/// `{release_id, release, cover_sha256}` for EVERY release, cover or not.
#[derive(Clone, Debug)]
pub struct ReleaseView {
    pub release_id: i64,
    pub release: String,
    pub cover_sha256: Option<Value>,
}

/// The same view from the JSONL master (every `release` row, sorted by id,
/// left-joined to `release_cover`).
pub fn releases_from_rows(master: &Master) -> Vec<ReleaseView> {
    let mut titles: Vec<(i64, String)> = master
        .rows("release")
        .iter()
        .filter_map(|r| {
            let id = rows::row_int(r, "id")?;
            let title = match crate::jsonutil::get_str(r, "title") {
                Some(t) => t,
                None => rows::row_text(r, "title"),
            };
            Some((id, title))
        })
        .collect();
    titles.sort_by_key(|(id, _)| *id);
    let covers: Vec<(i64, Value)> = master
        .rows("release_cover")
        .iter()
        .filter_map(|r| {
            let rid = rows::row_int(r, "release_id")?;
            let cover = crate::jsonutil::get(r, "cover_sha256").cloned();
            Some((rid, cover.unwrap_or(Value::Null)))
        })
        .collect();
    titles
        .into_iter()
        .map(|(rid, title)| {
            let cover_sha256 = covers
                .iter()
                .find(|(id, _)| *id == rid)
                .map(|(_, cover)| cover.clone());
            ReleaseView {
                release_id: rid,
                release: title,
                cover_sha256,
            }
        })
        .collect()
}

/// `[(entry, payload)]` for every release, ordered release_id then kind.
pub fn build_pairs_with<F>(
    releases: &[ReleaseView],
    declared: &BTreeMap<(i64, u16), String>,
    allow_missing: &[i64],
    payload_source: F,
) -> Result<Vec<(Value, Vec<u8>)>, ArtRefusal>
where
    F: Fn(&str) -> Result<Vec<(u16, u32, Vec<u8>)>, String>,
{
    let mut sorted: Vec<&ReleaseView> = releases.iter().collect();
    sorted.sort_by_key(|r| r.release_id);
    let mut pairs = Vec::new();
    for rel in sorted {
        let rid = rel.release_id;
        let title = rel.release.clone();
        let present = match &rel.cover_sha256 {
            None => None,
            Some(v) => {
                if crate::jsonutil::truthy(Some(v)) {
                    Some(v)
                } else {
                    None
                }
            }
        };
        let Some(cover_value) = present else {
            if allow_missing.contains(&rid) {
                continue;
            }
            return Err(ArtRefusal::new(
                ART_MISSING,
                Some(rid),
                Some(&title),
                "no release_cover row, so there is no art to address; add one, or name this \
                 release in allow_missing if it is deliberately artless (the website then \
                 renders its text placeholder, not a blank medallion)",
            ));
        };
        let sha = check_cover_hash(cover_value, rid, &title)?;
        let payloads = payload_source(&sha).map_err(|message| {
            ArtRefusal::new(ART_MALFORMED, Some(rid), Some(&title), message)
        })?;
        let want_kinds: Vec<u16> = ART_KINDS.iter().map(|(k, _)| *k).collect();
        let got_kinds: Vec<u16> = payloads.iter().map(|(k, _, _)| *k).collect();
        if got_kinds != want_kinds {
            return Err(ArtRefusal::new(
                ART_MALFORMED,
                Some(rid),
                Some(&title),
                format!(
                    "artefact kinds {got_kinds:?}, want {want_kinds:?} (one entry per size, \
                     CATALOG.md §13.2)"
                ),
            ));
        }
        for (kind, edge, payload) in payloads {
            let entry = entry_for(rid, &title, kind, edge, &payload, &sha)?;
            if let Some(claim) = declared.get(&(rid, kind)) {
                let actual = rows::row_str(&entry, "sha256").unwrap_or_default();
                if claim != &actual {
                    let name = kind_name(kind)?;
                    return Err(ArtRefusal::new(
                        ART_DIGEST_MISMATCH,
                        Some(rid),
                        Some(&title),
                        format!(
                            "the master declares {name} sha256 {claim} but the {name} bytes \
                             hash to {actual}; the digest is taken from the bytes, and the \
                             declared value is refused rather than copied"
                        ),
                    ));
                }
            }
            pairs.push((entry, payload));
        }
    }
    Ok(pairs)
}

/// [`build_pairs_with`] over the real cover pipeline (`cover::art_payloads`).
pub fn build_pairs(
    releases: &[ReleaseView],
    declared: &BTreeMap<(i64, u16), String>,
    allow_missing: &[i64],
) -> Result<Vec<(Value, Vec<u8>)>, ArtRefusal> {
    build_pairs_with(releases, declared, allow_missing, |sha| {
        cover::art_payloads(sha).map_err(|error| error.0)
    })
}

/// Write `<out_dir>/<sha256>.rgb444` for every pair; content-addressed, so
/// the name IS the check.
pub fn publish(pairs: &[(Value, Vec<u8>)], out_dir: &Path) -> Result<Vec<PathBuf>, ArtRefusal> {
    std::fs::create_dir_all(out_dir).map_err(|error| {
        ArtRefusal::new(
            ART_MALFORMED,
            None,
            None,
            format!("{}: {error}", out_dir.display()),
        )
    })?;
    let mut written = Vec::new();
    for (entry, payload) in pairs {
        let sha = rows::row_str(entry, "sha256").unwrap_or_default();
        let release_id = rows::row_int(entry, "release_id");
        let release = rows::row_str(entry, "release");
        let path = out_dir.join(format!("{sha}{KEY_EXT}"));
        if path.exists() {
            let have = std::fs::read(&path).map_err(|error| {
                ArtRefusal::new(
                    ART_MALFORMED,
                    release_id,
                    release.as_deref(),
                    format!("{}: {error}", path.display()),
                )
            })?;
            if have != *payload {
                return Err(ArtRefusal::new(
                    ART_DIGEST_MISMATCH,
                    release_id,
                    release.as_deref(),
                    format!(
                        "{} already holds {} B that do NOT hash to its own name",
                        path.display(),
                        have.len()
                    ),
                ));
            }
            written.push(path);
            continue;
        }
        let tmp = PathBuf::from(format!("{}.part", path.display()));
        std::fs::write(&tmp, payload).map_err(|error| {
            ArtRefusal::new(
                ART_MALFORMED,
                release_id,
                release.as_deref(),
                format!("{}: {error}", tmp.display()),
            )
        })?;
        std::fs::rename(&tmp, &path).map_err(|error| {
            ArtRefusal::new(
                ART_MALFORMED,
                release_id,
                release.as_deref(),
                format!("{}: {error}", path.display()),
            )
        })?;
        let got = std::fs::read(&path).map_err(|error| {
            ArtRefusal::new(
                ART_MALFORMED,
                release_id,
                release.as_deref(),
                format!("{}: {error}", path.display()),
            )
        })?;
        let digest = sha256::digest(&got);
        let got_hex: String = digest.iter().map(|b| format!("{b:02x}")).collect();
        if got_hex != sha {
            return Err(ArtRefusal::new(
                ART_DIGEST_MISMATCH,
                release_id,
                release.as_deref(),
                format!(
                    "{} hashes to {} after writing, want {}",
                    path.display(),
                    got_hex,
                    sha
                ),
            ));
        }
        written.push(path);
    }
    Ok(written)
}

/// The manifest's `art` array; writes the artefacts when `write` is true.
pub fn manifest_section(
    releases: &[ReleaseView],
    out_dir: &Path,
    write: bool,
    declared: &BTreeMap<(i64, u16), String>,
    allow_missing: &[i64],
) -> Result<Vec<Value>, ArtRefusal> {
    let pairs = build_pairs(releases, declared, allow_missing)?;
    if write {
        publish(&pairs, out_dir)?;
    }
    Ok(pairs.into_iter().map(|(entry, _)| entry).collect())
}

/// Default art output directory (`pica/fixtures/art`).
pub fn art_dir() -> PathBuf {
    crate::author::pica_root().join("fixtures").join("art")
}
