//! kin-catalog — the owned Rust implementation of the catalog host tools.
//!
//! Ports the retired Python modules `fold.py`, `id3.py`, `validate.py`,
//! `project_pica.py` and `ingest.py` while linking the owned `kin-lib` rlibs
//! (`lib-id3` strict mode, `lib-json`, `lib-sha256`, `lib-base64`, `lib-utf`,
//! `lib-deflate`). NFKD folding policy and the catalog schema invariants stay
//! KIN-owned code in this crate.

pub mod fold;
pub mod ingest;
pub mod project;
pub mod regex;
pub mod validate;
pub mod value;

pub use fold::{fold, FoldRefusal};
pub use ingest::{ingest, IngestError, IngestParams, IngestRefusal};
pub use project::{project, release_song_schema, ProjectionError};
pub use validate::{validate, UnsupportedKeywordError};
pub use value::{
    canonical_json, compact_sorted, json_eq, parse_json_bytes, parse_json_str, pretty_sorted, J,
};

pub use id3::{
    decode_text, parse_id3, strip_id3, text_split, Document as Id3Document, Frame as Id3Frame,
    Refusal as Id3Refusal, RefusalCode as Id3RefusalCode,
};
