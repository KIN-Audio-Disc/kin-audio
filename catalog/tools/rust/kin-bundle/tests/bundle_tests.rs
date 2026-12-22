//! Integration tests for the `kin-bundle` tool: round-trip byte identity,
//! determinism, manifest canonicalisation, named refusals and inspect without
//! entry payload reads.

use std::collections::BTreeMap;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::atomic::{AtomicU64, Ordering};

use kin_bundle::{
    hex_string, inspect_source, pack_directory, pack_to_file, parse_manifest, parse_sha256_hex,
    sha256_hex, unpack_file, verify_source, BundleError, Manifest, ManifestEntry, SCHEMA_ID,
};

static NEXT_TEMP: AtomicU64 = AtomicU64::new(0);

struct TempDir {
    path: PathBuf,
}

impl TempDir {
    fn new(tag: &str) -> Self {
        let id = NEXT_TEMP.fetch_add(1, Ordering::SeqCst);
        let path =
            std::env::temp_dir().join(format!("kin-bundle-test-{}-{tag}-{id}", std::process::id()));
        let _ = fs::remove_dir_all(&path);
        fs::create_dir_all(&path).unwrap();
        Self { path }
    }

    fn join(&self, relative: &str) -> PathBuf {
        self.path.join(relative)
    }
}

impl Drop for TempDir {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.path);
    }
}

fn fixture_bundle() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("tests")
        .join("fixtures")
        .join("sample-bundle")
}

fn read_tree(root: &Path) -> BTreeMap<String, Vec<u8>> {
    fn walk(root: &Path, dir: &Path, out: &mut BTreeMap<String, Vec<u8>>) {
        for entry in fs::read_dir(dir).unwrap() {
            let entry = entry.unwrap();
            let metadata = fs::symlink_metadata(entry.path()).unwrap();
            if metadata.is_dir() {
                walk(root, &entry.path(), out);
            } else if metadata.is_file() {
                let relative = entry
                    .path()
                    .strip_prefix(root)
                    .unwrap()
                    .to_string_lossy()
                    .replace('\\', "/");
                out.insert(relative, fs::read(entry.path()).unwrap());
            }
        }
    }
    let mut out = BTreeMap::new();
    walk(root, root, &mut out);
    out
}

fn write_tree(root: &Path, files: &[(&str, &[u8])]) {
    for (relative, data) in files {
        let path = root.join(relative);
        if let Some(parent) = path.parent() {
            fs::create_dir_all(parent).unwrap();
        }
        fs::write(path, data).unwrap();
    }
}

fn expect_code<T: std::fmt::Debug>(result: Result<T, BundleError>, expected: &str) {
    match result {
        Ok(value) => panic!("expected refusal {expected}, got Ok({value:?})"),
        Err(error) => assert_eq!(error.code, expected, "unexpected refusal: {error}"),
    }
}

fn container_bytes(manifest: &[u8], entries: &[&[u8]], index: bool) -> Vec<u8> {
    let specs: Vec<kinfile::EntrySpec<'_>> = entries
        .iter()
        .map(|data| kinfile::EntrySpec {
            data,
            compression: kinfile::Compression::Store,
        })
        .collect();
    let options = kinfile::WriteOptions { sign: None, index };
    let bound = kinfile::write_kin_bound(manifest, &specs, &options).unwrap();
    let mut out = vec![0u8; bound];
    let written = kinfile::write_kin(manifest, &specs, &options, &mut out).unwrap();
    out.truncate(written);
    out
}

fn entry(sha256: &str, bytes: u64, path: &str) -> ManifestEntry {
    ManifestEntry {
        sha256: sha256.to_string(),
        bytes,
        role: "meta".to_string(),
        media_type: None,
        path: Some(path.to_string()),
        codec: None,
    }
}

#[test]
fn pack_unpack_round_trip_is_byte_identical_and_repack_stable() {
    let temp = TempDir::new("roundtrip");
    let kin = temp.join("bundle.kin");
    let report = pack_to_file(&fixture_bundle(), &kin, true).unwrap();
    assert_eq!(report.entries, 8);

    let unpacked = temp.join("out");
    let unpack = unpack_file(&kin, &unpacked).unwrap();
    assert_eq!(unpack.entries, report.entries);
    assert_eq!(read_tree(&unpacked), read_tree(&fixture_bundle()));

    let repacked = temp.join("repacked.kin");
    pack_to_file(&unpacked, &repacked, true).unwrap();
    assert_eq!(fs::read(&kin).unwrap(), fs::read(&repacked).unwrap());
}

#[test]
fn pack_is_deterministic_and_no_compress_changes_bytes() {
    let (first, first_report) = pack_directory(&fixture_bundle(), true).unwrap();
    let (second, second_report) = pack_directory(&fixture_bundle(), true).unwrap();
    assert_eq!(first, second);
    assert_eq!(first_report, second_report);

    let (stored, stored_report) = pack_directory(&fixture_bundle(), false).unwrap();
    assert_ne!(first, stored);
    assert_eq!(stored_report.entries, first_report.entries);
    assert_eq!(stored_report.manifest_bytes, first_report.manifest_bytes);
}

#[test]
fn pack_no_compress_round_trip_and_index_flags() {
    let temp = TempDir::new("store");
    let kin = temp.join("store.kin");
    pack_to_file(&fixture_bundle(), &kin, false).unwrap();
    let bytes = fs::read(&kin).unwrap();
    let report = verify_source(&bytes[..]).unwrap();
    assert!(report.verified);
    assert_eq!(report.verified_entries, report.info.entry_count);
    assert!(!report.index.is_empty());
    assert!(report
        .index
        .iter()
        .all(|record| record.flags == 0 && record.raw_size == record.stored_size));
    let unpacked = temp.join("out");
    unpack_file(&kin, &unpacked).unwrap();
    assert_eq!(read_tree(&unpacked), read_tree(&fixture_bundle()));
}

#[test]
fn pack_manifest_roles_media_types_and_path_order() {
    let (bytes, pack) = pack_directory(&fixture_bundle(), true).unwrap();
    let report = inspect_source(&bytes[..], false).unwrap();
    assert_eq!(report.manifest.entries.len(), pack.entries as usize);

    let by_path: BTreeMap<&str, &ManifestEntry> = report
        .manifest
        .entries
        .iter()
        .map(|entry| (entry.path.as_deref().unwrap(), entry))
        .collect();
    assert_eq!(by_path["catalog.pica"].role, "pica");
    assert_eq!(by_path["catalog.assets.json"].role, "meta");
    assert_eq!(by_path["audio.index"].role, "meta");
    assert_eq!(by_path["manifest.json"].role, "meta");
    assert_eq!(by_path["user.delta.json"].role, "user");
    assert_eq!(by_path["notes.txt"].role, "meta");

    assert_eq!(
        by_path["catalog.pica"].media_type.as_deref(),
        Some("application/vnd.kin.pica")
    );
    assert_eq!(
        by_path["catalog.assets.json"].media_type.as_deref(),
        Some("application/json")
    );
    assert_eq!(
        by_path["notes.txt"].media_type.as_deref(),
        Some("text/plain")
    );
    let audio = report
        .manifest
        .entries
        .iter()
        .find(|entry| entry.role == "audio")
        .unwrap();
    assert_eq!(audio.media_type.as_deref(), Some("audio/mpeg"));
    let art = report
        .manifest
        .entries
        .iter()
        .find(|entry| entry.role == "art")
        .unwrap();
    assert_eq!(
        art.media_type.as_deref(),
        Some("application/vnd.kin.rgb444")
    );

    let paths: Vec<&str> = report
        .manifest
        .entries
        .iter()
        .map(|entry| entry.path.as_deref().unwrap())
        .collect();
    let mut sorted = paths.clone();
    sorted.sort_unstable();
    assert_eq!(paths, sorted, "entries must be in sorted-path order");
    assert_eq!(SCHEMA_ID, "kin-bundle/1");
}

#[test]
fn pack_refuses_invalid_share_manifest_by_name() {
    let temp = TempDir::new("share");
    let bad_json = temp.join("bad-json");
    write_tree(&bad_json, &[("manifest.json", b"{not json")]);
    expect_code(
        pack_directory(&bad_json, true).map(|_| ()),
        "SHARE_MANIFEST_JSON",
    );

    let not_object = temp.join("not-object");
    write_tree(&not_object, &[("manifest.json", b"[]")]);
    expect_code(
        pack_directory(&not_object, true).map(|_| ()),
        "SHARE_MANIFEST_JSON",
    );

    let bad_schema = temp.join("bad-schema");
    write_tree(
        &bad_schema,
        &[("manifest.json", br#"{"schema":"kin-release-song/1"}"#)],
    );
    expect_code(
        pack_directory(&bad_schema, true).map(|_| ()),
        "SHARE_MANIFEST_SCHEMA",
    );

    let missing_schema = temp.join("missing-schema");
    write_tree(&missing_schema, &[("manifest.json", br#"{"identity":{}}"#)]);
    expect_code(
        pack_directory(&missing_schema, true).map(|_| ()),
        "SHARE_MANIFEST_SCHEMA",
    );
}

#[test]
fn inspect_reports_header_manifest_entries_and_index() {
    let (bytes, pack) = pack_directory(&fixture_bundle(), true).unwrap();
    let report = inspect_source(&bytes[..], false).unwrap();
    assert_eq!(report.info.version, 1);
    assert_eq!(report.info.flags, 0);
    assert_eq!(report.info.header_size, 24);
    assert_eq!(report.info.total_size, bytes.len() as u64);
    assert_eq!(report.info.entry_count, pack.entries);
    assert_eq!(report.info.has_index, 1);
    assert_eq!(report.index.len(), pack.entries as usize);
    assert_eq!(report.manifest.entries.len(), pack.entries as usize);
    assert!(!report.verified);
    assert_eq!(
        report.manifest_sha256,
        sha256::digest(report.manifest_text.as_bytes())
    );
    assert_eq!(report.manifest_size, report.manifest_text.len());
}

#[test]
fn tampered_entry_payload_is_refused_with_checksum() {
    // Store mode keeps payload bytes verbatim so a flipped byte fails the
    // chunk CRC-32 (CHECKSUM) rather than the DEFLATE decoder.
    let (bytes, _) = pack_directory(&fixture_bundle(), false).unwrap();
    let (offset, stored) = {
        let mut reader = kinfile::Reader::open(&bytes[..]).unwrap();
        let info = *reader.info();
        let mut scratch = vec![0u8; info.index_size as usize];
        let count = reader.validate_index(&mut scratch).unwrap();
        assert!(count > 0);
        let record = reader.index_entry(0, &mut scratch).unwrap();
        (record.offset as usize, record.stored_size as usize)
    };
    let mut tampered = bytes.clone();
    tampered[offset + stored - 1] ^= 0x01;
    expect_code(verify_source(&tampered[..]).map(|_| ()), "CHECKSUM");
}

#[test]
fn tampered_entry_hash_is_refused_with_entry_hash() {
    let temp = TempDir::new("hash");
    let dir = temp.join("bundle");
    write_tree(&dir, &[("data.bin", b"kin-bundle hash test bytes")]);
    let (bytes, _) = pack_directory(&dir, false).unwrap();

    let (info, manifest, record) = {
        let mut reader = kinfile::Reader::open(&bytes[..]).unwrap();
        let info = *reader.info();
        let mut manifest = vec![0u8; info.manifest_size as usize];
        reader.manifest(&mut manifest).unwrap();
        let mut scratch = vec![0u8; info.index_size as usize];
        reader.validate_index(&mut scratch).unwrap();
        let record = reader.index_entry(0, &mut scratch).unwrap();
        (info, manifest, record)
    };
    let manifest_text = String::from_utf8(manifest).unwrap();
    let old_sha = hex_string(&record.sha256);
    let replacement = if old_sha.starts_with('0') { "1" } else { "0" };
    let mut new_sha = old_sha.clone();
    new_sha.replace_range(0..1, replacement);
    let new_manifest_text = manifest_text.replacen(&old_sha, &new_sha, 1);
    assert_ne!(manifest_text, new_manifest_text);
    let new_manifest = new_manifest_text.into_bytes();

    let mut tampered = bytes.clone();
    let manifest_start = info.manifest_offset as usize;
    tampered[manifest_start..manifest_start + new_manifest.len()].copy_from_slice(&new_manifest);
    let manf_crc = deflate::crc32(&new_manifest);
    let manf_crc_pos = manifest_start - 4;
    tampered[manf_crc_pos..manf_crc_pos + 4].copy_from_slice(&manf_crc.to_le_bytes());

    let record_pos = info.index_offset as usize + 4;
    let new_digest = parse_sha256_hex(&new_sha).unwrap();
    tampered[record_pos..record_pos + 32].copy_from_slice(&new_digest);
    let index_start = info.index_offset as usize;
    let index_end = index_start + info.index_size as usize;
    let index_crc = deflate::crc32(&tampered[index_start..index_end]);
    let index_crc_pos = index_start - 4;
    tampered[index_crc_pos..index_crc_pos + 4].copy_from_slice(&index_crc.to_le_bytes());

    expect_code(verify_source(&tampered[..]).map(|_| ()), "ENTRY_HASH");
}

#[test]
fn unpack_refuses_path_traversal_and_absolute_paths() {
    let data = b"abc";
    let sha = sha256_hex(data);
    for path in [
        "../evil.txt",
        "/abs.txt",
        "a/../b.txt",
        "a//b.txt",
        "a\\b.txt",
        "./x",
        "a/./b",
    ] {
        let manifest =
            Manifest::new(vec![entry(&sha, data.len() as u64, path)]).to_canonical_bytes();
        expect_code(parse_manifest(&manifest).map(|_| ()), "PATH_TRAVERSAL");
        let container = container_bytes(&manifest, &[data], true);
        let temp = TempDir::new("traversal");
        let kin = temp.join("evil.kin");
        fs::write(&kin, &container).unwrap();
        let out = temp.join("out");
        expect_code(unpack_file(&kin, &out).map(|_| ()), "PATH_TRAVERSAL");
        assert!(
            !out.exists(),
            "refused unpack must not create the output dir"
        );
    }
}

#[test]
fn unpack_refuses_duplicate_paths_and_manifest_path_conflicts() {
    let first = b"abc";
    let second = b"def";
    let manifest = Manifest::new(vec![
        entry(&sha256_hex(first), first.len() as u64, "dup.txt"),
        entry(&sha256_hex(second), second.len() as u64, "dup.txt"),
    ])
    .to_canonical_bytes();
    expect_code(parse_manifest(&manifest).map(|_| ()), "DUPLICATE_PATH");
    let container = container_bytes(&manifest, &[first, second], true);
    let temp = TempDir::new("duplicate");
    let kin = temp.join("dup.kin");
    fs::write(&kin, &container).unwrap();
    expect_code(
        unpack_file(&kin, &temp.join("out")).map(|_| ()),
        "DUPLICATE_PATH",
    );

    let conflict = Manifest::new(vec![
        entry(&sha256_hex(first), first.len() as u64, "a"),
        entry(&sha256_hex(second), second.len() as u64, "a/b"),
    ])
    .to_canonical_bytes();
    expect_code(parse_manifest(&conflict).map(|_| ()), "PATH_CONFLICT");
}

#[test]
fn manifest_with_unsorted_keys_whitespace_or_duplicate_keys_is_refused() {
    let unsorted = br#"{"schema":"kin-bundle/1","entries":[]}"#;
    expect_code(
        parse_manifest(unsorted).map(|_| ()),
        "MANIFEST_NOT_CANONICAL",
    );
    let container = container_bytes(unsorted, &[], true);
    expect_code(
        verify_source(&container[..]).map(|_| ()),
        "MANIFEST_NOT_CANONICAL",
    );

    let spaced = br#"{"entries": [], "schema": "kin-bundle/1"}"#;
    expect_code(parse_manifest(spaced).map(|_| ()), "MANIFEST_NOT_CANONICAL");

    let escaped = br#"{"entries":[],"schema":"kin-bundle\/1"}"#;
    expect_code(
        parse_manifest(escaped).map(|_| ()),
        "MANIFEST_NOT_CANONICAL",
    );

    let duplicate_keys = br#"{"entries":[],"schema":"kin-bundle/1","schema":"kin-bundle/1"}"#;
    expect_code(
        parse_manifest(duplicate_keys).map(|_| ()),
        "MANIFEST_DUPLICATE_KEY",
    );
}

#[test]
fn manifest_with_duplicate_sha256_is_refused() {
    let data = b"abc";
    let sha = sha256_hex(data);
    let manifest = format!(
        concat!(
            r#"{{"entries":["#,
            r#"{{"bytes":3,"path":"a.txt","role":"meta","sha256":"{sha}"}},"#,
            r#"{{"bytes":3,"path":"b.txt","role":"meta","sha256":"{sha}"}}"#,
            r#"],"schema":"kin-bundle/1"}}"#
        ),
        sha = sha
    );
    expect_code(
        parse_manifest(manifest.as_bytes()).map(|_| ()),
        "DUPLICATE_SHA256",
    );
    // No index: lib-kinfile allows duplicate digests, the manifest layer refuses.
    let container = container_bytes(manifest.as_bytes(), &[data, data], false);
    expect_code(
        verify_source(&container[..]).map(|_| ()),
        "DUPLICATE_SHA256",
    );
}

#[test]
fn manifest_schema_structure_and_open_codec_are_enforced() {
    expect_code(
        parse_manifest(br#"{"entries":[],"schema":"kin-bundle/2"}"#).map(|_| ()),
        "MANIFEST_SCHEMA",
    );
    expect_code(
        parse_manifest(br#"{"schema":"kin-bundle/1"}"#).map(|_| ()),
        "MANIFEST_STRUCTURE",
    );
    expect_code(
        parse_manifest(br#"{"entries":[],"extra":1,"schema":"kin-bundle/1"}"#).map(|_| ()),
        "MANIFEST_STRUCTURE",
    );
    let empty_sha = sha256_hex(b"");
    let bad_role = format!(
        r#"{{"entries":[{{"bytes":0,"role":"","sha256":"{empty_sha}"}}],"schema":"kin-bundle/1"}}"#
    );
    expect_code(
        parse_manifest(bad_role.as_bytes()).map(|_| ()),
        "MANIFEST_STRUCTURE",
    );

    let sha = sha256_hex(b"abc");
    let with_codec = format!(
        r#"{{"entries":[{{"bytes":3,"codec":{{"a":1,"b":[true,null]}},"path":"a.bin","role":"meta","sha256":"{sha}"}}],"schema":"kin-bundle/1"}}"#
    );
    let parsed = parse_manifest(with_codec.as_bytes()).unwrap();
    assert_eq!(parsed.to_canonical_bytes(), with_codec.as_bytes());
    assert!(matches!(
        parsed.entries[0].codec,
        Some(json::Value::Object(_))
    ));
}

#[test]
fn unpack_requires_path_while_verify_accepts_optional_path() {
    let empty: &[u8] = b"";
    let sha = sha256_hex(empty);
    let manifest = format!(
        r#"{{"entries":[{{"bytes":0,"role":"meta","sha256":"{sha}"}}],"schema":"kin-bundle/1"}}"#
    );
    assert_eq!(
        parse_manifest(manifest.as_bytes()).unwrap().entries[0].path,
        None
    );
    let container = container_bytes(manifest.as_bytes(), &[empty], false);
    let report = verify_source(&container[..]).unwrap();
    assert!(report.verified);
    assert_eq!(report.verified_entries, 1);

    let temp = TempDir::new("nopath");
    let kin = temp.join("nopath.kin");
    fs::write(&kin, &container).unwrap();
    expect_code(
        unpack_file(&kin, &temp.join("out")).map(|_| ()),
        "MISSING_PATH",
    );
}

#[test]
fn manifest_entry_count_and_bytes_disagreement_is_refused() {
    let data = b"abc";
    let sha = sha256_hex(data);
    let manifest_one = format!(
        r#"{{"entries":[{{"bytes":3,"path":"a.txt","role":"meta","sha256":"{sha}"}}],"schema":"kin-bundle/1"}}"#
    );
    let empty_container = container_bytes(manifest_one.as_bytes(), &[], false);
    expect_code(
        verify_source(&empty_container[..]).map(|_| ()),
        "MANIFEST_ENTRY_COUNT",
    );

    let manifest_wrong_bytes = format!(
        r#"{{"entries":[{{"bytes":4,"path":"a.txt","role":"meta","sha256":"{sha}"}}],"schema":"kin-bundle/1"}}"#
    );
    let container = container_bytes(manifest_wrong_bytes.as_bytes(), &[data], false);
    expect_code(
        verify_source(&container[..]).map(|_| ()),
        "MANIFEST_BYTES_MISMATCH",
    );
}

struct GuardSource<'a> {
    data: &'a [u8],
    forbidden: Vec<(u64, u64)>,
}

impl<'a> kinfile::Source for GuardSource<'a> {
    fn read_at(&mut self, offset: u64, buf: &mut [u8]) -> Result<usize, kinfile::Refusal> {
        let end = offset
            .checked_add(buf.len() as u64)
            .ok_or(kinfile::Refusal::Limit)?;
        for &(start, stop) in &self.forbidden {
            if offset < stop && start < end {
                return Err(kinfile::Refusal::InvalidArgument);
            }
        }
        let start = usize::try_from(offset).map_err(|_| kinfile::Refusal::Limit)?;
        if start >= self.data.len() {
            return Ok(0);
        }
        let available = &self.data[start..];
        let count = available.len().min(buf.len());
        buf[..count].copy_from_slice(&available[..count]);
        Ok(count)
    }
}

#[test]
fn inspect_reads_no_entry_payloads() {
    let (bytes, _) = pack_directory(&fixture_bundle(), true).unwrap();
    let ranges = {
        let mut reader = kinfile::Reader::open(&bytes[..]).unwrap();
        let info = *reader.info();
        let mut scratch = vec![0u8; info.index_size as usize];
        let count = reader.validate_index(&mut scratch).unwrap();
        assert!(count > 0);
        let mut ranges = Vec::new();
        for ordinal in 0..count {
            let record = reader.index_entry(ordinal, &mut scratch).unwrap();
            ranges.push((record.offset, record.offset + record.stored_size as u64));
        }
        ranges
    };
    let source = GuardSource {
        data: &bytes[..],
        forbidden: ranges.clone(),
    };
    let report = inspect_source(source, false).unwrap();
    assert_eq!(report.index.len(), ranges.len());
    assert!(!report.verified);

    // With --verify the payloads are read and checked.
    let verified = inspect_source(&bytes[..], true).unwrap();
    assert!(verified.verified);
    assert_eq!(verified.verified_entries, verified.info.entry_count);
}

#[test]
fn unpack_refuses_unexpected_existing_files_and_allows_declared_ones() {
    let temp = TempDir::new("extra");
    let kin = temp.join("bundle.kin");
    pack_to_file(&fixture_bundle(), &kin, true).unwrap();
    let out = temp.join("out");
    fs::create_dir_all(&out).unwrap();
    fs::write(out.join("stray.txt"), b"stray").unwrap();
    expect_code(unpack_file(&kin, &out).map(|_| ()), "UNEXPECTED_FILE");

    fs::remove_file(out.join("stray.txt")).unwrap();
    fs::write(out.join("catalog.pica"), b"stale").unwrap();
    let report = unpack_file(&kin, &out).unwrap();
    assert_eq!(report.entries, 8);
    assert_eq!(read_tree(&out), read_tree(&fixture_bundle()));
}

#[cfg(unix)]
#[test]
fn pack_refuses_symlink_entries() {
    use std::os::unix::fs::symlink;
    let temp = TempDir::new("symlink");
    let dir = temp.join("bundle");
    fs::create_dir_all(&dir).unwrap();
    let outside = temp.join("outside.txt");
    fs::write(&outside, b"outside").unwrap();
    symlink(&outside, dir.join("link.txt")).unwrap();
    expect_code(pack_directory(&dir, true).map(|_| ()), "UNSUPPORTED_ENTRY");
}

#[test]
fn cli_verify_exits_zero_on_good_file_and_one_with_named_refusal() {
    let temp = TempDir::new("cli");
    let bin = env!("CARGO_BIN_EXE_kin-bundle");
    let kin = temp.join("stored.kin");
    let packed = Command::new(bin)
        .args([
            "pack",
            fixture_bundle().to_str().unwrap(),
            "--no-compress",
            "-o",
            kin.to_str().unwrap(),
        ])
        .output()
        .unwrap();
    assert!(
        packed.status.success(),
        "pack failed: {} {}",
        String::from_utf8_lossy(&packed.stdout),
        String::from_utf8_lossy(&packed.stderr)
    );
    let ok = Command::new(bin)
        .args(["verify", kin.to_str().unwrap()])
        .output()
        .unwrap();
    assert!(ok.status.success());
    assert!(String::from_utf8_lossy(&ok.stdout).starts_with("OK "));

    let mut tampered = fs::read(&kin).unwrap();
    let offset = {
        let mut reader = kinfile::Reader::open(&tampered[..]).unwrap();
        let info = *reader.info();
        let mut scratch = vec![0u8; info.index_size as usize];
        reader.validate_index(&mut scratch).unwrap();
        reader.index_entry(0, &mut scratch).unwrap().offset as usize
    };
    tampered[offset] ^= 0x01;
    let bad = temp.join("tampered.kin");
    fs::write(&bad, &tampered).unwrap();
    let refused = Command::new(bin)
        .args(["verify", bad.to_str().unwrap()])
        .output()
        .unwrap();
    assert_eq!(refused.status.code(), Some(1));
    let stdout = String::from_utf8_lossy(&refused.stdout);
    assert!(stdout.contains("REFUSAL "), "stdout: {stdout}");
    assert!(stdout.contains("CHECKSUM"), "stdout: {stdout}");

    let inspect_json = Command::new(bin)
        .args(["inspect", kin.to_str().unwrap(), "--json"])
        .output()
        .unwrap();
    assert!(inspect_json.status.success());
    let text = String::from_utf8_lossy(&inspect_json.stdout);
    assert!(text.contains("\"schema\":\"kin-bundle/1\""), "json: {text}");
}
