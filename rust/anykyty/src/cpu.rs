// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 AnyKyty contributors

use anyhow::Result;

/// Host CPU capabilities that matter to the x86-64-v3 runtime and to the
/// AMD-only instructions a PS5 title can contain.
#[derive(Clone, Debug)]
pub struct CpuInfo {
    pub vendor: String,
    pub avx2: bool,
    pub sse4a: bool,
    pub clwb: bool,
}

impl CpuInfo {
    pub fn detect() -> Self {
        #[cfg(target_arch = "x86_64")]
        {
            // CPUID is available on every x86-64 Windows machine.
            unsafe { detect_x86_64() }
        }
        #[cfg(not(target_arch = "x86_64"))]
        {
            Self {
                vendor: "unknown".to_string(),
                avx2: false,
                sse4a: false,
                clwb: false,
            }
        }
    }

    /// The runtime itself is built with `-march=x86-64-v3`, so a host without
    /// AVX2 cannot run it. Fail before launching instead of crashing with
    /// 0xC000001D.
    pub fn require_avx2(&self) -> Result<()> {
        if self.avx2 {
            return Ok(());
        }
        anyhow::bail!(
            "This AnyKyty build needs an x86-64-v3 CPU with AVX2.\n\nDetected: {}",
            self.describe()
        )
    }

    /// True when the host is missing an instruction PS5 titles can contain.
    /// The relinker's `--to-intel` conversion handles SSE4a and cache flushes.
    pub fn needs_intel_conversion(&self) -> bool {
        !self.sse4a || !self.clwb
    }

    /// Automatic conversion with `ANYKYTY_TO_INTEL=0/1` as an override.
    pub fn to_intel_requested(&self) -> bool {
        match std::env::var("ANYKYTY_TO_INTEL") {
            Ok(value) => match value.trim().to_ascii_lowercase().as_str() {
                "1" | "true" | "yes" | "on" => true,
                "0" | "false" | "no" | "off" => false,
                _ => self.needs_intel_conversion(),
            },
            Err(_) => self.needs_intel_conversion(),
        }
    }

    pub fn describe(&self) -> String {
        format!(
            "vendor={} avx2={} sse4a={} clwb={}",
            if self.vendor.is_empty() { "unknown" } else { &self.vendor },
            yes_no(self.avx2),
            yes_no(self.sse4a),
            yes_no(self.clwb)
        )
    }
}

fn yes_no(value: bool) -> &'static str {
    if value { "yes" } else { "no" }
}

#[cfg(target_arch = "x86_64")]
unsafe fn detect_x86_64() -> CpuInfo {
    use std::arch::x86_64::{__cpuid, __cpuid_count};

    let leaf0 = __cpuid(0);
    let mut vendor = Vec::with_capacity(12);
    vendor.extend_from_slice(&leaf0.ebx.to_le_bytes());
    vendor.extend_from_slice(&leaf0.edx.to_le_bytes());
    vendor.extend_from_slice(&leaf0.ecx.to_le_bytes());
    let vendor = String::from_utf8_lossy(&vendor).trim().to_string();

    let max_basic = leaf0.eax;
    let max_extended = __cpuid(0x8000_0000).eax;

    let sse4a = max_extended >= 0x8000_0001
        && (__cpuid(0x8000_0001).ecx & (1 << 6)) != 0;
    let clwb = max_basic >= 7 && (__cpuid_count(7, 0).ebx & (1 << 24)) != 0;
    let avx2 = std::is_x86_feature_detected!("avx2");

    CpuInfo {
        vendor,
        avx2,
        sse4a,
        clwb,
    }
}

#[cfg(test)]
mod tests {
    use super::CpuInfo;

    fn cpu(vendor: &str, avx2: bool, sse4a: bool, clwb: bool) -> CpuInfo {
        CpuInfo {
            vendor: vendor.to_string(),
            avx2,
            sse4a,
            clwb,
        }
    }

    #[test]
    fn selects_conversion_from_instruction_features() {
        assert!(cpu("GenuineIntel", true, false, true).needs_intel_conversion());
        assert!(cpu("GenuineIntel", true, false, false).needs_intel_conversion());
        assert!(!cpu("AuthenticAMD", true, true, true).needs_intel_conversion());
        assert!(cpu("AuthenticAMD", true, true, false).needs_intel_conversion());
    }

    #[test]
    fn detects_this_host() {
        let info = CpuInfo::detect();
        assert!(!info.vendor.is_empty());
        assert!(info.describe().contains("vendor="));
    }
}
