//! The audio fixture workflow (port of `tools/picauthor/audio_fetch.py`):
//! `select`, `prune`, `fetch`, `run` — plus `attach`, the offline replay of
//! what `fetch` recorded (`fixtures/audio/provenance.json`), so the committed
//! catalog can be rebuilt with no network.
//!
//! Discovery is offline and reproducible: Discogs releases carry a `videos[]`
//! array and the recorded fixtures under `fixtures/discogs/` already contain
//! it. Only the download itself touches the network: `yt-dlp` fetches the
//! source stream, `ffmpeg` decodes it to raw interleaved S16 PCM (arbitrary
//! container/codec), the owned kin-lib `mp3` engine encodes that PCM
//! (MPEG-1 Layer III CBR, `mp3::encode` — no LAME sidecar), and `ffprobe`
//! verifies the result. The external tools are shelled out with
//! `std::process::Command`; the master it updates is the JSONL master.

use std::io::Write;
use std::path::{Path, PathBuf};
use std::process::Command;

use json::Value;

use crate::author::{pica_root, repr_value};
use crate::jsonutil::{as_array, get, get_str, py_int, py_str};
use crate::manifest;
use crate::pyjson;
use crate::rows::{self, Master};

/// The catalog's declared decoder configuration (CATALOG.md §7.6).
pub const CODEC: &str = "MP3";
pub const SAMPLE_RATE: i64 = 44100;
pub const CHANNELS: i64 = 2;
pub const BITRATE: &str = "128k";
/// The owned encoder's constant bitrate in kbps (the numeric `BITRATE`).
pub const BITRATE_KBPS: u32 = 128;
/// Encoder priming samples before input sample 0 (`mp3` crate contract): the
/// encoded MP3 decodes `ENCODER_DELAY_SAMPLES` frames ahead of the source.
pub const ENCODER_DELAY_SAMPLES: usize = mp3::ENCODER_DELAY_SAMPLES;

/// Provenance `note` text (frozen: the committed `provenance.json` carries it).
pub const PROVENANCE_NOTE: &str =
    "DEVELOPMENT fixture audio. Rights are not cleared for shipping; see tools/picauthor/audio_fetch.py";

/// Release-platitude words removed from title tokens.
pub const NOISE: [&str; 16] = [
    "official",
    "video",
    "videos",
    "audio",
    "music",
    "lyric",
    "lyrics",
    "hd",
    "hq",
    "remaster",
    "remastered",
    "version",
    "album",
    "full",
    "song",
    "the",
];

pub fn audio_dir() -> PathBuf {
    pica_root().join("fixtures").join("audio")
}

pub fn selection_path() -> PathBuf {
    audio_dir().join("selection.json")
}

pub fn fixture_dir() -> PathBuf {
    pica_root().join("fixtures").join("discogs")
}

fn chars_take(text: &str, n: usize) -> String {
    text.chars().take(n).collect()
}

fn pad_right(text: &str, width: usize) -> String {
    let len = text.chars().count();
    if len >= width {
        text.to_string()
    } else {
        format!("{text}{}", " ".repeat(width - len))
    }
}

fn first_line(text: &str) -> &str {
    text.lines().next().unwrap_or("")
}

fn tail_chars(text: &str, n: usize) -> String {
    let chars: Vec<char> = text.chars().collect();
    let start = chars.len().saturating_sub(n);
    chars[start..].iter().collect()
}

fn text_or_empty(obj: &Value, key: &str) -> String {
    match get(obj, key) {
        None | Some(Value::Null) => String::new(),
        Some(v) => py_str(v),
    }
}

// --------------------------------------------------------------------------
// Title matching (offline, from the recorded fixtures' videos[])
// --------------------------------------------------------------------------

/// Lowercase word tokens, punctuation and release-platitude removed.
pub fn norm(text: &str) -> Vec<String> {
    let lowered = text.to_lowercase();
    let mut out = Vec::new();
    let mut current = String::new();
    let flush = |current: &mut String, out: &mut Vec<String>| {
        if !current.is_empty() {
            if !NOISE.contains(&current.as_str()) {
                out.push(current.clone());
            }
            current.clear();
        }
    };
    for ch in lowered.chars() {
        if ch.is_ascii_lowercase() || ch.is_ascii_digit() {
            current.push(ch);
        } else {
            flush(&mut current, &mut out);
        }
    }
    flush(&mut current, &mut out);
    out
}

/// Number of shared tokens between two normalised titles.
pub fn overlap(a: &str, b: &str) -> usize {
    let ta = norm(a);
    let tb = norm(b);
    let mut seen: Vec<&String> = Vec::new();
    for token in &ta {
        if !seen.contains(&token) && tb.contains(token) {
            seen.push(token);
        }
    }
    seen.len()
}

/// The recorded Discogs response for a release, or `None`.
pub fn fixture_for(release_id: i64) -> Option<Value> {
    let dir = fixture_dir();
    let mut names: Vec<String> = std::fs::read_dir(&dir)
        .ok()?
        .flatten()
        .map(|e| e.file_name().to_string_lossy().into_owned())
        .filter(|n| n.ends_with(".json"))
        .collect();
    names.sort();
    for name in names {
        let path = dir.join(&name);
        let Ok(text) = std::fs::read_to_string(&path) else {
            continue;
        };
        let Ok(data) = json::parse(text.as_bytes()) else {
            continue;
        };
        let id = get(&data, "id").and_then(py_int).unwrap_or(-1);
        if id == release_id {
            return Some(data);
        }
    }
    None
}

/// YouTube links recorded on the fixture.
pub fn youtube_videos(fixture: &Value) -> Vec<(String, String)> {
    let mut out = Vec::new();
    for video in as_array(get(fixture, "videos")) {
        let uri = text_or_empty(video, "uri");
        if uri.contains("youtube.com") || uri.contains("youtu.be") {
            out.push((uri, text_or_empty(video, "title")));
        }
    }
    out
}

/// `(index, score)` of the video whose title overlaps `track_title` most.
pub fn best_video(track_title: &str, videos: &[(String, String)]) -> (Option<usize>, usize) {
    let mut best: Option<usize> = None;
    let mut score = 0usize;
    for (index, (_, title)) in videos.iter().enumerate() {
        let s = overlap(track_title, title);
        if s > score {
            best = Some(index);
            score = s;
        }
    }
    (best, score)
}

struct TrackRow {
    release_id: i64,
    release_title: String,
    artist: Option<String>,
    recording_id: i64,
    title: String,
    position: i64,
}

fn track_rows(master: &Master) -> Vec<TrackRow> {
    let mut rows: Vec<(Option<i64>, Option<i64>, TrackRow)> = Vec::new();
    for rt in master.rows("release_track") {
        let Some(rec_id) = rows::row_int(rt, "recording_id") else {
            continue;
        };
        let Some(rel_id) = rows::row_int(rt, "release_id") else {
            continue;
        };
        let Some(rec) = master.find("recording", |r| rows::row_int(r, "id") == Some(rec_id)) else {
            continue;
        };
        let Some(rel) = master.find("release", |r| rows::row_int(r, "id") == Some(rel_id)) else {
            continue;
        };
        let Some(discogs_id) = rows::row_int(rel, "discogs_release_id") else {
            continue;
        };
        let artist = rows::row_int(rec, "artist_id").and_then(|aid| {
            master
                .find("artist", |r| rows::row_int(r, "id") == Some(aid))
                .and_then(|r| get_str(r, "name"))
        });
        let position = rows::row_int(rt, "track_no").unwrap_or(0);
        rows.push((
            Some(discogs_id),
            rows::row_int(rt, "track_no"),
            TrackRow {
                release_id: discogs_id,
                release_title: rows::row_text(rel, "title"),
                artist,
                recording_id: rec_id,
                title: rows::row_text(rec, "title"),
                position,
            },
        ));
    }
    rows.sort_by(|a, b| (a.0, a.1).cmp(&(b.0, b.1)));
    rows.into_iter().map(|(_, _, row)| row).collect()
}

/// The `select` output: one chosen track per release with its ranked video
/// candidates, ordered `(-score, release_id)`.
pub fn select_entries(master: &Master, limit: usize) -> (Vec<Value>, Vec<(i64, &'static str)>) {
    let rows = track_rows(master);
    let mut by_release: Vec<(i64, Vec<&TrackRow>)> = Vec::new();
    for row in &rows {
        match by_release.iter_mut().find(|(id, _)| *id == row.release_id) {
            Some((_, tracks)) => tracks.push(row),
            None => by_release.push((row.release_id, vec![row])),
        }
    }

    struct Choice<'a> {
        track: &'a TrackRow,
        score: usize,
        youtube_uri: String,
        video_title: String,
        videos_available: usize,
        candidates: Vec<(String, String, usize)>,
    }

    let mut selection: Vec<Choice> = Vec::new();
    let mut skipped: Vec<(i64, &'static str)> = Vec::new();
    for (release_id, tracks) in &by_release {
        let Some(fixture) = fixture_for(*release_id) else {
            skipped.push((*release_id, "no recorded Discogs fixture"));
            continue;
        };
        let videos = youtube_videos(&fixture);
        if videos.is_empty() {
            skipped.push((*release_id, "fixture carries no YouTube video"));
            continue;
        }
        let mut choice: Option<Choice> = None;
        for track in tracks {
            let (best, score) = best_video(&track.title, &videos);
            let Some(index) = best else { continue };
            if score == 0 {
                continue;
            }
            if choice.as_ref().map(|c| score > c.score).unwrap_or(true) {
                let mut ranked: Vec<(String, String, usize)> = Vec::new();
                for (uri, title) in &videos {
                    let cand_score = overlap(&track.title, title);
                    if cand_score > 0 {
                        ranked.push((uri.clone(), title.clone(), cand_score));
                    }
                }
                ranked.sort_by(|a, b| b.2.cmp(&a.2));
                ranked.truncate(4);
                choice = Some(Choice {
                    track,
                    score,
                    youtube_uri: videos[index].0.clone(),
                    video_title: videos[index].1.clone(),
                    videos_available: videos.len(),
                    candidates: ranked,
                });
            }
        }
        let Some(choice) = choice else {
            skipped.push((*release_id, "no track title matched any video"));
            continue;
        };
        selection.push(choice);
        if selection.len() >= limit {
            break;
        }
    }
    selection.sort_by(|a, b| b.score.cmp(&a.score).then(a.track.release_id.cmp(&b.track.release_id)));
    let out: Vec<Value> = selection
        .iter()
        .map(|c| {
            let candidates: Vec<Value> = c
                .candidates
                .iter()
                .map(|(uri, title, score)| {
                    rows::object(vec![
                        ("uri", rows::str_value(uri)),
                        ("title", rows::str_value(title)),
                        ("score", rows::int(*score as i64)),
                    ])
                })
                .collect();
            rows::object(vec![
                ("release_id", rows::int(c.track.release_id)),
                ("release_title", rows::str_value(&c.track.release_title)),
                (
                    "artist",
                    match &c.track.artist {
                        Some(a) => rows::str_value(a),
                        None => rows::null(),
                    },
                ),
                ("recording_id", rows::int(c.track.recording_id)),
                ("title", rows::str_value(&c.track.title)),
                ("position", rows::int(c.track.position)),
                ("youtube_uri", rows::str_value(&c.youtube_uri)),
                ("video_title", rows::str_value(&c.video_title)),
                ("match_score", rows::int(c.score as i64)),
                ("videos_available", rows::int(c.videos_available as i64)),
                ("video_candidates", Value::Array(candidates)),
            ])
        })
        .collect();
    (out, skipped)
}

/// `select`: write the selection JSON and print the summary. Returns the exit
/// code.
pub fn cmd_select(master: &Master, limit: usize, out_path: &Path) -> i32 {
    let (entries, skipped) = select_entries(master, limit);
    if let Some(parent) = out_path.parent() {
        if !parent.as_os_str().is_empty() {
            if let Err(error) = std::fs::create_dir_all(parent) {
                eprintln!("picauthor: {}: {error}", parent.display());
                return 1;
            }
        }
    }
    let mut text = pyjson::dumps(&Value::Array(entries.clone()), false, Some(2));
    text.push('\n');
    if let Err(error) = std::fs::write(out_path, text) {
        eprintln!("picauthor: {}: {error}", out_path.display());
        return 1;
    }
    println!(
        "picauthor: selected {} song(s) -> {}",
        entries.len(),
        out_path.display()
    );
    for entry in &entries {
        let artist = match get_str(entry, "artist") {
            Some(a) if !a.is_empty() => a,
            _ => "?".to_string(),
        };
        let title = get_str(entry, "title").unwrap_or_default();
        let video_title = get_str(entry, "video_title").unwrap_or_default();
        let score = rows::row_int(entry, "match_score").unwrap_or(0);
        let videos = rows::row_int(entry, "videos_available").unwrap_or(0);
        println!(
            "  {} {} <- {} (score {}/{} videos)",
            pad_right(&chars_take(&artist, 22), 22),
            pad_right(&chars_take(&title, 32), 32),
            pad_right(&chars_take(&video_title, 46), 46),
            score,
            videos
        );
    }
    for (release_id, why) in skipped {
        eprintln!("  SKIP release {} {}", pad_right(&release_id.to_string(), 8), why);
    }
    0
}

// --------------------------------------------------------------------------
// prune
// --------------------------------------------------------------------------

pub fn selection_ids(selection_path: &Path) -> Result<Vec<i64>, String> {
    let text = std::fs::read_to_string(selection_path)
        .map_err(|error| format!("{}: {error}", selection_path.display()))?;
    let value = json::parse(text.as_bytes())
        .map_err(|error| format!("{}: {}", selection_path.display(), error.name()))?;
    let mut ids = Vec::new();
    for entry in as_array(Some(&value)) {
        let id = get(entry, "recording_id")
            .and_then(py_int)
            .ok_or_else(|| format!("{}: selection entry has no recording_id", selection_path.display()))?;
        ids.push(id);
    }
    Ok(ids)
}

/// Keep ONLY the selected recordings. Runs the twelve deletions in the Python
/// tool's order (with SQL's `NOT IN` NULL semantics), printing each non-zero
/// count. Returns the labels and counts.
pub fn prune_steps(master: &mut Master, keep: &[i64], dry_run: bool) -> Vec<(String, usize)> {
    let labels: [&str; 12] = [
        "release_track (unselected tracks)",
        "recording_credit",
        "recording_featuring",
        "recording_tag",
        "work_right (orphan works)",
        "recording",
        "work (now unreferenced)",
        "release (no tracks left)",
        "release_cover (unkept releases)",
        "tag (unreferenced)",
        "artist (unreferenced)",
        "asset (unreferenced)",
    ];
    let mut results: Vec<(String, usize)> = Vec::new();
    for (step, label) in labels.iter().enumerate() {
        let count = if dry_run {
            // Same steps, no writes: count what would be deleted by running the
            // same predicate on a scratch copy.
            let mut scratch = master.clone();
            step_delete(&mut scratch, step, keep)
        } else {
            step_delete(master, step, keep)
        };
        results.push(((*label).to_string(), count));
    }
    results
}

fn step_delete(master: &mut Master, step: usize, keep: &[i64]) -> usize {
    let keep_set: Vec<i64> = keep.to_vec();
    match step {
        0 => master.delete_where("release_track", |r| {
            matches!(rows::row_int(r, "recording_id"), Some(id) if !keep_set.contains(&id))
        }),
        1 => master.delete_where("recording_credit", |r| {
            matches!(rows::row_int(r, "recording_id"), Some(id) if !keep_set.contains(&id))
        }),
        2 => master.delete_where("recording_featuring", |r| {
            matches!(rows::row_int(r, "recording_id"), Some(id) if !keep_set.contains(&id))
        }),
        3 => master.delete_where("recording_tag", |r| {
            matches!(rows::row_int(r, "recording_id"), Some(id) if !keep_set.contains(&id))
        }),
        4 => {
            // DELETE FROM work_right WHERE work_id NOT IN
            //   (SELECT work_id FROM recording WHERE id IN (keep))
            let kept_work_ids: Vec<Option<i64>> = master
                .rows("recording")
                .iter()
                .filter(|r| matches!(rows::row_int(r, "id"), Some(id) if keep_set.contains(&id)))
                .map(|r| rows::row_int(r, "work_id"))
                .collect();
            if kept_work_ids.iter().any(|w| w.is_none()) {
                return 0; // NOT IN (subquery containing NULL) is never true
            }
            let ids: Vec<i64> = kept_work_ids.into_iter().flatten().collect();
            master.delete_where("work_right", |r| {
                matches!(rows::row_int(r, "work_id"), Some(w) if !ids.contains(&w))
            })
        }
        5 => master.delete_where("recording", |r| {
            matches!(rows::row_int(r, "id"), Some(id) if !keep_set.contains(&id))
        }),
        6 => {
            // DELETE FROM work WHERE id NOT IN (SELECT work_id FROM recording)
            let work_ids: Vec<Option<i64>> = master
                .rows("recording")
                .iter()
                .map(|r| rows::row_int(r, "work_id"))
                .collect();
            if work_ids.iter().any(|w| w.is_none()) {
                return 0;
            }
            let ids: Vec<i64> = work_ids.into_iter().flatten().collect();
            master.delete_where("work", |r| {
                matches!(rows::row_int(r, "id"), Some(id) if !ids.contains(&id))
            })
        }
        7 => {
            // DELETE FROM release WHERE id NOT IN (SELECT release_id FROM release_track)
            let release_ids: Vec<Option<i64>> = master
                .rows("release_track")
                .iter()
                .map(|r| rows::row_int(r, "release_id"))
                .collect();
            if release_ids.iter().any(|w| w.is_none()) {
                return 0;
            }
            let ids: Vec<i64> = release_ids.into_iter().flatten().collect();
            master.delete_where("release", |r| {
                matches!(rows::row_int(r, "id"), Some(id) if !ids.contains(&id))
            })
        }
        8 => {
            // DELETE FROM release_cover WHERE release_id NOT IN (SELECT id FROM release)
            let ids: Vec<i64> = master
                .rows("release")
                .iter()
                .filter_map(|r| rows::row_int(r, "id"))
                .collect();
            master.delete_where("release_cover", |r| {
                matches!(rows::row_int(r, "release_id"), Some(id) if !ids.contains(&id))
            })
        }
        9 => {
            // DELETE FROM tag WHERE name NOT IN (SELECT tag FROM recording_tag)
            let tags: Vec<Option<String>> = master
                .rows("recording_tag")
                .iter()
                .map(|r| rows::row_str(r, "tag"))
                .collect();
            if tags.iter().any(|t| t.is_none()) {
                return 0;
            }
            let names: Vec<String> = tags.into_iter().flatten().collect();
            master.delete_where("tag", |r| {
                matches!(rows::row_str(r, "name"), Some(name) if !names.contains(&name))
            })
        }
        10 => {
            // DELETE FROM artist WHERE id NOT IN
            //   (SELECT artist_id FROM recording WHERE artist_id IS NOT NULL)
            let ids: Vec<i64> = master
                .rows("recording")
                .iter()
                .filter_map(|r| rows::row_int(r, "artist_id"))
                .collect();
            master.delete_where("artist", |r| {
                matches!(rows::row_int(r, "id"), Some(id) if !ids.contains(&id))
            })
        }
        11 => {
            // DELETE FROM asset WHERE sha256 NOT IN (
            //   SELECT audio_sha256 FROM recording WHERE audio_sha256 IS NOT NULL
            //   UNION SELECT cover_sha256 FROM release_cover)
            let mut keep_shas: Vec<String> = master
                .rows("recording")
                .iter()
                .filter_map(|r| rows::row_str(r, "audio_sha256"))
                .collect();
            let covers: Vec<Option<String>> = master
                .rows("release_cover")
                .iter()
                .map(|r| rows::row_str(r, "cover_sha256"))
                .collect();
            if covers.iter().any(|c| c.is_none()) {
                return 0;
            }
            keep_shas.extend(covers.into_iter().flatten());
            master.delete_where("asset", |r| {
                matches!(rows::row_str(r, "sha256"), Some(sha) if !keep_shas.contains(&sha))
            })
        }
        _ => 0,
    }
}

/// `prune`: keep only the selected recordings and print the counts. Returns
/// the exit code.
pub fn cmd_prune(master: &mut Master, master_path: &Path, selection: &Path, dry_run: bool) -> i32 {
    let keep = match selection_ids(selection) {
        Ok(ids) => ids,
        Err(error) => {
            eprintln!("picauthor: {error}");
            return 1;
        }
    };
    let results = prune_steps(master, &keep, dry_run);
    for (label, count) in &results {
        if dry_run {
            println!("  would prune {}", pad_right(label, 34));
        } else if *count > 0 {
            println!("  pruned {} {} row(s)", pad_right(label, 34), count);
        }
    }
    if !dry_run {
        if let Err(error) = master.write_jsonl(master_path) {
            eprintln!("picauthor: {error}");
            return 1;
        }
    }
    let with_audio = master
        .rows("recording")
        .iter()
        .filter(|r| rows::row_truthy(r, "audio_sha256"))
        .count();
    println!(
        "picauthor: catalog is now {} release(s), {} recording(s), {} track row(s), {} with audio{}",
        master.count("release"),
        master.count("recording"),
        master.count("release_track"),
        with_audio,
        if dry_run { " (dry run)" } else { "" }
    );
    0
}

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

// --------------------------------------------------------------------------
// fetch: yt-dlp -> ffmpeg (decode to PCM) -> lib-mp3 (encode) -> ffprobe
// --------------------------------------------------------------------------

fn which(tool: &str) -> Result<PathBuf, String> {
    let path = std::env::var_os("PATH").unwrap_or_default();
    for dir in std::env::split_paths(&path) {
        let candidate = dir.join(tool);
        if candidate.is_file() {
            return Ok(candidate);
        }
    }
    Err(format!(
        "{tool} not found in PATH. yt-dlp: `brew install yt-dlp`; ffmpeg: `brew install ffmpeg`"
    ))
}

struct DownloadMeta {
    id: String,
    title: String,
    uri: String,
}

/// yt-dlp the best audio stream into `workdir`. Returns the downloaded file
/// and the metadata of what was actually downloaded.
fn download(url: &str, workdir: &Path) -> Result<(PathBuf, DownloadMeta), String> {
    let yt = which("yt-dlp")?;
    let template = workdir.join("src.%(ext)s");
    let output = Command::new(&yt)
        .args([
            "--no-playlist",
            "--no-warnings",
            "--no-progress",
            "-f",
            "bestaudio/best",
            "--no-simulate",
            "--print",
            "%(id)s\t%(title)s\t%(webpage_url)s",
            "-o",
        ])
        .arg(&template)
        .arg(url)
        .output()
        .map_err(|error| format!("yt-dlp failed for {url}\n{error}"))?;
    if !output.status.success() {
        let stderr = String::from_utf8_lossy(&output.stderr);
        let stdout = String::from_utf8_lossy(&output.stdout);
        let text = if stderr.trim().is_empty() {
            stdout.trim().to_string()
        } else {
            stderr.trim().to_string()
        };
        return Err(format!(
            "yt-dlp failed for {url}\n{}",
            tail_chars(&text, 600)
        ));
    }
    let stdout = String::from_utf8_lossy(&output.stdout).into_owned();
    let mut meta = DownloadMeta {
        id: String::new(),
        title: String::new(),
        uri: url.to_string(),
    };
    for line in stdout.trim().lines().rev() {
        let parts: Vec<&str> = line.split('\t').collect();
        if parts.len() == 3 {
            meta = DownloadMeta {
                id: parts[0].to_string(),
                title: parts[1].to_string(),
                uri: parts[2].to_string(),
            };
            break;
        }
    }
    let mut names: Vec<String> = std::fs::read_dir(workdir)
        .map_err(|error| format!("{}: {error}", workdir.display()))?
        .flatten()
        .map(|e| e.file_name().to_string_lossy().into_owned())
        .filter(|n| n.starts_with("src."))
        .collect();
    names.sort();
    if let Some(name) = names.first() {
        return Ok((workdir.join(name), meta));
    }
    Err(format!("yt-dlp reported success but wrote nothing for {url}"))
}

/// Produce exactly the format the AUDIO frame declares: `ffmpeg` decodes the
/// downloaded source to raw interleaved S16 PCM, then the owned kin-lib
/// `mp3` encoder (`mp3::encode`) writes the CBR MPEG-1 Layer III stream.
/// Returns the number of source PCM frames fed to the encoder.
fn transcode(src: &Path, dst: &Path) -> Result<usize, String> {
    let ff = which("ffmpeg")?;
    let output = Command::new(&ff)
        .args(["-hide_banner", "-loglevel", "error", "-i"])
        .arg(src)
        .args([
            "-ac",
            &CHANNELS.to_string(),
            "-ar",
            &SAMPLE_RATE.to_string(),
            "-f",
            "s16le",
            "-",
        ])
        .output()
        .map_err(|error| format!("ffmpeg failed:\n{error}"))?;
    if !output.status.success() {
        let stderr = String::from_utf8_lossy(&output.stderr);
        return Err(format!(
            "ffmpeg failed:\n{}",
            tail_chars(stderr.trim(), 600)
        ));
    }
    let frame_bytes = 2 * CHANNELS as usize;
    if output.stdout.len() % frame_bytes != 0 {
        return Err(format!(
            "refusing: ffmpeg produced {} bytes of S16 PCM, not a whole number of {} ch frames",
            output.stdout.len(),
            CHANNELS
        ));
    }
    let pcm: Vec<i16> = output
        .stdout
        .chunks_exact(2)
        .map(|pair| i16::from_le_bytes([pair[0], pair[1]]))
        .collect();
    let frames = pcm.len() / CHANNELS as usize;
    let config = mp3::EncodeConfig::new(
        SAMPLE_RATE as u32,
        BITRATE_KBPS,
        CHANNELS as u8,
    );
    let mut encoded = vec![0u8; mp3::encode_bound(frames)];
    let written = mp3::encode(config, &pcm, &mut encoded)
        .map_err(|status| format!("mp3 encode failed: {status}"))?;
    std::fs::write(dst, &encoded[..written])
        .map_err(|error| format!("{}: {error}", dst.display()))?;
    Ok(frames)
}

struct ProbeFacts {
    sample_rate: i64,
    channels: i64,
    duration_s: f64,
}

/// ffprobe the result and REFUSE anything that is not the declared format.
fn probe(path: &Path) -> Result<ProbeFacts, String> {
    let ff = which("ffprobe")?;
    let output = Command::new(&ff)
        .args([
            "-hide_banner",
            "-loglevel",
            "error",
            "-show_entries",
            "stream=codec_name,sample_rate,channels:format=duration",
            "-of",
            "json",
        ])
        .arg(path)
        .output()
        .map_err(|error| format!("ffprobe failed:\n{error}"))?;
    if !output.status.success() {
        let stderr = String::from_utf8_lossy(&output.stderr);
        return Err(format!("ffprobe failed:\n{}", stderr.trim()));
    }
    let stdout = String::from_utf8_lossy(&output.stdout);
    let data = json::parse(stdout.as_bytes())
        .map_err(|error| format!("ffprobe json: {}", error.name()))?;
    let streams = as_array(get(&data, "streams"));
    let stream = streams.first().cloned().unwrap_or(Value::Object(vec![]));
    let codec_value = get(&stream, "codec_name").cloned().unwrap_or(Value::Null);
    let codec = match &codec_value {
        Value::String(s) => Some(s.clone()),
        _ => None,
    };
    let sample_rate = get(&stream, "sample_rate").and_then(py_int).unwrap_or(0);
    let channels = get(&stream, "channels").and_then(py_int).unwrap_or(0);
    let format = get(&data, "format").cloned().unwrap_or(Value::Object(vec![]));
    let duration_s = match get(&format, "duration") {
        Some(Value::Number(n)) => n.as_str().parse::<f64>().unwrap_or(0.0),
        Some(Value::String(s)) => s.parse::<f64>().unwrap_or(0.0),
        _ => 0.0,
    };
    if codec.as_deref() != Some("mp3") {
        return Err(format!(
            "refusing: codec is {}, the frame declares MP3",
            repr_value(&codec_value)
        ));
    }
    if sample_rate != SAMPLE_RATE {
        return Err(format!(
            "refusing: {sample_rate} Hz, the frame declares {SAMPLE_RATE}"
        ));
    }
    Ok(ProbeFacts {
        sample_rate,
        channels,
        duration_s,
    })
}

fn sha256_file(path: &Path) -> Result<String, String> {
    let data = std::fs::read(path).map_err(|error| format!("{}: {error}", path.display()))?;
    let digest = sha256::digest(&data);
    Ok(digest.iter().map(|b| format!("{b:02x}")).collect())
}

fn temp_workdir() -> Result<PathBuf, String> {
    let base = std::env::temp_dir();
    let unique = format!(
        "kin-audio-{}-{}",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.as_nanos())
            .unwrap_or(0)
    );
    let dir = base.join(unique);
    std::fs::create_dir_all(&dir).map_err(|error| format!("{}: {error}", dir.display()))?;
    Ok(dir)
}

fn write_provenance(path: &Path, prov: &Value) -> Result<(), String> {
    let mut text = pyjson::dumps(prov, true, Some(2));
    text.push('\n');
    if let Some(parent) = path.parent() {
        let _ = std::fs::create_dir_all(parent);
    }
    std::fs::write(path, text).map_err(|error| format!("{}: {error}", path.display()))
}

/// `fetch` with the production fixture paths (`fixtures/audio/mp3` and
/// `fixtures/audio/provenance.json`).
pub fn cmd_fetch(
    master: &mut Master,
    master_path: &Path,
    selection: &Path,
    force: bool,
    dry_run: bool,
) -> i32 {
    cmd_fetch_paths(
        master,
        master_path,
        selection,
        force,
        dry_run,
        &manifest::mp3_dir(),
        &manifest::provenance_path(),
    )
}

/// `fetch`: download, transcode, attach to the JSONL master. Returns the exit
/// code (1 when any entry failed). `mp3_dir` and `provenance_path` are the
/// content-addressed output directory and its audit file.
pub fn cmd_fetch_paths(
    master: &mut Master,
    master_path: &Path,
    selection: &Path,
    force: bool,
    dry_run: bool,
    mp3_dir: &Path,
    provenance_path: &Path,
) -> i32 {
    let text = match std::fs::read_to_string(selection) {
        Ok(t) => t,
        Err(error) => {
            eprintln!("picauthor: {}: {error}", selection.display());
            return 1;
        }
    };
    let selection_value = match json::parse(text.as_bytes()) {
        Ok(v) => v,
        Err(error) => {
            eprintln!("picauthor: {}: {}", selection.display(), error.name());
            return 1;
        }
    };
    let entries: Vec<Value> = as_array(Some(&selection_value)).to_vec();
    if let Err(error) = std::fs::create_dir_all(mp3_dir) {
        eprintln!("picauthor: {}: {error}", mp3_dir.display());
        return 1;
    }
    let provenance_path = provenance_path.to_path_buf();
    let mut prov = match manifest::load_provenance(&provenance_path) {
        Ok(p) => p,
        Err(error) => {
            eprintln!("picauthor: {error}");
            return 1;
        }
    };
    if !matches!(prov, Value::Object(_)) {
        prov = Value::Object(vec![]);
    }

    let mut done = 0usize;
    let mut skipped = 0usize;
    let mut failed: Vec<(String, String)> = Vec::new();
    for entry in &entries {
        let rid = rows::row_int(entry, "recording_id").unwrap_or(0);
        let title = text_or_empty(entry, "title");
        let youtube_uri = text_or_empty(entry, "youtube_uri");
        let existing = master
            .find("recording", |r| rows::row_int(r, "id") == Some(rid))
            .map(|r| rows::row_str(r, "audio_sha256").unwrap_or_default());
        let Some(existing_sha) = existing else {
            failed.push((
                title.clone(),
                format!("recording id {rid} is not in the store"),
            ));
            continue;
        };
        if !existing_sha.is_empty() && !force {
            let path = mp3_dir.join(format!("{existing_sha}.mp3"));
            if path.is_file() {
                println!("  skip (already has audio): {title}");
                skipped += 1;
                continue;
            }
        }
        if dry_run {
            println!(
                "  would fetch: {} <- {}",
                pad_right(&chars_take(&title, 40), 40),
                youtube_uri
            );
            done += 1;
            continue;
        }
        let workdir = match temp_workdir() {
            Ok(d) => d,
            Err(error) => {
                failed.push((title.clone(), error));
                continue;
            }
        };
        let result: Result<(), String> = (|| {
            let candidates: Vec<Value> = match get(entry, "video_candidates") {
                Some(Value::Array(items)) if !items.is_empty() => items.clone(),
                _ => vec![rows::object(vec![
                    ("uri", rows::str_value(&youtube_uri)),
                    ("title", rows::str_value(&text_or_empty(entry, "video_title"))),
                ])],
            };
            let mut source: Option<PathBuf> = None;
            let mut used_candidate: Option<Value> = None;
            for (index, cand) in candidates.iter().enumerate() {
                let attempt = index + 1;
                let label = if attempt == 1 {
                    "  fetching".to_string()
                } else {
                    format!("  retry {attempt}/{}", candidates.len())
                };
                let uri = text_or_empty(cand, "uri");
                println!(
                    "{}: {} <- {}",
                    label,
                    pad_right(&chars_take(&title, 38), 38),
                    uri
                );
                match download(&uri, &workdir) {
                    Ok((path, meta)) => {
                        let mut resolved = cand.clone();
                        rows::set(&mut resolved, "id", rows::str_value(&meta.id));
                        rows::set(&mut resolved, "title", rows::str_value(&meta.title));
                        rows::set(&mut resolved, "uri", rows::str_value(&meta.uri));
                        rows::set(&mut resolved, "resolved_via", rows::str_value("discogs video"));
                        used_candidate = Some(resolved);
                        source = Some(path);
                        break;
                    }
                    Err(error) => {
                        eprintln!("           dead link: {}", first_line(&error));
                    }
                }
            }
            let source = match source {
                Some(s) => s,
                None => {
                    let query = format!(
                        "ytsearch1:{} {} audio",
                        text_or_empty(entry, "artist"),
                        title
                    );
                    println!(
                        "  search  : {} <- {}",
                        pad_right(&chars_take(&title, 38), 38),
                        query
                    );
                    let (path, meta) = download(&query, &workdir)?;
                    used_candidate = Some(rows::object(vec![
                        ("id", rows::str_value(&meta.id)),
                        ("title", rows::str_value(&meta.title)),
                        ("uri", rows::str_value(&meta.uri)),
                        ("resolved_via", rows::str_value("ytsearch fallback")),
                    ]));
                    path
                }
            };
            let tmp_mp3 = workdir.join("out.mp3");
            let source_frames = transcode(&source, &tmp_mp3)?;
            let facts = probe(&tmp_mp3)?;
            // `ffprobe` reports the decoded MP3's duration, which spans the
            // `ENCODER_DELAY_SAMPLES` priming frames, the zero-padded last
            // input frame and the flush frame. The catalog duration is the
            // source audio's: remove that encoder padding.
            let decoded_samples = mp3::encode_frame_count(source_frames) as i64
                * mp3::ENCODE_INPUT_FRAMES_PER_FRAME as i64;
            let tail_samples = decoded_samples
                .saturating_sub(ENCODER_DELAY_SAMPLES as i64)
                .saturating_sub(source_frames as i64);
            let padding_s =
                (ENCODER_DELAY_SAMPLES as i64 + tail_samples) as f64 / facts.sample_rate as f64;
            let duration_s = (facts.duration_s - padding_s).max(0.0);
            let digest = sha256_file(&tmp_mp3)?;
            let final_path = mp3_dir.join(format!("{digest}.mp3"));
            if final_path.is_file() {
                let _ = std::fs::remove_file(&tmp_mp3);
            } else if std::fs::rename(&tmp_mp3, &final_path).is_err() {
                std::fs::copy(&tmp_mp3, &final_path)
                    .map_err(|error| format!("{}: {error}", final_path.display()))?;
                let _ = std::fs::remove_file(&tmp_mp3);
            }
            let size = std::fs::metadata(&final_path)
                .map_err(|error| format!("{}: {error}", final_path.display()))?
                .len() as i64;
            let rel = format!("fixtures/audio/mp3/{digest}.mp3");
            master.insert_or_replace(
                "asset",
                rows::object(vec![
                    ("sha256", rows::str_value(&digest)),
                    ("path", rows::str_value(&rel)),
                    ("bytes", rows::int(size)),
                ]),
            );
            if let Some(index) = master
                .find_index("recording", |r| rows::row_int(r, "id") == Some(rid))
            {
                let row = &mut master.rows_mut("recording")[index];
                rows::set(row, "audio_sha256", rows::str_value(&digest));
                rows::set(row, "audio_codec", rows::str_value(CODEC));
                rows::set(row, "audio_sample_rate", rows::int(facts.sample_rate));
                rows::set(row, "audio_channels", rows::int(facts.channels));
                rows::set(
                    row,
                    "duration_s",
                    rows::int(std::cmp::max(1, duration_s.round_ties_even() as i64)),
                );
            }
            master.write_jsonl(master_path)?;

            let candidate = used_candidate.clone().unwrap_or(Value::Object(vec![]));
            let resolved_via = get_str(&candidate, "resolved_via")
                .unwrap_or_else(|| "discogs video".to_string());
            let video_id = text_or_empty(&candidate, "id");
            let uri = get_str(&candidate, "uri").unwrap_or_else(|| youtube_uri.clone());
            let video_title = match get(&candidate, "title") {
                Some(v) if !matches!(v, Value::Null) => py_str(v),
                _ => text_or_empty(entry, "video_title"),
            };
            let release_id = get(entry, "release_id").cloned().unwrap_or(Value::Null);
            let release_title = get(entry, "release_title").cloned().unwrap_or(Value::Null);
            let artist = get(entry, "artist").cloned().unwrap_or(Value::Null);
            let prov_entry = rows::object(vec![
                ("release_id", release_id),
                ("release_title", release_title),
                ("artist", artist),
                ("recording_id", rows::int(rid)),
                ("title", rows::str_value(&title)),
                (
                    "source",
                    rows::object(vec![
                        ("service", rows::str_value("youtube")),
                        ("resolved_via", rows::str_value(&resolved_via)),
                        ("video_id", rows::str_value(&video_id)),
                        ("uri", rows::str_value(&uri)),
                        ("video_title", rows::str_value(&video_title)),
                        (
                            "discovered_via",
                            rows::str_value("discogs release videos[] (recorded fixture)"),
                        ),
                    ]),
                ),
                (
                    "encoded",
                    rows::object(vec![
                        ("codec", rows::str_value(CODEC)),
                        ("sample_rate", rows::int(facts.sample_rate)),
                        ("channels", rows::int(facts.channels)),
                        ("bitrate", rows::str_value(BITRATE)),
                    ]),
                ),
                ("duration_s", rows::float(duration_s)),
                ("bytes", rows::int(size)),
                ("note", rows::str_value(PROVENANCE_NOTE)),
            ]);
            rows::set(&mut prov, &digest, prov_entry);
            write_provenance(&provenance_path, &prov)?;
            println!(
                "             -> {} ({} B, {:.1}s, {} ch)",
                chars_take(&digest, 12),
                size,
                duration_s,
                facts.channels
            );
            Ok(())
        })();
        match result {
            Ok(()) => done += 1,
            Err(error) => {
                eprintln!("             !! {}", first_line(&error));
                failed.push((title, error));
            }
        }
        let _ = std::fs::remove_dir_all(&workdir);
    }

    println!(
        "picauthor: {} fetched, {} already present, {} failed",
        done,
        skipped,
        failed.len()
    );
    for (title, why) in &failed {
        eprintln!("  FAILED {} {}", pad_right(&chars_take(title, 40), 40), why);
    }
    if failed.is_empty() {
        0
    } else {
        1
    }
}

/// `run`: select then fetch (then report, when fetch succeeded).
pub fn cmd_run(master: &mut Master, master_path: &Path, limit: usize, force: bool) -> i32 {
    cmd_run_paths(
        master,
        master_path,
        limit,
        force,
        &selection_path(),
        &manifest::mp3_dir(),
        &manifest::provenance_path(),
    )
}

/// `run` with explicit selection/mp3/provenance paths (the CLI uses the
/// fixture defaults; tests use a temp directory).
pub fn cmd_run_paths(
    master: &mut Master,
    master_path: &Path,
    limit: usize,
    force: bool,
    selection: &Path,
    mp3_dir: &Path,
    provenance_path: &Path,
) -> i32 {
    let rc = cmd_select(master, limit, selection);
    if rc != 0 {
        return rc;
    }
    let rc = cmd_fetch_paths(
        master,
        master_path,
        selection,
        force,
        false,
        mp3_dir,
        provenance_path,
    );
    if rc != 0 {
        return rc;
    }
    print!("{}", manifest::report(master));
    let _ = std::io::stdout().flush();
    0
}
