//! Shared test helpers: the pica root, the built binary and a per-run temp
//! directory. No committed binaries are written; every output lands in the
//! temp dir.
#![allow(dead_code)]

use std::path::{Path, PathBuf};
use std::process::Command;

pub fn pica_root() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("..")
        .join("..")
        .to_path_buf()
}

pub fn bin_path() -> &'static str {
    env!("CARGO_BIN_EXE_picapack")
}

pub fn picauthor_bin_path() -> &'static str {
    env!("CARGO_BIN_EXE_picauthor")
}

pub fn fixture(rel: &str) -> PathBuf {
    pica_root().join("fixtures").join(rel)
}

pub fn read(rel: &str) -> Vec<u8> {
    std::fs::read(fixture(rel)).unwrap_or_else(|e| panic!("read fixtures/{rel}: {e}"))
}

pub fn temp_dir(tag: &str) -> PathBuf {
    let dir = std::env::temp_dir().join(format!(
        "pica-pack-rust-{}-{}-{}",
        tag,
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.as_nanos())
            .unwrap_or(0)
    ));
    std::fs::create_dir_all(&dir).expect("create temp dir");
    dir
}

pub struct CliOutput {
    pub code: i32,
    pub stdout: String,
    pub stderr: String,
}

pub fn run_cli(args: &[&str]) -> CliOutput {
    let output = Command::new(bin_path())
        .args(args)
        .output()
        .expect("spawn picapack");
    CliOutput {
        code: output.status.code().unwrap_or(-1),
        stdout: String::from_utf8_lossy(&output.stdout).into_owned(),
        stderr: String::from_utf8_lossy(&output.stderr).into_owned(),
    }
}

/// Run the `picauthor` binary (the JSONL authoring path).
pub fn run_picauthor(args: &[&str]) -> CliOutput {
    let output = Command::new(picauthor_bin_path())
        .args(args)
        .output()
        .expect("spawn picauthor");
    CliOutput {
        code: output.status.code().unwrap_or(-1),
        stdout: String::from_utf8_lossy(&output.stdout).into_owned(),
        stderr: String::from_utf8_lossy(&output.stderr).into_owned(),
    }
}

pub fn sha256_hex(bytes: &[u8]) -> String {
    let digest = sha256::digest(bytes);
    digest.iter().map(|b| format!("{b:02x}")).collect()
}

pub fn u16le(b: &[u8], o: usize) -> u16 {
    u16::from_le_bytes([b[o], b[o + 1]])
}

pub fn u32le(b: &[u8], o: usize) -> u32 {
    u32::from_le_bytes([b[o], b[o + 1], b[o + 2], b[o + 3]])
}
