// SPDX-License-Identifier: GPL-3.0-or-later
// Non-destructive earlyoom-style dual-threshold hysteresis monitor (inspired by rfjakob/earlyoom, MIT).
// NEVER kills Kindle host services or SINGLE_APP; emits pressure level for telemetry & safe cache trim.

use std::fs;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PressureLevel {
    Normal = 0,
    Low = 1,
    Critical = 2,
}

#[derive(Debug, Clone, Copy)]
pub struct MemSnapshot {
    pub total_kb: u64,
    pub avail_kb: u64,
    pub swap_total_kb: u64,
    pub swap_free_kb: u64,
}

impl MemSnapshot {
    /// Parse /proc/meminfo; falls back to MemFree + Buffers + Cached on Linux 3.0.35 kernels lacking MemAvailable.
    pub fn parse(content: &str) -> Self {
        let mut total = 0u64;
        let mut avail = 0u64;
        let mut has_avail = false;
        let mut free = 0u64;
        let mut buffers = 0u64;
        let mut cached = 0u64;
        let mut swap_total = 0u64;
        let mut swap_free = 0u64;

        for line in content.lines() {
            let mut it = line.split_whitespace();
            let Some(k) = it.next() else { continue };
            let Some(v_str) = it.next() else { continue };
            let Ok(v) = v_str.parse::<u64>() else { continue };
            match k {
                "MemTotal:" => total = v,
                "MemAvailable:" => {
                    avail = v;
                    has_avail = true;
                }
                "MemFree:" => free = v,
                "Buffers:" => buffers = v,
                "Cached:" => cached = v,
                "SwapTotal:" => swap_total = v,
                "SwapFree:" => swap_free = v,
                _ => {}
            }
        }
        if !has_avail {
            avail = free.saturating_add(buffers).saturating_add(cached);
        }
        Self {
            total_kb: total,
            avail_kb: avail,
            swap_total_kb: swap_total,
            swap_free_kb: swap_free,
        }
    }

    pub fn read() -> Option<Self> {
        let c = fs::read_to_string("/proc/meminfo").ok()?;
        Some(Self::parse(&c))
    }
}

pub struct EarlyOomMonitor {
    level: PressureLevel,
}

impl EarlyOomMonitor {
    pub fn new() -> Self {
        Self {
            level: PressureLevel::Normal,
        }
    }

    /// Dual-threshold hysteresis on available RAM & free swap percentages.
    pub fn evaluate(&mut self, snap: MemSnapshot) -> PressureLevel {
        if snap.total_kb == 0 {
            return self.level;
        }
        let mem_pct = snap.avail_kb.saturating_mul(100) / snap.total_kb;
        let swap_pct = if snap.swap_total_kb > 0 {
            snap.swap_free_kb.saturating_mul(100) / snap.swap_total_kb
        } else {
            100
        };

        self.level = match self.level {
            PressureLevel::Normal => {
                if mem_pct <= 8 && swap_pct <= 15 {
                    PressureLevel::Critical
                } else if mem_pct <= 15 || swap_pct <= 20 {
                    PressureLevel::Low
                } else {
                    PressureLevel::Normal
                }
            }
            PressureLevel::Low => {
                if mem_pct <= 8 && swap_pct <= 15 {
                    PressureLevel::Critical
                } else if mem_pct >= 20 && swap_pct >= 25 {
                    PressureLevel::Normal
                } else {
                    PressureLevel::Low
                }
            }
            PressureLevel::Critical => {
                if mem_pct >= 12 || swap_pct >= 20 {
                    PressureLevel::Low
                } else {
                    PressureLevel::Critical
                }
            }
        };
        self.level
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_linux_3035_meminfo_fallback() {
        let old = "MemTotal:       512000 kB\nMemFree:         20000 kB\nBuffers:         10000 kB\nCached:          50000 kB\nSwapTotal:      262144 kB\nSwapFree:        30000 kB\n";
        let s = MemSnapshot::parse(old);
        assert_eq!(s.avail_kb, 80000);
        assert_eq!(s.swap_free_kb, 30000);
    }

    #[test]
    fn test_hysteresis_transitions() {
        let mut m = EarlyOomMonitor::new();
        assert_eq!(
            m.evaluate(MemSnapshot { total_kb: 500_000, avail_kb: 150_000, swap_total_kb: 200_000, swap_free_kb: 100_000 }),
            PressureLevel::Normal
        );
        assert_eq!(
            m.evaluate(MemSnapshot { total_kb: 500_000, avail_kb: 35_000, swap_total_kb: 200_000, swap_free_kb: 20_000 }),
            PressureLevel::Critical
        );
        // Slightly above critical exit -> drops to Low (hysteresis)
        assert_eq!(
            m.evaluate(MemSnapshot { total_kb: 500_000, avail_kb: 65_000, swap_total_kb: 200_000, swap_free_kb: 45_000 }),
            PressureLevel::Low
        );
        // Well recovered -> back to Normal
        assert_eq!(
            m.evaluate(MemSnapshot { total_kb: 500_000, avail_kb: 120_000, swap_total_kb: 200_000, swap_free_kb: 80_000 }),
            PressureLevel::Normal
        );
    }
}
