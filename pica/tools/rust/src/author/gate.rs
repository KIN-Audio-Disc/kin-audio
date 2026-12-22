//! Pre-pack integrity gate (`check`): every refusal is named, in the Python
//! tool's order; `[]` means the master may pack.

use std::collections::BTreeMap;

use json::Value;

use crate::fold::py_repr;
use crate::jsonutil::{get, py_int, py_str};
use crate::rows::{self, Master};

use super::common::{repr_value, AUDIO_CODEC_VALUES};

// --------------------------------------------------------------------------
// Integrity gates (run BEFORE packing; every refusal is named)
// --------------------------------------------------------------------------

fn string_form(value: &Value) -> String {
    match value {
        Value::String(s) => s.clone(),
        other => py_str(other),
    }
}

/// Every pre-pack integrity refusal for the master, in the Python tool's
/// order; `[]` means the master may pack.
pub fn check(master: &Master) -> Vec<String> {
    let mut errors: Vec<String> = Vec::new();

    // 1. duplicate ISRC (case-insensitive), grouped by UPPER(isrc).
    let mut groups: BTreeMap<String, Vec<i64>> = BTreeMap::new();
    for row in master.rows("recording") {
        if let Some(isrc) = rows::row_str(row, "isrc") {
            if !isrc.is_empty() {
                groups
                    .entry(isrc.to_ascii_uppercase())
                    .or_default()
                    .push(rows::row_int(row, "id").unwrap_or(0));
            }
        }
    }
    for (key, ids) in &groups {
        if ids.len() > 1 {
            let joined: Vec<String> = ids.iter().map(|i| i.to_string()).collect();
            errors.push(format!(
                "duplicate ISRC {} on recordings ({})",
                py_repr(key),
                joined.join(",")
            ));
        }
    }

    let release_ids: Vec<i64> = master
        .rows("release")
        .iter()
        .filter_map(|r| rows::row_int(r, "id"))
        .collect();
    let recording_ids: Vec<i64> = master
        .rows("recording")
        .iter()
        .filter_map(|r| rows::row_int(r, "id"))
        .collect();
    let asset_shas: Vec<String> = master
        .rows("asset")
        .iter()
        .filter_map(|r| rows::row_str(r, "sha256"))
        .collect();
    let vocab: Vec<String> = master
        .rows("tag")
        .iter()
        .filter_map(|r| rows::row_str(r, "name"))
        .collect();

    // 2. release_track -> release.
    for rt in master.rows("release_track") {
        let release_id = get(rt, "release_id").unwrap_or(&Value::Null);
        let exists = !matches!(release_id, Value::Null)
            && release_ids.contains(&py_int(release_id).unwrap_or(i64::MIN));
        if !exists {
            errors.push(format!(
                "track {} points at missing release {}",
                rows::row_int(rt, "id").unwrap_or(0),
                repr_value(release_id)
            ));
        }
    }
    // 3. release_track -> recording.
    for rt in master.rows("release_track") {
        let rec_id = get(rt, "recording_id").unwrap_or(&Value::Null);
        let exists = !matches!(rec_id, Value::Null)
            && recording_ids.contains(&py_int(rec_id).unwrap_or(i64::MIN));
        if !exists {
            errors.push(format!(
                "track {} points at missing recording {}",
                rows::row_int(rt, "id").unwrap_or(0),
                repr_value(rec_id)
            ));
        }
    }
    // 4. recording_tag.tag must name a row in tag.
    for row in master.rows("recording_tag") {
        let tag = get(row, "tag").unwrap_or(&Value::Null);
        if matches!(tag, Value::Null) {
            continue; // SQL `NULL NOT IN (...)` is NULL, not true
        }
        let tag_text = string_form(tag);
        if !vocab.contains(&tag_text) {
            errors.push(format!(
                "tag {} on recording {} outside the vocabulary",
                py_repr(&tag_text),
                repr_value(get(row, "recording_id").unwrap_or(&Value::Null))
            ));
        }
    }
    // 5. rights shares per work sum to 100.
    let mut sums: BTreeMap<Option<i64>, Option<i64>> = BTreeMap::new();
    for row in master.rows("work_right") {
        let work_id = rows::row_int(row, "work_id");
        let entry = sums.entry(work_id).or_insert(None);
        if let Some(share) = rows::row_int(row, "share") {
            *entry = Some(entry.unwrap_or(0) + share);
        }
    }
    for (work_id, total) in &sums {
        if let Some(total) = total {
            if *total != 100 {
                errors.push(format!(
                    "rights shares for work {} sum to {}, want 100",
                    repr_value(&rows::opt_int(*work_id)),
                    repr_value(&rows::int(*total))
                ));
            }
        }
    }
    // 6. featuring -> recording.
    for row in master.rows("recording_featuring") {
        let rec_id = get(row, "recording_id").unwrap_or(&Value::Null);
        if matches!(rec_id, Value::Null) {
            continue;
        }
        if !recording_ids.contains(&py_int(rec_id).unwrap_or(i64::MIN)) {
            errors.push(format!(
                "featuring points at missing recording {}",
                repr_value(rec_id)
            ));
        }
    }
    // 7. release_cover -> release.
    for row in master.rows("release_cover") {
        let release_id = get(row, "release_id").unwrap_or(&Value::Null);
        if matches!(release_id, Value::Null) {
            continue;
        }
        if !release_ids.contains(&py_int(release_id).unwrap_or(i64::MIN)) {
            errors.push(format!(
                "cover points at missing release {}",
                repr_value(release_id)
            ));
        }
    }
    // 8. release_cover.cover_sha256 -> asset.
    for row in master.rows("release_cover") {
        let sha = get(row, "cover_sha256").unwrap_or(&Value::Null);
        if matches!(sha, Value::Null) {
            continue;
        }
        let sha_text = string_form(sha);
        if !asset_shas.contains(&sha_text) {
            errors.push(format!(
                "cover asset hash {} on release {} has no row in asset",
                py_repr(&sha_text),
                repr_value(get(row, "release_id").unwrap_or(&Value::Null))
            ));
        }
    }
    // 9. recording.audio_sha256 -> asset.
    for row in master.rows("recording") {
        let Some(sha) = get(row, "audio_sha256") else {
            continue;
        };
        if matches!(sha, Value::Null) {
            continue;
        }
        let sha_text = string_form(sha);
        if !asset_shas.contains(&sha_text) {
            errors.push(format!(
                "asset hash {} on recording {} has no row in asset",
                py_repr(&sha_text),
                repr_value(get(row, "id").unwrap_or(&Value::Null))
            ));
        }
    }
    // 10. audio descriptor: codec, rate, channels, NONE contradiction.
    for row in master.rows("recording") {
        let Some(codec_value) = get(row, "audio_codec") else {
            continue;
        };
        if matches!(codec_value, Value::Null) {
            continue;
        }
        let codec = string_form(codec_value);
        if !AUDIO_CODEC_VALUES.contains(&codec.as_str()) {
            errors.push(format!(
                "audio codec {} on recording {} is not one of {} — those are the only \
                 values the device can decode (minimp3)",
                py_repr(&codec),
                repr_value(get(row, "id").unwrap_or(&Value::Null)),
                AUDIO_CODEC_VALUES.join("/")
            ));
        }
    }
    for row in master.rows("recording") {
        let Some(rate_value) = get(row, "audio_sample_rate") else {
            continue;
        };
        if matches!(rate_value, Value::Null) {
            continue;
        }
        let bad = match py_int(rate_value) {
            Some(rate) => rate <= 0 || rate > 4_294_967_295,
            None => true,
        };
        if bad {
            errors.push(format!(
                "audio sample rate {} on recording {} is not a bare Hz count",
                repr_value(rate_value),
                repr_value(get(row, "id").unwrap_or(&Value::Null))
            ));
        }
    }
    for row in master.rows("recording") {
        let Some(channels_value) = get(row, "audio_channels") else {
            continue;
        };
        if matches!(channels_value, Value::Null) {
            continue;
        }
        let bad = match py_int(channels_value) {
            Some(channels) => channels != 1 && channels != 2,
            None => true,
        };
        if bad {
            errors.push(format!(
                "audio channels {} on recording {} is neither 1 (mono) nor 2 (stereo)",
                repr_value(channels_value),
                repr_value(get(row, "id").unwrap_or(&Value::Null))
            ));
        }
    }
    for row in master.rows("recording") {
        let Some(codec_value) = get(row, "audio_codec") else {
            continue;
        };
        if string_form(codec_value) != "NONE" {
            continue;
        }
        let rate = rows::row_int(row, "audio_sample_rate").unwrap_or(0);
        let channels = rows::row_int(row, "audio_channels").unwrap_or(0);
        if rate != 0 || channels != 0 {
            errors.push(format!(
                "recording {} declares audio codec NONE but carries a rate or a channel \
                 count; NONE states no audio metadata at all",
                repr_value(get(row, "id").unwrap_or(&Value::Null))
            ));
        }
    }

    errors
}
