// Culling dependencies adapted from RicerBoy/DropItLikeItsHot 3cce948
// (GPL-3.0-or-later). See CREDITS.md.
//! Identify dependencies once at shader registration. The pipeline keys,
//! warm list and hardware-specific exclusions stay unchanged.

use super::Shader;
use std::sync::{
    Arc, LazyLock,
    atomic::{AtomicU64, Ordering::Relaxed},
};

static ON: LazyLock<bool> = LazyLock::new(|| {
    std::env::var_os("LARP_CULL_FIRST").is_none() || larp_core::switch::on("LARP_CULL_FIRST")
});
static KNOWN: AtomicU64 = AtomicU64::new(0);
static WAITS: AtomicU64 = AtomicU64::new(0);

fn chain(stage: &str, container: &[u8]) -> bool {
    if !matches!(stage, "compute" | "pixel") {
        return false;
    }
    let Some(name) = super::make::entry_name(container).and_then(|s| s.strip_suffix("_Wrapped"))
    else {
        return false;
    };
    let n = name
        .rsplit_once('_')
        .filter(|(_, end)| end.len() == 8 && end.bytes().all(|b| b.is_ascii_hexdigit()))
        .map_or(name, |(n, _)| n);
    n == "CS_Visibility"
        || [
            "DepthPyramid",
            "DownsampleMinDepth",
            "HiZ",
            "Hiz",
            "BatchCull",
            "CullMeshlets",
            "CulledMeshlet",
            "BatchCSCull",
            "BatchNoCull",
            "CullMaskPass",
        ]
        .iter()
        .any(|s| n.contains(s))
}

pub(super) fn classify(stage: &str, bytes: &[u8]) -> bool {
    if !chain(stage, bytes) {
        return false;
    }
    let known = KNOWN.fetch_add(1, Relaxed) + 1;
    if known.is_power_of_two() {
        tracing::info!(enabled=*ON,known,name=?super::make::entry_name(bytes),"culling: registered dependency");
    }
    true
}

pub(super) fn protect(shaders: &[Arc<Shader>]) -> bool {
    *ON && shaders.iter().any(|s| s.cull)
}

pub(super) fn waited() {
    let waits = WAITS.fetch_add(1, Relaxed) + 1;
    if waits.is_power_of_two() {
        tracing::info!(waits, "culling: waiting for a dependency");
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn cullfirst_identifies_depth_reset_and_visibility_only_in_relevant_stages() {
        for name in [
            "CS_InitDepthPyramid3x3",
            "CS_InitBatchCullDispatchArgs",
            "CS_InitTotalCulledMeshlets",
            "CS_AllocBatchCSCullOutput",
            "CS_Visibility",
            "CS_ClearCulledMeshletOffsets",
            "CS_CullMaskPass",
            "CS_Tree_BatchCull",
        ] {
            let s = format!("group:{name}_01234abc_Wrapped");
            assert!(chain("compute", s.as_bytes()));
            assert!(!chain("vertex", s.as_bytes()));
        }
        assert!(chain("pixel", b"PS_DownsampleMinDepth_Wrapped"));
        assert!(!chain("compute", b"CS_Visibility2_Wrapped"));
        assert!(!chain("pixel", b"PS_Water_12345678_Wrapped"));
        assert!(!chain("compute", b"CS_Visibility"));
    }
}
