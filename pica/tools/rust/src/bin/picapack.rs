//! `picapack` CLI — `pack`, `check`, `--selftest`, mirroring the retired
//! Python tool's arguments, stdout, stderr and exit codes.

use std::io::{self, Write};
use std::path::Path;
use std::process::ExitCode;

use picapack::cover::PackError;
use picapack::master::load_master_any;
use picapack::pack::{pack_master, report, DEFAULT_BUDGET};

const USAGE: &str = "\
usage: picapack [--budget N] pack MASTER.json|MASTER.jsonl -o OUT.pica
       picapack [--budget N] check MASTER OUT.pica
       picapack --selftest
";

struct Parsed {
    budget: u64,
    selftest: bool,
    cmd: Option<String>,
    positional: Vec<String>,
    output: Option<String>,
}

fn parse_args(args: &[String]) -> Result<Parsed, String> {
    let mut parsed = Parsed {
        budget: DEFAULT_BUDGET,
        selftest: false,
        cmd: None,
        positional: Vec::new(),
        output: None,
    };
    let mut index = 0usize;
    while index < args.len() {
        let arg = &args[index];
        match arg.as_str() {
            "--selftest" => parsed.selftest = true,
            "--budget" => {
                index += 1;
                let Some(value) = args.get(index) else {
                    return Err("argument --budget: expected one argument".to_string());
                };
                parsed.budget = value
                    .parse::<u64>()
                    .map_err(|_| format!("argument --budget: invalid int value: '{value}'"))?;
            }
            "-o" | "--output" => {
                index += 1;
                let Some(value) = args.get(index) else {
                    return Err("argument -o/--output: expected one argument".to_string());
                };
                parsed.output = Some(value.clone());
            }
            other => {
                if let Some(rest) = other.strip_prefix("--budget=") {
                    parsed.budget = rest
                        .parse::<u64>()
                        .map_err(|_| format!("argument --budget: invalid int value: '{rest}'"))?;
                } else if let Some(rest) = other.strip_prefix("--output=") {
                    parsed.output = Some(rest.to_string());
                } else if parsed.cmd.is_none() && !other.starts_with('-') {
                    parsed.cmd = Some(other.to_string());
                } else if other.starts_with('-') {
                    return Err(format!("unrecognized arguments: {other}"));
                } else {
                    parsed.positional.push(other.to_string());
                }
            }
        }
        index += 1;
    }
    Ok(parsed)
}

fn cmd_pack(master_path: &Path, output: &Path, budget: u64) -> i32 {
    let master = match load_master_any(master_path) {
        Ok(master) => master,
        Err(error) => {
            eprintln!("picapack: refused: {error}");
            return 1;
        }
    };
    let (image, sections) = match pack_master(&master, budget) {
        Ok(packed) => packed,
        Err(PackError(message)) => {
            eprintln!("picapack: refused: {message}");
            return 1;
        }
    };
    if let Err(error) = std::fs::write(output, &image) {
        eprintln!("picapack: refused: {}: {error}", output.display());
        return 1;
    }
    let stdout = io::stdout();
    let mut lock = stdout.lock();
    let _ = lock.write_all(report(&sections, budget).as_bytes());
    0
}

fn cmd_check(master_path: &Path, pack_path: &Path, budget: u64) -> i32 {
    let master = match load_master_any(master_path) {
        Ok(master) => master,
        Err(error) => {
            eprintln!("picapack: refused: {error}");
            return 1;
        }
    };
    let (image, _sections) = match pack_master(&master, budget) {
        Ok(packed) => packed,
        Err(PackError(message)) => {
            eprintln!("picapack: refused: {message}");
            return 1;
        }
    };
    let committed = match std::fs::read(pack_path) {
        Ok(bytes) => bytes,
        Err(error) => {
            eprintln!("picapack: refused: {}: {error}", pack_path.display());
            return 1;
        }
    };
    if committed != image {
        eprintln!(
            "picapack: MISMATCH: repack differs from {} (committed {}, repacked {})",
            pack_path.display(),
            committed.len(),
            image.len()
        );
        return 1;
    }
    println!(
        "picapack: OK: repack reproduces {} byte for byte ({} bytes)",
        pack_path.display(),
        image.len()
    );
    0
}

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let parsed = match parse_args(&args) {
        Ok(parsed) => parsed,
        Err(message) => {
            eprintln!("picapack: error: {message}");
            return ExitCode::from(2);
        }
    };
    if parsed.selftest {
        return ExitCode::from(picapack::selftest::selftest() as u8);
    }
    let code = match parsed.cmd.as_deref() {
        Some("pack") => {
            if parsed.positional.is_empty() || parsed.output.is_none() {
                eprint!("{USAGE}");
                2
            } else {
                cmd_pack(
                    Path::new(&parsed.positional[0]),
                    Path::new(parsed.output.as_deref().unwrap_or_default()),
                    parsed.budget,
                )
            }
        }
        Some("check") => {
            if parsed.positional.len() < 2 {
                eprint!("{USAGE}");
                2
            } else {
                cmd_check(
                    Path::new(&parsed.positional[0]),
                    Path::new(&parsed.positional[1]),
                    parsed.budget,
                )
            }
        }
        _ => {
            eprint!("{USAGE}");
            2
        }
    };
    ExitCode::from(code as u8)
}
