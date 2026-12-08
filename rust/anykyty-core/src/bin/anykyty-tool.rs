// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 AnyKyty contributors

use anyhow::{bail, Context, Result};
use anykyty_core::cpu::CpuInfo;
use anykyty_core::pkg::PkgStream;
use anykyty_core::platform::Platform;
use anykyty_core::report;
use anykyty_core::staging;
use anykyty_core::zar::ZArchive;
use serde_json::json;
use std::io::Write;
use std::path::{Path, PathBuf};

fn value(args: &[String], name: &str) -> Result<Option<String>> {
    let mut index = 0;
    while index < args.len() {
        if args[index] == name {
            if index + 1 >= args.len() {
                bail!("{name} needs a value");
            }
            return Ok(Some(args[index + 1].clone()));
        }
        index += 1;
    }
    Ok(None)
}

fn required(args: &[String], name: &str) -> Result<String> {
    value(args, name)?.with_context(|| format!("{name} is required"))
}

fn flag(args: &[String], name: &str) -> bool {
    args.iter().any(|argument| argument == name)
}

fn main() {
    if let Err(error) = run() {
        eprintln!("anykyty-tool: {error:#}");
        std::process::exit(1);
    }
}

fn run() -> Result<()> {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let Some(command) = args.first().map(String::as_str) else {
        bail!("usage: anykyty-tool <probe-cpu|platform|zar-list|zar-read|zar-extract|stage-sce-sys|save-dirs|error-summary>");
    };
    match command {
        "probe-cpu" => probe_cpu(),
        "platform" => platform(),
        "zar-list" => zar_list(&args[1..]),
        "zar-read" => zar_read(&args[1..]),
        "zar-extract" => zar_extract(&args[1..]),
        "stage-sce-sys" => stage_sce_sys(&args[1..]),
        "save-dirs" => save_dirs(&args[1..]),
        "error-summary" => error_summary(&args[1..]),
        other => bail!("unknown command {other:?}"),
    }
}

fn probe_cpu() -> Result<()> {
    let cpu = CpuInfo::detect();
    println!(
        "{}",
        json!({
            "vendor": cpu.vendor,
            "avx2": cpu.avx2,
            "sse4a": cpu.sse4a,
            "clwb": cpu.clwb,
            "needs_intel_conversion": cpu.needs_intel_conversion(),
            "to_intel": cpu.to_intel_requested(),
            "description": cpu.describe(),
        })
    );
    Ok(())
}

fn platform() -> Result<()> {
    let platform = Platform::current();
    println!(
        "{}",
        json!({
            "name": platform.name(),
            "relinker": platform.relinker_name(),
            "relinker_target_args": platform.relinker_target_args(),
            "executable_suffix": platform.executable_suffix(),
            "default_executable": platform.default_executable_name(),
            "pkgstream": platform.pkgstream_name(),
            "libraries_dir": platform.libraries_dir(),
        })
    );
    Ok(())
}

fn zar_list(args: &[String]) -> Result<()> {
    let archive = PathBuf::from(required(args, "--archive")?);
    let zar = ZArchive::open(&archive)
        .with_context(|| format!("cannot open {}", archive.display()))?;
    let entries: Vec<_> = zar
        .entries()
        .into_iter()
        .map(|entry| {
            json!({
                "path": entry.path,
                "is_dir": entry.is_dir,
                "size": entry.size,
            })
        })
        .collect();
    println!("{}", json!({ "entries": entries }));
    Ok(())
}


fn zar_read(args: &[String]) -> Result<()> {
    let archive = PathBuf::from(required(args, "--archive")?);
    let path = required(args, "--path")?;
    let offset = value(args, "--offset")?
        .map(|text| text.parse::<u64>())
        .transpose()?
        .unwrap_or(0);
    let length = value(args, "--length")?
        .map(|text| text.parse::<usize>())
        .transpose()?
        .unwrap_or(4);
    let mut zar = ZArchive::open(&archive)
        .with_context(|| format!("cannot open {}", archive.display()))?;
    let data = zar.read_file(&path, offset, length)?;
    std::io::stdout().write_all(&data)?;
    Ok(())
}

fn zar_extract(args: &[String]) -> Result<()> {
    let archive = PathBuf::from(required(args, "--archive")?);
    let output = PathBuf::from(required(args, "--output")?);
    let path = value(args, "--path")?;
    let tree = value(args, "--tree")?;
    if path.is_some() == tree.is_some() {
        bail!("give exactly one of --path or --tree");
    }
    let max_size = value(args, "--max-size")?
        .map(|text| text.parse::<u64>())
        .transpose()?;
    let mut zar = ZArchive::open(&archive)
        .with_context(|| format!("cannot open {}", archive.display()))?;
    let count = if let Some(path) = path {
        zar.extract_file(&path, &output)?;
        1
    } else {
        zar.extract_tree(tree.as_deref().unwrap_or_default(), &output, max_size)?
    };
    println!("{}", json!({ "output": output, "files": count }));
    Ok(())
}

fn stage_sce_sys(args: &[String]) -> Result<()> {
    let source = required(args, "--source")?;
    let source_path = PathBuf::from(required(args, "--path")?);
    let target = PathBuf::from(required(args, "--target")?);
    let count = match source.as_str() {
        "zar" => staging::stage_sce_sys_from_zar(&source_path, &target)?,
        "dir" => staging::stage_sce_sys_from_directory(&source_path, &target)?,
        "pkg" => {
            let library = PathBuf::from(required(args, "--pkgstream")?);
            let stream = PkgStream::new(&library, &source_path)?;
            stream.open()?;
            staging::stage_sce_sys_from_pkg(&stream, &target)?
        }
        other => bail!("--source must be zar, pkg or dir, not {other:?}"),
    };
    println!("{}", json!({ "target": target, "files": count }));
    Ok(())
}

fn save_dirs(args: &[String]) -> Result<()> {
    let root = PathBuf::from(required(args, "--root")?);
    let created = staging::create_save_directories(&root)?;
    println!("{}", json!({ "created": created }));
    Ok(())
}

fn error_summary(args: &[String]) -> Result<()> {
    let root_value = required(args, "--root")?;
    let root = Path::new(&root_value);
    let code = required(args, "--code")?
        .parse::<i32>()
        .context("--code must be a signed 32-bit integer")?;
    let to_intel = flag(args, "--to-intel");
    let run_log = value(args, "--run-log")?.map(PathBuf::from).unwrap_or_else(|| root.join("run.log"));
    let console_log = value(args, "--console-log")?.map(PathBuf::from).unwrap_or_else(|| root.join("console.log"));
    let prepare_log = value(args, "--prepare-log")?.map(PathBuf::from).unwrap_or_else(|| root.join("prepare.log"));
    let build_info = value(args, "--build-info")?.map(PathBuf::from).unwrap_or_else(|| root.join("build-info.json"));
    let summary = report::write_at(root, code, to_intel, &CpuInfo::detect(), &run_log, &console_log, &prepare_log, &build_info)?;
    println!(
        "{}",
        json!({
            "path": summary.path,
            "message": summary.message,
        })
    );
    Ok(())
}
