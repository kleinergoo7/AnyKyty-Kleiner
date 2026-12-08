// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 AnyKyty contributors

use crate::pkg::PkgStream;
use crate::zar::ZArchive;
use anyhow::{Context, Result};
use std::fs;
use std::path::{Path, PathBuf};

/// Directories the current test title expects below the run root.  The helper
/// is generic; callers in this project pass this compatibility list.
pub const GTA6_SAVE_DIRECTORIES: &[&str] = &[
    "_sd/SAVEDATAPlayer",
    "_sd/SAVEDATASettingsProfileSettings",
];

pub fn create_directories(root: &Path, relative: &[&str]) -> std::io::Result<Vec<PathBuf>> {
    let mut created = Vec::with_capacity(relative.len());
    for path in relative {
        let directory = root.join(path);
        fs::create_dir_all(&directory)?;
        created.push(directory);
    }
    Ok(created)
}

pub fn create_save_directories(root: &Path) -> std::io::Result<Vec<PathBuf>> {
    create_directories(root, GTA6_SAVE_DIRECTORIES)
}

/// Stage the small metadata tree the runtime opens through stdio.  A `.zar`
/// is read in place; nothing else in the archive is extracted.
pub fn stage_sce_sys_from_zar(archive: &Path, target_app0: &Path) -> Result<usize> {
    let mut zar = ZArchive::open(archive)
        .with_context(|| format!("cannot open {}", archive.display()))?;
    if !zar.has("sce_sys") {
        return Ok(0);
    }
    let target = target_app0.join("sce_sys");
    zar.extract_tree("sce_sys", &target, None)
        .with_context(|| format!("cannot stage sce_sys from {}", archive.display()))
}

/// Stage `sce_sys` from an already extracted `app0` tree.
pub fn stage_sce_sys_from_directory(source_app0: &Path, target_app0: &Path) -> Result<usize> {
    let source = source_app0.join("sce_sys");
    if !source.is_dir() {
        return Ok(0);
    }
    let target = target_app0.join("sce_sys");
    copy_tree(&source, &target)?;
    Ok(walk_files(&target).len())
}

/// Stage `sce_sys` from an FPKG through libpkgstream.
pub fn stage_sce_sys_from_pkg(stream: &PkgStream, target_app0: &Path) -> Result<usize> {
    let Some(root) = ["sce_sys", "app0/sce_sys"]
        .into_iter()
        .find(|path| stream.lookup_ci(path).is_some_and(|entry| entry.is_dir))
    else {
        return Ok(0);
    };
    let target = target_app0.join("sce_sys");
    stage_pkg_directory(stream, root, &target)?;
    Ok(walk_files(&target).len())
}

fn stage_pkg_directory(stream: &PkgStream, directory: &str, target: &Path) -> Result<()> {
    fs::create_dir_all(target)
        .with_context(|| format!("cannot create {}", target.display()))?;
    for entry in stream.list(directory) {
        let relative = entry
            .path
            .strip_prefix(directory)
            .unwrap_or(&entry.path)
            .trim_start_matches('/');
        if relative.is_empty()
            || relative
                .split('/')
                .any(|part| part.is_empty() || part == "." || part == ".." || part.contains('\\'))
        {
            continue;
        }
        let destination = target.join(relative);
        if entry.is_dir {
            stage_pkg_directory(stream, &entry.path, &destination)?;
        } else {
            stream
                .extract(&entry.path, &destination)
                .with_context(|| format!("cannot extract {}", entry.path))?;
        }
    }
    Ok(())
}

fn copy_tree(source: &Path, destination: &Path) -> Result<()> {
    fs::create_dir_all(destination)?;
    for entry in fs::read_dir(source)? {
        let entry = entry?;
        let path = entry.path();
        let target = destination.join(entry.file_name());
        if path.is_dir() {
            copy_tree(&path, &target)?;
        } else if path.is_file() {
            if let Some(parent) = target.parent() {
                fs::create_dir_all(parent)?;
            }
            fs::copy(&path, &target)?;
        }
    }
    Ok(())
}

fn walk_files(root: &Path) -> Vec<PathBuf> {
    let mut files = Vec::new();
    let mut stack = vec![root.to_path_buf()];
    while let Some(directory) = stack.pop() {
        let Ok(entries) = fs::read_dir(&directory) else {
            continue;
        };
        for entry in entries.flatten() {
            let path = entry.path();
            if path.is_dir() {
                stack.push(path);
            } else if path.is_file() {
                files.push(path);
            }
        }
    }
    files
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::time::{SystemTime, UNIX_EPOCH};

    fn temp_root(name: &str) -> PathBuf {
        let unique = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        std::env::temp_dir().join(format!("anykyty-staging-{name}-{unique}"))
    }

    #[test]
    fn creates_the_expected_save_directories_and_keeps_existing_data() {
        let root = temp_root("save");
        fs::create_dir_all(root.join("_sd/SAVEDATAPlayer")).unwrap();
        fs::write(root.join("_sd/SAVEDATAPlayer/existing"), b"keep").unwrap();

        create_save_directories(&root).unwrap();

        assert!(root.join("_sd/SAVEDATAPlayer").is_dir());
        assert!(root.join("_sd/SAVEDATASettingsProfileSettings").is_dir());
        assert_eq!(
            fs::read(root.join("_sd/SAVEDATAPlayer/existing")).unwrap(),
            b"keep"
        );
        fs::remove_dir_all(root).unwrap();
    }

    #[test]
    fn stages_sce_sys_from_a_directory() {
        let root = temp_root("dir");
        let source = root.join("source");
        fs::create_dir_all(source.join("sce_sys/trophy2")).unwrap();
        fs::write(source.join("sce_sys/param.json"), b"{}").unwrap();
        fs::write(source.join("sce_sys/trophy2/trophy00.ucp"), b"trophy").unwrap();

        let target = root.join("target");
        let count = stage_sce_sys_from_directory(&source, &target).unwrap();

        assert_eq!(count, 2);
        assert_eq!(fs::read(target.join("sce_sys/trophy2/trophy00.ucp")).unwrap(), b"trophy");
        fs::remove_dir_all(root).unwrap();
    }
}
