//! kin-bundle — the `.kin` bundle tool (ADR 0009 migration step 3).
//!
//! Packs a share-bundle directory into one `.kin` v1 file over `lib-kinfile`,
//! unpacks it byte-identically, and inspects/verifies it without loading
//! payloads. The `MANF` chunk is the canonical `kin-bundle/1` manifest
//! (`catalog/schema/kin-bundle-1.json`, `catalog/generated/rust/kin_bundle.rs`);
//! the share-bundle `manifest.json` stays the authority for the share profile
//! and is stored verbatim as a `meta` entry.

pub mod canonical;
pub mod error;
pub mod manifest;
pub mod ops;
pub mod source;

/// Generated `kin-bundle/1` schema bindings (never edited by hand).
#[path = "../../../../generated/rust/kin_bundle.rs"]
pub mod generated;

pub use error::BundleError;
pub use manifest::{
    hex_string, media_type_for_path, parse_manifest, parse_sha256_hex, require_paths,
    role_for_path, sha256_hex, validate_safe_path, validate_share_manifest, Manifest,
    ManifestEntry,
};
pub use ops::{
    inspect_file, inspect_source, pack_directory, pack_to_file, unpack_file, verify_file,
    verify_source, InspectReport, PackReport, UnpackReport,
};
pub use source::FileSource;

/// The manifest schema id this tool writes (`kin-bundle/1` from the generated
/// bindings, not a hand-copied string).
pub const SCHEMA_ID: &str = generated::SCHEMA_ID;
