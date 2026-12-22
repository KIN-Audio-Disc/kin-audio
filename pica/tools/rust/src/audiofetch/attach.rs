//! Offline replay of what `fetch` recorded in `provenance.json` (`cmd_attach`).

use std::path::Path;

use json::Value;

use crate::jsonutil::{get, get_str};
use crate::manifest;
use crate::rows::{self, Master};

use super::common::{CHANNELS, CODEC, SAMPLE_RATE};

// --------------------------------------------------------------------------
// attach: offline replay of what fetch recorded
// --------------------------------------------------------------------------
/// Apply the recorded audio (`provenance.json`) to a seeded master — the
/// effect of `fetch`, replayed offline. Refuses if a vendored file's size
/// disagrees with its provenance entry.
pub fn attach_recorded(
    master: &mut Master,
    provenance: &Value,
    mp3_dir: &Path,
) -> Result<usize, String> {
    let Value::Object(members) = provenance else {
        return Ok(0);
    };
    let mut keys: Vec<&String> = members.iter().map(|(k, _)| k).collect();
    keys.sort();
    let mut applied = 0usize;
    for sha in keys {
        let Some(entry) = get(provenance, sha) else {
            continue;
        };
        if !matches!(entry, Value::Object(_)) {
            continue;
        }
        let rel_path = format!("fixtures/audio/mp3/{sha}.mp3");
        let vendored = mp3_dir.join(format!("{sha}.mp3"));
        let recorded_bytes = rows::row_int(entry, "bytes").unwrap_or(0);
        let size = if vendored.is_file() {
            let disk = std::fs::metadata(&vendored)
                .map_err(|error| format!("{}: {error}", vendored.display()))?
                .len() as i64;
            if disk != recorded_bytes {
                return Err(format!(
                    "{} is {} B on disk but provenance says {}",
                    rel_path, disk, recorded_bytes
                ));
            }
            disk
        } else {
            recorded_bytes
        };
        let encoded = get(entry, "encoded").cloned().unwrap_or(Value::Object(vec![]));
        let codec = get_str(&encoded, "codec").unwrap_or_else(|| CODEC.to_string());
        let sample_rate = rows::row_int(&encoded, "sample_rate").unwrap_or(SAMPLE_RATE);
        let channels = rows::row_int(&encoded, "channels").unwrap_or(CHANNELS);
        let duration = match get(entry, "duration_s") {
            Some(Value::Number(n)) => n.as_str().parse::<f64>().unwrap_or(0.0),
            Some(Value::String(s)) => s.parse::<f64>().unwrap_or(0.0),
            _ => 0.0,
        };
        let duration_s = std::cmp::max(1, duration.round_ties_even() as i64);
        let recording_id = rows::row_int(entry, "recording_id")
            .ok_or_else(|| format!("provenance entry {sha} has no recording_id"))?;
        master.insert_or_replace(
            "asset",
            rows::object(vec![
                ("sha256", rows::str_value(sha)),
                ("path", rows::str_value(&rel_path)),
                ("bytes", rows::int(size)),
            ]),
        );
        if let Some(index) = master
            .find_index("recording", |r| rows::row_int(r, "id") == Some(recording_id))
        {
            let row = &mut master.rows_mut("recording")[index];
            rows::set(row, "audio_sha256", rows::str_value(sha));
            rows::set(row, "audio_codec", rows::str_value(&codec));
            rows::set(row, "audio_sample_rate", rows::int(sample_rate));
            rows::set(row, "audio_channels", rows::int(channels));
            rows::set(row, "duration_s", rows::int(duration_s));
        }
        applied += 1;
    }
    Ok(applied)
}

/// `attach`: replay provenance onto the master and write it back.
pub fn cmd_attach(master: &mut Master, master_path: &Path) -> i32 {
    let provenance = match manifest::load_provenance(&manifest::provenance_path()) {
        Ok(p) => p,
        Err(error) => {
            eprintln!("picauthor: {error}");
            return 1;
        }
    };
    match attach_recorded(master, &provenance, &manifest::mp3_dir()) {
        Ok(applied) => {
            if let Err(error) = master.write_jsonl(master_path) {
                eprintln!("picauthor: {error}");
                return 1;
            }
            println!(
                "picauthor: attached recorded audio for {applied} recording(s) -> {}",
                master_path.display()
            );
            0
        }
        Err(error) => {
            eprintln!("picauthor: {error}");
            1
        }
    }
}
