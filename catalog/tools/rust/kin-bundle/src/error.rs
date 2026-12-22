//! Named refusals for the `kin-bundle` layer.
//!
//! Container refusals keep the exact `lib-kinfile` names (`BAD_MAGIC`,
//! `CHECKSUM`, `ENTRY_HASH`, `BAD_INDEX`, ...). Bundle-layer refusals are
//! named in `docs/AUTHORITY.md` ("Bundle tool") and never collapse into a
//! generic error: every rejection carries its stable code.

use std::fmt;

/// A named refusal: `code` is stable and printable, `detail` is diagnostic.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct BundleError {
    pub code: &'static str,
    pub detail: String,
}

impl BundleError {
    pub fn new(code: &'static str, detail: impl Into<String>) -> Self {
        Self {
            code,
            detail: detail.into(),
        }
    }

    /// Wrap a `lib-kinfile` refusal, preserving its stable name.
    pub fn from_kinfile(refusal: kinfile::Refusal) -> Self {
        Self {
            code: refusal.name(),
            detail: String::new(),
        }
    }

    /// Wrap an `std::io::Error` with a named `IO` refusal.
    pub fn io(context: impl AsRef<str>, error: std::io::Error) -> Self {
        Self::new("IO", format!("{}: {error}", context.as_ref()))
    }
}

impl fmt::Display for BundleError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        if self.detail.is_empty() {
            f.write_str(self.code)
        } else {
            write!(f, "{}: {}", self.code, self.detail)
        }
    }
}

impl std::error::Error for BundleError {}

impl From<kinfile::Refusal> for BundleError {
    fn from(value: kinfile::Refusal) -> Self {
        Self::from_kinfile(value)
    }
}
