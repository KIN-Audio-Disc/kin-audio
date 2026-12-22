//! External tools (`yt-dlp`, `ffmpeg`, `ffprobe`) and `fetch` / `run`
//! orchestration. The only module of the audio workflow that spawns external
//! processes or touches the network.

use std::io::Write;
use std::path::{Path, PathBuf};
use std::process::Command;

use json::Value;

use crate::author::repr_value;
use crate::jsonutil::{as_array, get, get_str, py_int, py_str};
use crate::manifest;
use crate::pyjson;
use crate::rows::{self, Master};

use super::common::{
    chars_take, first_line, pad_right, selection_path, tail_chars, text_or_empty, BITRATE,
    BITRATE_KBPS, CHANNELS, CODEC, ENCODER_DELAY_SAMPLES, PROVENANCE_NOTE, SAMPLE_RATE,
};
use super::selection::cmd_select;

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
