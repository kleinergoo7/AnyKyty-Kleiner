// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 AnyKyty contributors

use crate::cpu::CpuInfo;
use std::fs::{self, File};
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

pub struct ErrorSummary {
    pub path: PathBuf,
    pub message: String,
}

/// Write `error.log` next to the other runtime logs and return a short message
/// suitable for the GUI dialog. Keep the dialog readable; the file carries the
/// detail the tester can send.
pub fn write(root: &Path, code: i32, to_intel: bool, cpu: &CpuInfo) -> std::io::Result<ErrorSummary> {
    write_at(
        root,
        code,
        to_intel,
        cpu,
        &root.join("run.log"),
        &root.join("console.log"),
        &root.join("prepare.log"),
        &root.join("build-info.json"),
    )
}

/// Write the same summary with explicit log paths.  The Linux launcher keeps
/// its log under the profile directory instead of the run root.
pub fn write_at(
    root: &Path,
    code: i32,
    to_intel: bool,
    cpu: &CpuInfo,
    run_log: &Path,
    console_log: &Path,
    prepare_log: &Path,
    build_info: &Path,
) -> std::io::Result<ErrorSummary> {
    let path = root.join("error.log");
    let status = code as u32;
    let meaning = exit_meaning(status);

    let mut file = String::new();
    file.push_str("AnyKyty error report\n");
    file.push_str(&format!("time: {}\n", timestamp()));
    file.push_str(&format!("root: {}\n", root.display()));
    file.push_str(&format!(
        "exit: {} (0x{:08X}) {}\n",
        code, status, meaning
    ));
    file.push_str(&format!("to-intel: {}\n", yes_no(to_intel)));
    file.push_str(&format!("cpu: {}\n", cpu.describe()));
    file.push_str(&format!("run.log: {}\n", run_log.display()));
    file.push_str(&format!("console.log: {}\n", console_log.display()));
    file.push_str(&format!("prepare.log: {}\n", prepare_log.display()));
    file.push_str(&format!("build-info.json: {}\n", build_info.display()));
    file.push_str("\n--- build-info.json ---\n");
    file.push_str(&read_text(&build_info, 16 * 1024));
    file.push_str("\n--- run.log (tail) ---\n");
    file.push_str(&tail(&run_log, 128 * 1024, 120));
    file.push_str("\n--- console.log (tail) ---\n");
    file.push_str(&tail(&console_log, 64 * 1024, 80));
    file.push_str("\n--- prepare.log (tail) ---\n");
    file.push_str(&tail(&prepare_log, 128 * 1024, 120));

    if let Some(parent) = path.parent() {
        fs::create_dir_all(parent)?;
    }
    let mut out = File::create(&path)?;
    out.write_all(file.as_bytes())?;

    let last = last_meaningful_line(&run_log)
        .or_else(|| last_meaningful_line(&console_log))
        .unwrap_or_else(|| "(the game stopped before it wrote a log line)".to_string());
    let message = format!(
        "The game stopped with {meaning}.\n\n\
         Exit code: {code} (0x{status:08X})\n\
         Instruction conversion: {conversion}\n\
         CPU: {cpu}\n\n\
         A diagnostic summary was written to:\n{path}\n\n\
         Please send error.log, run.log, console.log and prepare.log.\n\n\
         Last log line:\n{last}",
        conversion = if to_intel { "applied (--to-intel)" } else { "not applied" },
        path = path.display(),
        cpu = cpu.describe(),
        last = truncate(&last, 600),
    );

    Ok(ErrorSummary { path, message })
}

fn yes_no(value: bool) -> &'static str {
    if value { "yes" } else { "no" }
}

fn exit_meaning(status: u32) -> &'static str {
    match status {
        0xC000001D => "an illegal instruction (STATUS_ILLEGAL_INSTRUCTION)",
        0xC0000005 => "an access violation (STATUS_ACCESS_VIOLATION)",
        0xC00000FD => "a stack overflow (STATUS_STACK_OVERFLOW)",
        0xC0000409 => "a fail-fast termination (STATUS_STACK_BUFFER_OVERRUN)",
        0xC0000374 => "heap corruption (STATUS_HEAP_CORRUPTION)",
        0xC0000135 => "a missing DLL (STATUS_DLL_NOT_FOUND)",
        0xC0000139 => "a missing entry point (STATUS_ENTRYPOINT_NOT_FOUND)",
        0xC000007B => "an invalid image format (STATUS_INVALID_IMAGE_FORMAT)",
        0xC0000094 => "an integer divide by zero (STATUS_INTEGER_DIVIDE_BY_ZERO)",
        0xC0000096 => "a privileged instruction (STATUS_PRIVILEGED_INSTRUCTION)",
        0xC0000017 => "out of memory (STATUS_NO_MEMORY)",
        _ => "an error (unknown NTSTATUS)",
    }
}

fn timestamp() -> String {
    match SystemTime::now().duration_since(UNIX_EPOCH) {
        Ok(duration) => format!("unix {}.{:09}", duration.as_secs(), duration.subsec_nanos()),
        Err(_) => "unknown".to_string(),
    }
}

fn read_text(path: &Path, limit: u64) -> String {
    let file = match File::open(path) {
        Ok(file) => file,
        Err(_) => return "(missing)\n".to_string(),
    };
    let mut bytes = Vec::new();
    let _ = file.take(limit).read_to_end(&mut bytes);
    let text = String::from_utf8_lossy(&bytes);
    if text.trim().is_empty() {
        "(empty)\n".to_string()
    } else {
        text.into_owned()
    }
}

fn tail(path: &Path, max_bytes: u64, max_lines: usize) -> String {
    let mut file = match File::open(path) {
        Ok(file) => file,
        Err(_) => return "(missing)\n".to_string(),
    };
    let length = file.metadata().map(|metadata| metadata.len()).unwrap_or(0);
    let start = length.saturating_sub(max_bytes);
    if file.seek(SeekFrom::Start(start)).is_err() {
        return "(cannot seek)\n".to_string();
    }
    let mut bytes = Vec::new();
    if file.read_to_end(&mut bytes).is_err() {
        return "(cannot read)\n".to_string();
    }
    let text = String::from_utf8_lossy(&bytes);
    let lines: Vec<&str> = text.lines().collect();
    let first = lines.len().saturating_sub(max_lines);
    let selected = lines[first..].join("\n");
    if selected.trim().is_empty() {
        "(empty)\n".to_string()
    } else {
        format!("{selected}\n")
    }
}

fn last_meaningful_line(path: &Path) -> Option<String> {
    let mut file = File::open(path).ok()?;
    let length = file.metadata().ok()?.len();
    let start = length.saturating_sub(64 * 1024);
    file.seek(SeekFrom::Start(start)).ok()?;
    let mut bytes = Vec::new();
    file.read_to_end(&mut bytes).ok()?;
    let text = String::from_utf8_lossy(&bytes);
    text.lines()
        .rev()
        .find(|line| !line.trim().is_empty())
        .map(|line| line.trim().to_string())
}

fn truncate(text: &str, limit: usize) -> String {
    if text.len() <= limit {
        return text.to_string();
    }
    let mut end = limit;
    while end > 0 && !text.is_char_boundary(end) {
        end -= 1;
    }
    format!("{}...", &text[..end])
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::cpu::CpuInfo;

    #[test]
    fn decodes_illegal_instruction() {
        assert_eq!(
            exit_meaning(0xC000001D),
            "an illegal instruction (STATUS_ILLEGAL_INSTRUCTION)"
        );
        assert_eq!(
            exit_meaning(0xC0000005),
            "an access violation (STATUS_ACCESS_VIOLATION)"
        );
    }

    #[test]
    fn writes_the_summary_and_last_log_line() {
        let unique = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let root = std::env::temp_dir().join(format!(
            "anykyty-report-test-{}-{unique}",
            std::process::id()
        ));
        fs::create_dir_all(&root).unwrap();
        fs::write(root.join("run.log"), "first\nFATAL: unhandled exception 0xc000001d\n")
            .unwrap();
        fs::write(root.join("console.log"), "console line\n").unwrap();
        fs::write(root.join("prepare.log"), "to-intel=yes\n").unwrap();
        fs::write(root.join("build-info.json"), "{\"version\":\"0.2.3\"}\n").unwrap();

        let cpu = CpuInfo {
            vendor: "GenuineIntel".to_string(),
            avx2: true,
            sse4a: false,
            clwb: false,
        };
        let summary = write(&root, -1073741795, true, &cpu).unwrap();
        let text = fs::read_to_string(&summary.path).unwrap();

        assert!(text.contains("0xC000001D"));
        assert!(text.contains("illegal instruction"));
        assert!(text.contains("vendor=GenuineIntel"));
        assert!(summary.message.contains("error.log"));
        assert!(summary.message.contains("FATAL: unhandled exception 0xc000001d"));

        fs::remove_dir_all(root).unwrap();
    }
}
