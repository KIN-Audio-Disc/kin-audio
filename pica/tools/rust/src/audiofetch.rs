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

mod attach;
mod common;
mod prune;
mod selection;
mod tools;

pub use attach::{attach_recorded, cmd_attach};
pub use common::{
    audio_dir, fixture_dir, selection_path, BITRATE, BITRATE_KBPS, CHANNELS, CODEC,
    ENCODER_DELAY_SAMPLES, NOISE, PROVENANCE_NOTE, SAMPLE_RATE,
};
pub use prune::{cmd_prune, prune_steps};
pub use selection::{
    best_video, cmd_select, fixture_for, norm, overlap, select_entries, selection_ids,
    youtube_videos,
};
pub use tools::{cmd_fetch, cmd_fetch_paths, cmd_run, cmd_run_paths};
