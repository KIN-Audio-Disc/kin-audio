//! `picauthor` CLI — the JSONL master-catalog authoring path (Rust port of
//! the retired Python `picauthor.py` / `art_publish.py` / `audio_fetch.py`).
//!
//! The master is the committed `pica-master-jsonl` file (`--master M.jsonl`);
//! SQLite (`--db`, `migrate`, `.sqlite`) is gone and refused by name. The host
//! tool is offline only: the Discogs fixtures are committed, and only
//! `fetch`/`run` shell out to `yt-dlp`/`ffmpeg`/`ffprobe`; `ffmpeg` only
//! decodes the downloaded stream to raw PCM, and the owned kin-lib `mp3`
//! engine encodes the MP3 (no LAME sidecar).

use std::path::Path;
use std::process::ExitCode;

use picapack::commands;
use picapack::pack::DEFAULT_BUDGET;

const USAGE: &str = "\
usage: picauthor [--master M.jsonl] <command> [options]
       picauthor --selftest

commands:
  seed [FIXTURE] [--fixture F] [--cover-slug S]   seed one recorded Discogs fixture
  seed-all [--dir fixtures/discogs]               seed every seed-*.json (offline)
  check                                           run the pre-pack integrity gates
  pack -o OUT.pica [--budget N]                   check then pack the master
  export -o OUT.jsonl                             canonical JSONL rewrite
  import IN.jsonl                                 merge rows into the master
  manifest [--out OUT] [--art-dir DIR] [--no-art-write] [--allow-missing-art LIST]
                                                  regenerate fixtures/catalog.assets.json
  report                                          what audio the master has
  art-publish [--out-dir DIR] [--no-write] [--allow-missing-art LIST] [--json]
                                                  publish art/<sha256>.rgb444 + section
  select [--limit N] [--out PATH]                 pick one track per release from videos[]
  prune [--selection PATH] [--dry-run]            keep only the selected recordings
  fetch [--selection PATH] [--force] [--dry-run]  yt-dlp -> ffmpeg decode -> lib-mp3 encode -> ffprobe -> master
  run [--limit N] [--force]                       select then fetch
  attach                                          replay provenance.json onto the master
";

#[derive(Default)]
struct Parsed {
    selftest: bool,
    cmd: Option<String>,
    master: Option<String>,
    output: Option<String>,
    out: Option<String>,
    dir: Option<String>,
    fixture: Option<String>,
    cover_slug: Option<String>,
    selection: Option<String>,
    art_dir: Option<String>,
    out_dir: Option<String>,
    allow_missing_art: String,
    budget: Option<u64>,
    limit: Option<usize>,
    force: bool,
    dry_run: bool,
    no_art_write: bool,
    no_write: bool,
    json: bool,
    positional: Vec<String>,
}

fn parse_args(args: &[String]) -> Result<Parsed, (i32, String)> {
    let mut parsed = Parsed::default();
    let mut index = 0usize;
    macro_rules! take {
        ($name:expr) => {{
            index += 1;
            match args.get(index) {
                Some(v) => v.clone(),
                None => {
                    return Err((2, format!("argument {}: expected one argument", $name)))
                }
            }
        }};
    }
    while index < args.len() {
        let arg = &args[index];
        match arg.as_str() {
            "--selftest" => parsed.selftest = true,
            "--master" | "--jsonl" => {
                let value = take!(arg);
                parsed.master = Some(value);
            }
            "-o" | "--output" => {
                let value = take!(arg);
                parsed.output = Some(value);
            }
            "--out" => {
                let value = take!(arg);
                parsed.out = Some(value);
            }
            "--dir" => {
                let value = take!(arg);
                parsed.dir = Some(value);
            }
            "--fixture" => {
                let value = take!(arg);
                parsed.fixture = Some(value);
            }
            "--cover-slug" => {
                let value = take!(arg);
                parsed.cover_slug = Some(value);
            }
            "--selection" => {
                let value = take!(arg);
                parsed.selection = Some(value);
            }
            "--art-dir" => {
                let value = take!(arg);
                parsed.art_dir = Some(value);
            }
            "--out-dir" => {
                let value = take!(arg);
                parsed.out_dir = Some(value);
            }
            "--allow-missing-art" => {
                let value = take!(arg);
                parsed.allow_missing_art = value;
            }
            "--budget" => {
                let value = take!(arg);
                parsed.budget = Some(value.parse::<u64>().map_err(|_| {
                    (2, format!("argument --budget: invalid int value: '{value}'"))
                })?);
            }
            "--limit" => {
                let value = take!(arg);
                parsed.limit = Some(value.parse::<usize>().map_err(|_| {
                    (2, format!("argument --limit: invalid int value: '{value}'"))
                })?);
            }
            "--force" => parsed.force = true,
            "--dry-run" => parsed.dry_run = true,
            "--no-art-write" => parsed.no_art_write = true,
            "--no-write" => parsed.no_write = true,
            "--json" => parsed.json = true,
            // The SQLite path is gone: refuse each retired flag by name.
            "--db" => {
                return Err((
                    2,
                    "--db is gone: SQLite was dropped from picauthor; the JSONL master is \
                     the one authoring authority (pass --master M.jsonl)"
                        .to_string(),
                ))
            }
            "--online" | "--release-id" | "--refresh" => {
                return Err((
                    2,
                    format!(
                        "{arg} is gone: the host tool is offline only; the recorded Discogs \
                         fixtures under fixtures/discogs/ are committed (see docs/SEEDING.md)"
                    ),
                ))
            }
            other => {
                if let Some(rest) = other.strip_prefix("--master=") {
                    parsed.master = Some(rest.to_string());
                } else if let Some(rest) = other.strip_prefix("--jsonl=") {
                    parsed.master = Some(rest.to_string());
                } else if let Some(rest) = other.strip_prefix("--output=") {
                    parsed.output = Some(rest.to_string());
                } else if let Some(rest) = other.strip_prefix("--out=") {
                    parsed.out = Some(rest.to_string());
                } else if let Some(rest) = other.strip_prefix("--dir=") {
                    parsed.dir = Some(rest.to_string());
                } else if let Some(rest) = other.strip_prefix("--budget=") {
                    parsed.budget = Some(rest.parse::<u64>().map_err(|_| {
                        (2, format!("argument --budget: invalid int value: '{rest}'"))
                    })?);
                } else if let Some(rest) = other.strip_prefix("--limit=") {
                    parsed.limit = Some(rest.parse::<usize>().map_err(|_| {
                        (2, format!("argument --limit: invalid int value: '{rest}'"))
                    })?);
                } else if let Some(rest) = other.strip_prefix("--allow-missing-art=") {
                    parsed.allow_missing_art = rest.to_string();
                } else if other.starts_with('-') {
                    return Err((2, format!("unrecognized arguments: {other}")));
                } else if parsed.cmd.is_none() {
                    parsed.cmd = Some(other.to_string());
                } else {
                    parsed.positional.push(other.to_string());
                }
            }
        }
        index += 1;
    }
    Ok(parsed)
}

fn master_path(parsed: &Parsed) -> String {
    parsed
        .master
        .clone()
        .unwrap_or_else(|| "master.jsonl".to_string())
}

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let parsed = match parse_args(&args) {
        Ok(parsed) => parsed,
        Err((code, message)) => {
            eprintln!("picauthor: error: {message}");
            return ExitCode::from(code as u8);
        }
    };
    if parsed.selftest {
        return ExitCode::from(picapack::author_selftest::selftest() as u8);
    }
    let Some(cmd) = parsed.cmd.clone() else {
        eprint!("{USAGE}");
        return ExitCode::from(2);
    };
    let master = master_path(&parsed);
    let master_path = Path::new(&master);
    let code = match cmd.as_str() {
        "migrate" => {
            eprintln!(
                "picauthor: error: migrate is gone: the JSONL master has no schema migrations \
                 (SQLite was dropped)"
            );
            2
        }
        "seed" => {
            let fixture = parsed
                .fixture
                .clone()
                .or_else(|| parsed.positional.first().cloned())
                .unwrap_or_else(|| {
                    picapack::author::default_fixture()
                        .to_string_lossy()
                        .into_owned()
                });
            commands::cmd_seed(
                master_path,
                Path::new(&fixture),
                parsed.cover_slug.as_deref(),
            )
        }
        "seed-all" => {
            let dir = parsed
                .dir
                .clone()
                .map(std::path::PathBuf::from)
                .unwrap_or_else(picapack::author::seed_dir);
            commands::cmd_seed_all(master_path, &dir)
        }
        "check" => commands::cmd_check(master_path),
        "pack" => {
            let Some(output) = parsed.output.clone() else {
                eprint!("{USAGE}");
                return ExitCode::from(2);
            };
            commands::cmd_pack(
                master_path,
                Path::new(&output),
                parsed.budget.unwrap_or(DEFAULT_BUDGET),
            )
        }
        "export" => {
            let Some(output) = parsed.output.clone() else {
                eprint!("{USAGE}");
                return ExitCode::from(2);
            };
            commands::cmd_export(master_path, Path::new(&output))
        }
        "import" => {
            let Some(input) = parsed.positional.first().cloned() else {
                eprint!("{USAGE}");
                return ExitCode::from(2);
            };
            commands::cmd_import(master_path, Path::new(&input))
        }
        "manifest" => commands::cmd_manifest(
            master_path,
            parsed.out.as_deref().map(Path::new),
            parsed.art_dir.as_deref().map(Path::new),
            parsed.no_art_write,
            &parsed.allow_missing_art,
        ),
        "report" => commands::cmd_report(master_path),
        "art-publish" => {
            let out_dir = parsed
                .out_dir
                .as_deref()
                .or(parsed.art_dir.as_deref())
                .map(Path::new);
            commands::cmd_art_publish(
                master_path,
                out_dir,
                parsed.no_write,
                &parsed.allow_missing_art,
                parsed.json,
            )
        }
        "select" => commands::cmd_select(
            master_path,
            parsed.limit.unwrap_or(10),
            parsed.out.as_deref().map(Path::new),
        ),
        "prune" => commands::cmd_prune(
            master_path,
            parsed.selection.as_deref().map(Path::new),
            parsed.dry_run,
        ),
        "fetch" => commands::cmd_fetch(
            master_path,
            parsed.selection.as_deref().map(Path::new),
            parsed.force,
            parsed.dry_run,
        ),
        "run" => commands::cmd_run(master_path, parsed.limit.unwrap_or(10), parsed.force),
        "attach" => commands::cmd_attach(master_path),
        other => {
            eprintln!("picauthor: error: unknown command {other:?}");
            eprint!("{USAGE}");
            2
        }
    };
    ExitCode::from(code as u8)
}
