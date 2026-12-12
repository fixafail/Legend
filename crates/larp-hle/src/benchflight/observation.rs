//! Opt-in observations at entry to the title's camera commit. The native
//! focus at that point belongs to the previous commit.
use super::{LOCAL_PLAYER, Vec3, ptr_ok, unpack_world_pos};
use windows_sys::Win32::System::{
    Diagnostics::Debug::ReadProcessMemory, Threading::GetCurrentProcess,
};

const ENTITY_POSITION: usize = 0x70;
const FOCUS_MODE: usize = 0x0ab5_6f20;
const FOCUS_POSITION: usize = 0x0ab5_6f30;

// A player can disappear between the two reads. Copy from our own mapped
// image through the OS so a stale address yields a missing observation.
fn copy<const N: usize>(address: usize) -> Option<[u8; N]> {
    let mut buffer = [0; N];
    let mut read = 0;
    // SAFETY: local buffer of exactly N bytes, valid length pointer. No
    // references to guest objects are constructed or retained.
    let ok = unsafe {
        ReadProcessMemory(
            GetCurrentProcess(),
            address as _,
            buffer.as_mut_ptr().cast(),
            N,
            &mut read,
        )
    };
    (ok != 0 && read == N).then_some(buffer)
}

fn vector(bytes: [u8; 16]) -> [f32; 4] {
    std::array::from_fn(|i| f32::from_le_bytes(bytes[i * 4..i * 4 + 4].try_into().unwrap()))
}

pub(super) fn player(base: usize) -> Option<Vec3> {
    let slot = base.checked_add(LOCAL_PLAYER)?;
    let address = usize::from_le_bytes(copy(slot)?);
    if !ptr_ok(address) {
        return None;
    }
    let position = unpack_world_pos(vector(copy(address.checked_add(ENTITY_POSITION)?)?));
    (position.is_finite() && usize::from_le_bytes(copy(slot)?) == address).then_some(position)
}

// Read the dominant director itself. A cinematic director may also blend
// with gameplay, so this is not a classification of every rendered layer.
pub(super) fn director(base: usize) -> &'static str {
    let read = |slot: usize| {
        copy(base.checked_add(slot)?)
            .map(usize::from_le_bytes)
            .filter(|p| ptr_ok(*p))
    };
    classify_director(read)
}

fn classify_director(read: impl Fn(usize) -> Option<usize>) -> &'static str {
    use crate::vehicle::{
        CAM_CINEMATIC_ALT_DIRECTOR, CAM_CINEMATIC_DIRECTOR, CAM_DOMINANT_DIRECTOR,
        CAM_GAMEPLAY_DIRECTOR,
    };
    let Some(active) = read(CAM_DOMINANT_DIRECTOR) else {
        return "unknown";
    };
    for (slot, name) in [
        (CAM_GAMEPLAY_DIRECTOR, "gameplay"),
        (CAM_CINEMATIC_DIRECTOR, "cinematic"),
        (CAM_CINEMATIC_ALT_DIRECTOR, "cinematic_alt"),
    ] {
        if read(slot) == Some(active) {
            return name;
        }
    }
    "other"
}

pub(super) fn log(base: usize, t: f64, native: Vec3, rendered: Vec3) {
    // FUN_144f8c5c0 reads the explicit world point only in position mode.
    // In particular, never report its stale value for an entity focus.
    let mode = copy(base + FOCUS_MODE).map(u32::from_le_bytes);
    let focus = if mode == Some(2) {
        copy(base + FOCUS_POSITION).and_then(|b| {
            let [x, y, z, _] = vector(b);
            let pos = Vec3::new(x, y, z);
            pos.is_finite().then_some(pos)
        })
    } else {
        None
    };
    let player = player(base);
    let director = director(base);
    tracing::info!(
        "[bench-flight] POSE t={t:.3} native={native:?} rendered={rendered:?} player={player:?} previous_focus_mode={mode:?} previous_point={focus:?} director={director}"
    );
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::benchflight::pack_world_pos;

    #[test]
    fn only_a_known_active_gameplay_director_qualifies() {
        use crate::vehicle::{
            CAM_CINEMATIC_ALT_DIRECTOR, CAM_CINEMATIC_DIRECTOR, CAM_DOMINANT_DIRECTOR,
            CAM_GAMEPLAY_DIRECTOR,
        };
        for (active, expected) in [
            (None, "unknown"),
            (Some(CAM_GAMEPLAY_DIRECTOR), "gameplay"),
            (Some(CAM_CINEMATIC_DIRECTOR), "cinematic"),
            (Some(CAM_CINEMATIC_ALT_DIRECTOR), "cinematic_alt"),
            (Some(1), "other"),
        ] {
            assert_eq!(
                classify_director(|slot| if slot == CAM_DOMINANT_DIRECTOR {
                    active
                } else {
                    Some(slot)
                }),
                expected
            );
        }
    }

    #[test]
    fn read_sector_position_only_through_a_live_slot() {
        let mut entity = [0u32; 32];
        let pos = Vec3::new(-1739.3, -4256.4, 2.5);
        for (word, component) in entity[ENTITY_POSITION / 4..]
            .iter_mut()
            .zip(pack_world_pos(pos))
        {
            *word = component.to_bits();
        }
        let slot = entity.as_ptr() as usize;
        assert_eq!(
            player(std::ptr::addr_of!(slot) as usize - LOCAL_PLAYER),
            Some(pos)
        );
        let empty = 0usize;
        assert_eq!(
            player(std::ptr::addr_of!(empty) as usize - LOCAL_PLAYER),
            None
        );
        assert!(player(usize::MAX).is_none());
    }
}
