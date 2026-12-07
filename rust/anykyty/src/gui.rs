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
    use rfd::{FileDialog, MessageButtons, MessageDialog, MessageDialogResult};
    let choice = MessageDialog::new()
        .set_title("AnyKyty")
        .set_description(
            "Select the game input.\n\n\
             Yes: game package (.pkg or .zar)\n\
             No: extracted game folder\n\
             Cancel: quit",
        )
        .set_buttons(MessageButtons::YesNoCancel)
        .show();
    match choice {
        MessageDialogResult::Yes => {
            let Some(path) = FileDialog::new()
                .set_title("Select the game package or app0.zar")
                .add_filter("Game package", &["pkg", "zar"])
                .add_filter("All files", &["*"])
                .pick_file()
            else {
                return Ok(());
            };
            run_path(path)
        }
        MessageDialogResult::No => {
            let Some(folder) = FileDialog::new()
                .set_title("Select the extracted game folder")
                .pick_folder()
            else {
                return Ok(());
            };
            run_path(folder)
        }
        _ => Ok(()),
    }
}

#[cfg(windows)]
pub fn run_path(path: PathBuf) -> Result<()> {
    let extension = path
        .extension()
        .and_then(|value| value.to_str())
        .unwrap_or("")
        .to_ascii_lowercase();
    if path.is_dir() {
        crate::prepare::run(None, Some(path), None, false)?;
    } else if extension == "pkg" {
        crate::prepare::run(Some(path), None, None, false)?;
    } else if extension == "zar" {
        let folder = path.parent().map(|parent| parent.to_path_buf());
        crate::prepare::run(None, folder, Some(path), false)?;
    } else {
        let folder = path.parent().map(|parent| parent.to_path_buf());
        crate::prepare::run(None, folder, None, false)?;
    }
    launch_game()
}

#[cfg(windows)]
fn launch_game() -> Result<()> {
    let root = crate::prepare::root_dir()?;
    let script = root.join("run-gta6.cmd");
    if !script.is_file() {
        anyhow::bail!("run-gta6.cmd was not created in {}", root.display());
    }
    let status = std::process::Command::new("cmd")
        .arg("/c")
        .arg(&script)
        .current_dir(&root)
        .status()?;
    if !status.success() {
        anyhow::bail!("the game exited with code {:?}", status.code());
    }
    Ok(())
}

#[cfg(windows)]
fn show_error(message: &str) {
    use rfd::{MessageButtons, MessageDialog, MessageLevel};
    let _ = MessageDialog::new()
        .set_title("AnyKyty")
        .set_description(message)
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
    let folder = path.parent().map(|parent| parent.to_path_buf());
    let output = path.with_file_name("zar-diag.log");
    if let Err(error) = crate::diag::run(Some(path), folder, Some(output.clone()), 2000) {
        let _ = MessageDialog::new()
            .set_title("AnyKyty")
            .set_description(format!("{error:#}"))
            .set_level(MessageLevel::Error)
            .set_buttons(MessageButtons::Ok)
            .show();
        return Err(error);
    }
    let _ = MessageDialog::new()
        .set_title("AnyKyty")
        .set_description(format!("Wrote {}", output.display()))
        .set_level(MessageLevel::Info)
        .set_buttons(MessageButtons::Ok)
        .show();
    Ok(())
}

#[cfg(not(windows))]
pub fn diag() -> Result<()> {
    anyhow::bail!("the graphical archive check is available in the Windows build only")
}
