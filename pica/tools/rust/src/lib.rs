//! kin-picapack — the owned Rust implementation of the pica v3 packer.
//!
//! Ports the retired `tools/picapack/picapack.py` and `cover_ingest.py` while
//! linking the owned `kin-lib` rlibs (`lib-json`, `lib-sha256`,
//! `lib-deflate`, `lib-base64`, `lib-utf`, `lib-jpeg`, `lib-png`, `lib-webp`).
//! Every pica policy rule — the fold, `pica-cover-ingest/1` admission, the
//! crop -> box -> RGB444 pipeline, the AUDIO descriptor rules and the v3 wire
//! packing — stays KIN-owned code in this crate.

pub mod audio;
pub mod cover;
pub mod fold;
pub mod ingest;
pub mod jsonutil;
pub mod master;
pub mod pack;
pub mod selftest;

pub use cover::{cover_source, cover_source_bytes, PackError};
pub use pack::{pack_master, report, Sections};
