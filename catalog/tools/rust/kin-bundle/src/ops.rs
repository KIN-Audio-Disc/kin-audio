//! pack / unpack / inspect / verify over `lib-kinfile`.

use std::collections::{HashMap, HashSet};
use std::path::{Path, PathBuf};

use crate::error::BundleError;
use crate::manifest::{self, Manifest};
use crate::source::FileSource;

/// Result of a successful `pack`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct PackReport {
    pub entries: u32,
    pub file_bytes: u64,
    pub manifest_bytes: usize,
}

/// Result of a successful `unpack`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct UnpackReport {
    pub entries: u32,
    pub bytes: u64,
}

/// Result of `inspect` (and `verify` when `verified` is true).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct InspectReport {
    pub info: kinfile::FileInfo,
    pub manifest_size: usize,
    pub manifest_sha256: [u8; 32],
    pub manifest_text: String,
    pub manifest: Manifest,
    pub index: Vec<kinfile::IndexEntry>,
    pub verified: bool,
    pub verified_entries: u32,
    pub verified_bytes: u64,
}

pub(crate) fn zeroed(len: usize) -> Result<Vec<u8>, BundleError> {
    let mut buffer = Vec::new();
    buffer
        .try_reserve_exact(len)
        .map_err(|_| BundleError::new("LIMIT", format!("cannot allocate {len} bytes")))?;
    buffer.resize(len, 0);
    Ok(buffer)
}

fn walk_bundle(
    dir: &Path,
    prefix: &str,
    files: &mut Vec<(String, PathBuf)>,
) -> Result<(), BundleError> {
    let mut entries: Vec<std::fs::DirEntry> = std::fs::read_dir(dir)
        .map_err(|error| BundleError::io(format!("read {}", dir.display()), error))?
        .collect::<Result<Vec<_>, _>>()
        .map_err(|error| BundleError::io(format!("read {}", dir.display()), error))?;
    entries.sort_by(|left, right| left.file_name().cmp(&right.file_name()));
    for entry in entries {
        let name = entry.file_name().into_string().map_err(|_| {
            BundleError::new("UNSUPPORTED_ENTRY", "bundle contains a non-UTF-8 file name")
        })?;
        let relative = if prefix.is_empty() {
            name
        } else {
            format!("{prefix}/{name}")
        };
        if let Err(error) = manifest::validate_safe_path(&relative) {
            return Err(BundleError::new(
                "UNSUPPORTED_ENTRY",
                format!("bundle path '{relative}' is not safe ({})", error.detail),
            ));
        }
        let metadata = std::fs::symlink_metadata(entry.path())
            .map_err(|error| BundleError::io(format!("stat {}", entry.path().display()), error))?;
        if metadata.file_type().is_symlink() {
            return Err(BundleError::new(
                "UNSUPPORTED_ENTRY",
                format!("symlink '{relative}' is not a regular file"),
            ));
        }
        if metadata.is_dir() {
            walk_bundle(&entry.path(), &relative, files)?;
        } else if metadata.is_file() {
            files.push((relative, entry.path()));
        } else {
            return Err(BundleError::new(
                "UNSUPPORTED_ENTRY",
                format!("'{relative}' is not a regular file"),
            ));
        }
    }
    Ok(())
}

fn collect_bundle_files(root: &Path) -> Result<Vec<(String, PathBuf)>, BundleError> {
    let metadata = std::fs::symlink_metadata(root)
        .map_err(|error| BundleError::io(format!("stat {}", root.display()), error))?;
    if metadata.file_type().is_symlink() || !metadata.is_dir() {
        return Err(BundleError::new(
            "UNSUPPORTED_ENTRY",
            format!("bundle root {} is not a directory", root.display()),
        ));
    }
    let mut files = Vec::new();
    walk_bundle(root, "", &mut files)?;
    files.sort_by(|left, right| left.0.as_bytes().cmp(right.0.as_bytes()));
    Ok(files)
}

/// Pack a share-bundle directory into `.kin` bytes (deterministic).
///
/// Regular files are walked in sorted-path byte order; `manifest.json`, when
/// present, is checked for valid JSON with `schema` `"kin-share-bundle/1"` and
/// stored verbatim (no second metadata authority). The `MANF` payload is the
/// canonical `kin-bundle/1` JSON manifest, `ENTR` chunks follow manifest
/// order, and the sorted `INDX` chunk is written last.
pub fn pack_directory(
    input_dir: &Path,
    compress: bool,
) -> Result<(Vec<u8>, PackReport), BundleError> {
    let files = collect_bundle_files(input_dir)?;
    let mut datas: Vec<Vec<u8>> = Vec::with_capacity(files.len());
    let mut manifest_entries = Vec::with_capacity(files.len());
    let mut seen_sha: HashMap<String, String> = HashMap::new();
    for (relative, absolute) in &files {
        let data = std::fs::read(absolute)
            .map_err(|error| BundleError::io(format!("read {}", absolute.display()), error))?;
        if relative == "manifest.json" {
            manifest::validate_share_manifest(&data)?;
        }
        let sha = manifest::sha256_hex(&data);
        if let Some(other) = seen_sha.insert(sha.clone(), relative.clone()) {
            return Err(BundleError::new(
                "DUPLICATE_SHA256",
                format!("'{other}' and '{relative}' share sha256 {sha}"),
            ));
        }
        manifest_entries.push(manifest::ManifestEntry {
            sha256: sha,
            bytes: data.len() as u64,
            role: manifest::role_for_path(relative).to_string(),
            media_type: manifest::media_type_for_path(relative).map(str::to_string),
            path: Some(relative.clone()),
            codec: None,
        });
        datas.push(data);
    }

    let manifest = Manifest::new(manifest_entries);
    let manifest_bytes = manifest.to_canonical_bytes();
    let specs: Vec<kinfile::EntrySpec<'_>> = datas
        .iter()
        .map(|data| kinfile::EntrySpec {
            data: data.as_slice(),
            compression: if compress {
                kinfile::Compression::Deflate
            } else {
                kinfile::Compression::Store
            },
        })
        .collect();
    let options = kinfile::WriteOptions {
        sign: None,
        index: true,
    };
    let bound = kinfile::write_kin_bound(&manifest_bytes, &specs, &options)?;
    let mut out = zeroed(bound)?;
    let written = kinfile::write_kin(&manifest_bytes, &specs, &options, &mut out)?;
    out.truncate(written);
    let report = PackReport {
        entries: manifest.entries.len() as u32,
        file_bytes: written as u64,
        manifest_bytes: manifest_bytes.len(),
    };
    Ok((out, report))
}

/// Pack a share-bundle directory and write the `.kin` file to `out_path`.
pub fn pack_to_file(
    input_dir: &Path,
    out_path: &Path,
    compress: bool,
) -> Result<PackReport, BundleError> {
    let (bytes, report) = pack_directory(input_dir, compress)?;
    std::fs::write(out_path, &bytes)
        .map_err(|error| BundleError::io(format!("write {}", out_path.display()), error))?;
    Ok(report)
}

fn read_manifest_bytes<S: kinfile::Source>(
    reader: &mut kinfile::Reader<S>,
    info: &kinfile::FileInfo,
) -> Result<Vec<u8>, BundleError> {
    let size = usize::try_from(info.manifest_size)
        .map_err(|_| BundleError::new("LIMIT", "manifest size does not fit usize"))?;
    let mut buffer = zeroed(size)?;
    let written = reader.manifest(&mut buffer)?;
    if written != size {
        return Err(BundleError::new(
            "LIMIT",
            "manifest copy length disagrees with the header",
        ));
    }
    Ok(buffer)
}

fn read_index<S: kinfile::Source>(
    reader: &mut kinfile::Reader<S>,
    info: &kinfile::FileInfo,
) -> Result<Vec<kinfile::IndexEntry>, BundleError> {
    if info.has_index == 0 {
        return Ok(Vec::new());
    }
    let size = usize::try_from(info.index_size)
        .map_err(|_| BundleError::new("LIMIT", "index size does not fit usize"))?;
    let mut scratch = zeroed(size)?;
    let count = reader.validate_index(&mut scratch)?;
    let mut records = Vec::new();
    records
        .try_reserve_exact(count as usize)
        .map_err(|_| BundleError::new("LIMIT", "cannot allocate the index record table"))?;
    for ordinal in 0..count {
        records.push(reader.index_entry(ordinal, &mut scratch)?);
    }
    Ok(records)
}

fn parse_manifest_bytes(bytes: Vec<u8>) -> Result<(Manifest, String, [u8; 32]), BundleError> {
    let digest = sha256::digest(&bytes);
    let text = String::from_utf8(bytes)
        .map_err(|_| BundleError::new("MANIFEST_JSON", "manifest is not valid UTF-8"))?;
    let manifest = manifest::parse_manifest(text.as_bytes())?;
    Ok((manifest, text, digest))
}

fn find_index_record<'a>(
    index: &'a [kinfile::IndexEntry],
    sha: &[u8; 32],
) -> Option<&'a kinfile::IndexEntry> {
    index
        .binary_search_by(|record| record.sha256.cmp(sha))
        .ok()
        .map(|position| &index[position])
}

fn check_manifest_against_index(
    manifest: &Manifest,
    index: &[kinfile::IndexEntry],
) -> Result<(), BundleError> {
    let mut previous_offset: Option<u64> = None;
    for entry in &manifest.entries {
        let sha = manifest::parse_sha256_hex(&entry.sha256)?;
        let record = find_index_record(index, &sha).ok_or_else(|| {
            BundleError::new(
                "ENTRY_NOT_FOUND",
                format!(
                    "manifest entry {} is not in the container index",
                    entry.sha256
                ),
            )
        })?;
        if record.raw_size as u64 != entry.bytes {
            return Err(BundleError::new(
                "MANIFEST_BYTES_MISMATCH",
                format!(
                    "manifest declares {} bytes for {} but the ENTR chunk has {}",
                    entry.bytes, entry.sha256, record.raw_size
                ),
            ));
        }
        if let Some(previous) = previous_offset {
            if record.offset <= previous {
                return Err(BundleError::new(
                    "MANIFEST_ENTRY_ORDER",
                    format!(
                        "manifest order disagrees with ENTR chunk order at {}",
                        entry.sha256
                    ),
                ));
            }
        }
        previous_offset = Some(record.offset);
    }
    Ok(())
}

fn find_entry<S: kinfile::Source>(
    reader: &mut kinfile::Reader<S>,
    sha: &[u8; 32],
    has_index: bool,
    max_raw: u64,
    info: &kinfile::FileInfo,
    walk_scratch: &mut Vec<u8>,
) -> Result<kinfile::IndexEntry, BundleError> {
    if has_index {
        // The index was validated by `read_index`; the cached state needs no
        // scratch for the binary search itself.
        return reader.find(sha, &mut []).map_err(BundleError::from);
    }
    let total = usize::try_from(info.total_size).unwrap_or(usize::MAX);
    let max_raw_usize = usize::try_from(max_raw).unwrap_or(usize::MAX);
    let cap = total.saturating_add(max_raw_usize);
    let mut want = max_raw_usize.max(1);
    loop {
        if walk_scratch.len() < want {
            *walk_scratch = zeroed(want)?;
        }
        match reader.find(sha, walk_scratch) {
            Ok(entry) => return Ok(entry),
            Err(kinfile::Refusal::ScratchTooSmall) => {
                let next = want.checked_mul(2).ok_or_else(|| {
                    BundleError::new("LIMIT", "scratch size overflow while walking entries")
                })?;
                if next > cap {
                    return Err(BundleError::new(
                        "LIMIT",
                        "scratch needed to walk entries exceeds the file bound",
                    ));
                }
                want = next;
            }
            Err(error) => return Err(error.into()),
        }
    }
}

fn verify_entries<S: kinfile::Source>(
    reader: &mut kinfile::Reader<S>,
    manifest: &Manifest,
    info: &kinfile::FileInfo,
    collect: bool,
) -> Result<(Vec<Vec<u8>>, u64), BundleError> {
    let max_raw = manifest
        .entries
        .iter()
        .map(|entry| entry.bytes)
        .max()
        .unwrap_or(0);
    let mut walk_scratch: Vec<u8> = Vec::new();
    let mut previous_offset: Option<u64> = None;
    let mut payloads: Vec<Vec<u8>> = Vec::new();
    if collect {
        payloads
            .try_reserve_exact(manifest.entries.len())
            .map_err(|_| {
                BundleError::new("LIMIT", "cannot allocate the extracted payload table")
            })?;
    }
    let mut total = 0u64;
    for entry in &manifest.entries {
        let sha = manifest::parse_sha256_hex(&entry.sha256)?;
        let found = find_entry(
            reader,
            &sha,
            info.has_index != 0,
            max_raw,
            info,
            &mut walk_scratch,
        )?;
        if found.raw_size as u64 != entry.bytes {
            return Err(BundleError::new(
                "MANIFEST_BYTES_MISMATCH",
                format!(
                    "manifest declares {} bytes for {} but the ENTR chunk has {}",
                    entry.bytes, entry.sha256, found.raw_size
                ),
            ));
        }
        if let Some(previous) = previous_offset {
            if found.offset <= previous {
                return Err(BundleError::new(
                    "MANIFEST_ENTRY_ORDER",
                    format!(
                        "manifest order disagrees with ENTR chunk order at {}",
                        entry.sha256
                    ),
                ));
            }
        }
        previous_offset = Some(found.offset);
        let raw = usize::try_from(found.raw_size)
            .map_err(|_| BundleError::new("LIMIT", "entry size does not fit usize"))?;
        let mut out = zeroed(raw)?;
        let mut data_scratch = if found.flags & kinfile::FLAG_COMPRESSED != 0 {
            zeroed(
                usize::try_from(found.stored_size)
                    .map_err(|_| BundleError::new("LIMIT", "stored size does not fit usize"))?,
            )?
        } else {
            Vec::new()
        };
        let written = reader.read_entry(&found, &mut out, &mut data_scratch)?;
        if written != raw {
            return Err(BundleError::new(
                "LIMIT",
                "entry read length disagrees with the chunk header",
            ));
        }
        total = total
            .checked_add(raw as u64)
            .ok_or_else(|| BundleError::new("LIMIT", "verified byte total overflow"))?;
        if collect {
            payloads.push(out);
        }
    }
    Ok((payloads, total))
}

/// Inspect a `.kin` source: header, canonical manifest, entries and index
/// table without reading `ENTR` payloads. With `verify`, every entry's CRC-32
/// and SHA-256 is checked as well.
pub fn inspect_source<S: kinfile::Source>(
    source: S,
    verify: bool,
) -> Result<InspectReport, BundleError> {
    let mut reader = kinfile::Reader::open(source)?;
    let info = *reader.info();
    let manifest_bytes = read_manifest_bytes(&mut reader, &info)?;
    let manifest_size = manifest_bytes.len();
    let (manifest, manifest_text, manifest_sha256) = parse_manifest_bytes(manifest_bytes)?;
    if manifest.entries.len() != info.entry_count as usize {
        return Err(BundleError::new(
            "MANIFEST_ENTRY_COUNT",
            format!(
                "manifest declares {} entries but the container has {} ENTR chunks",
                manifest.entries.len(),
                info.entry_count
            ),
        ));
    }
    let index = read_index(&mut reader, &info)?;
    if info.has_index != 0 {
        check_manifest_against_index(&manifest, &index)?;
    }
    let mut report = InspectReport {
        info,
        manifest_size,
        manifest_sha256,
        manifest_text,
        manifest,
        index,
        verified: false,
        verified_entries: 0,
        verified_bytes: 0,
    };
    if verify {
        let (_, total) = verify_entries(&mut reader, &report.manifest, &info, false)?;
        report.verified = true;
        report.verified_entries = report.manifest.entries.len() as u32;
        report.verified_bytes = total;
    }
    Ok(report)
}

/// Inspect (and optionally verify) a `.kin` file.
pub fn inspect_file(path: &Path, verify: bool) -> Result<InspectReport, BundleError> {
    let source = FileSource::open(path)?;
    inspect_source(source, verify)
}

/// Full verification of a `.kin` source: envelope, index, manifest rules,
/// entry order/sizes, CRC-32 and SHA-256 of every entry.
pub fn verify_source<S: kinfile::Source>(source: S) -> Result<InspectReport, BundleError> {
    inspect_source(source, true)
}

/// Full verification of a `.kin` file.
pub fn verify_file(path: &Path) -> Result<InspectReport, BundleError> {
    inspect_file(path, true)
}

fn scan_existing(
    root: &Path,
    prefix: &str,
    files: &mut Vec<String>,
    dirs: &mut Vec<String>,
) -> Result<(), BundleError> {
    let mut entries: Vec<std::fs::DirEntry> = std::fs::read_dir(root)
        .map_err(|error| BundleError::io(format!("read {}", root.display()), error))?
        .collect::<Result<Vec<_>, _>>()
        .map_err(|error| BundleError::io(format!("read {}", root.display()), error))?;
    entries.sort_by(|left, right| left.file_name().cmp(&right.file_name()));
    for entry in entries {
        let name = entry.file_name().into_string().map_err(|_| {
            BundleError::new("UNEXPECTED_FILE", "non-UTF-8 name in the output directory")
        })?;
        let relative = if prefix.is_empty() {
            name
        } else {
            format!("{prefix}/{name}")
        };
        let metadata = std::fs::symlink_metadata(entry.path())
            .map_err(|error| BundleError::io(format!("stat {}", entry.path().display()), error))?;
        if metadata.file_type().is_symlink() {
            return Err(BundleError::new(
                "UNEXPECTED_FILE",
                format!("symlink '{relative}' in the output directory"),
            ));
        }
        if metadata.is_dir() {
            dirs.push(relative.clone());
            scan_existing(&entry.path(), &relative, files, dirs)?;
        } else if metadata.is_file() {
            files.push(relative);
        } else {
            return Err(BundleError::new(
                "UNEXPECTED_FILE",
                format!("non-regular '{relative}' in the output directory"),
            ));
        }
    }
    Ok(())
}

fn check_output_dir(out_dir: &Path, paths: &[String]) -> Result<(), BundleError> {
    match std::fs::symlink_metadata(out_dir) {
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => return Ok(()),
        Err(error) => {
            return Err(BundleError::io(
                format!("stat {}", out_dir.display()),
                error,
            ))
        }
        Ok(metadata) => {
            if metadata.file_type().is_symlink() || !metadata.is_dir() {
                return Err(BundleError::new(
                    "PATH_CONFLICT",
                    format!("output path {} is not a directory", out_dir.display()),
                ));
            }
        }
    }
    let manifest_set: HashSet<&str> = paths.iter().map(String::as_str).collect();
    let mut allowed_dirs: HashSet<String> = HashSet::new();
    for path in paths {
        let mut offset = 0usize;
        while let Some(relative) = path[offset..].find('/') {
            let end = offset + relative;
            allowed_dirs.insert(path[..end].to_string());
            offset = end + 1;
        }
    }
    let mut files = Vec::new();
    let mut dirs = Vec::new();
    scan_existing(out_dir, "", &mut files, &mut dirs)?;
    for file in files {
        if manifest_set.contains(file.as_str()) {
            continue;
        }
        if allowed_dirs.contains(&file) {
            return Err(BundleError::new(
                "PATH_CONFLICT",
                format!("output path '{file}' is a file where the manifest needs a directory"),
            ));
        }
        return Err(BundleError::new(
            "UNEXPECTED_FILE",
            format!("unexpected existing file '{file}' in the output directory"),
        ));
    }
    for dir in dirs {
        if allowed_dirs.contains(&dir) {
            continue;
        }
        if manifest_set.contains(dir.as_str()) {
            return Err(BundleError::new(
                "PATH_CONFLICT",
                format!("output path '{dir}' is a directory where the manifest declares a file"),
            ));
        }
        return Err(BundleError::new(
            "UNEXPECTED_FILE",
            format!("unexpected existing directory '{dir}' in the output directory"),
        ));
    }
    Ok(())
}

/// Verify and unpack a `.kin` file into `out_dir`, writing each entry to its
/// manifest `path` byte-for-byte. Traversal/absolute/duplicate paths,
/// missing paths, manifest/container disagreements and unexpected existing
/// files in the output directory are refused by name.
pub fn unpack_file(input: &Path, out_dir: &Path) -> Result<UnpackReport, BundleError> {
    let source = FileSource::open(input)?;
    let mut reader = kinfile::Reader::open(source)?;
    let info = *reader.info();
    let manifest_bytes = read_manifest_bytes(&mut reader, &info)?;
    let (manifest, _, _) = parse_manifest_bytes(manifest_bytes)?;
    let paths = manifest::require_paths(&manifest)?;
    if manifest.entries.len() != info.entry_count as usize {
        return Err(BundleError::new(
            "MANIFEST_ENTRY_COUNT",
            format!(
                "manifest declares {} entries but the container has {} ENTR chunks",
                manifest.entries.len(),
                info.entry_count
            ),
        ));
    }
    let index = read_index(&mut reader, &info)?;
    if info.has_index != 0 {
        check_manifest_against_index(&manifest, &index)?;
    }
    let (payloads, total) = verify_entries(&mut reader, &manifest, &info, true)?;
    check_output_dir(out_dir, &paths)?;
    std::fs::create_dir_all(out_dir)
        .map_err(|error| BundleError::io(format!("create {}", out_dir.display()), error))?;
    for (relative, data) in paths.iter().zip(payloads.iter()) {
        let mut target = out_dir.to_path_buf();
        for segment in relative.split('/') {
            target.push(segment);
        }
        if let Some(parent) = target.parent() {
            std::fs::create_dir_all(parent)
                .map_err(|error| BundleError::io(format!("create {}", parent.display()), error))?;
        }
        std::fs::write(&target, data)
            .map_err(|error| BundleError::io(format!("write {}", target.display()), error))?;
    }
    Ok(UnpackReport {
        entries: manifest.entries.len() as u32,
        bytes: total,
    })
}
