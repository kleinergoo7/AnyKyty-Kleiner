use anyhow::Result;
use std::path::PathBuf;

#[cfg(windows)]
pub fn run() -> Result<()> {
    let result = run_inner();
    if let Err(error) = &result {
        show_error(&format!("{error:#}"));
    }
    result
}

#[cfg(windows)]
fn run_inner() -> Result<()> {
    use rfd::FileDialog;
    crate::cpu::CpuInfo::detect().require_avx2()?;
    let Some(path) = FileDialog::new()
        .set_title("Select a game package or archive (Cancel to choose a folder)")
        .add_filter("Game package or archive", &["pkg", "zar"])
        .add_filter("All files", &["*"])
        .pick_file()
    else {
        let Some(folder) = FileDialog::new()
            .set_title("Select the extracted game folder")
            .pick_folder()
        else {
            return Ok(());
        };
        return run_path(folder);
    };
    run_path(path)
}

#[cfg(windows)]
fn is_zar(path: &std::path::Path) -> bool {
    use std::io::{Read, Seek, SeekFrom};
    let Ok(mut file) = std::fs::File::open(path) else {
        return false;
    };
    let Ok(size) = file.metadata().map(|metadata| metadata.len()) else {
        return false;
    };
    if size < 144 {
        return false;
    }
    if file.seek(SeekFrom::End(-144)).is_err() {
        return false;
    }
    let mut footer = [0u8; 144];
    if file.read_exact(&mut footer).is_err() {
        return false;
    }
    let magic = u32::from_be_bytes([footer[140], footer[141], footer[142], footer[143]]);
    let version = u32::from_be_bytes([footer[136], footer[137], footer[138], footer[139]]);
    magic == 0x169f_52d6 && version == 0x61bf_3a01
}

#[cfg(windows)]
pub fn run_path_dialog(path: PathBuf) -> Result<()> {
    let result = run_path(path);
    if let Err(error) = &result {
        show_error(&format!("{error:#}"));
    }
    result
}

#[cfg(windows)]
pub fn run_path(path: PathBuf) -> Result<()> {
    let cpu = crate::cpu::CpuInfo::detect();
    cpu.require_avx2()?;
    let to_intel = cpu.to_intel_requested();
    let extension = path
        .extension()
        .and_then(|value| value.to_str())
        .unwrap_or("")
        .to_ascii_lowercase();
    let profile = if path.is_dir() {
        crate::prepare::run(None, Some(path), None, to_intel)?
    } else if extension == "pkg" {
        crate::prepare::run(Some(path), None, None, to_intel)?
    } else if extension == "zar" || is_zar(&path) {
        let folder = path.parent().map(|parent| parent.to_path_buf());
        crate::prepare::run(None, folder, Some(path), to_intel)?
    } else {
        let folder = path.parent().map(|parent| parent.to_path_buf());
        crate::prepare::run(None, folder, None, to_intel)?
    };
    let outcome = crate::prepare::launch(&profile)?;
    if let Some(error) = outcome.error {
        show_launch_error(&error);
        return Ok(());
    }
    if outcome.code != 0 {
        anyhow::bail!("the game exited with code {}", outcome.code);
    }
    Ok(())
}

#[cfg(windows)]
fn show_launch_error(error: &crate::report::ErrorSummary) {
    use rfd::{MessageButtons, MessageDialog, MessageDialogResult, MessageLevel};
    let _ = MessageDialog::new()
        .set_title("AnyKyty")
        .set_description(error.message.as_str())
        .set_level(MessageLevel::Error)
        .set_buttons(MessageButtons::Ok)
        .show();
    let answer = MessageDialog::new()
        .set_title("AnyKyty")
        .set_description(format!(
            "Open the folder containing the logs?\n\n{}",
            error
                .path
                .parent()
                .map(|path| path.display().to_string())
                .unwrap_or_else(|| "(unknown)".to_string())
        ))
        .set_level(MessageLevel::Info)
        .set_buttons(MessageButtons::YesNo)
        .show();
    if answer == MessageDialogResult::Yes {
        if let Some(folder) = error.path.parent() {
            let _ = std::process::Command::new("explorer.exe").arg(folder).spawn();
        }
    }
}

#[cfg(windows)]
fn show_error(message: &str) {
    use rfd::{MessageButtons, MessageDialog, MessageLevel};
    let mut description = message.to_string();
    if let Ok(root) = crate::prepare::root_dir() {
        description.push_str(&format!("\n\nLogs: {}", root.display()));
    }
    let _ = MessageDialog::new()
        .set_title("AnyKyty")
        .set_description(description)
        .set_level(MessageLevel::Error)
        .set_buttons(MessageButtons::Ok)
        .show();
}

#[cfg(not(windows))]
pub fn run() -> Result<()> {
    anyhow::bail!("the graphical chooser is available in the Windows build only")
}

#[cfg(not(windows))]
pub fn run_path(_path: PathBuf) -> Result<()> {
    anyhow::bail!("the graphical chooser is available in the Windows build only")
}

#[cfg(not(windows))]
pub fn run_path_dialog(_path: PathBuf) -> Result<()> {
    anyhow::bail!("the graphical chooser is available in the Windows build only")
}

#[cfg(windows)]
pub fn diag() -> Result<()> {
    use rfd::{FileDialog, MessageButtons, MessageDialog, MessageLevel};
    let Some(path) = FileDialog::new()
        .set_title("Select app0.zar to inspect")
        .add_filter("ZArchive", &["zar"])
        .add_filter("All files", &["*"])
        .pick_file()
    else {
        return Ok(());
    };
    if !is_zar(&path) {
        let _ = MessageDialog::new()
            .set_title("AnyKyty")
            .set_description("That file is not a ZArchive.")
            .set_level(MessageLevel::Error)
            .set_buttons(MessageButtons::Ok)
            .show();
        return Ok(());
    }
    let folder = path.parent().map(|parent| parent.to_path_buf());
    let output = path.with_file_name("zar-diag.log");
    match crate::diag::run(Some(path), folder, Some(output.clone()), 2000) {
        Ok(true) => {
            let _ = MessageDialog::new()
                .set_title("AnyKyty")
                .set_description(format!("Wrote {}", output.display()))
                .set_level(MessageLevel::Info)
                .set_buttons(MessageButtons::Ok)
                .show();
            Ok(())
        }
        Ok(false) => {
            let _ = MessageDialog::new()
                .set_title("AnyKyty")
                .set_description(format!("The archive is not usable. See {}", output.display()))
                .set_level(MessageLevel::Error)
                .set_buttons(MessageButtons::Ok)
                .show();
            Ok(())
        }
        Err(error) => {
            let _ = MessageDialog::new()
                .set_title("AnyKyty")
                .set_description(format!("{error:#}"))
                .set_level(MessageLevel::Error)
                .set_buttons(MessageButtons::Ok)
                .show();
            Err(error)
        }
    }
}

#[cfg(not(windows))]
pub fn diag() -> Result<()> {
    anyhow::bail!("the graphical archive check is available in the Windows build only")
}
