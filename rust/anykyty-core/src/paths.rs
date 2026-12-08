// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 AnyKyty contributors

/// True when `relative` is a non-empty relative path made only of ordinary
/// components.  Archive and package entries are written below a caller-owned
/// directory, so separators, parent components and drive prefixes are rejected
/// on every host, not only on Windows.
pub fn is_safe_relative(relative: &str) -> bool {
    !relative.is_empty()
        && relative.split(['/', '\\']).all(|part| {
            !part.is_empty() && part != "." && part != ".." && !part.contains(':')
        })
}

#[cfg(test)]
mod tests {
    use super::is_safe_relative;

    #[test]
    fn accepts_ordinary_relative_paths() {
        assert!(is_safe_relative("sce_sys/param.json"));
        assert!(is_safe_relative("データ/メモ.txt"));
        assert!(is_safe_relative("libc.prx"));
    }

    #[test]
    fn rejects_traversal_and_platform_prefixes() {
        assert!(!is_safe_relative(""));
        assert!(!is_safe_relative("../escape"));
        assert!(!is_safe_relative("a/../../escape"));
        assert!(!is_safe_relative("a\\..\\escape"));
        assert!(!is_safe_relative("C:/Windows/System32"));
        assert!(!is_safe_relative("C:relative"));
        assert!(!is_safe_relative("/absolute"));
        assert!(!is_safe_relative("a//b"));
    }
}
