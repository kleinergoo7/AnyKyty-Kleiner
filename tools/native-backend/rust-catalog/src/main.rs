use rage_catalog::catalog::{parse_catalog_text, Catalog, CatalogEntry, DigestMode};
use rage_catalog::gates::{evaluate_all_gates, parse_events, schedule_aot, GateEvent};
use rage_catalog::json::{canon, parse, Value};
use std::collections::BTreeSet;
use std::io::Write;
use std::time::Instant;

const USAGE: &str = "usage:\n  rage-catalog check <input.jsonl> [--digest xxh3|sha256]\n  rage-catalog normalize <input.jsonl> <output.jsonl|-> [--digest xxh3|sha256]\n  rage-catalog keys <input.jsonl> [--digest xxh3|sha256]\n  rage-catalog schedule <input.jsonl> [--max-modules N] [--max-code-words N] [--digest xxh3|sha256]\n  rage-catalog gate <input.jsonl> [--events <events.jsonl>] [--covered pass-a,pass-b] [--digest xxh3|sha256]\n  rage-catalog parity <vectors.json>\ninput may be raw entry JSONL or checksummed catalog JSONL (auto-detected)\ndigest mode: xxh3 (default, C++-mirrored XXH3-64) or sha256 (legacy); --digest re-keys the loaded catalog, checksummed input otherwise keeps its stored mode";

fn read_file(path: &str) -> Result<String, String> {
    std::fs::read_to_string(path).map_err(|e| format!("cannot read {}: {}", path, e))
}

fn write_file(path: &str, contents: &str) -> Result<(), String> {
    if path == "-" {
        print!("{}", contents);
        let _ = std::io::stdout().flush();
        return Ok(());
    }
    std::fs::write(path, contents).map_err(|e| format!("cannot write {}: {}", path, e))
}

fn arg_value(args: &[String], flag: &str) -> Option<String> {
    let mut iter = args.iter();
    while let Some(arg) = iter.next() {
        if arg == flag {
            return iter.next().cloned();
        }
        if let Some(rest) = arg.strip_prefix(&format!("{}=", flag)) {
            return Some(rest.to_string());
        }
    }
    None
}

fn load_catalog(path: &str) -> Result<Catalog, String> {
    let text = read_file(path)?;
    parse_catalog_text(&text)
}

fn load_catalog_with_digest(args: &[String], pos: usize) -> Result<Catalog, String> {
    let mut cat = load_catalog(&args[pos])?;
    if let Some(text) = arg_value(args, "--digest") {
        let mode = DigestMode::parse(&text)?;
        cat.set_digest_mode(mode)?;
    }
    Ok(cat)
}

fn entry_summary(entry: &CatalogEntry) -> Value {
    entry_summary_with(entry, DigestMode::Xxh3)
}

fn entry_summary_with(entry: &CatalogEntry, mode: DigestMode) -> Value {
    Value::Object(vec![
        ("catalog_key".into(), Value::Str(entry.catalog_key_with(mode))),
        ("guest_hash".into(), Value::Str(entry.guest_hash.clone())),
        ("stage".into(), Value::Str(entry.stage.clone())),
    ])
}

fn cmd_parity(path: &str) -> Result<(), String> {
    let text = read_file(path)?;
    let vectors = parse(&text).map_err(|e| format!("invalid vectors: {}", e))?;
    let entries = vectors
        .get("entries")
        .and_then(|v| v.as_array())
        .ok_or_else(|| "vectors: entries missing".to_string())?;
    let mut checked = 0usize;
    for (index, item) in entries.iter().enumerate() {
        let entry_value = item
            .get("entry")
            .ok_or_else(|| format!("vectors entries[{}]: entry missing", index))?;
        let entry = CatalogEntry::from_value(entry_value)
            .map_err(|e| format!("vectors entries[{}]: {}", index, e))?;
        let errs = entry.validate();
        if !errs.is_empty() {
            return Err(format!("vectors entries[{}]: invalid: {}", index, errs.join("; ")));
        }
        for (field, actual) in [
            ("module_key", entry.module_key()),
            ("pipeline_key", entry.pipeline_key()),
            ("catalog_key", entry.catalog_key()),
        ] {
            let expected = item
                .get(field)
                .and_then(|v| v.as_str())
                .ok_or_else(|| format!("vectors entries[{}]: {} missing", index, field))?;
            if actual != expected {
                return Err(format!(
                    "vectors entries[{}]: {} mismatch: computed {} != expected {}",
                    index, field, actual, expected
                ));
            }
        }
        checked += 1;
    }
    if let Some(catalog_text) = vectors.get("catalog_text").and_then(|v| v.as_str()) {
        let mut cat = Catalog::new();
        let subset = vectors
            .get("catalog_subset")
            .and_then(|v| v.as_array())
            .ok_or_else(|| "vectors: catalog_subset missing".to_string())?;
        for raw in subset {
            cat.add(CatalogEntry::from_value(raw).map_err(|e| e)?)?;
        }
        if cat.dumps() != catalog_text {
            return Err("vectors: catalog_text mismatch".to_string());
        }
        checked += 1;
    }
    println!("parity ok: {} entry vector(s) verified", checked);
    Ok(())
}

fn run() -> Result<i32, String> {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.is_empty() {
        return Err(USAGE.to_string());
    }
    let started = Instant::now();
    match args[0].as_str() {
        "check" => {
            if args.len() < 2 {
                return Err(USAGE.to_string());
            }
            let cat = load_catalog_with_digest(&args, 1)?;
            println!("ok: {} entries", cat.len());
            Ok(0)
        }
        "normalize" => {
            if args.len() < 3 {
                return Err(USAGE.to_string());
            }
            let cat = load_catalog_with_digest(&args, 1)?;
            write_file(&args[2], &cat.dumps())?;
            Ok(0)
        }
        "keys" => {
            if args.len() < 2 {
                return Err(USAGE.to_string());
            }
            let cat = load_catalog_with_digest(&args, 1)?;
            for entry in cat.entries() {
                println!("{}", canon(&entry_summary_with(entry, cat.digest_mode())));
            }
            Ok(0)
        }
        "schedule" => {
            if args.len() < 2 {
                return Err(USAGE.to_string());
            }
            let max_modules: usize = match arg_value(&args, "--max-modules") {
                Some(v) => v.parse().map_err(|_| "--max-modules must be a non-negative integer".to_string())?,
                None => 2048,
            };
            let max_code_words: i64 = match arg_value(&args, "--max-code-words") {
                Some(v) => v.parse().map_err(|_| "--max-code-words must be an integer".to_string())?,
                None => 0,
            };
            let cat = load_catalog_with_digest(&args, 1)?;
            let mode = cat.digest_mode();
            let owned: Vec<CatalogEntry> = cat.entries().into_iter().cloned().collect();
            let (graphics, large) = schedule_aot(&owned, max_modules, max_code_words);
            let report = Value::Object(vec![
                (
                    "graphics_queue".into(),
                    Value::Array(graphics.iter().map(|e| entry_summary_with(e, mode)).collect()),
                ),
                (
                    "large_compute_fifo".into(),
                    Value::Array(large.iter().map(|e| entry_summary_with(e, mode)).collect()),
                ),
            ]);
            println!("{}", canon(&report));
            Ok(0)
        }
        "gate" => {
            if args.len() < 2 {
                return Err(USAGE.to_string());
            }
            let cat = load_catalog_with_digest(&args, 1)?;
            let events: Option<Vec<GateEvent>> = match arg_value(&args, "--events") {
                Some(path) => Some(parse_events(&read_file(&path)?)?),
                None => None,
            };
            let covered: BTreeSet<String> = match arg_value(&args, "--covered") {
                Some(list) => list
                    .split(',')
                    .filter(|s| !s.is_empty())
                    .map(|s| s.to_string())
                    .collect(),
                None => BTreeSet::new(),
            };
            let mut report = evaluate_all_gates(&cat, events.as_deref(), &covered);
            let elapsed_ms = started.elapsed().as_millis() as i64;
            if let Value::Object(pairs) = &mut report {
                if let Some((_, ge6)) = pairs.iter_mut().find(|(k, _)| k == "G-E6") {
                    if let Value::Object(ge6_pairs) = ge6 {
                        ge6_pairs.push(("elapsed_ms".into(), Value::Int(elapsed_ms)));
                    }
                }
            }
            let ok = report.get("ok") == Some(&Value::Bool(true));
            println!("{}", canon(&report));
            if ok {
                Ok(0)
            } else {
                Ok(1)
            }
        }
        "parity" => {
            if args.len() != 2 {
                return Err(USAGE.to_string());
            }
            cmd_parity(&args[1])?;
            Ok(0)
        }
        "-h" | "--help" | "help" => {
            println!("{}", USAGE);
            Ok(0)
        }
        other => Err(format!("unknown subcommand '{}'\n{}", other, USAGE)),
    }
}

fn main() {
    match run() {
        Ok(code) => std::process::exit(code),
        Err(message) => {
            eprintln!("error: {}", message);
            std::process::exit(2);
        }
    }
}
