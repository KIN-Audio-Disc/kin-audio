//! The JSONL authoring path: Discogs fixture → master rows, the pre-pack
//! integrity gates, and the JSONL export/import merge.
//!
//! Port of `tools/picauthor/picauthor.py` with SQLite removed (owner decision
//! 2026-12-21, option C). The master is the JSONL file ([`crate::rows::Master`])
//! — the one authoring authority — and every command mutates that store and
//! writes it back canonically. There are no migrations and no `.db`.
//!
//! Offline only: the Python `--online` fetch is dropped (the recorded fixtures
//! under `fixtures/discogs/` are committed). Every mapping rule — audio-track
//! filtering, UPC extraction, writer/producer/featuring roles, the even share
//! split, the deterministic fixture hashes, the per-release audio descriptor —
//! is ported verbatim so `seed-all` reproduces the committed ids and rows.

mod common;
mod gate;
mod io;
mod seed;

pub use common::{
    default_fixture, pica_root, repr_value, seed_dir, AUDIO_CODEC_VALUES, DEFAULT_ROLES,
    FIXTURE_AUDIO_CHANNELS, FIXTURE_AUDIO_CODEC, FIXTURE_AUDIO_SAMPLE_RATE,
    FIXTURE_PCM_BYTES_PER_SAMPLE, FORMAT_VERSION, NON_AUDIO_POSITIONS,
};
pub use gate::check;
pub use io::{export_master, import_into};
pub use seed::{
    audio_tracks, extract_upc, fixture_audio_channels, fixture_audio_sha256,
    fixture_cover_sha256, fixture_slug, is_featuring_role, is_producer_role, is_writer_role,
    ordered_unique, parse_duration, primary_image_uri, seed_catalog_dir, seed_fixture,
    seed_release, split_shares, vendored_cover,
};
