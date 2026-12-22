//! Offline selection: title matching against recorded Discogs `videos[]`,
//! ranking candidates and writing `selection.json` (`cmd_select`), plus the
//! selection-id reader used by `prune`.

use std::path::Path;

use json::Value;

use crate::jsonutil::{as_array, get, get_str, py_int};
use crate::pyjson;
use crate::rows::{self, Master};

use super::common::{chars_take, fixture_dir, pad_right, text_or_empty, NOISE};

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
// Selection ids (consumed by prune)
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
