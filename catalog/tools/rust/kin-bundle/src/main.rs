//! `kin-bundle` CLI — pack / unpack / inspect / verify a `.kin` share bundle.
//!
//! Exit codes: 0 success, 1 named refusal (prints `REFUSAL <input>: <CODE>...`),
//! 2 usage error. Refusals never write output files (pack/unpack validate
//! before writing).

use std::path::Path;
use std::process::ExitCode;

use kin_bundle::{
    hex_string, inspect_file, pack_to_file, unpack_file, verify_file, BundleError, InspectReport,
};

const USAGE: &str = "\
usage: kin-bundle <command> [arguments]

commands:
  pack <dir> -o <out.kin> [--no-compress]
  unpack <file.kin> -d <dir>
  inspect <file.kin> [--json] [--verify]
  verify <file.kin>
";

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.is_empty() {
        eprint!("{USAGE}");
        return ExitCode::from(2);
    }
    let code = match args[0].as_str() {
        "pack" => cmd_pack(&args[1..]),
        "unpack" => cmd_unpack(&args[1..]),
        "inspect" => cmd_inspect(&args[1..]),
        "verify" => cmd_verify(&args[1..]),
        "help" | "-h" | "--help" => {
            print!("{USAGE}");
            0
        }
        other => {
            eprintln!("kin-bundle: unknown command '{other}'");
            eprint!("{USAGE}");
            2
        }
    };
    ExitCode::from(code as u8)
}

fn value_after<'a>(args: &'a [String], index: &usize, flag: &str) -> Option<&'a str> {
    let current = args.get(*index)?;
    current
        .strip_prefix(flag)
        .and_then(|rest| rest.strip_prefix('='))
}

fn refuse(label: &str, error: &BundleError) -> i32 {
    println!("REFUSAL {label}: {error}");
    1
}

fn cmd_pack(args: &[String]) -> i32 {
    let mut positional: Vec<&str> = Vec::new();
    let mut out_path: Option<&str> = None;
    let mut no_compress = false;
    let mut index = 0usize;
    while index < args.len() {
        let arg = args[index].as_str();
        if arg == "-o" {
            index += 1;
            match args.get(index) {
                Some(value) => out_path = Some(value.as_str()),
                None => {
                    eprintln!("kin-bundle pack: -o needs a value");
                    return 2;
                }
            }
        } else if let Some(value) = value_after(args, &index, "-o") {
            out_path = Some(value);
        } else if arg == "--no-compress" {
            no_compress = true;
        } else if arg.starts_with('-') {
            eprintln!("kin-bundle pack: unknown argument '{arg}'");
            return 2;
        } else {
            positional.push(arg);
        }
        index += 1;
    }
    if positional.len() != 1 || out_path.is_none() {
        eprintln!("usage: kin-bundle pack <dir> -o <out.kin> [--no-compress]");
        return 2;
    }
    let dir = positional[0];
    let out = out_path.unwrap_or_default();
    match pack_to_file(Path::new(dir), Path::new(out), !no_compress) {
        Ok(report) => {
            println!(
                "OK {out} entries={} bytes={} manifest_bytes={}",
                report.entries, report.file_bytes, report.manifest_bytes
            );
            0
        }
        Err(error) => refuse(dir, &error),
    }
}

fn cmd_unpack(args: &[String]) -> i32 {
    let mut positional: Vec<&str> = Vec::new();
    let mut dest_dir: Option<&str> = None;
    let mut index = 0usize;
    while index < args.len() {
        let arg = args[index].as_str();
        if arg == "-d" {
            index += 1;
            match args.get(index) {
                Some(value) => dest_dir = Some(value.as_str()),
                None => {
                    eprintln!("kin-bundle unpack: -d needs a value");
                    return 2;
                }
            }
        } else if let Some(value) = value_after(args, &index, "-d") {
            dest_dir = Some(value);
        } else if arg.starts_with('-') {
            eprintln!("kin-bundle unpack: unknown argument '{arg}'");
            return 2;
        } else {
            positional.push(arg);
        }
        index += 1;
    }
    if positional.len() != 1 || dest_dir.is_none() {
        eprintln!("usage: kin-bundle unpack <file.kin> -d <dir>");
        return 2;
    }
    let input = positional[0];
    let dest = dest_dir.unwrap_or_default();
    match unpack_file(Path::new(input), Path::new(dest)) {
        Ok(report) => {
            println!(
                "OK {dest} entries={} bytes={}",
                report.entries, report.bytes
            );
            0
        }
        Err(error) => refuse(input, &error),
    }
}

fn cmd_inspect(args: &[String]) -> i32 {
    let mut positional: Vec<&str> = Vec::new();
    let mut as_json = false;
    let mut verify = false;
    for arg in args {
        match arg.as_str() {
            "--json" => as_json = true,
            "--verify" => verify = true,
            other if other.starts_with('-') => {
                eprintln!("kin-bundle inspect: unknown argument '{other}'");
                return 2;
            }
            other => positional.push(other),
        }
    }
    if positional.len() != 1 {
        eprintln!("usage: kin-bundle inspect <file.kin> [--json] [--verify]");
        return 2;
    }
    let input = positional[0];
    match inspect_file(Path::new(input), verify) {
        Ok(report) => {
            if as_json {
                println!("{}", report_json(input, &report));
            } else {
                print_inspect_text(input, &report);
            }
            0
        }
        Err(error) => refuse(input, &error),
    }
}

fn cmd_verify(args: &[String]) -> i32 {
    if args.len() != 1 || args[0].starts_with('-') {
        eprintln!("usage: kin-bundle verify <file.kin>");
        return 2;
    }
    let input = &args[0];
    match verify_file(Path::new(input)) {
        Ok(report) => {
            println!(
                "OK {input} entries={} bytes={} verified_entries={} verified_bytes={}",
                report.info.entry_count,
                report.info.total_size,
                report.verified_entries,
                report.verified_bytes
            );
            0
        }
        Err(error) => refuse(input, &error),
    }
}

fn print_inspect_text(label: &str, report: &InspectReport) {
    let info = &report.info;
    println!("file: {label}");
    println!("version: {}", info.version);
    println!("flags: {}", info.flags);
    println!("header_size: {}", info.header_size);
    println!("total_size: {}", info.total_size);
    println!("manifest_offset: {}", info.manifest_offset);
    println!("manifest_size: {}", report.manifest_size);
    println!("entry_count: {}", info.entry_count);
    println!("has_index: {}", info.has_index);
    println!("index_offset: {}", info.index_offset);
    println!("index_size: {}", info.index_size);
    println!("has_sign: {}", info.has_sign);
    println!("sign_offset: {}", info.sign_offset);
    println!("sign_size: {}", info.sign_size);
    println!("manifest_sha256: {}", hex_string(&report.manifest_sha256));
    println!("manifest: {}", report.manifest_text);
    println!("entries:");
    for (ordinal, entry) in report.manifest.entries.iter().enumerate() {
        println!(
            "  [{ordinal}] sha256={} bytes={} role={} media_type={} path={}",
            entry.sha256,
            entry.bytes,
            entry.role,
            entry.media_type.as_deref().unwrap_or("-"),
            entry.path.as_deref().unwrap_or("-")
        );
    }
    println!("index:");
    for (ordinal, record) in report.index.iter().enumerate() {
        println!(
            "  [{ordinal}] sha256={} offset={} raw_size={} stored_size={} crc32=0x{:08x} flags={}",
            hex_string(&record.sha256),
            record.offset,
            record.raw_size,
            record.stored_size,
            record.crc32,
            record.flags
        );
    }
    if report.verified {
        println!(
            "verified: entries={} bytes={}",
            report.verified_entries, report.verified_bytes
        );
    }
}

fn json_uint(value: u64) -> json::Value {
    json::Value::Number(json::Number::Raw(value.to_string()))
}

fn report_json(label: &str, report: &InspectReport) -> String {
    let info = &report.info;
    let header = json::Value::Object(vec![
        (
            "entry_count".to_string(),
            json_uint(info.entry_count as u64),
        ),
        ("flags".to_string(), json_uint(info.flags as u64)),
        (
            "has_index".to_string(),
            json::Value::Bool(info.has_index != 0),
        ),
        (
            "has_sign".to_string(),
            json::Value::Bool(info.has_sign != 0),
        ),
        (
            "header_size".to_string(),
            json_uint(info.header_size as u64),
        ),
        ("index_offset".to_string(), json_uint(info.index_offset)),
        ("index_size".to_string(), json_uint(info.index_size as u64)),
        (
            "manifest_offset".to_string(),
            json_uint(info.manifest_offset),
        ),
        (
            "manifest_size".to_string(),
            json_uint(report.manifest_size as u64),
        ),
        ("sign_offset".to_string(), json_uint(info.sign_offset)),
        ("sign_size".to_string(), json_uint(info.sign_size as u64)),
        ("total_size".to_string(), json_uint(info.total_size)),
        ("version".to_string(), json_uint(info.version as u64)),
    ]);
    let entries: Vec<json::Value> = report
        .manifest
        .entries
        .iter()
        .map(|entry| {
            let mut fields: Vec<(String, json::Value)> = Vec::new();
            fields.push(("bytes".to_string(), json_uint(entry.bytes)));
            if let Some(codec) = &entry.codec {
                fields.push(("codec".to_string(), codec.clone()));
            }
            if let Some(media_type) = &entry.media_type {
                fields.push((
                    "media_type".to_string(),
                    json::Value::String(media_type.clone()),
                ));
            }
            if let Some(path) = &entry.path {
                fields.push(("path".to_string(), json::Value::String(path.clone())));
            }
            fields.push(("role".to_string(), json::Value::String(entry.role.clone())));
            fields.push((
                "sha256".to_string(),
                json::Value::String(entry.sha256.clone()),
            ));
            json::Value::Object(fields)
        })
        .collect();
    let index: Vec<json::Value> = report
        .index
        .iter()
        .map(|record| {
            json::Value::Object(vec![
                ("crc32".to_string(), json_uint(record.crc32 as u64)),
                ("flags".to_string(), json_uint(record.flags as u64)),
                ("offset".to_string(), json_uint(record.offset)),
                ("raw_size".to_string(), json_uint(record.raw_size as u64)),
                (
                    "sha256".to_string(),
                    json::Value::String(hex_string(&record.sha256)),
                ),
                (
                    "stored_size".to_string(),
                    json_uint(record.stored_size as u64),
                ),
            ])
        })
        .collect();
    let root = json::Value::Object(vec![
        ("entries".to_string(), json::Value::Array(entries)),
        ("file".to_string(), json::Value::String(label.to_string())),
        ("header".to_string(), header),
        ("index".to_string(), json::Value::Array(index)),
        ("manifest".to_string(), report.manifest.to_json_value()),
        (
            "manifest_sha256".to_string(),
            json::Value::String(hex_string(&report.manifest_sha256)),
        ),
        (
            "manifest_text".to_string(),
            json::Value::String(report.manifest_text.clone()),
        ),
        ("verified".to_string(), json::Value::Bool(report.verified)),
        (
            "verified_bytes".to_string(),
            json_uint(report.verified_bytes),
        ),
        (
            "verified_entries".to_string(),
            json_uint(report.verified_entries as u64),
        ),
    ]);
    kin_bundle::canonical::emit_canonical(&root)
}
