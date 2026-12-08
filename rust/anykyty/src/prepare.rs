use crate::diag;
use crate::self_format;
use crate::zar::ZArchive;
use anyhow::{bail, Context, Result};
use std::fs::{self, File};
use std::io::{Read, Write};
use std::path::{Path, PathBuf};
use std::process::Command;

const AUTOMATIC_MODULE_DIRS: [&str; 3] = ["sce_module", "sce_modules", "prx"];
const MODULE_DIRS: [&str; 5] = ["sce_module", "sce_modules", "prx", "Media/Modules", "Media/Plugins"];

#[derive(Clone, Debug)]
pub struct LaunchProfile {
    pub root: PathBuf,
    pub pkg: Option<PathBuf>,
    pub archive: Option<PathBuf>,
    pub pkgstream: Option<PathBuf>,
    pub to_intel: bool,
}

pub struct LaunchOutcome {
    pub code: i32,
    pub error: Option<crate::report::ErrorSummary>,
}

struct Logger {
    file: Option<File>,
}

impl Logger {
    fn new(root: &Path) -> Self {
        let file = File::create(root.join("prepare.log")).ok();
        Self { file }
    }

    fn log(&mut self, text: impl AsRef<str>) {
        let text = text.as_ref();
        println!("{text}");
        if let Some(file) = self.file.as_mut() {
            let _ = writeln!(file, "{text}");
            let _ = file.flush();
        }
    }
}

pub fn run(
    pkg: Option<PathBuf>,
    game_dir: Option<PathBuf>,
    archive: Option<PathBuf>,
    to_intel: bool,
) -> Result<LaunchProfile> {
    let root = root_dir()?;
    create_save_directories(&root);
    let pkg = pkg.map(|path| std::path::absolute(&path).unwrap_or(path));
    if let Some(pkg) = pkg {
        let mut logger = Logger::new(&root);
        logger.log("AnyKyty prepare 2");
        logger.log(format!("root={}", root.display()));
        logger.log(format!("package={}", pkg.display()));
        log_environment(&mut logger, to_intel);
        return prepare_pkg(&root, &pkg, to_intel, &mut logger);
    }
    let mut folder = game_dir;
    if folder.is_none() {
        folder = archive.as_ref().and_then(|path| path.parent()).map(|parent| {
            if parent.as_os_str().is_empty() {
                PathBuf::from(".")
            } else {
                parent.to_path_buf()
            }
        });
    }
    let Some(mut folder) = folder else {
        bail!("give --game-dir or --zar");
    };
    if folder.is_file() {
        folder = folder.parent().unwrap_or(Path::new(".")).to_path_buf();
    }
    if !folder.is_dir() {
        bail!("the game folder does not exist or is not a directory: {}", folder.display());
    }
    let folder = folder.canonicalize().unwrap_or(folder);
    let archive = match archive {
        Some(path) => {
            let path = std::path::absolute(&path).unwrap_or(path);
            if !path.is_file() {
                bail!("the selected archive does not exist: {}", path.display());
            }
            Some(path)
        }
        None => {
            let candidate = folder.join("app0.zar");
            candidate.is_file().then_some(candidate)
        }
    };
    let mut logger = Logger::new(&root);
    logger.log(format!("AnyKyty prepare 2"));
    logger.log(format!("root={}", root.display()));
    logger.log(format!("game={}", folder.display()));
    if let Some(archive) = archive.as_deref() {
        logger.log(format!("archive={}", archive.display()));
    }
    log_environment(&mut logger, to_intel);
    prepare_folder(&root, &folder, archive.as_deref(), to_intel, &mut logger)
}

fn create_save_directories(root: &Path) {
    for relative in ["_sd/SAVEDATAPlayer", "_sd/SAVEDATASettingsProfileSettings"] {
        let _ = fs::create_dir_all(root.join(relative));
    }
}

fn log_environment(logger: &mut Logger, to_intel: bool) {
    let cpu = crate::cpu::CpuInfo::detect();
    logger.log(format!("cpu={}", cpu.describe()));
    logger.log(format!("to-intel={}", if to_intel { "yes" } else { "no" }));
}

pub fn root_dir() -> Result<PathBuf> {
    if let Ok(value) = std::env::var("ANYKYTY_ROOT") {
        return Ok(PathBuf::from(value));
    }
    let executable = std::env::current_exe()?;
    let parent = executable.parent().unwrap_or(Path::new("."));
    if parent.join("relinker.exe").is_file() || parent.join("libs").is_dir() {
        return Ok(parent.to_path_buf());
    }
    Ok(std::env::current_dir()?)
}

fn prepare_pkg(root: &Path, package: &Path, to_intel: bool, logger: &mut Logger) -> Result<LaunchProfile> {
    let work = root.join("work");
    let inputs = work.join("inputs");
    fs::create_dir_all(&work)?;
    if inputs.exists() {
        fs::remove_dir_all(&inputs)?;
    }
    fs::create_dir_all(&inputs)?;
    let library = if cfg!(windows) {
        root.join("libs").join("libpkgstream.dll")
    } else {
        root.join("libs").join("libpkgstream.so")
    };
    let stream = crate::pkg::PkgStream::new(&library, package)?;
    stream.open()?;
    let (title_id, version, title_name) = stream.title();
    logger.log(format!("title={title_id} {version} {title_name:?}"));
    let executable = find_pkg_executable(&stream)?;
    logger.log(format!("selected={}", executable.path));
    stream.extract(&executable.path, &inputs.join("eboot.bin"))?;
    let mut module_dirs = Vec::new();
    let parent = executable.path.rsplit_once('/').map(|(parent, _)| parent).unwrap_or("");
    for base in ["", parent, "app0"] {
        for relative in MODULE_DIRS {
            let directory = if base.is_empty() { relative.to_string() } else { format!("{base}/{relative}") };
            let entries = stream.list(&directory);
            if entries.is_empty() {
                continue;
            }
            if module_dirs.iter().any(|existing: &String| existing.eq_ignore_ascii_case(relative)) {
                continue;
            }
            for entry in entries {
                if entry.is_dir {
                    continue;
                }
                let nested = entry
                    .path
                    .strip_prefix(&format!("{directory}/"))
                    .unwrap_or_else(|| entry.path.rsplit_once('/').map(|(_, name)| name).unwrap_or(&entry.path));
                let relative_path = format!("{relative}/{nested}");
                let destination = inputs.join(&relative_path);
                stream.extract(&entry.path, &destination)?;
            }
            module_dirs.push(relative.to_string());
            logger.log(format!("module dir {relative} <- {directory}"));
        }
    }
    let elf = unwrap_if_self(&inputs.join("eboot.bin"), &inputs, logger)?;
    unwrap_modules(&inputs, &module_dirs, logger)?;
    let relinker = root.join("relinker.exe");
    if !relinker.is_file() {
        bail!("relinker.exe was not found next to AnyKyty.exe: {}", relinker.display());
    }
    let output = work.join("app.exe.new");
    if output.exists() {
        fs::remove_file(&output)?;
    }
    let mut command = Command::new(&relinker);
    if !module_dirs.is_empty() {
        command.arg("--sce-module-path").arg(&inputs);
    }
    command.arg("--windows");
    if to_intel {
        command.arg("--to-intel");
    }
    for relative in &module_dirs {
        if !AUTOMATIC_MODULE_DIRS.iter().any(|automatic| relative.eq_ignore_ascii_case(automatic)) {
            command.arg("--module-dir").arg(relative);
        }
    }
    if module_dirs.is_empty() {
        command.arg("--skip-sce-module");
    }
    command.arg("--").arg(&elf).arg(&output);
    command.current_dir(&work);
    let path = std::env::var_os("PATH").unwrap_or_default();
    let mut paths = vec![root.join("libs")];
    paths.extend(std::env::split_paths(&path));
    command.env("PATH", std::env::join_paths(paths)?);
    logger.log(format!("relinker: {:?}", command));
    let result = command.output().with_context(|| "cannot start relinker.exe")?;
    for line in String::from_utf8_lossy(&result.stdout).lines().chain(String::from_utf8_lossy(&result.stderr).lines()) {
        logger.log(line);
    }
    if !result.status.success() {
        bail!("relinker failed with exit code {:?}", result.status.code());
    }
    let bytes = fs::read(&output)?;
    if bytes.len() < 4 || (!bytes.starts_with(b"MZ") && !bytes.starts_with(b"\x7fELF")) {
        bail!("relinker did not produce a PE or ELF executable");
    }
    fs::copy(&output, root.join("app.exe"))?;
    logger.log(format!("app.exe={}", root.join("app.exe").display()));
    let app0 = root.join("app0");
    fs::create_dir_all(&app0)?;
    let generated = work.join("app0");
    if generated.is_dir() {
        copy_tree(&generated, &app0)?;
    }
    let sce_sys = app0.join("sce_sys");
    if sce_sys.is_dir() {
        fs::remove_dir_all(&sce_sys)?;
    }
    materialize_pkg_sce_sys(&stream, &sce_sys, logger)?;
    Ok(LaunchProfile {
        root: root.to_path_buf(),
        pkg: Some(package.to_path_buf()),
        archive: None,
        pkgstream: Some(library),
        to_intel,
    })
}

fn find_pkg_executable(stream: &crate::pkg::PkgStream) -> Result<crate::pkg::Entry> {
    let candidates = [
        "eboot.bin", "eboot.elf", "eboot", "eboot.self", "eboot.fself",
        "app0/eboot.bin", "app0/eboot.elf",
    ];
    for candidate in candidates {
        if let Some(entry) = stream.lookup_ci(candidate) {
            if !entry.is_dir {
                return Ok(entry);
            }
        }
    }
    let skip = ["data", "download0", "savedata", "temp", "tmp", "user"];
    let mut queue = vec![(String::new(), 0usize)];
    let mut seen_dirs = std::collections::HashSet::new();
    let mut best: Option<(i32, crate::pkg::Entry)> = None;
    let mut seen = 0usize;
    while let Some((directory, depth)) = queue.pop() {
        if !seen_dirs.insert(directory.clone()) {
            continue;
        }
        for entry in stream.list(&directory) {
            seen += 1;
            if seen > 50_000 {
                break;
            }
            let name = entry.path.rsplit('/').next().unwrap_or("").to_ascii_lowercase();
            if entry.is_dir {
                if depth < 4 && !skip.iter().any(|skip| name == *skip) {
                    queue.push((entry.path.clone(), depth + 1));
                }
                continue;
            }
            let score = if name == "eboot.bin" {
                100
            } else if name == "eboot.elf" {
                95
            } else if name == "eboot" {
                90
            } else if name.contains("eboot") {
                45
            } else if name.ends_with(".elf") {
                55
            } else if name.ends_with(".bin") {
                20
            } else {
                0
            } - depth as i32 * 2;
            if score <= 0 {
                continue;
            }
            let magic = stream
                .read(&entry, 0, 4)
                .ok()
                .and_then(|bytes| {
                    if bytes.starts_with(b"\x7fELF") {
                        Some(3)
                    } else if bytes.len() >= 4 {
                        match u32::from_le_bytes([bytes[0], bytes[1], bytes[2], bytes[3]]) {
                            0x1d3d_154f | 0xeef5_1454 => Some(2),
                            _ => Some(1),
                        }
                    } else {
                        None
                    }
                })
                .unwrap_or(0);
            let total = score + magic * 10;
            if total > best.as_ref().map(|(score, _)| *score).unwrap_or(0) {
                best = Some((total, entry));
            }
        }
    }
    best.map(|(_, entry)| entry).ok_or_else(|| {
        anyhow::anyhow!("no eboot executable was found in the package")
    })
}

fn materialize_pkg_sce_sys(stream: &crate::pkg::PkgStream, target: &Path, logger: &mut Logger) -> Result<()> {
    for root in ["sce_sys", "app0/sce_sys"] {
        let entries = stream.list(root);
        if entries.is_empty() {
            continue;
        }
        for entry in entries {
            if entry.is_dir {
                continue;
            }
            let name = entry.path.rsplit('/').next().unwrap_or("");
            let limit = if name.eq_ignore_ascii_case("icon0.png") { 2 * 1024 * 1024 } else { 64 * 1024 };
            if entry.size > limit {
                continue;
            }
            let relative = entry.path.strip_prefix(root).unwrap_or(&entry.path).trim_start_matches('/');
            let destination = target.join(relative);
            stream.extract(&entry.path, &destination)?;
            logger.log(format!("metadata {:>7} {}", entry.size, entry.path));
        }
        return Ok(());
    }
    Ok(())
}

fn validate_archive(
    archive: &Path,
    folder: &Path,
    root: &Path,
    needs_executable: bool,
    logger: &mut Logger,
) -> Result<()> {
    let log_path = root.join("zar-diag.log");
    match diag::run(
        Some(archive.to_path_buf()),
        Some(folder.to_path_buf()),
        Some(log_path.clone()),
        2000,
    ) {
        Ok(true) => {}
        Ok(false) => {
            bail!("the archive is not usable as app0.zar; see {}", log_path.display());
        }
        Err(error) => {
            logger.log(format!("zar-diag failed: {error:#}"));
            bail!("cannot inspect {}: {error:#}", archive.display());
        }
    }
    let zar = ZArchive::open(archive)
        .with_context(|| format!("cannot open {}", archive.display()))?;
    let entries = zar.entries();
    if entries.iter().any(|entry| {
        entry
            .path
            .split('/')
            .next()
            .is_some_and(|part| part.eq_ignore_ascii_case("app0"))
    }) {
        bail!(
            "the archive root contains app0/; the runtime expects the contents of app0/ at the root. See {}",
            log_path.display()
        );
    }
    if needs_executable
        && !entries.iter().any(|entry| {
            !entry.is_dir
                && (entry.path.eq_ignore_ascii_case("eboot.bin")
                    || entry.path.eq_ignore_ascii_case("eboot.elf")
                    || entry.path.eq_ignore_ascii_case("app.elf"))
        })
    {
        bail!(
            "the archive has no eboot.bin/eboot.elf and no extracted executable was found. See {}",
            log_path.display()
        );
    }
    logger.log(format!("zar-diag={}", log_path.display()));
    Ok(())
}

fn prepare_folder(
    root: &Path,
    folder: &Path,
    archive: Option<&Path>,
    to_intel: bool,
    logger: &mut Logger,
) -> Result<LaunchProfile> {
    let work = root.join("work");
    let inputs = work.join("inputs");
    fs::create_dir_all(&work)?;
    if inputs.exists() {
        fs::remove_dir_all(&inputs)?;
    }
    fs::create_dir_all(&inputs)?;

    let mut source_executable = if archive.is_some() {
        diag::find_executable_shallow(folder)
    } else {
        diag::find_executable(folder)
    };
    let mut source_root = folder.to_path_buf();
    if let Some(archive) = archive {
        validate_archive(archive, folder, root, source_executable.is_none(), logger)?;
    }
    let mut module_dirs: Vec<String> = Vec::new();
    if let Some(executable) = source_executable.clone() {
        logger.log(format!("folder executable={}", executable.display()));
        source_root = if executable.parent().and_then(|path| path.file_name()).is_some_and(|name| name.eq_ignore_ascii_case("app0")) {
            executable.parent().unwrap().to_path_buf()
        } else if folder.join("app0").is_dir() {
            folder.join("app0")
        } else {
            executable.parent().unwrap_or(folder).to_path_buf()
        };
        stage_folder_inputs(&executable, folder, &inputs, &mut module_dirs, logger)?;
        let _ = source_executable.take();
    } else if let Some(archive) = archive {
        logger.log(format!("extracting executable and modules from {}", archive.display()));
        let mut zar = ZArchive::open(archive)?;
        let executable_name = ["eboot.bin", "eboot.elf", "app.elf"]
            .into_iter()
            .find(|name| zar.has(name))
            .ok_or_else(|| anyhow::anyhow!("the archive has no eboot.bin/eboot.elf/app.elf"))?;
        zar.extract_file(executable_name, &inputs.join("eboot.bin"))?;
        for relative in MODULE_DIRS {
            if zar.has(relative) {
                zar.extract_tree(relative, &inputs.join(relative), None)?;
                module_dirs.push(relative.to_string());
            }
        }
        if module_dirs.is_empty() && zar.has("sce_module") {
            module_dirs.push("sce_module".into());
        }
        logger.log(format!("extracted modules={}", module_dirs.len()));
    } else {
        bail!(
            "No eboot.bin, eboot.elf or app.elf was found in {}. The folder contains no app0.zar either.",
            folder.display()
        );
    }

    let executable = inputs.join("eboot.bin");
    if !executable.is_file() {
        bail!("no eboot.bin was staged in {}", inputs.display());
    }
    let elf = unwrap_if_self(&executable, &inputs, logger)?;
    unwrap_modules(&inputs, &module_dirs, logger)?;

    let relinker = root.join("relinker.exe");
    if !relinker.is_file() {
        bail!("relinker.exe was not found next to AnyKyty.exe: {}", relinker.display());
    }
    let output = work.join("app.exe.new");
    if output.exists() {
        fs::remove_file(&output)?;
    }
    let mut command = Command::new(&relinker);
    if !module_dirs.is_empty() {
        command.arg("--sce-module-path").arg(&inputs);
    }
    command.arg("--windows");
    if to_intel {
        command.arg("--to-intel");
    }
    for relative in &module_dirs {
        if !AUTOMATIC_MODULE_DIRS.iter().any(|automatic| relative.eq_ignore_ascii_case(automatic)) {
            command.arg("--module-dir").arg(relative);
        }
    }
    if module_dirs.is_empty() {
        command.arg("--skip-sce-module");
    }
    command.arg("--").arg(&elf).arg(&output);
    command.current_dir(&work);
    let path = std::env::var_os("PATH").unwrap_or_default();
    let mut paths = vec![root.join("libs")];
    paths.extend(std::env::split_paths(&path));
    command.env("PATH", std::env::join_paths(paths)?);
    logger.log(format!("relinker: {:?}", command));
    let result = command.output().with_context(|| "cannot start relinker.exe")?;
    let stdout = String::from_utf8_lossy(&result.stdout);
    let stderr = String::from_utf8_lossy(&result.stderr);
    for line in stdout.lines().chain(stderr.lines()) {
        logger.log(line);
    }
    if !result.status.success() {
        bail!("relinker failed with exit code {:?}", result.status.code());
    }
    let bytes = fs::read(&output)?;
    if bytes.len() < 4 || (!bytes.starts_with(b"MZ") && !bytes.starts_with(b"\x7fELF")) {
        bail!("relinker did not produce a PE or ELF executable");
    }
    fs::copy(&output, root.join("app.exe"))?;
    logger.log(format!("app.exe={}", root.join("app.exe").display()));

    stage_app0(root, &source_root, archive, &work, logger)?;
    Ok(LaunchProfile {
        root: root.to_path_buf(),
        pkg: None,
        archive: archive.map(Path::to_path_buf),
        pkgstream: None,
        to_intel,
    })
}

fn stage_folder_inputs(
    executable: &Path,
    folder: &Path,
    inputs: &Path,
    module_dirs: &mut Vec<String>,
    logger: &mut Logger,
) -> Result<()> {
    fs::copy(executable, inputs.join("eboot.bin"))?;
    let bases = [executable.parent().unwrap_or(folder).to_path_buf(), folder.to_path_buf(), folder.join("app0")];
    for base in bases {
        for relative in MODULE_DIRS {
            if !base.join(relative).is_dir()
                || module_dirs.iter().any(|existing| existing.eq_ignore_ascii_case(relative))
            {
                continue;
            }
            copy_tree(&base.join(relative), &inputs.join(relative))?;
            module_dirs.push(relative.to_string());
            logger.log(format!("module dir {relative} <- {}", base.join(relative).display()));
        }
    }
    Ok(())
}

fn unwrap_if_self(executable: &Path, inputs: &Path, logger: &mut Logger) -> Result<PathBuf> {
    let mut prefix = [0u8; 4];
    File::open(executable)?.read_exact(&mut prefix)?;
    let magic = u32::from_le_bytes(prefix);
    if magic == 0x1d3d_154f || magic == 0xeef5_1454 {
        let output = inputs.join("eboot.elf");
        logger.log(format!("unwrapping SELF executable {}", executable.display()));
        self_format::unwrap(executable.to_str().unwrap_or_default(), output.to_str().unwrap_or_default(), false)?;
        Ok(output)
    } else if prefix == [0x7f, b'E', b'L', b'F'] {
        Ok(executable.to_path_buf())
    } else {
        bail!("the executable is neither ELF nor SELF (magic {magic:#x})")
    }
}

fn unwrap_modules(inputs: &Path, module_dirs: &[String], logger: &mut Logger) -> Result<()> {
    for relative in module_dirs {
        let directory = inputs.join(relative);
        let files = walk_files(&directory);
        for file in files {
            let mut prefix = [0u8; 4];
            match File::open(&file).and_then(|mut handle| handle.read_exact(&mut prefix)) {
                Ok(()) => {}
                Err(error) => {
                    logger.log(format!("cannot read module {}: {error}; leaving it unchanged", file.display()));
                    continue;
                }
            }
            let magic = u32::from_le_bytes(prefix);
            if magic == 0x1d3d_154f || magic == 0xeef5_1454 {
                let output = file.with_file_name(format!(
                    "{}.unwrapped",
                    file.file_name().and_then(|name| name.to_str()).unwrap_or("module")
                ));
                logger.log(format!("unwrapping SELF module {}", file.display()));
                self_format::unwrap(file.to_str().unwrap_or_default(), output.to_str().unwrap_or_default(), false)?;
                fs::rename(output, &file)?;
            }
        }
    }
    Ok(())
}

fn stage_app0(root: &Path, source_root: &Path, archive: Option<&Path>, work: &Path, logger: &mut Logger) -> Result<()> {
    let target = root.join("app0");
    fs::create_dir_all(&target)?;
    if archive.is_none() && source_root.is_dir() {
        let source = source_root.canonicalize().unwrap_or_else(|_| source_root.to_path_buf());
        let target_path = target.canonicalize().unwrap_or_else(|_| target.clone());
        if source == target_path {
            logger.log("app0 source is already the runtime app0; skipping resource copy");
        } else if target_path.starts_with(&source) {
            bail!(
                "AnyKyty is installed inside the game folder ({}). Move AnyKyty to a separate folder, or use a .pkg/.zar input.",
                source.display()
            );
        } else {
            copy_tree_filtered(source_root, &target)?;
            logger.log(format!("staged app0 resources={}", source_root.display()));
        }
    }

    let generated = work.join("app0");
    if generated.is_dir() {
        copy_tree(&generated, &target)?;
    }
    if let Some(archive) = archive {
        // The archive is opened in place through ANYPS5_APP0_ZAR.  Only the
        // small metadata the runtime reads from disk is extracted here, and
        // it always replaces metadata from a previous title.
        let sce_sys = target.join("sce_sys");
        if sce_sys.is_dir() {
            fs::remove_dir_all(&sce_sys)?;
        }
        let mut zar = ZArchive::open(archive)?;
        if zar.has("sce_sys") {
            // The runtime opens sce_sys files directly through stdio.  They
            // must therefore exist on disk; the archive-only path cannot
            // service those reads.  This includes trophy00.ucp (~10 MiB) and
            // imagedigs.dat, so the old 1 MiB per-file limit skipped files the
            // title actually opens.
            zar.extract_tree("sce_sys", &sce_sys, None)?;
            logger.log("extracted sce_sys metadata from app0.zar");
        }
    }
    Ok(())
}

pub fn launch(profile: &LaunchProfile) -> Result<LaunchOutcome> {
    let root = &profile.root;
    let executable = root.join("app.exe");
    if !executable.is_file() {
        bail!("app.exe was not found in {}", root.display());
    }
    let mut command = Command::new(&executable);
    command.current_dir(root);
    let path = std::env::var_os("PATH").unwrap_or_default();
    let mut paths = vec![root.join("libs")];
    paths.extend(std::env::split_paths(&path));
    command.env("PATH", std::env::join_paths(paths)?);
    if let Some(pkg) = profile.pkg.as_deref() {
        command.env("ANYPS5_PKG", pkg);
        if let Some(pkgstream) = profile.pkgstream.as_deref() {
            command.env("ANYPS5_PKGSTREAM", pkgstream);
        }
        command.env_remove("ANYPS5_APP0_ZAR");
        command.env("ANYPS5_APP0_ZAR_NONE", "1");
    } else {
        command.env_remove("ANYPS5_PKG");
        command.env_remove("ANYPS5_PKGSTREAM");
        if let Some(archive) = profile.archive.as_deref() {
            command.env("ANYPS5_APP0_ZAR", archive);
            command.env_remove("ANYPS5_APP0_ZAR_NONE");
        } else {
            command.env_remove("ANYPS5_APP0_ZAR");
            command.env("ANYPS5_APP0_ZAR_NONE", "1");
        }
    }
    command.env("ANYPS5_LOG_FILE", root.join("run.log"));
    command.env("ANYPS5_FULLSCREEN", "windowed");
    command.env("KYTY_ASYNC_PIPELINES", "0");
    command.env("KYTY_GUARD_PIXEL_LOOPS", "16384");
    command.env("KYTY_GUEST_MIRROR", "0");
    command.env("KYTY_GUEST_MIRROR_MAX_MIB", "1024");
    command.env("KYTY_MEMORY_BUDGET_MB", "4608");
    command.env("KYTY_NATIVE_RT", "0");
    command.env("KYTY_PIPELINE_LIBRARIES", "0");
    command.env("KYTY_SHADER_CACHE", "0");
    command.env("KYTY_SHADER_VALIDATION", "1");
    command.env("KYTY_PRINTF_DIRECTION", "Console");
    let console = File::create(root.join("console.log"))?;
    command.stdout(console.try_clone()?);
    command.stderr(console);
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        const CREATE_NO_WINDOW: u32 = 0x0800_0000;
        command.creation_flags(CREATE_NO_WINDOW);
    }
    let status = command.status()?;
    let code = status.code().unwrap_or(1);
    let error = if code != 0 {
        let cpu = crate::cpu::CpuInfo::detect();
        match crate::report::write(root, code, profile.to_intel, &cpu) {
            Ok(summary) => Some(summary),
            Err(write_error) => Some(crate::report::ErrorSummary {
                path: root.join("error.log"),
                message: format!(
                    "The game exited with code {code} (0x{:08X}).\n\n\
                     Could not write error.log: {write_error}\n\n\
                     Please send run.log, console.log and prepare.log from:\n{}",
                    code as u32,
                    root.display()
                ),
            }),
        }
    } else {
        None
    };
    Ok(LaunchOutcome { code, error })
}

fn copy_tree(source: &Path, destination: &Path) -> Result<()> {
    copy_tree_filtered(source, destination)
}

fn copy_tree_filtered(source: &Path, destination: &Path) -> Result<()> {
    fs::create_dir_all(destination)?;
    let mut stack = vec![(source.to_path_buf(), destination.to_path_buf())];
    while let Some((from, to)) = stack.pop() {
        for entry in fs::read_dir(&from)? {
            let entry = entry?;
            let path = entry.path();
            let name = entry.file_name();
            let name_text = name.to_string_lossy();
            if name_text == "app0.zar"
                || matches!(name_text.as_ref(), "app0" | "work" | "libs" | "python" | "tools" | "windows" | "launcher" | "docs" | "_PipelineCache" | "_FrameProfile" | "__pycache__")
                || matches!(name_text.as_ref(), "AnyKyty.exe" | "AnyKytyCheck.exe" | "relinker.exe" | "README-WINDOWS.md" | "LICENSE" | "THIRD_PARTY_NOTICES.md" | "build-info.json" | "prepare.log" | "run.log" | "console.log" | "zar-diag.log")
                || name_text.ends_with(".log") || name_text.ends_with(".cmd") || name_text.ends_with(".dll")
            {
                continue;
            }
            let target = to.join(&name);
            if path.is_dir() {
                fs::create_dir_all(&target)?;
                stack.push((path, target));
            } else if path.is_file() {
                if let Some(parent) = target.parent() {
                    fs::create_dir_all(parent)?;
                }
                fs::copy(&path, &target)?;
            }
        }
    }
    Ok(())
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
