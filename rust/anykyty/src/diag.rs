use crate::zar::ZArchive;
use anyhow::{Context, Result};
use std::fs;
use std::path::{Path, PathBuf};

pub fn run(
    archive: Option<PathBuf>,
    game_dir: Option<PathBuf>,
    output: Option<PathBuf>,
    limit: usize,
) -> Result<bool> {
    let mut text = String::new();
    let mut valid = true;
    text.push_str("AnyKyty zar-diag 2\n\n");
    if let Some(path) = archive.as_deref() {
        match ZArchive::open(path) {
            Ok(zar) => {
                text.push_str(&format!("archive: {}\n", path.display()));
                text.push_str(&format!("size: {}\n", fs::metadata(path)?.len()));
                text.push_str("valid: yes\n");
                let entries = zar.entries();
                let files = entries.iter().filter(|entry| !entry.is_dir).count();
                let dirs = entries.iter().filter(|entry| entry.is_dir).count();
                let bytes: u64 = entries.iter().filter(|entry| !entry.is_dir).map(|entry| entry.size).sum();
                text.push_str(&format!("files: {files}\n"));
                text.push_str(&format!("directories: {dirs}\n"));
                text.push_str(&format!("uncompressed bytes: {bytes}\n"));
                let app0_prefix = entries.iter().any(|entry| {
                    entry
                        .path
                        .split('/')
                        .next()
                        .is_some_and(|part| part.eq_ignore_ascii_case("app0"))
                });
                if app0_prefix {
                    valid = false;
                    text.push_str("error: the archive root contains an app0/ directory\n");
                }
                let has_param = entries
                    .iter()
                    .any(|entry| entry.path.eq_ignore_ascii_case("sce_sys/param.json"));
                if !has_param {
                    text.push_str("warning: expected app0 file is missing: sce_sys/param.json\n");
                }
                text.push_str(&format!("listing: {} entries\n", entries.len().min(limit)));
                text.push_str("entries:\n");
                for entry in entries.iter().take(limit) {
                    text.push_str(&format!(
                        "  {} {:>14}  {}\n",
                        if entry.is_dir { "d" } else { "f" },
                        entry.size,
                        entry.path
                    ));
                }
                if let Some(folder) = game_dir.as_deref() {
                    text.push_str("\ngame folder:\n");
                    text.push_str(&folder_report(folder));
                }
                let _ = (files, dirs);
            }
            Err(error) => {
                valid = false;
                text.push_str(&format!("archive: {}\n", path.display()));
                text.push_str("valid: no\n");
                text.push_str(&format!("error: {error:#}\n"));
            }
        }
    } else if let Some(folder) = game_dir.as_deref() {
        text.push_str("archive: not inspected\n\n");
        text.push_str("game folder:\n");
        text.push_str(&folder_report(folder));
    }
    if let Some(output) = output {
        if let Some(parent) = output.parent() {
            fs::create_dir_all(parent)?;
        }
        fs::write(&output, &text).with_context(|| format!("cannot write {}", output.display()))?;
        println!("wrote {}", output.display());
    } else {
        print!("{text}");
    }
    Ok(valid)
}

fn folder_report(folder: &Path) -> String {
    let mut text = String::new();
    text.push_str(&format!("  game folder: {}\n", folder.display()));
    if !folder.is_dir() {
        text.push_str("  error: game folder does not exist or is not a directory\n");
        return text;
    }
    text.push_str("  top level:\n");
    if let Ok(mut children) = fs::read_dir(folder) {
        let mut entries: Vec<_> = children.by_ref().filter_map(|entry| entry.ok()).collect();
        entries.sort_by_key(|entry| entry.file_name());
        for entry in entries.iter().take(40) {
            let path = entry.path();
            let kind = if path.is_dir() { "dir " } else { "file" };
            let size = if path.is_file() {
                fs::metadata(&path).map(|metadata| metadata.len()).unwrap_or(0)
            } else {
                0
            };
            text.push_str(&format!("    {kind} {size:>16}  {}\n", entry.file_name().to_string_lossy()));
        }
    }
    let executable = find_executable(folder);
    if let Some(executable) = executable {
        text.push_str(&format!("  executable: {}\n", executable.display()));
        text.push_str(&format!("    magic: {}\n", magic(&executable)));
    } else {
        text.push_str("  error: no eboot.bin/eboot.elf/app.elf found\n");
    }
    for base in [folder.to_path_buf(), folder.join("app0")] {
        for relative in ["sce_module", "sce_modules", "prx", "Media/Modules", "Media/Plugins"] {
            let module_dir = base.join(relative);
            if !module_dir.is_dir() {
                continue;
            }
            let files = walk_files(&module_dir);
            text.push_str(&format!("  module dir: {} ({} file(s))\n", module_dir.display(), files.len()));
            for path in files.iter().take(10) {
                text.push_str(&format!("    {}  magic={}\n", path.display(), magic(path)));
            }
        }
    }
    if let Some(zar) = [folder.join("app0.zar"), folder.join("app0.zar")]
        .into_iter()
        .find(|path| path.is_file())
    {
        text.push_str(&format!("  app0.zar: {} ({} bytes)\n", zar.display(), fs::metadata(&zar).map(|m| m.len()).unwrap_or(0)));
    }
    text
}

pub fn find_executable(folder: &Path) -> Option<PathBuf> {
    find_executable_impl(folder, true)
}

pub fn find_executable_shallow(folder: &Path) -> Option<PathBuf> {
    find_executable_impl(folder, false)
}

fn find_executable_impl(folder: &Path, deep: bool) -> Option<PathBuf> {
    for base in [folder.to_path_buf(), folder.join("app0")] {
        for name in ["eboot.bin", "eboot.elf", "app.elf"] {
            let candidate = base.join(name);
            if candidate.is_file() {
                return Some(candidate);
            }
        }
    }
    if deep {
        if let Ok(children) = fs::read_dir(folder) {
        for child in children.filter_map(|entry| entry.ok()) {
            let path = child.path();
            if !path.is_dir() {
                continue;
            }
            for name in ["eboot.bin", "eboot.elf", "app.elf"] {
                let candidate = path.join(name);
                if candidate.is_file() {
                    return Some(candidate);
                }
                let candidate = path.join("app0").join(name);
                if candidate.is_file() {
                    return Some(candidate);
                }
            }
        }
    }
    }
    None
}

fn walk_files(path: &Path) -> Vec<PathBuf> {
    let mut files = Vec::new();
    let mut stack = vec![path.to_path_buf()];
    while let Some(directory) = stack.pop() {
        if let Ok(entries) = fs::read_dir(&directory) {
            for entry in entries.filter_map(|entry| entry.ok()) {
                let path = entry.path();
                if path.is_dir() {
                    stack.push(path);
                } else if path.is_file() {
                    files.push(path);
                }
            }
        }
    }
    files.sort();
    files
}

fn magic(path: &Path) -> String {
    let mut prefix = [0u8; 4];
    match fs::File::open(path).and_then(|mut file| std::io::Read::read_exact(&mut file, &mut prefix)) {
        Ok(()) if prefix == [0x7f, b'E', b'L', b'F'] => "ELF".into(),
        Ok(()) => {
            let value = u32::from_le_bytes(prefix);
            if value == 0x1d3d_154f {
                "SELF".into()
            } else if value == 0xeef5_1454 {
                "SELF (kernel)".into()
            } else if prefix.starts_with(b"PK\x03\x04") {
                "ZIP".into()
            } else {
                format!("unknown ({})", prefix.iter().map(|byte| format!("{byte:02x}")).collect::<String>())
            }
        }
        Err(_) => "unreadable".into(),
    }
}
