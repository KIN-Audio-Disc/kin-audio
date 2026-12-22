//! The `picauthor` subcommands over the JSONL master. Every command returns
//! the process exit code and prints exactly what the retired Python tools
//! printed (with the `picauthor:` prefix).

use std::io::Write;
use std::path::{Path, PathBuf};

use json::Value;

use crate::art::{self, ArtRefusal};
use crate::audiofetch;
use crate::author::{self, AUDIO_CODEC_VALUES, FIXTURE_AUDIO_CHANNELS, FIXTURE_AUDIO_SAMPLE_RATE};
use crate::cover::PackError;
use crate::jsonutil::get_str;
use crate::manifest::{self, ManifestError};
use crate::pack::{pack_master, report};
use crate::rows::{self, Master};

/// Refuse a SQLite master path by name (`.db` / `.sqlite` / `.sqlite3`).
pub fn load_master(path: &Path) -> Result<Master, String> {
    rows::refuse_sqlite_path(path)?;
    Master::load(path)
}

pub fn load_or_empty_master(path: &Path) -> Result<Master, String> {
    rows::refuse_sqlite_path(path)?;
    Master::load_or_empty(path)
}

/// Build the packer master dict from the JSONL rows (the single mapping,
/// `master::rows_to_master`).
pub fn master_to_packer_value(master: &Master) -> Result<Value, String> {
    crate::master::rows_to_master(&master.flat_rows()).map_err(|error| error.0)
}

fn pad_right(text: &str, width: usize) -> String {
    let len = text.chars().count();
    if len >= width {
        text.to_string()
    } else {
        format!("{text}{}", " ".repeat(width - len))
    }
}

fn print_counts(counts: &[(&str, usize)], width: usize) {
    for (table, count) in counts {
        println!("  {} {}", pad_right(table, width), count);
    }
}

/// `picauthor seed <fixture.json> --master M.jsonl`
pub fn cmd_seed(master_path: &Path, fixture: &Path, cover_slug: Option<&str>) -> i32 {
    let mut master = match load_or_empty_master(master_path) {
        Ok(m) => m,
        Err(error) => {
            eprintln!("picauthor: refused: {error}");
            return 1;
        }
    };
    let release_id = match author::seed_fixture(&mut master, fixture, cover_slug) {
        Ok(id) => id,
        Err(error) => {
            eprintln!("picauthor: refused: {error}");
            return 1;
        }
    };
    if let Err(error) = master.write_jsonl(master_path) {
        eprintln!("picauthor: refused: {error}");
        return 1;
    }
    println!(
        "picauthor: seeded release {} from fixture ({})",
        release_id,
        fixture.display()
    );
    print_counts(&master.counts(), 16);
    0
}

/// `picauthor seed-all [--dir fixtures/discogs] --master M.jsonl`
pub fn cmd_seed_all(master_path: &Path, dir: &Path) -> i32 {
    let mut master = match load_or_empty_master(master_path) {
        Ok(m) => m,
        Err(error) => {
            eprintln!("picauthor: refused: {error}");
            return 1;
        }
    };
    let seeded = match author::seed_catalog_dir(&mut master, dir) {
        Ok(seeded) => seeded,
        Err(error) => {
            eprintln!("picauthor: refused: {error}");
            return 1;
        }
    };
    if let Err(error) = master.write_jsonl(master_path) {
        eprintln!("picauthor: refused: {error}");
        return 1;
    }
    println!(
        "picauthor: seeded catalog: {} releases from {}",
        seeded.len(),
        dir.display()
    );
    print_counts(&master.counts(), 20);
    0
}

/// `picauthor export --master M.jsonl -o OUT.jsonl` — canonical rewrite.
pub fn cmd_export(master_path: &Path, out_path: &Path) -> i32 {
    let master = match load_master(master_path) {
        Ok(m) => m,
        Err(error) => {
            eprintln!("picauthor: refused: {error}");
            return 1;
        }
    };
    if let Err(error) = master.write_jsonl(out_path) {
        eprintln!("picauthor: refused: {error}");
        return 1;
    }
    println!(
        "picauthor: exported {} rows to {}",
        master.total_rows(),
        out_path.display()
    );
    0
}

/// `picauthor import IN.jsonl --master M.jsonl` — merge rows into the master.
pub fn cmd_import(master_path: &Path, in_path: &Path) -> i32 {
    let mut master = match load_or_empty_master(master_path) {
        Ok(m) => m,
        Err(error) => {
            eprintln!("picauthor: refused: {error}");
            return 1;
        }
    };
    let counts = match author::import_into(&mut master, in_path) {
        Ok(counts) => counts,
        Err(error) => {
            eprintln!("picauthor: refused: {error}");
            return 1;
        }
    };
    if let Err(error) = master.write_jsonl(master_path) {
        eprintln!("picauthor: refused: {error}");
        return 1;
    }
    let total: usize = counts.iter().map(|(_, n)| *n).sum();
    println!(
        "picauthor: imported {} rows from {}",
        total,
        in_path.display()
    );
    0
}

/// `picauthor check --master M.jsonl`
pub fn cmd_check(master_path: &Path) -> i32 {
    let master = match load_master(master_path) {
        Ok(m) => m,
        Err(error) => {
            eprintln!("picauthor: refused: {error}");
            return 1;
        }
    };
    let errors = author::check(&master);
    if !errors.is_empty() {
        for error in errors {
            eprintln!("picauthor: refused: {error}");
        }
        return 1;
    }
    println!("picauthor: check OK: master may pack");
    0
}

/// Run the integrity gates, then pack; `Err(Vec<String>)` carries the named
/// refusals, `Err` from the packer is a single refusal.
pub fn check_and_pack(master: &Master, budget: u64) -> Result<Result<(Vec<u8>, crate::pack::Sections), PackError>, Vec<String>> {
    let errors = author::check(master);
    if !errors.is_empty() {
        return Err(errors);
    }
    let value = match master_to_packer_value(master) {
        Ok(v) => v,
        Err(message) => return Ok(Err(PackError(message))),
    };
    Ok(pack_master(&value, budget))
}

/// `picauthor pack --master M.jsonl -o OUT.pica [--budget N]`
pub fn cmd_pack(master_path: &Path, output: &Path, budget: u64) -> i32 {
    let master = match load_master(master_path) {
        Ok(m) => m,
        Err(error) => {
            eprintln!("picauthor: refused: {error}");
            return 1;
        }
    };
    let packed = match check_and_pack(&master, budget) {
        Err(errors) => {
            for error in errors {
                eprintln!("picauthor: refused: {error}");
            }
            return 1;
        }
        Ok(Err(PackError(message))) => {
            eprintln!("picauthor: refused: {message}");
            return 1;
        }
        Ok(Ok(packed)) => packed,
    };
    let (image, sections) = packed;
    if let Some(parent) = output.parent() {
        if !parent.as_os_str().is_empty() {
            let _ = std::fs::create_dir_all(parent);
        }
    }
    if let Err(error) = std::fs::write(output, &image) {
        eprintln!("picauthor: refused: {}: {error}", output.display());
        return 1;
    }
    print!("{}", report(&sections, budget));
    let _ = std::io::stdout().flush();
    0
}

fn parse_allow_missing(list: &str) -> Result<Vec<i64>, String> {
    let mut out = Vec::new();
    for token in list.replace(',', " ").split_whitespace() {
        let id = token
            .parse::<i64>()
            .map_err(|_| format!("--allow-missing-art: {token:?} is not a release id"))?;
        out.push(id);
    }
    Ok(out)
}

/// `picauthor manifest --master M.jsonl [--out OUT] [--art-dir DIR]
/// [--no-art-write] [--allow-missing-art LIST]`
pub fn cmd_manifest(
    master_path: &Path,
    out: Option<&Path>,
    art_dir: Option<&Path>,
    no_art_write: bool,
    allow_missing_art: &str,
) -> i32 {
    let master = match load_master(master_path) {
        Ok(m) => m,
        Err(error) => {
            eprintln!("picauthor: refused: {error}");
            return 1;
        }
    };
    let provenance = match manifest::load_provenance(&manifest::provenance_path()) {
        Ok(p) => p,
        Err(error) => {
            eprintln!("picauthor: refused: {error}");
            return 1;
        }
    };
    let allow = match parse_allow_missing(allow_missing_art) {
        Ok(allow) => allow,
        Err(error) => {
            eprintln!("picauthor: refused: {error}");
            return 1;
        }
    };
    let out_path: PathBuf = out
        .map(|p| p.to_path_buf())
        .unwrap_or_else(manifest::manifest_path);
    let art_out_dir: PathBuf = art_dir
        .map(|p| p.to_path_buf())
        .unwrap_or_else(art::art_dir);
    let outcome = match manifest::generate(
        &master,
        &provenance,
        &out_path,
        &art_out_dir,
        !no_art_write,
        &allow,
    ) {
        Ok(outcome) => outcome,
        Err(ManifestError::Art(refusal)) => {
            eprintln!("picauthor: {}", refusal.describe());
            return 1;
        }
        Err(ManifestError::Other(message)) => {
            eprintln!("picauthor: {message}");
            return 1;
        }
    };
    println!(
        "picauthor: manifest written for {} asset(s), {} B ({:.1} MiB) -> {}",
        outcome.assets,
        outcome.audio_bytes,
        outcome.audio_bytes as f64 / (1024.0 * 1024.0),
        out_path.display()
    );
    println!(
        "picauthor: art section: {} artefact(s) over {} release(s), {} B{}",
        outcome.art_entries,
        outcome.art_releases,
        outcome.art_bytes,
        if no_art_write {
            " (not written)".to_string()
        } else {
            format!(" -> {}", art_out_dir.display())
        }
    );
    0
}

/// `picauthor report --master M.jsonl`
pub fn cmd_report(master_path: &Path) -> i32 {
    let master = match load_master(master_path) {
        Ok(m) => m,
        Err(error) => {
            eprintln!("picauthor: refused: {error}");
            return 1;
        }
    };
    print!("{}", manifest::report(&master));
    let _ = std::io::stdout().flush();
    0
}

/// `picauthor art-publish --master M.jsonl [--out-dir DIR] [--no-write]
/// [--allow-missing-art LIST] [--json]`
pub fn cmd_art_publish(
    master_path: &Path,
    out_dir: Option<&Path>,
    no_write: bool,
    allow_missing_art: &str,
    json: bool,
) -> i32 {
    let master = match load_master(master_path) {
        Ok(m) => m,
        Err(error) => {
            eprintln!("picauthor: refused: {error}");
            return 1;
        }
    };
    let allow = match parse_allow_missing(allow_missing_art) {
        Ok(allow) => allow,
        Err(error) => {
            eprintln!("picauthor: refused: {error}");
            return 1;
        }
    };
    let dir: PathBuf = out_dir.map(|p| p.to_path_buf()).unwrap_or_else(art::art_dir);
    let releases = art::releases_from_rows(&master);
    let declared = std::collections::BTreeMap::new();
    let section = match art::manifest_section(&releases, &dir, !no_write, &declared, &allow) {
        Ok(section) => section,
        Err(refusal) => {
            eprintln!("picauthor: {}", refusal.describe());
            return 1;
        }
    };
    if json {
        println!("{}", crate::pyjson::dumps(&Value::Array(section), false, Some(2)));
        return 0;
    }
    let mut per_kind: std::collections::BTreeMap<String, i64> = std::collections::BTreeMap::new();
    let mut releases_seen: Vec<i64> = Vec::new();
    let mut total = 0i64;
    for entry in &section {
        let kind = get_str(entry, "kind").unwrap_or_default();
        let release_id = rows::row_int(entry, "release_id").unwrap_or(0);
        let release = get_str(entry, "release").unwrap_or_default();
        let sha = get_str(entry, "sha256").unwrap_or_default();
        let bytes = rows::row_int(entry, "bytes").unwrap_or(0);
        let key = get_str(entry, "key").unwrap_or_default();
        println!(
            "  {} release {} {} {} {:>6} B  {}",
            pad_right(&kind, 9),
            pad_right(&release_id.to_string(), 3),
            pad_right(&release.chars().take(28).collect::<String>(), 28),
            sha.chars().take(12).collect::<String>(),
            bytes,
            key
        );
        *per_kind.entry(kind).or_insert(0) += bytes;
        if !releases_seen.contains(&release_id) {
            releases_seen.push(release_id);
        }
        total += bytes;
    }
    let per_kind_text: Vec<String> = per_kind
        .iter()
        .map(|(k, v)| format!("{k} {v}"))
        .collect();
    println!(
        "picauthor: art_publish: {} artefact(s) over {} release(s), {} B ({}) -> {}",
        section.len(),
        releases_seen.len(),
        total,
        per_kind_text.join(", "),
        if no_write {
            "(not written)".to_string()
        } else {
            dir.display().to_string()
        }
    );
    0
}

/// `picauthor select --master M.jsonl [--limit N] [--out PATH]`
pub fn cmd_select(master_path: &Path, limit: usize, out: Option<&Path>) -> i32 {
    let master = match load_master(master_path) {
        Ok(m) => m,
        Err(error) => {
            eprintln!("picauthor: refused: {error}");
            return 1;
        }
    };
    let out_path: PathBuf = out
        .map(|p| p.to_path_buf())
        .unwrap_or_else(audiofetch::selection_path);
    audiofetch::cmd_select(&master, limit, &out_path)
}

/// `picauthor prune --master M.jsonl [--selection PATH] [--dry-run]`
pub fn cmd_prune(master_path: &Path, selection: Option<&Path>, dry_run: bool) -> i32 {
    let mut master = match load_master(master_path) {
        Ok(m) => m,
        Err(error) => {
            eprintln!("picauthor: refused: {error}");
            return 1;
        }
    };
    let selection_path: PathBuf = selection
        .map(|p| p.to_path_buf())
        .unwrap_or_else(audiofetch::selection_path);
    audiofetch::cmd_prune(&mut master, master_path, &selection_path, dry_run)
}

/// `picauthor fetch --master M.jsonl [--selection PATH] [--force] [--dry-run]`
pub fn cmd_fetch(
    master_path: &Path,
    selection: Option<&Path>,
    force: bool,
    dry_run: bool,
) -> i32 {
    let mut master = match load_master(master_path) {
        Ok(m) => m,
        Err(error) => {
            eprintln!("picauthor: refused: {error}");
            return 1;
        }
    };
    let selection_path: PathBuf = selection
        .map(|p| p.to_path_buf())
        .unwrap_or_else(audiofetch::selection_path);
    audiofetch::cmd_fetch(&mut master, master_path, &selection_path, force, dry_run)
}

/// `picauthor run --master M.jsonl [--limit N] [--force]`
pub fn cmd_run(master_path: &Path, limit: usize, force: bool) -> i32 {
    let mut master = match load_master(master_path) {
        Ok(m) => m,
        Err(error) => {
            eprintln!("picauthor: refused: {error}");
            return 1;
        }
    };
    audiofetch::cmd_run(&mut master, master_path, limit, force)
}

/// `picauthor attach --master M.jsonl`
pub fn cmd_attach(master_path: &Path) -> i32 {
    let mut master = match load_master(master_path) {
        Ok(m) => m,
        Err(error) => {
            eprintln!("picauthor: refused: {error}");
            return 1;
        }
    };
    audiofetch::cmd_attach(&mut master, master_path)
}

/// Expose the descriptor constants so tests and docs share one source.
pub fn descriptor_constants() -> (&'static str, i64, i64, [&'static str; 2]) {
    (
        author::FIXTURE_AUDIO_CODEC,
        FIXTURE_AUDIO_SAMPLE_RATE,
        FIXTURE_AUDIO_CHANNELS,
        AUDIO_CODEC_VALUES,
    )
}

/// Re-exported for the selftest's art checks.
pub fn art_refusal_code(refusal: &ArtRefusal) -> &'static str {
    refusal.code
}
