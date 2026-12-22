// Generated from catalog/schema/kin-bundle-1.json; do not edit.
// Authority: catalog/schema/kin-bundle-1.json ($id kin-bundle/1).
// no_std-compatible: no allocator, no std imports, borrowed data only.
#![allow(dead_code)]

pub const SCHEMA_ID: &str = "kin-bundle/1";

/// An open object whose members are defined by the owning schema.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct OpenObject<'a> {
    /// Canonical JSON text of the object.
    pub json: &'a str,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct KinBundleEntry<'a> {
    pub sha256: &'a str,
    pub bytes: u64,
    pub role: &'a str,
    pub media_type: Option<&'a str>,
    pub path: Option<&'a str>,
    pub codec: Option<OpenObject<'a>>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct KinBundle<'a> {
    pub schema: &'a str,
    pub entries: &'a [KinBundleEntry<'a>],
}
