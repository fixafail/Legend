//! AMD discrete GPU generation classification by PCI Device ID.
//!
//! Adapted from `iceboerg00/larp-amd` (`crates/larp-gpu/src/amdgen.rs`, GPL-3.0-or-later)
//! so RDNA 2 (RX 6000) workarounds follow the card's actual silicon generation instead
//! of misclassifying older drivers on RX 7000 / RX 9000 cards.

/// Discrete AMD RDNA architecture generation identified by PCI Device ID.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum AmdGen {
    /// RX 5000 (Navi 10, 12, 14).
    Rdna1,
    /// RX 6000 (Navi 21, 22, 23, 24).
    Rdna2,
    /// RX 7000 (Navi 31, 32, 33).
    Rdna3,
    /// RX 9000 (Navi 48, 44).
    Rdna4,
}

impl AmdGen {
    /// Short human-readable generation name for startup logs.
    pub(crate) fn name(self) -> &'static str {
        match self {
            AmdGen::Rdna1 => "RDNA 1 (RX 5000)",
            AmdGen::Rdna2 => "RDNA 2 (RX 6000)",
            AmdGen::Rdna3 => "RDNA 3 (RX 7000)",
            AmdGen::Rdna4 => "RDNA 4 (RX 9000)",
        }
    }
}

/// Classifies a discrete AMD GPU by PCI Device ID, returning `None` for integrated
/// or unrecognized IDs (which fall back to the `OPTIONS22` byte-offset-views rule).
pub(crate) fn generation(device_id: u32) -> Option<AmdGen> {
    match device_id {
        // Navi 10 (0x731f: RX 5700 XT), Navi 14 (0x7340s: RX 5500), Navi 12 (0x7360).
        0x7310..=0x737f => Some(AmdGen::Rdna1),
        // Navi 21 (0x73bf: RX 6800/6800 XT/6900 XT; 0x73a5: RX 6950 XT),
        // Navi 22 (0x73df: RX 6700 XT/6750 XT),
        // Navi 23 (0x73ff, 0x73ef: RX 6600/6600 XT/6650 XT),
        // Navi 24 (0x743f: RX 6400/6500 XT).
        0x73a0..=0x73ff | 0x7420..=0x743f => Some(AmdGen::Rdna2),
        // Navi 31 (0x744c: RX 7900 XTX/XT/GRE), Navi 32 (0x747e: RX 7700/7800 XT),
        // Navi 33 (0x7480: RX 7600/7600 XT).
        0x7440..=0x749f => Some(AmdGen::Rdna3),
        // Navi 48 (0x7550: RX 9070/9070 XT), Navi 44 (0x7590: RX 9060 XT).
        0x7500..=0x75ff => Some(AmdGen::Rdna4),
        _ => None,
    }
}

/// Whether RDNA 2-scoped AMD workarounds (such as `LARP_HEAP_NONUNIFORM` for
/// `0x3e28ebd6128bd351`) apply: determined by silicon generation when known,
/// falling back to `!byte_offset_views` for RDNA 1 or unknown/integrated IDs.
pub(crate) fn rdna2_workarounds(generation: Option<AmdGen>, byte_offset_views: bool) -> bool {
    match generation {
        Some(AmdGen::Rdna2) => true,
        Some(AmdGen::Rdna3 | AmdGen::Rdna4) => false,
        Some(AmdGen::Rdna1) | None => !byte_offset_views,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn generation_by_device_id() {
        assert_eq!(generation(0x7550), Some(AmdGen::Rdna4)); // RX 9070 XT
        assert_eq!(generation(0x7590), Some(AmdGen::Rdna4)); // RX 9060 XT
        assert_eq!(generation(0x744c), Some(AmdGen::Rdna3)); // RX 7900 XTX
        assert_eq!(generation(0x747e), Some(AmdGen::Rdna3)); // RX 7800 XT
        assert_eq!(generation(0x7480), Some(AmdGen::Rdna3)); // RX 7600
        assert_eq!(generation(0x73bf), Some(AmdGen::Rdna2)); // RX 6800 XT / 6900 XT
        assert_eq!(generation(0x73a5), Some(AmdGen::Rdna2)); // RX 6950 XT
        assert_eq!(generation(0x73df), Some(AmdGen::Rdna2)); // RX 6700 XT / 6750 XT
        assert_eq!(generation(0x73ff), Some(AmdGen::Rdna2)); // RX 6600 / 6600 XT
        assert_eq!(generation(0x73ef), Some(AmdGen::Rdna2)); // RX 6650 XT
        assert_eq!(generation(0x743f), Some(AmdGen::Rdna2)); // RX 6500 XT
        assert_eq!(generation(0x731f), Some(AmdGen::Rdna1)); // RX 5700 XT
        assert_eq!(generation(0x15bf), None); // Radeon 780M
        assert_eq!(generation(0x164e), None); // Ryzen iGPU
        assert_eq!(generation(0x0000), None);
    }

    #[test]
    fn rdna2_workarounds_follow_silicon_then_options22_fallback() {
        assert!(!rdna2_workarounds(Some(AmdGen::Rdna4), false));
        assert!(!rdna2_workarounds(Some(AmdGen::Rdna4), true));
        assert!(!rdna2_workarounds(Some(AmdGen::Rdna3), false));
        assert!(rdna2_workarounds(Some(AmdGen::Rdna2), false));
        assert!(rdna2_workarounds(Some(AmdGen::Rdna2), true));
        assert!(rdna2_workarounds(None, false));
        assert!(!rdna2_workarounds(None, true));
        assert!(rdna2_workarounds(Some(AmdGen::Rdna1), false));
    }
}
