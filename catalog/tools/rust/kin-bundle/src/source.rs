//! `std::fs::File` as a `lib-kinfile` [`kinfile::Source`].
//!
//! Reads are positioned (`Seek` + `Read`) so open/inspect never loads the
//! file into memory and only touches the header/chunk headers/index ranges
//! requested by `lib-kinfile`.

use std::fs::File;
use std::io::{Read, Seek, SeekFrom};
use std::path::Path;

use crate::error::BundleError;

/// Positioned file source for the `.kin` reader.
pub struct FileSource {
    file: File,
}

impl FileSource {
    pub fn open(path: &Path) -> Result<Self, BundleError> {
        let file = File::open(path)
            .map_err(|error| BundleError::io(format!("open {}", path.display()), error))?;
        Ok(Self { file })
    }
}

impl kinfile::Source for FileSource {
    fn read_at(&mut self, offset: u64, buf: &mut [u8]) -> Result<usize, kinfile::Refusal> {
        if buf.is_empty() {
            return Ok(0);
        }
        self.file
            .seek(SeekFrom::Start(offset))
            .map_err(|_| kinfile::Refusal::InvalidArgument)?;
        let mut filled = 0usize;
        while filled < buf.len() {
            match self.file.read(&mut buf[filled..]) {
                Ok(0) => break,
                Ok(count) => filled += count,
                Err(error) if error.kind() == std::io::ErrorKind::Interrupted => continue,
                Err(_) => return Err(kinfile::Refusal::InvalidArgument),
            }
        }
        Ok(filled)
    }
}
