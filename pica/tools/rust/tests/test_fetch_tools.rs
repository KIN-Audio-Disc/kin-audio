//! The `fetch`/`run` subprocess path, exercised offline with fake `yt-dlp`,
//! `ffmpeg` and `ffprobe` executables on `PATH`.
//!
//! `picauthor fetch` shells out with `std::process::Command`: `yt-dlp`
//! downloads into a temp dir, `ffmpeg` decodes the stream to raw interleaved
//! S16 PCM on stdout, the owned kin-lib `mp3` encoder writes the MP3,
//! `ffprobe` reports the facts, the digest names the file under
//! `mp3/<sha256>.mp3`, and the JSONL master + provenance are updated. This
//! test puts three shell scripts on `PATH` that stand in for the external
//! tools (no network) and drives the real code path — including the owned
//! encoder — into a temp mp3/provenance directory, so nothing in `fixtures/`
//! is written.
//!
//! One test in its own binary: it mutates `PATH` for the process, which is
//! safe only because no sibling test in this binary runs in parallel.

mod common;

use std::os::unix::fs::PermissionsExt;
use std::path::Path;

use common::{fixture, read, temp_dir};
use json::Value;

use picapack::audiofetch;
use picapack::rows::{self, Master};

/// Stereo PCM frames the fake `ffmpeg` emits as raw S16LE on stdout.
const FAKE_PCM_FRAMES: usize = 4096;

/// A `ByteSource` over an in-memory MP3 stream for the owned decoder.
struct SliceSource<'a> {
    data: &'a [u8],
    pos: usize,
}

impl mp3::ByteSource for SliceSource<'_> {
    fn read(&mut self, dst: &mut [u8]) -> u32 {
        let remaining = self.data.len() - self.pos;
        let n = remaining.min(dst.len());
        dst[..n].copy_from_slice(&self.data[self.pos..self.pos + n]);
        self.pos += n;
        n as u32
    }
}

/// Decode an MP3 with the owned `lib-mp3` streaming decoder: asserts a clean
/// frame-boundary end and returns the stream info plus every decoded frame.
fn decode_with_lib_mp3(bytes: &[u8]) -> (mp3::Info, Vec<mp3::Stereo>) {
    let source = SliceSource { data: bytes, pos: 0 };
    let mut info = mp3::Info::default();
    let mut stream = mp3::Stream::open(source, Some(&mut info)).expect("lib-mp3 stream open");
    let mut frames = Vec::new();
    let mut chunk = [mp3::Stereo::default(); 1152];
    loop {
        let (status, decoded) = stream.read(&mut chunk);
        assert_eq!(status, mp3::Status::Ok, "lib-mp3 stream read");
        if decoded == 0 {
            break;
        }
        frames.extend_from_slice(&chunk[..decoded]);
    }
    assert_eq!(stream.get_info(&mut info), mp3::Status::Ok, "lib-mp3 get_info");
    stream.close();
    (info, frames)
}

fn write_tool(dir: &Path, name: &str, body: &str) {
    let path = dir.join(name);
    std::fs::write(&path, body).unwrap();
    let mut perms = std::fs::metadata(&path).unwrap().permissions();
    perms.set_mode(0o755);
    std::fs::set_permissions(&path, perms).unwrap();
}

fn install_fake_tools(tools_dir: &Path) {
    std::fs::create_dir_all(tools_dir).unwrap();
    // `yt-dlp`: refuses any URL containing "dead" (to exercise the candidate
    // retry and the ytsearch fallback), otherwise writes a stand-in source
    // file and prints the three tab-separated metadata fields.
    write_tool(
        tools_dir,
        "yt-dlp",
        r#"#!/bin/sh
case "$*" in
  *dead*) echo "ERROR: Video unavailable" >&2; exit 1;;
esac
out=""
prev=""
for a in "$@"; do
  if [ "$prev" = "-o" ]; then out="$a"; fi
  prev="$a"
done
path=$(printf '%s' "$out" | sed 's/%(ext)s/wav/')
printf 'RIFFFAKE' > "$path"
printf 'FAKEID\tFake Video Title\thttps://www.youtube.com/watch?v=FAKEID\n'
"#,
    );
    // `ffmpeg`: decode to raw interleaved S16LE PCM on stdout — 4096 stereo
    // frames of a deterministic +/-4000 pattern (8 bytes = 2 frames, repeated
    // 2048 times), writing nothing to the requested destination.
    write_tool(
        tools_dir,
        "ffmpeg",
        r#"#!/bin/sh
i=0
while [ "$i" -lt 2048 ]; do
  printf '\240\017\140\360\140\360\240\017'
  i=$((i + 1))
done
"#,
    );
    // `ffprobe`: the declared format facts.
    write_tool(
        tools_dir,
        "ffprobe",
        r#"#!/bin/sh
printf '{"streams":[{"codec_name":"mp3","sample_rate":"44100","channels":2}],"format":{"duration":"12.5"}}\n'
"#,
    );
}

fn sha256_hex(bytes: &[u8]) -> String {
    let digest = sha256::digest(bytes);
    digest.iter().map(|b| format!("{b:02x}")).collect()
}

fn get<'a>(obj: &'a Value, key: &str) -> Option<&'a Value> {
    match obj {
        Value::Object(members) => members.iter().find(|(k, _)| k == key).map(|(_, v)| v),
        _ => None,
    }
}

fn get_str(obj: &Value, key: &str) -> Option<String> {
    match get(obj, key) {
        Some(Value::String(s)) => Some(s.clone()),
        _ => None,
    }
}

fn get_int(obj: &Value, key: &str) -> Option<i64> {
    match get(obj, key) {
        Some(Value::Number(n)) => n.as_str().parse::<i64>().ok(),
        _ => None,
    }
}

fn parse_selection(entries: &str) -> std::path::PathBuf {
    let dir = temp_dir("fetch-selection");
    let path = dir.join("selection.json");
    std::fs::write(&path, entries).unwrap();
    path
}

#[test]
fn fetch_and_run_shell_out_to_the_tools_and_update_the_jsonl_master() {
    let dir = temp_dir("fetch-tools");
    let tools = dir.join("bin");
    install_fake_tools(&tools);
    // Prepend the fake tools; keep the rest of PATH intact.
    let old_path = std::env::var_os("PATH").unwrap_or_default();
    let mut parts: Vec<std::path::PathBuf> = vec![tools.clone()];
    parts.extend(std::env::split_paths(&old_path));
    std::env::set_var("PATH", std::env::join_paths(parts).unwrap());

    // ---- fetch: a dead first candidate -> retry; an empty candidate list ->
    // ytsearch fallback.
    let master_path = dir.join("master.jsonl");
    std::fs::write(&master_path, read("catalog.seed.jsonl")).unwrap();
    let mut master = Master::load(&master_path).unwrap();
    let selection = parse_selection(
        r#"[
  {
    "release_id": 857505,
    "release_title": "A Love Supreme",
    "artist": "John Coltrane",
    "recording_id": 1,
    "title": "Part I - Acknowledgement",
    "position": 1,
    "youtube_uri": "https://www.youtube.com/watch?v=good",
    "video_title": "good",
    "match_score": 2,
    "videos_available": 2,
    "video_candidates": [
      {"uri": "https://www.youtube.com/watch?v=dead", "title": "dead", "score": 2},
      {"uri": "https://www.youtube.com/watch?v=good", "title": "good", "score": 2}
    ]
  },
  {
    "release_id": 37006,
    "release_title": "Bitches Brew",
    "artist": "Miles Davis",
    "recording_id": 25,
    "title": "Miles Runs The Voodoo Down",
    "position": 1,
    "youtube_uri": "https://www.youtube.com/watch?v=dead",
    "video_title": "dead",
    "match_score": 4,
    "videos_available": 1,
    "video_candidates": []
  }
]"#,
    );
    let mp3_dir = dir.join("mp3");
    let provenance = dir.join("provenance.json");
    let rc = audiofetch::cmd_fetch_paths(
        &mut master,
        &master_path,
        &selection,
        false,
        false,
        &mp3_dir,
        &provenance,
    );
    assert_eq!(rc, 0, "fetch with fake tools must succeed");

    // The content-addressed file is written and named by its own digest, and
    // it is a valid MP3 produced by the owned encoder (ffmpeg only decoded).
    let mp3_files: Vec<std::path::PathBuf> = std::fs::read_dir(&mp3_dir)
        .unwrap()
        .flatten()
        .map(|e| e.path())
        .collect();
    assert_eq!(mp3_files.len(), 1, "both recordings share one encoded digest");
    let final_path = mp3_files[0].clone();
    let bytes = std::fs::read(&final_path).unwrap();
    let digest = sha256_hex(&bytes);
    assert_eq!(
        final_path.file_name().unwrap().to_string_lossy(),
        format!("{digest}.mp3")
    );
    let (info, decoded) = decode_with_lib_mp3(&bytes);
    assert_eq!(info.sample_rate, 44100);
    assert_eq!(info.channels, 2);
    assert_eq!(info.layer, 3);
    assert_eq!(info.bitrate_kbps, 128);
    assert_eq!(info.frame_samples, 1152);
    let expected_frames = mp3::encode_frame_count(FAKE_PCM_FRAMES) * 1152;
    assert_eq!(decoded.len(), expected_frames, "decoded sample count");
    assert!(
        decoded[mp3::ENCODER_DELAY_SAMPLES..].iter().any(|s| s.left != 0 || s.right != 0),
        "decoded PCM after the encoder delay is not silent"
    );

    // The master was rewritten: both recordings point at the digest, the
    // asset row carries the path and byte count, and duration is the probed
    // duration (12.5 s) minus the encoder delay + tail padding, rounded
    // half-to-even to 12.
    let reloaded = Master::load(&master_path).unwrap();
    for rid in [1i64, 25] {
        let rec = reloaded
            .find("recording", |r| rows::row_int(r, "id") == Some(rid))
            .unwrap_or_else(|| panic!("recording {rid} missing"));
        assert_eq!(rows::row_str(rec, "audio_sha256").as_deref(), Some(digest.as_str()));
        assert_eq!(rows::row_str(rec, "audio_codec").as_deref(), Some("MP3"));
        assert_eq!(rows::row_int(rec, "audio_sample_rate"), Some(44100));
        assert_eq!(rows::row_int(rec, "audio_channels"), Some(2));
        assert_eq!(rows::row_int(rec, "duration_s"), Some(12), "round-half-to-even");
    }
    let asset = reloaded
        .find("asset", |a| rows::row_str(a, "sha256").as_deref() == Some(digest.as_str()))
        .expect("asset row written");
    assert_eq!(
        rows::row_str(asset, "path").as_deref(),
        Some(format!("fixtures/audio/mp3/{digest}.mp3").as_str())
    );
    assert_eq!(rows::row_int(asset, "bytes"), Some(bytes.len() as i64));

    // Provenance is the audit: candidate retry recorded "discogs video", the
    // empty candidate list recorded the ytsearch fallback, and the file is
    // Python-`json`-shaped (indent=2, sorted keys).
    let prov_text = std::fs::read_to_string(&provenance).unwrap();
    assert!(prov_text.starts_with("{\n  \""), "{}", &prov_text[..40.min(prov_text.len())]);
    let prov = json::parse(prov_text.as_bytes()).unwrap();
    let entry = get(&prov, &digest).expect("provenance entry");
    assert_eq!(get_int(entry, "bytes"), Some(bytes.len() as i64));
    let decoded_samples = mp3::encode_frame_count(FAKE_PCM_FRAMES) * 1152;
    let tail_samples = decoded_samples - mp3::ENCODER_DELAY_SAMPLES - FAKE_PCM_FRAMES;
    let expected_duration =
        12.5 - (mp3::ENCODER_DELAY_SAMPLES + tail_samples) as f64 / 44100.0;
    let recorded_duration = match get(entry, "duration_s") {
        Some(Value::Number(n)) => n.as_str().parse::<f64>().unwrap(),
        Some(Value::String(s)) => s.parse::<f64>().unwrap(),
        other => panic!("provenance duration_s: {other:?}"),
    };
    assert!(
        (recorded_duration - expected_duration).abs() < 1e-6,
        "provenance duration {recorded_duration} vs {expected_duration}"
    );
    assert_eq!(get_int(entry, "recording_id"), Some(25), "last write wins for one digest");
    assert_eq!(
        get_str(entry, "note").as_deref(),
        Some(audiofetch::PROVENANCE_NOTE)
    );
    let source = get(entry, "source").unwrap();
    assert_eq!(
        get_str(source, "resolved_via").as_deref(),
        Some("ytsearch fallback")
    );
    assert_eq!(get_str(source, "service").as_deref(), Some("youtube"));
    let encoded = get(entry, "encoded").unwrap();
    assert_eq!(get_str(encoded, "codec").as_deref(), Some("MP3"));
    assert_eq!(get_int(encoded, "sample_rate"), Some(44100));
    assert_eq!(get_int(encoded, "channels"), Some(2));
    assert_eq!(get_str(encoded, "bitrate").as_deref(), Some("128k"));

    // A selection naming a recording that is not in the master fails cleanly.
    let bad_selection = parse_selection(
        r#"[{"release_id": 1, "release_title": "X", "artist": "Y", "recording_id": 999999, "title": "Ghost", "position": 1, "youtube_uri": "https://www.youtube.com/watch?v=good", "video_title": "good", "match_score": 1, "videos_available": 1, "video_candidates": []}]"#,
    );
    let before = std::fs::read(&master_path).unwrap();
    let rc = audiofetch::cmd_fetch_paths(
        &mut master,
        &master_path,
        &bad_selection,
        false,
        false,
        &mp3_dir,
        &provenance,
    );
    assert_eq!(rc, 1, "a missing recording must fail the entry");
    assert_eq!(std::fs::read(&master_path).unwrap(), before);

    // ---- run: select (offline from the fixtures' videos[]) then fetch then
    // report, all into temp paths.
    let run_master_path = dir.join("run.jsonl");
    std::fs::write(&run_master_path, read("catalog.seed.jsonl")).unwrap();
    let mut run_master = Master::load(&run_master_path).unwrap();
    let run_selection = dir.join("run-selection.json");
    let run_mp3 = dir.join("run-mp3");
    let run_prov = dir.join("run-provenance.json");
    let rc = audiofetch::cmd_run_paths(
        &mut run_master,
        &run_master_path,
        10,
        true,
        &run_selection,
        &run_mp3,
        &run_prov,
    );
    assert_eq!(rc, 0, "run with fake tools must succeed");
    let sel = json::parse(&std::fs::read(&run_selection).unwrap()).unwrap();
    let sel_items = match &sel {
        Value::Array(items) => items.clone(),
        other => panic!("selection: {other:?}"),
    };
    assert_eq!(sel_items.len(), 10);
    let reloaded = Master::load(&run_master_path).unwrap();
    assert_eq!(reloaded.count("recording"), 10);
    for rec in reloaded.rows("recording") {
        assert_eq!(
            rows::row_str(rec, "audio_sha256").as_deref(),
            Some(digest.as_str()),
            "every recording must point at the fetched digest"
        );
    }
    let run_prov_value = json::parse(&std::fs::read(&run_prov).unwrap()).unwrap();
    assert!(get(&run_prov_value, &digest).is_some());
    let run_path = run_mp3.join(format!("{digest}.mp3"));
    assert!(run_path.is_file());
    // Deterministic: ten more encodes of the same PCM reproduce the bytes.
    assert_eq!(std::fs::read(&run_path).unwrap(), bytes);

    // The fixtures were not touched by the test.
    assert!(fixture("audio/provenance.json").is_file());
    let _ = std::fs::remove_dir_all(&dir);
}
