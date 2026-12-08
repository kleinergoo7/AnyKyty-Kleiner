// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 AnyKyty contributors

/// Host platform facts used by the launchers.  Keep the platform-specific
/// names and relinker arguments here instead of spelling them out in every
/// prepare/launch path.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum Platform {
    Windows,
    Linux,
    MacOs,
}

impl Platform {
    pub fn current() -> Self {
        if cfg!(target_os = "windows") {
            Self::Windows
        } else if cfg!(target_os = "macos") {
            Self::MacOs
        } else {
            Self::Linux
        }
    }

    pub fn name(self) -> &'static str {
        match self {
            Self::Windows => "windows",
            Self::Linux => "linux",
            Self::MacOs => "macos",
        }
    }

    pub fn relinker_name(self) -> &'static str {
        match self {
            Self::Windows => "relinker.exe",
            Self::Linux | Self::MacOs => "relinker",
        }
    }

    pub fn relinker_target_args(self) -> &'static [&'static str] {
        match self {
            Self::Windows => &["--windows"],
            Self::Linux | Self::MacOs => &[],
        }
    }

    pub fn executable_suffix(self) -> &'static str {
        match self {
            Self::Windows => "exe",
            Self::Linux | Self::MacOs => "elf",
        }
    }

    pub fn default_executable_name(self) -> String {
        format!("app.{}", self.executable_suffix())
    }

    pub fn pkgstream_name(self) -> &'static str {
        match self {
            Self::Windows => "libpkgstream.dll",
            Self::Linux | Self::MacOs => "libpkgstream.so",
        }
    }

    pub fn libraries_dir(self) -> &'static str {
        "libs"
    }

    pub fn launcher_suffix(self) -> &'static str {
        match self {
            Self::Windows => "exe",
            Self::Linux | Self::MacOs => "",
        }
    }
}

#[cfg(test)]
mod tests {
    use super::Platform;

    #[test]
    fn windows_descriptor_matches_the_current_windows_launcher() {
        let platform = Platform::Windows;
        assert_eq!(platform.relinker_name(), "relinker.exe");
        assert_eq!(platform.relinker_target_args(), &["--windows"]);
        assert_eq!(platform.default_executable_name(), "app.exe");
        assert_eq!(platform.pkgstream_name(), "libpkgstream.dll");
        assert_eq!(platform.libraries_dir(), "libs");
    }

    #[test]
    fn linux_descriptor_matches_the_native_linux_launcher() {
        let platform = Platform::Linux;
        assert_eq!(platform.relinker_name(), "relinker");
        assert!(platform.relinker_target_args().is_empty());
        assert_eq!(platform.default_executable_name(), "app.elf");
        assert_eq!(platform.pkgstream_name(), "libpkgstream.so");
        assert_eq!(platform.libraries_dir(), "libs");
    }
}
