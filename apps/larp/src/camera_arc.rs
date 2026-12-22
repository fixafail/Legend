//! Previous-frame orientation only. The title decides whether to limit the
//! turn using abs(dot(q0, q1)), but interpolates with the signed dot. Crossing
//! a matrix-to-quaternion sign boundary then traverses the long arc.
//! Keep the comparison, its branch, the rate and both angle formulas intact.

use anyhow::{Result, ensure};
use larp_game::hooks::CameraArc;

// Entry at the destination of JA, not the camera input or the branch itself.
// The two horizontal adds have broadcast the signed dot in xmm7. xmm13 still
// holds the broadcast magnitude mask. xmm2 is dead, overwritten by ORIGINAL.
// Negating q and its dot together preserves the endpoint rotation. An ordered
// comparison leaves the ambiguous half turn (including -0) alone.
const PREFIX: &[u8] = &[
    0xc5, 0xe8, 0x57, 0xd2, // vxorps xmm2, xmm2, xmm2
    0xc5, 0xc0, 0xc2, 0xd2, 0x11, // vcmplt_oqps xmm2, xmm7, xmm2
    0xc5, 0x90, 0x55, 0xd2, // vandnps xmm2, xmm13, xmm2
    0xc5, 0xd8, 0x57, 0xe2, // vxorps xmm4, xmm4, xmm2
    0xc5, 0xc0, 0x57, 0xfa, // vxorps xmm7, xmm7, xmm2
];
const ORIGINAL: &[u8] = &[
    0xc5, 0xf8, 0x28, 0xd7, // vmovaps xmm2, xmm7
    0xc4, 0xe2, 0x41, 0xac, 0xd3, // vfnmadd213ps xmm2, xmm7, xmm3
];

fn verify(site: CameraArc, branch: [u8; 6], mask: u32) -> Result<()> {
    let displacement = i32::from_le_bytes([branch[2], branch[3], branch[4], branch[5]]);
    ensure!(
        branch[..2] == [0x0f, 0x87]
            && (site.branch + branch.len()).checked_add_signed(displacement as isize)
                == Some(site.interpolate)
            && mask == 0x7fff_ffff,
        "unexpected previous-frame camera limit or quaternion mask"
    );
    Ok(())
}

/// # Safety
/// The hash must identify this mapped image. Call before any title thread runs.
pub(crate) unsafe fn install(hash: &str, image: &larp_loader::LoadedImage) -> Result<()> {
    let Some(site) = larp_game::hooks::hooks(hash).and_then(|h| h.camera_arc) else {
        return Ok(());
    };
    let base = image.base();
    let size = image.info().size_of_image as usize;
    for (offset, len) in [
        (site.branch, 6),
        (site.mask, 4),
        (site.interpolate, ORIGINAL.len()),
    ] {
        ensure!(
            offset <= size.saturating_sub(len) && size >= len,
            "camera site outside image"
        );
    }
    // SAFETY: mapped code and constant data at checked offsets for this build.
    let branch = unsafe { ((base + site.branch) as *const [u8; 6]).read() };
    let mask = unsafe { ((base + site.mask) as *const u32).read_unaligned() };
    verify(site, branch, mask)?;
    let stub = [PREFIX, ORIGINAL, &[0xc3]].concat();
    // SAFETY: call_stub verifies both complete instructions before writing.
    // No internal target, stack access, relocation or flag change in the stub.
    // Only the endpoint and its dot change sign before the displaced pair.
    unsafe { larp_loader::call_stub(base + site.interpolate, ORIGINAL, &stub) }?;
    tracing::info!("camera: previous-frame shortest arc, original turn limit retained");
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use iced_x86::{Decoder, DecoderOptions, Mnemonic, Register};

    #[test]
    fn only_the_original_limit_can_lead_to_the_interpolation_site() {
        let hash = larp_game::KNOWN_BUILDS[0].blake3;
        let site = larp_game::hooks::hooks(hash).unwrap().camera_arc.unwrap();
        assert_eq!(
            (site.branch, site.interpolate, site.mask),
            (0x8752d4, 0x875600, 0x5fc6f4c)
        );
        let ja = [0x0f, 0x87, 0x26, 3, 0, 0];
        verify(site, ja, 0x7fff_ffff).unwrap();
        for i in 0..ja.len() {
            let mut other = ja;
            other[i] ^= 1;
            assert!(verify(site, other, 0x7fff_ffff).is_err());
        }
        assert!(verify(site, [0x90; 6], 0x7fff_ffff).is_err());
        assert!(verify(site, ja, 0xffff_ffff).is_err());
        assert!(larp_game::hooks::hooks("unknown").is_none());
    }

    #[test]
    fn prefix_uses_only_dead_scratch_and_changes_both_signs_together() {
        use Register::{XMM2, XMM4, XMM7, XMM13};
        let mut d = Decoder::new(64, PREFIX, DecoderOptions::NONE);
        for (op, out, left, right) in [
            (Mnemonic::Vxorps, XMM2, XMM2, XMM2),
            (Mnemonic::Vcmpps, XMM2, XMM7, XMM2),
            (Mnemonic::Vandnps, XMM2, XMM13, XMM2),
            (Mnemonic::Vxorps, XMM4, XMM4, XMM2),
            (Mnemonic::Vxorps, XMM7, XMM7, XMM2),
        ] {
            let inst = d.decode();
            assert_eq!(inst.mnemonic(), op);
            assert_eq!(
                (
                    inst.op0_register(),
                    inst.op1_register(),
                    inst.op2_register()
                ),
                (out, left, right)
            );
            if op == Mnemonic::Vcmpps {
                assert_eq!(inst.immediate8(), 0x11);
            }
        }
        assert!(!d.can_decode());
    }
}
