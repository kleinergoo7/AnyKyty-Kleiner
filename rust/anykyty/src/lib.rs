pub mod cpu;
pub mod diag;
pub mod gui;
pub mod pkg;
pub mod prepare;
pub mod report;
pub mod self_format;
pub mod zar;

use std::path::PathBuf;

const VERSION: &str = env!("CARGO_PKG_VERSION");

pub fn usage() -> &'static str {
    "AnyKyty quickstart\n\
\n\
usage:\n\
  anykyty gui\n\
  anykyty prepare --pkg <game.pkg> [--run]\n\
  anykyty prepare --game-dir <folder> [--zar <app0.zar>] [--run]\n\
  anykyty prepare --zar <app0.zar> [--game-dir <folder>] [--run]\n\
  anykyty diag --zar <app0.zar> [--game-dir <folder>] [--output <log>] [--limit N]\n\
  anykyty extract --archive <app0.zar> --path <entry> --output <file>\n\
  anykyty extract --archive <app0.zar> --tree <dir> --output <dir> [--max-size BYTES]\n\
  anykyty unwrap <input.self> <output.elf> [--verbose]\n\
  anykyty version\n"
}

fn value(args: &[String], name: &str) -> anyhow::Result<Option<String>> {
    let mut index = 0;
    while index < args.len() {
        if args[index] == name {
            if index + 1 >= args.len() {
                anyhow::bail!("{name} needs a value");
            }
            return Ok(Some(args[index + 1].clone()));
        }
        index += 1;
    }
    Ok(None)
}

fn flag(args: &[String], name: &str) -> bool {
    args.iter().any(|argument| argument == name)
}

pub fn run() -> anyhow::Result<()> {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.is_empty() {
        return gui::run();
    }
    match args[0].as_str() {
        "help" | "-h" | "--help" => {
            print!("{}", usage());
            Ok(())
        }
        "version" | "-V" | "--version" => {
            println!("anykyty {VERSION}");
            Ok(())
        }
        "gui" => gui::run(),
        "diag-gui" => gui::diag(),
        "diag" => {
            let archive = value(&args[1..], "--zar")?.map(PathBuf::from);
            let game_dir = value(&args[1..], "--game-dir")?.map(PathBuf::from);
            let output = value(&args[1..], "--output")?.map(PathBuf::from);
            let limit = value(&args[1..], "--limit")?
                .map(|text| text.parse::<usize>())
                .transpose()?
                .unwrap_or(2000);
            let valid = diag::run(archive, game_dir, output, limit)?;
            if !valid {
                std::process::exit(1);
            }
            Ok(())
        }
        "extract" => {
            let archive = value(&args[1..], "--archive")?
                .map(PathBuf::from)
                .ok_or_else(|| anyhow::anyhow!("--archive is required"))?;
            let path = value(&args[1..], "--path")?;
            let tree = value(&args[1..], "--tree")?;
            if path.is_none() == tree.is_none() {
                anyhow::bail!("give exactly one of --path or --tree");
            }
            let output = value(&args[1..], "--output")?
                .map(PathBuf::from)
                .ok_or_else(|| anyhow::anyhow!("--output is required"))?;
            let max_size = value(&args[1..], "--max-size")?
                .map(|text| text.parse::<u64>())
                .transpose()?;
            let mut archive = zar::ZArchive::open(&archive)?;
            if let Some(path) = path {
                archive.extract_file(&path, &output)?;
            } else if let Some(tree) = tree {
                archive.extract_tree(&tree, &output, max_size)?;
            }
            Ok(())
        }
        "unwrap" => {
            let positional: Vec<&String> = args[1..]
                .iter()
                .filter(|argument| !argument.starts_with("--"))
                .collect();
            if positional.len() != 2 {
                anyhow::bail!("unwrap needs <input.self> <output.elf>");
            }
            let size = self_format::unwrap(
                positional[0],
                positional[1],
                flag(&args[1..], "--verbose"),
            )?;
            println!("wrote {}, {} bytes", positional[1], size);
            Ok(())
        }
        "prepare" => {
            let cpu = cpu::CpuInfo::detect();
            cpu.require_avx2()?;
            let pkg = value(&args[1..], "--pkg")?.map(PathBuf::from);
            let game_dir = value(&args[1..], "--game-dir")?.map(PathBuf::from);
            let archive = value(&args[1..], "--zar")?.map(PathBuf::from);
            let to_intel = flag(&args[1..], "--to-intel") || cpu.to_intel_requested();
            let profile = prepare::run(pkg, game_dir, archive, to_intel)?;
            if flag(&args[1..], "--run") {
                let outcome = prepare::launch(&profile)?;
                if let Some(error) = outcome.error {
                    eprintln!("{}", error.message);
                    eprintln!("error report: {}", error.path.display());
                }
                if outcome.code != 0 {
                    std::process::exit(outcome.code);
                }
            }
            Ok(())
        }
        other if !other.starts_with('-') => gui::run_path_dialog(PathBuf::from(other)),
        other => anyhow::bail!("unknown command {other:?}\n\n{}", usage()),
    }
}
