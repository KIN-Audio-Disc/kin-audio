//! `kin-catalog` CLI — subcommands `id3`, `validate`, `fold`, `project`,
//! `ingest`, mirroring the retired Python host tools' stdout, exit codes and
//! byte-identical JSON output.

use std::fs;
use std::io::{self, Write};
use std::process::ExitCode;

use kin_catalog::{
    canonical_json, fold, ingest, parse_id3, parse_json_bytes, project, strip_id3, validate, J,
    IngestError, IngestParams,
};

const USAGE: &str = "\
usage: kin-catalog <command> [arguments]

commands:
  validate <schema.json> <instance.json> [--reference ref.json]
  fold <text>
  id3 parse <audio> [--out doc.json]
  id3 strip <audio> [--out audio.bin]
  project <canonical.json> [-o master.json] [--loss-out losses.txt]
  ingest <audio> --release-id N --track-no N --duration-s N
         --channels N --sample-rate N [--allow-id3v1]
         [--art-json art.json] [--out doc.json] [--loss-out losses.txt]
";

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.is_empty() {
        eprint!("{USAGE}");
        return ExitCode::from(2);
    }
    let code = match args[0].as_str() {
        "validate" => cmd_validate(&args[1..]),
        "fold" => cmd_fold(&args[1..]),
        "id3" => cmd_id3(&args[1..]),
        "project" => cmd_project(&args[1..]),
        "ingest" => cmd_ingest(&args[1..]),
        "help" | "-h" | "--help" => {
            print!("{USAGE}");
            0
        }
        other => {
            eprintln!("kin-catalog: unknown command '{other}'");
            eprint!("{USAGE}");
            2
        }
    };
    ExitCode::from(code as u8)
}

fn read_file(path: &str) -> Result<Vec<u8>, String> {
    fs::read(path).map_err(|error| error.to_string())
}

fn read_json(path: &str) -> Result<J, String> {
    let bytes = read_file(path)?;
    parse_json_bytes(&bytes).map_err(|error| error.code.to_string())
}

fn value_after<'a>(args: &'a [String], index: &mut usize, flag: &str) -> Option<&'a str> {
    let current = args.get(*index)?;
    if current == flag {
        *index += 1;
        args.get(*index).map(String::as_str)
    } else {
        current
            .strip_prefix(flag)
            .and_then(|rest| rest.strip_prefix('='))
    }
}

fn cmd_validate(args: &[String]) -> i32 {
    let mut positional: Vec<&str> = Vec::new();
    let mut reference: Option<&str> = None;
    let mut index = 0usize;
    while index < args.len() {
        if let Some(value) = value_after(args, &mut index, "--reference") {
            reference = Some(value);
        } else if args[index].starts_with("--reference") {
            eprintln!("kin-catalog validate: --reference needs a value");
            return 2;
        } else {
            positional.push(&args[index]);
        }
        index += 1;
    }
    if positional.len() != 2 {
        eprintln!("usage: kin-catalog validate <schema.json> <instance.json> [--reference ref.json]");
        return 2;
    }
    let schema = match read_json(positional[0]) {
        Ok(value) => value,
        Err(error) => {
            eprintln!("kin-catalog validate: {}: {error}", positional[0]);
            return 2;
        }
    };
    let instance = match read_json(positional[1]) {
        Ok(value) => value,
        Err(error) => {
            eprintln!("kin-catalog validate: {}: {error}", positional[1]);
            return 2;
        }
    };
    let reference_value = match reference {
        Some(path) => match read_json(path) {
            Ok(value) => Some(value),
            Err(error) => {
                eprintln!("kin-catalog validate: {path}: {error}");
                return 2;
            }
        },
        None => None,
    };
    match validate(&schema, &instance, reference_value.as_ref()) {
        Ok(refusals) if refusals.is_empty() => {
            println!("OK {}", positional[1]);
            0
        }
        Ok(refusals) => {
            for refusal in refusals {
                println!("REFUSAL {}: {refusal}", positional[1]);
            }
            1
        }
        Err(error) => {
            eprintln!("kin-catalog validate: {error}");
            2
        }
    }
}

fn cmd_fold(args: &[String]) -> i32 {
    if args.len() != 1 {
        eprintln!("usage: kin-catalog fold <text>");
        return 2;
    }
    match fold(&args[0]) {
        Ok(folded) => {
            println!("{folded}");
            0
        }
        Err(refusal) => {
            println!("REFUSAL {}: {}", args[0], refusal.code);
            1
        }
    }
}

fn cmd_id3(args: &[String]) -> i32 {
    if args.len() < 2 {
        eprintln!("usage: kin-catalog id3 parse|strip <audio> [--out file]");
        return 2;
    }
    let action = args[0].as_str();
    let audio_path = args[1].as_str();
    let mut out_path: Option<&str> = None;
    let mut index = 2usize;
    while index < args.len() {
        if let Some(value) = value_after(args, &mut index, "--out") {
            out_path = Some(value);
        } else {
            eprintln!("kin-catalog id3: unknown argument {}", args[index]);
            return 2;
        }
        index += 1;
    }
    let data = match read_file(audio_path) {
        Ok(bytes) => bytes,
        Err(error) => {
            eprintln!("kin-catalog id3: {audio_path}: {error}");
            return 1;
        }
    };
    match action {
        "parse" => {
            let document = match parse_id3(&data) {
                Ok(document) => document,
                Err(refusal) => {
                    println!("REFUSAL {audio_path}: {}", refusal.code_str());
                    return 1;
                }
            };
            let frames: Vec<J> = document
                .frames
                .iter()
                .map(|frame| {
                    J::object(vec![
                        ("id", J::str(&frame.id)),
                        ("encoding", J::int(frame.encoding as i64)),
                        ("language", J::str(&frame.language)),
                        ("description", J::str(&frame.description)),
                        ("flags", J::int(frame.flags as i64)),
                        ("value_base64", J::str(&frame.base64)),
                    ])
                })
                .collect();
            let value = J::object(vec![
                (
                    "version",
                    J::Array(vec![
                        J::int(document.version.0 as i64),
                        J::int(document.version.1 as i64),
                    ]),
                ),
                ("v1", J::Bool(document.v1)),
                ("v2_end", J::uint(document.v2_end as u64)),
                ("frames", J::Array(frames)),
            ]);
            if let Some(path) = out_path {
                if let Err(error) = fs::write(path, canonical_json(&value)) {
                    eprintln!("kin-catalog id3: {path}: {error}");
                    return 1;
                }
            } else {
                print!("{}", canonical_json(&value));
            }
            println!("OK {audio_path}");
            0
        }
        "strip" => {
            let stripped = match strip_id3(&data) {
                Ok(bytes) => bytes,
                Err(refusal) => {
                    println!("REFUSAL {audio_path}: {}", refusal.code_str());
                    return 1;
                }
            };
            if let Some(path) = out_path {
                if let Err(error) = fs::write(path, stripped) {
                    eprintln!("kin-catalog id3: {path}: {error}");
                    return 1;
                }
                println!("OK {audio_path}");
            } else {
                if let Err(error) = io::stdout().write_all(stripped) {
                    eprintln!("kin-catalog id3: stdout: {error}");
                    return 1;
                }
            }
            0
        }
        other => {
            eprintln!("kin-catalog id3: unknown action '{other}'");
            2
        }
    }
}

fn cmd_project(args: &[String]) -> i32 {
    let mut positional: Vec<&str> = Vec::new();
    let mut out_path: Option<&str> = None;
    let mut loss_path: Option<&str> = None;
    let mut index = 0usize;
    while index < args.len() {
        let arg = args[index].as_str();
        if let Some(value) = value_after(args, &mut index, "--out") {
            out_path = Some(value);
        } else if let Some(value) = value_after(args, &mut index, "--loss-out") {
            loss_path = Some(value);
        } else if arg == "-o" {
            index += 1;
            out_path = args.get(index).map(String::as_str);
        } else if let Some(value) = arg.strip_prefix("-o=") {
            out_path = Some(value);
        } else if arg.starts_with('-') {
            eprintln!("kin-catalog project: unknown argument '{arg}'");
            return 2;
        } else {
            positional.push(arg);
        }
        index += 1;
    }
    if positional.len() != 1 {
        eprintln!("usage: kin-catalog project <canonical.json> [-o master.json] [--loss-out losses.txt]");
        return 2;
    }
    let canonical_path = positional[0];
    let doc = match read_json(canonical_path) {
        Ok(value) => value,
        Err(error) => {
            println!("REFUSAL {canonical_path}: BAD_CANONICAL_JSON [{error}]");
            return 1;
        }
    };
    let (master, losses) = match project(&doc) {
        Ok(result) => result,
        Err(error) => {
            println!("REFUSAL {canonical_path}: {}", error.codes.join(", "));
            return 1;
        }
    };
    if let Some(path) = out_path {
        if let Err(error) = fs::write(path, canonical_json(&master)) {
            eprintln!("kin-catalog project: {path}: {error}");
            return 1;
        }
    }
    if let Some(path) = loss_path {
        let mut text = String::new();
        for code in &losses {
            text.push_str(&format!("LOSS {code}\n"));
        }
        if let Err(error) = fs::write(path, text) {
            eprintln!("kin-catalog project: {path}: {error}");
            return 1;
        }
    }
    println!("OK {canonical_path}");
    for code in &losses {
        println!("LOSS {code}");
    }
    0
}

fn parse_i64(text: &str) -> Option<i64> {
    text.parse::<i64>().ok()
}

fn cmd_ingest(args: &[String]) -> i32 {
    let mut positional: Vec<&str> = Vec::new();
    let mut release_id: Option<i64> = None;
    let mut track_no: Option<i64> = None;
    let mut duration_s: Option<i64> = None;
    let mut channels: Option<i64> = None;
    let mut sample_rate: Option<i64> = None;
    let mut allow_v1 = false;
    let mut art_json: Option<&str> = None;
    let mut out_path: Option<&str> = None;
    let mut loss_path: Option<&str> = None;
    let mut index = 0usize;

    while index < args.len() {
        let arg = args[index].as_str();
        if arg == "--allow-id3v1" {
            allow_v1 = true;
        } else if let Some(value) = value_after(args, &mut index, "--release-id") {
            release_id = parse_i64(value);
            if release_id.is_none() {
                eprintln!("kin-catalog ingest: invalid int value: '{value}'");
                return 2;
            }
        } else if let Some(value) = value_after(args, &mut index, "--track-no") {
            track_no = parse_i64(value);
            if track_no.is_none() {
                eprintln!("kin-catalog ingest: invalid int value: '{value}'");
                return 2;
            }
        } else if let Some(value) = value_after(args, &mut index, "--duration-s") {
            duration_s = parse_i64(value);
            if duration_s.is_none() {
                eprintln!("kin-catalog ingest: invalid int value: '{value}'");
                return 2;
            }
        } else if let Some(value) = value_after(args, &mut index, "--channels") {
            channels = parse_i64(value);
            if channels.is_none() {
                eprintln!("kin-catalog ingest: invalid int value: '{value}'");
                return 2;
            }
        } else if let Some(value) = value_after(args, &mut index, "--sample-rate") {
            sample_rate = parse_i64(value);
            if sample_rate.is_none() {
                eprintln!("kin-catalog ingest: invalid int value: '{value}'");
                return 2;
            }
        } else if let Some(value) = value_after(args, &mut index, "--art-json") {
            art_json = Some(value);
        } else if let Some(value) = value_after(args, &mut index, "--out") {
            out_path = Some(value);
        } else if let Some(value) = value_after(args, &mut index, "--loss-out") {
            loss_path = Some(value);
        } else if arg.starts_with('-') {
            eprintln!("kin-catalog ingest: unknown argument '{arg}'");
            return 2;
        } else {
            positional.push(arg);
        }
        index += 1;
    }

    if positional.len() != 1
        || release_id.is_none()
        || track_no.is_none()
        || duration_s.is_none()
        || channels.is_none()
        || sample_rate.is_none()
    {
        eprintln!(
            "usage: kin-catalog ingest <audio> --release-id N --track-no N --duration-s N --channels N --sample-rate N [--allow-id3v1] [--art-json art.json] [--out doc.json] [--loss-out losses.txt]"
        );
        return 2;
    }
    let audio_path = positional[0];

    let art_value = match art_json {
        Some(path) => match read_json(path) {
            Ok(value) => Some(value),
            Err(error) => {
                println!("REFUSAL {audio_path}: BAD_ART_DESCRIPTOR [{error}]");
                return 1;
            }
        },
        None => None,
    };
    let data = match read_file(audio_path) {
        Ok(bytes) => bytes,
        Err(error) => {
            eprintln!("kin-catalog ingest: {audio_path}: {error}");
            return 1;
        }
    };
    let params = IngestParams {
        release_id,
        track_no,
        duration_s,
        channels,
        sample_rate_hz: sample_rate,
        allow_v1,
        cover_art_json: art_value,
    };
    let (doc, losses) = match ingest(&data, &params) {
        Ok(result) => result,
        Err(error) => {
            println!("REFUSAL {audio_path}: {}", match error {
                IngestError::Id3(_) | IngestError::Refusal(_) => error.refusal_codes(),
            });
            return 1;
        }
    };
    if let Some(path) = out_path {
        if let Err(error) = fs::write(path, canonical_json(&doc)) {
            eprintln!("kin-catalog ingest: {path}: {error}");
            return 1;
        }
    }
    if let Some(path) = loss_path {
        let mut text = String::new();
        for code in &losses {
            text.push_str(&format!("LOSS {code}\n"));
        }
        if let Err(error) = fs::write(path, text) {
            eprintln!("kin-catalog ingest: {path}: {error}");
            return 1;
        }
    }
    println!("OK {audio_path}");
    for code in &losses {
        println!("LOSS {code}");
    }
    0
}
