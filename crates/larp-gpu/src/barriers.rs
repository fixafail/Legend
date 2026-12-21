// Streaming and allocation work adapted from fixafail/Razor a64bf95 + a63a53d (GPL-3.0-or-later).
// Adapted from fixafail/Razor 882a65e and 4684b4b, skuza-oss/vodka (GPL-3.0-or-later). See CREDITS.md.
// Enhanced barriers adapted from fixafail/Razor e409b7c, skuza-oss/vodka and OceanDrive (GPL-3.0-or-later).
//! The title's barrier groups and the layer's own waits on host lists.
//!
//! The title records its orderings as barrier groups only (`BarrierX`,
//! `crate::list` `barrier_groups`): PC `D3D12_BARRIER_GROUP`s of buffer and
//! texture barriers, the values PC sync, access and layout constants.
//! Each call goes to the host as one `Barrier` call: its buffer
//! entries as global barriers, one per entry with its four values
//! unchanged (those that order nothing on the host, SyncBefore or
//! SyncAfter NONE, are dropped), and its texture entries as texture
//! barriers on the host textures ([`Read::texture`]). A buffer barrier's
//! resource has no host counterpart: a title buffer's bytes are served by
//! whichever host buffer holds their address (its host copy,
//! `crate::shadow`; the graphics heap's one buffer, `crate::heapfeed`; a
//! piece's buffer, `crate::pieces`), so no one host
//! resource stands for it. The layer's own waits become global barriers
//! that name what follows them ([`Wait`]).
//!
//! # Textures
//!
//! A title texture's host texture is in the layout the title's records
//! state, subresource by subresource, at every point of the order in which
//! the lists are submitted. The title makes that true by itself: it creates
//! the texture with its initial layout (the host texture is made in it,
//! `crate::resource` `hosted`, at its first use or at the first barrier
//! that names it, so that none is recorded without it), records a barrier
//! wherever a use needs another layout, and states a list's first use of a
//! texture in a list of its own that it submits ahead.
//! The layer changes no title texture's
//! layout for a use that mirrors a title command (a draw's targets, a
//! table's views, a copy, a clear, a resolve): the title recorded the
//! layout each needs. A host texture named by enhanced barriers is named by
//! no legacy `ResourceBarrier` (the specification allows the two on one
//! texture only through the common state): a legacy transition of the
//! title's is recorded as the texture barrier it stands for
//! ([`title_transition`]), its other legacy barriers of a texture name no
//! resource (`crate::list` `host_barrier`). The layer's own textures (a
//! depth texture's twins, an object at a loaded handle,
//! `crate::resource::HostTexture::rest`) keep legacy states, and an entry
//! of the title's that names one is not passed.
//!
//! An entry is translated by itself, so the layout before one entry is the
//! layout after the entry before it without the layer keeping any
//! ([`side`]):
//! - SHADER_RESOURCE becomes GENERIC_READ, and an access SHADER_RESOURCE
//!   in a read layout also has COPY_SOURCE, its sync COPY: a texture the
//!   title's shaders read is one the layer's copies read too (frame
//!   generation's copies of the upscaler's inputs, a cast view's copy),
//!   with no barrier of the layer's. A list cannot bracket such a read: it
//!   does not know the layout a texture has at its start.
//! - Layout 31, the back buffer handed to the display (state 22), becomes
//!   the common layout with any access: the layer reads the frame from it
//!   there (`crate::host` `present`).
//! - UNORDERED_ACCESS on a depth texture becomes the common layout with
//!   any access. The host gives a depth texture no unordered access: the
//!   shaders write its colour twin (`crate::resource::Twin`), and the
//!   common layout holds the reads and writes of the copies between the
//!   two, which stand at these entries: behind one that enters the layout
//!   the depth texture is copied to the twin, ahead of one that leaves it
//!   the twin to the depth texture ([`Read::twins`]). The entry's sync
//!   and access are also passed as a global barrier, which orders the
//!   twin's writes and reads: the texture barrier does not name the twin.
//! - Everything else, the subresource range and the flags, is the title's.
//!
//! What the layer records of its own on a title texture outside these: at
//! a submission, ahead of or behind its lists (uploads, the copy back of
//! written textures, the capture, the present), bracketed from and to the
//! layout each subresource has there ([`bracket`]), which each list's
//! entries are applied to when the list is submitted
//! (`crate::host::HostList::layouts_submitted`).
//!
//! An indirect record is ordered before its fetch by the title's barriers
//! alone, passed through, wherever they stand on the one host queue, and by
//! its waits for memory values, which need no barrier: the write a queue
//! waits for ends its `ExecuteCommandLists` call
//! (`crate::host::Host::send_groups`), the waiter's list is sent after it,
//! and D3D12 finishes and flushes a call's work at its completion
//! (DirectX-Specs `D3D12EnhancedBarriers.md`). The layer orders only what it
//! writes itself, the clamp's scratch ([`Wait::ClampAfter`]).
//!
//! With diagnostics each call and each wait of the layer's own is a line of
//! the frame dump's ops file, and the diagnostics report counts them.

use windows::Win32::Graphics::Direct3D12::{
    D3D12_BARRIER_GROUP, D3D12_BARRIER_GROUP_0, D3D12_BARRIER_TYPE_BUFFER, D3D12_BARRIER_TYPE_GLOBAL,
    D3D12_BARRIER_TYPE_TEXTURE, D3D12_BUFFER_BARRIER, D3D12_GLOBAL_BARRIER, D3D12_TEXTURE_BARRIER,
    ID3D12GraphicsCommandList, ID3D12GraphicsCommandList7, ID3D12Resource,
};
use windows::core::Interface;

use crate::host::HostList;

// D3D12_BARRIER_SYNC bits.
pub(crate) const SYNC_NONE: u32 = 0;
pub(crate) const SYNC_ALL: u32 = 0x1;

// An undefined texture layout requires NO_ACCESS, not NONE. NONE would
// promise no earlier/later use in the entire ExecuteCommandLists scope.
// Title lists and our transfer brackets can reactivate the same subresource
// within that scope (debug ID 1417). Its other users' stages are not known
// at record time. ALL works on DIRECT and COMPUTE, without preserving data.
const UNDEFINED_SYNC: u32 = SYNC_ALL;
const SYNC_DRAW: u32 = 0x2;
const SYNC_INDEX_INPUT: u32 = 0x4;
const SYNC_VERTEX_SHADING: u32 = 0x8;
const SYNC_PIXEL_SHADING: u32 = 0x10;
const SYNC_DEPTH_STENCIL: u32 = 0x20;
const SYNC_RENDER_TARGET: u32 = 0x40;
const SYNC_COMPUTE_SHADING: u32 = 0x80;
pub(crate) const SYNC_COPY: u32 = 0x200;
const SYNC_RESOLVE: u32 = 0x400;
pub(crate) const SYNC_EXECUTE_INDIRECT: u32 = 0x800;
pub(crate) const SYNC_ALL_SHADING: u32 = 0x1000;
const SYNC_CLEAR_UAV: u32 = 0x8000;
const SYNC_SPLIT: u32 = 0x8000_0000;
/// `D3D12_TEXTURE_BARRIER_FLAG_DISCARD`.
const BARRIER_FLAG_DISCARD: u32 = 0x1;
// D3D12_BARRIER_ACCESS bits.
pub(crate) const ACCESS_COMMON: u32 = 0;
const ACCESS_CONSTANT_BUFFER: u32 = 0x2;
const ACCESS_RENDER_TARGET: u32 = 0x8;
pub(crate) const ACCESS_UNORDERED_ACCESS: u32 = 0x10;
const ACCESS_DEPTH_STENCIL_WRITE: u32 = 0x20;
const ACCESS_DEPTH_STENCIL_READ: u32 = 0x40;
pub(crate) const ACCESS_SHADER_RESOURCE: u32 = 0x80;
pub(crate) const ACCESS_INDIRECT_ARGUMENT: u32 = 0x200;
pub(crate) const ACCESS_COPY_DEST: u32 = 0x400;
pub(crate) const ACCESS_COPY_SOURCE: u32 = 0x800;
const ACCESS_RESOLVE_DEST: u32 = 0x1000;
const ACCESS_RESOLVE_SOURCE: u32 = 0x2000;
const ACCESS_SHADING_RATE_SOURCE: u32 = 0x10000;
const ACCESS_NO_ACCESS: u32 = 0x8000_0000;
// D3D12_BARRIER_LAYOUT values; 31 is the console's for a back buffer handed
// to the display.
pub(crate) const LAYOUT_UNDEFINED: u32 = u32::MAX;
pub(crate) const LAYOUT_COMMON: u32 = 0;
pub(crate) const LAYOUT_GENERIC_READ: u32 = 1;
const LAYOUT_RENDER_TARGET: u32 = 2;
pub(crate) const LAYOUT_UNORDERED_ACCESS: u32 = 3;
pub(crate) const LAYOUT_DEPTH_STENCIL_WRITE: u32 = 4;
pub(crate) const LAYOUT_DEPTH_STENCIL_READ: u32 = 5;
pub(crate) const LAYOUT_SHADER_RESOURCE: u32 = 6;
pub(crate) const LAYOUT_COPY_SOURCE: u32 = 7;
pub(crate) const LAYOUT_COPY_DEST: u32 = 8;
const LAYOUT_RESOLVE_SOURCE: u32 = 9;
const LAYOUT_RESOLVE_DEST: u32 = 10;
const LAYOUT_SHADING_RATE_SOURCE: u32 = 11;
const LAYOUT_DIRECT_COMMON: u32 = 18;
pub(crate) const LAYOUT_DIRECT_GENERIC_READ: u32 = 19;
const LAYOUT_DIRECT_UNORDERED_ACCESS: u32 = 20;
pub(crate) const LAYOUT_DIRECT_SHADER_RESOURCE: u32 = 21;
const LAYOUT_DIRECT_COPY_SOURCE: u32 = 22;
const LAYOUT_DIRECT_COPY_DEST: u32 = 23;
const LAYOUT_COMPUTE_COMMON: u32 = 24;
pub(crate) const LAYOUT_COMPUTE_GENERIC_READ: u32 = 25;
const LAYOUT_COMPUTE_UNORDERED_ACCESS: u32 = 26;
pub(crate) const LAYOUT_COMPUTE_SHADER_RESOURCE: u32 = 27;
const LAYOUT_COMPUTE_COPY_SOURCE: u32 = 28;
const LAYOUT_COMPUTE_COPY_DEST: u32 = 29;
const LAYOUT_DISPLAYED: u32 = 31;

/// The sync bits the title's sync mapping gives (`gctx_state_code_to_barrier_sync`
/// 0x144E3A780; the title's global barrier ORs pending ones): ALL,
/// INDEX_INPUT, VERTEX_SHADING, PIXEL_SHADING, DEPTH_STENCIL, RENDER_TARGET,
/// COMPUTE_SHADING, COPY, RESOLVE, EXECUTE_INDIRECT, ALL_SHADING.
const SYNC_IMAGE: u32 = 0x1 | 0x4 | 0x8 | 0x10 | 0x20 | 0x40 | 0x80 | 0x200 | 0x400 | 0x800 | 0x1000;
/// The access bits its access mapping gives (`gctx_state_code_to_barrier_access`
/// 0x144E3A820); NO_ACCESS only alone.
const ACCESS_IMAGE: u32 =
    0x1 | 0x2 | 0x4 | 0x8 | 0x10 | 0x20 | 0x40 | 0x80 | 0x200 | 0x400 | 0x800 | 0x1000 | 0x2000 | 0x10000;

/// The accesses each texture layout allows, for the layouts no other
/// contains (the specification's "Layout Access Compatibility", a direct
/// queue's): COMMON (SHADER_RESOURCE, COPY_DEST, COPY_SOURCE,
/// UNORDERED_ACCESS), GENERIC_READ (SHADER_RESOURCE, COPY_SOURCE,
/// DEPTH_STENCIL_READ, RESOLVE_SOURCE, SHADING_RATE_SOURCE), RENDER_TARGET,
/// DEPTH_STENCIL_WRITE (with DEPTH_STENCIL_READ), RESOLVE_DEST. The other
/// access bits are a buffer's, which has no layout.
const LAYOUTS: [u32; 5] = [0x80 | 0x400 | 0x800 | 0x10, 0x80 | 0x800 | 0x40 | 0x2000 | 0x10000, 0x8, 0x20 | 0x40, 0x1000];

/// The most groups a title call has (its batch holds 256), and records of
/// one kind (1,024).
const MOST_GROUPS: u32 = 256;
const MOST_RECORDS: u32 = 1024;

const GROUP_TEXTURE: u32 = 1;
const GROUP_BUFFER: u32 = 2;

/// `D3D12_BARRIER_GROUP` as the title builds it.
#[repr(C)]
struct Group {
    kind: u32,
    count: u32,
    records: *const u8,
}

/// `D3D12_BUFFER_BARRIER`.
#[repr(C)]
struct BufferRecord {
    sync: [u32; 2],
    access: [u32; 2],
    resource: usize,
    offset: u64,
    size: u64,
}

/// `D3D12_TEXTURE_BARRIER`, with its `D3D12_BARRIER_SUBRESOURCE_RANGE`
/// (first mip, mips, first slice, slices, first plane, planes).
#[repr(C)]
#[derive(Clone, Copy)]
struct TextureRecord {
    sync: [u32; 2],
    access: [u32; 2],
    layout: [u32; 2],
    resource: usize,
    sub: [u32; 6],
    flags: u32,
    _pad: u32,
}
/// A texture barrier's first mip level when it names every subresource.
const ALL_SUBRESOURCES: u32 = u32::MAX;
const _: () = assert!(size_of::<Group>() == 16);
const _: () = assert!(size_of::<BufferRecord>() == 40);
const _: () = assert!(size_of::<TextureRecord>() == 64);
const _: () = assert!(size_of::<Global>() == size_of::<D3D12_GLOBAL_BARRIER>());
const _: () = assert!(size_of::<Texture>() == size_of::<D3D12_TEXTURE_BARRIER>());
const _: () = assert!(size_of::<Texture>() == size_of::<TextureRecord>());

/// A texture barrier on a host texture (`D3D12_TEXTURE_BARRIER`'s layout):
/// sync, access and layout before and after, the texture (borrowed: whoever
/// records the barrier holds it), the subresource range (an index with no
/// mip count, all of them for `u32::MAX`; or first mip, mips, first slice,
/// slices, first plane, planes) and the flags (1: discard).
#[repr(C)]
#[derive(Clone, Copy)]
pub(crate) struct Texture {
    pub(crate) sync: [u32; 2],
    pub(crate) access: [u32; 2],
    pub(crate) layout: [u32; 2],
    resource: *mut core::ffi::c_void,
    pub(crate) sub: [u32; 6],
    flags: u32,
}

/// Every subresource of a texture, as a barrier's range.
pub(crate) const WHOLE: [u32; 6] = [ALL_SUBRESOURCES, 0, 0, 0, 0, 0];

// Some title lists leave both planes in the direct read layout for depth
// testing, then the next list starts a new depth pass from plain generic
// read. The two read layouts are distinct in enhanced barriers. Preserve the
// title's depth access and repair only the boundary in actual submit order.
fn depth_entry(b: &Texture, shape: [u32; 3], flags: u32) -> bool {
    use windows::Win32::Graphics::Direct3D12::D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    b.layout[0] == LAYOUT_GENERIC_READ
        && matches!(b.layout[1], LAYOUT_DEPTH_STENCIL_WRITE | LAYOUT_DIRECT_GENERIC_READ)
        && b.sub == WHOLE
        && shape == [1, 1, 2]
        && flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL.0 as u32 != 0
        && b.flags == 0
        && b.sync[0] == SYNC_ALL_SHADING | SYNC_COPY
        && b.access[0] == ACCESS_SHADER_RESOURCE | ACCESS_COPY_SOURCE
}

pub(crate) fn depth_read_bridge(copy: &crate::resource::HostTexture) -> Option<Texture> {
    let current = copy.layouts();
    if !both_direct(&current) {
        return None;
    }
    Some(Texture {
        sync: [SYNC_ALL_SHADING | SYNC_COPY | SYNC_DEPTH_STENCIL, SYNC_ALL_SHADING | SYNC_COPY],
        access: [ACCESS_SHADER_RESOURCE | ACCESS_COPY_SOURCE | ACCESS_DEPTH_STENCIL_READ,
                 ACCESS_SHADER_RESOURCE | ACCESS_COPY_SOURCE],
        layout: [LAYOUT_DIRECT_GENERIC_READ, LAYOUT_GENERIC_READ],
        resource: copy.texture.as_raw(),
        sub: WHOLE,
        flags: 0,
    })
}

fn both_direct(ranges: &[([u32; 6], u32)]) -> bool {
    // HostTexture::layouts returns either WHOLE or exactly one entry per plane.
    matches!(ranges, [(WHOLE, LAYOUT_DIRECT_GENERIC_READ)] | [(_, LAYOUT_DIRECT_GENERIC_READ), (_, LAYOUT_DIRECT_GENERIC_READ)])
}

/// The title layouts in which the title writes a texture (target,
/// unordered access, depth write, copy and resolve destination, the direct
/// and the compute queue's of these): a list whose entry takes a texture to
/// one names it as written for the order between the host queues
/// (`crate::host::HostList::stated`). The common layouts allow writes too,
/// but do not say that one follows.
fn written_layout(layout: u32) -> bool {
    matches!(
        layout,
        LAYOUT_RENDER_TARGET
            | LAYOUT_UNORDERED_ACCESS
            | LAYOUT_DEPTH_STENCIL_WRITE
            | LAYOUT_COPY_DEST
            | LAYOUT_RESOLVE_DEST
            | LAYOUT_DIRECT_UNORDERED_ACCESS
            | LAYOUT_DIRECT_COPY_DEST
            | LAYOUT_COMPUTE_UNORDERED_ACCESS
            | LAYOUT_COMPUTE_COPY_DEST
    )
}

/// Exact narrow `(access, sync)` compatible with a concrete non-`UNDEFINED`
/// texture layout per Microsoft's `D3D12EnhancedBarriers.md` ("Layout Access
/// Compatibility"). Never sets `ACCESS_DEPTH_STENCIL_READ` on color-capable
/// generic layouts (which would fail on non-depth textures).
pub(crate) fn layout_default_access_sync(layout: u32) -> (u32, u32) {
    match layout {
        LAYOUT_COMMON | LAYOUT_DIRECT_COMMON | LAYOUT_COMPUTE_COMMON => (ACCESS_COMMON, SYNC_ALL),
        LAYOUT_GENERIC_READ | LAYOUT_COMPUTE_GENERIC_READ => {
            (ACCESS_SHADER_RESOURCE | ACCESS_COPY_SOURCE, SYNC_ALL_SHADING | SYNC_COPY)
        }
        // `DIRECT_QUEUE_GENERIC_READ` may hold either a color or a depth texture;
        // `ACCESS_COMMON` covers every layout-compatible access without invalid
        // `DEPTH_STENCIL_READ` on color textures.
        LAYOUT_DIRECT_GENERIC_READ => (ACCESS_COMMON, SYNC_ALL),
        LAYOUT_RENDER_TARGET => (ACCESS_RENDER_TARGET, SYNC_RENDER_TARGET),
        LAYOUT_UNORDERED_ACCESS | LAYOUT_DIRECT_UNORDERED_ACCESS | LAYOUT_COMPUTE_UNORDERED_ACCESS => {
            (ACCESS_UNORDERED_ACCESS, SYNC_ALL)
        }
        LAYOUT_DEPTH_STENCIL_WRITE => (ACCESS_DEPTH_STENCIL_WRITE | ACCESS_DEPTH_STENCIL_READ, SYNC_DEPTH_STENCIL),
        LAYOUT_DEPTH_STENCIL_READ => (ACCESS_DEPTH_STENCIL_READ, SYNC_DEPTH_STENCIL),
        LAYOUT_SHADER_RESOURCE | LAYOUT_DIRECT_SHADER_RESOURCE | LAYOUT_COMPUTE_SHADER_RESOURCE => {
            (ACCESS_SHADER_RESOURCE, SYNC_ALL_SHADING)
        }
        LAYOUT_COPY_SOURCE | LAYOUT_DIRECT_COPY_SOURCE | LAYOUT_COMPUTE_COPY_SOURCE => (ACCESS_COPY_SOURCE, SYNC_COPY),
        LAYOUT_COPY_DEST | LAYOUT_DIRECT_COPY_DEST | LAYOUT_COMPUTE_COPY_DEST => (ACCESS_COPY_DEST, SYNC_COPY),
        LAYOUT_RESOLVE_SOURCE => (ACCESS_RESOLVE_SOURCE, SYNC_RESOLVE),
        LAYOUT_RESOLVE_DEST => (ACCESS_RESOLVE_DEST, SYNC_RESOLVE),
        LAYOUT_SHADING_RATE_SOURCE => (ACCESS_SHADING_RATE_SOURCE, SYNC_PIXEL_SHADING),
        _ => (ACCESS_COMMON, SYNC_ALL),
    }
}

/// One side of a title texture entry on the host: the layout, access and
/// sync of the title's `(layout, access, sync)` (the module's notes say why
/// each). `depth_unordered`: the texture is a depth texture the title also
/// asks unordered access for.
fn side(layout: u32, access: u32, sync: u32, depth_unordered: bool) -> (u32, u32, u32) {
    if layout == LAYOUT_UNDEFINED {
        return (LAYOUT_UNDEFINED, ACCESS_NO_ACCESS, UNDEFINED_SYNC);
    }
    // (ALL names every stage: no other bit goes with it. NONE goes with no
    // access.)
    let with_copy = |sync: u32| if sync & SYNC_ALL != 0 || sync == SYNC_NONE { sync } else { sync | SYNC_COPY };
    let (layout, access, sync) = match layout {
        LAYOUT_DISPLAYED => (LAYOUT_COMMON, ACCESS_COMMON, SYNC_ALL),
        LAYOUT_UNORDERED_ACCESS if depth_unordered => (LAYOUT_COMMON, ACCESS_COMMON, with_copy(sync)),
        LAYOUT_SHADER_RESOURCE
        | LAYOUT_DIRECT_SHADER_RESOURCE
        | LAYOUT_COMPUTE_SHADER_RESOURCE
        | LAYOUT_GENERIC_READ
        | LAYOUT_DIRECT_GENERIC_READ
        | LAYOUT_COMPUTE_GENERIC_READ => {
            let layout = match layout {
                LAYOUT_SHADER_RESOURCE => LAYOUT_GENERIC_READ,
                LAYOUT_DIRECT_SHADER_RESOURCE => LAYOUT_DIRECT_GENERIC_READ,
                LAYOUT_COMPUTE_SHADER_RESOURCE => LAYOUT_COMPUTE_GENERIC_READ,
                _ => layout,
            };
            if access != ACCESS_NO_ACCESS && access & ACCESS_SHADER_RESOURCE != 0 {
                (layout, access | ACCESS_COPY_SOURCE, with_copy(sync))
            } else {
                (layout, access, sync)
            }
        }
        _ => (layout, access, sync),
    };
    // Per Microsoft `D3D12EnhancedBarriers.md`, `SyncBefore = NONE` promises no
    // preceding access/barrier and `SyncAfter = NONE` promises no subsequent
    // access/barrier in the SAME `ExecuteCommandLists` scope. Violating this
    // triggers `D3D12_MESSAGE_ID_INVALID_BARRIER_ACCESS (1417)` (e.g. on depth
    // `twin_in` copies immediately following a title barrier, or across batched
    // title command lists / `copyback::behind` in one `ExecuteCommandLists` —
    // fatal on strict drivers like Intel Arc Battlemage). Never emit
    // `SYNC_NONE` / `ACCESS_NO_ACCESS` on concrete non-`UNDEFINED` layouts.
    let (access, sync) = if sync == SYNC_NONE || access == ACCESS_NO_ACCESS {
        layout_default_access_sync(layout)
    } else if sync & SYNC_ALL != 0 {
        (access, SYNC_ALL)
    } else {
        (access, sync)
    };
    (layout, access, sync)
}

/// The layout a title texture's host texture is made in for the layout the
/// title creates it with ([`side`]'s; a texture the title creates in no
/// layout, a member of its alias pool, in the common one: the first
/// barrier that names it leaves UNDEFINED, which any layout may be left
/// as).
pub(crate) fn made_in(layout: u32, depth_unordered: bool) -> u32 {
    match side(layout, ACCESS_COMMON, SYNC_ALL, depth_unordered).0 {
        LAYOUT_UNDEFINED => LAYOUT_COMMON,
        layout => layout,
    }
}

/// A legacy resource state the title creates a texture in, as the layout
/// the enhanced barriers specification gives a texture created in it.
pub(crate) fn state_layout(state: u32) -> u32 {
    match crate::host::texture_state(state) {
        0 => LAYOUT_COMMON,
        0x4 => LAYOUT_RENDER_TARGET,
        0x8 => LAYOUT_UNORDERED_ACCESS,
        0x10 => LAYOUT_DEPTH_STENCIL_WRITE,
        0x20 => LAYOUT_DEPTH_STENCIL_READ,
        0x40 | 0x80 | 0xc0 => LAYOUT_SHADER_RESOURCE,
        0x400 => LAYOUT_COPY_DEST,
        0x800 => LAYOUT_COPY_SOURCE,
        0x1000 => LAYOUT_RESOLVE_DEST,
        0x2000 => LAYOUT_RESOLVE_SOURCE,
        0x100_0000 => LAYOUT_SHADING_RATE_SOURCE,
        // Several read states together: with the depth read, the direct
        // queue's (every host queue is one), which holds it.
        state if state & 0x20 != 0 => LAYOUT_DIRECT_GENERIC_READ,
        _ => LAYOUT_GENERIC_READ,
    }
}

/// Whether a texture in host layout `layout` may be used with `access`
/// (one of COPY_SOURCE, COPY_DEST, SHADER_RESOURCE) with no change of
/// layout, by the specification's table of the accesses each layout is
/// compatible with.
pub(crate) fn holds(layout: u32, access: u32) -> bool {
    match access {
        ACCESS_SHADER_RESOURCE => matches!(layout, 0 | 1 | 6 | 18 | 19 | 21),
        ACCESS_COPY_SOURCE => matches!(layout, 0 | 1 | 7 | 18 | 19 | 22),
        ACCESS_COPY_DEST => matches!(layout, 0 | 8 | 18 | 23),
        _ => false,
    }
}

/// Queue-aware version of [`holds`] for recording-time decisions on either
/// DIRECT (`is_compute == false`) or COMPUTE (`is_compute == true`) lists.
pub(crate) fn holds_for_queue(layout: u32, access: u32, is_compute: bool) -> bool {
    if !is_compute {
        return holds(layout, access);
    }
    match access {
        ACCESS_SHADER_RESOURCE => matches!(layout, 0 | 1 | 6 | 24 | 25 | 27),
        ACCESS_COPY_SOURCE => matches!(layout, 0 | 1 | 7 | 24 | 25 | 28),
        ACCESS_COPY_DEST => matches!(layout, 0 | 8 | 24 | 29),
        _ => false,
    }
}

/// Whether `layout` is natively valid on a `D3D12_COMMAND_LIST_TYPE_COMPUTE`
/// list without collapsing a graphics-only layout to `LAYOUT_COMMON`.
pub(crate) fn valid_on_compute(layout: u32) -> bool {
    matches!(
        layout,
        LAYOUT_COMMON
            | LAYOUT_GENERIC_READ
            | LAYOUT_UNORDERED_ACCESS
            | LAYOUT_SHADER_RESOURCE
            | LAYOUT_COPY_SOURCE
            | LAYOUT_COPY_DEST
            | LAYOUT_COMPUTE_COMMON
            | LAYOUT_COMPUTE_GENERIC_READ
            | LAYOUT_COMPUTE_UNORDERED_ACCESS
            | LAYOUT_COMPUTE_SHADER_RESOURCE
            | LAYOUT_COMPUTE_COPY_SOURCE
            | LAYOUT_COMPUTE_COPY_DEST
    )
}

/// The texture barriers that take host texture `texture` of a title
/// texture, at a submission (ahead of or behind its lists: the layouts it
/// has are those of the lists submitted, `HostTexture::layouts`), to a
/// layout in which a list of the layer's may use it with `access`
/// ([`ACCESS_COPY_SOURCE`], [`ACCESS_COPY_DEST`] or, for a shader of the
/// layer's that reads it, [`ACCESS_SHADER_RESOURCE`]), and those that take
/// it back: none for a subresource whose layout holds the access. One in
/// no layout (the title's last barrier left it UNDEFINED) is taken from
/// and back to UNDEFINED with no access, as the specification asks.
pub(crate) fn bracket(texture: &crate::resource::HostTexture, access: u32) -> (Vec<Texture>, Vec<Texture>) {
    let mut there = Vec::new();
    let mut back = Vec::new();
    for (sub, layout) in texture.layouts() {
        if holds(layout, access) {
            continue;
        }
        let [to, from] = around(&texture.texture, sub, layout, access);
        there.push(to);
        back.push(from);
    }
    #[cfg(feature = "diagnostics")]
    stats::add(stats::BRACKETS, there.len() as u64);
    (there, back)
}

/// The two barriers that take the subresources `sub` of `texture` from
/// `layout` to the layout of `access` ([`ACCESS_COPY_SOURCE`],
/// [`ACCESS_COPY_DEST`] or [`ACCESS_SHADER_RESOURCE`]) and back.
pub(crate) fn around(texture: &ID3D12Resource, sub: [u32; 6], layout: u32, access: u32) -> [Texture; 2] {
    use windows::core::Interface;
    let (to, used) = match access {
        ACCESS_COPY_DEST => (LAYOUT_COPY_DEST, SYNC_COPY),
        ACCESS_SHADER_RESOURCE => (LAYOUT_SHADER_RESOURCE, SYNC_ALL_SHADING),
        _ => (LAYOUT_COPY_SOURCE, SYNC_COPY),
    };
    let resource = texture.as_raw();
    let (sync, held) = if layout == LAYOUT_UNDEFINED {
        (UNDEFINED_SYNC, ACCESS_NO_ACCESS)
    } else {
        (SYNC_ALL, ACCESS_COMMON)
    };
    [
        Texture { sync: [sync, used], access: [held, access], layout: [layout, to], resource, sub, flags: 0 },
        Texture { sync: [used, sync], access: [access, held], layout: [to, layout], resource, sub, flags: 0 },
    ]
}

/// The two barriers that take subresource 0 of `texture`, a title texture
/// that draws of the title's in the list render to, from the target layout
/// to one a shader of the layer's reads it in, and back: around the skin
/// guide's passes between the title's draws (`crate::rr::skin`), where no
/// barrier of the title's has named the texture since those draws.
pub(crate) fn target_read(texture: &ID3D12Resource) -> [Texture; 2] {
    around(texture, [0, 0, 0, 0, 0, 0], LAYOUT_RENDER_TARGET, ACCESS_SHADER_RESOURCE)
}

/// Diagnostics (the pass recorder's and the capture's copies inside a
/// title list): the two barriers around a copy out of the first
/// subresource of title texture `texture` where a command of the title's
/// in the list just used it with legacy state `last`
/// (`crate::host::HostList::last_use`), by the layout that use needs: a
/// target's, an unordered access view's, a written depth plane's. None
/// where the layout holds the copy's read: any use that reads the texture
/// through a shader's view ([`side`]), and unordered access to a depth
/// texture, which is its twin's. (Not told apart: a depth view that
/// writes the stencil plane alone, which has the depth plane in a read
/// layout; a depth view that writes no plane and is not sampled, whose
/// layout, DEPTH_STENCIL_READ, does not hold the copy's read.)
#[cfg(feature = "diagnostics")]
pub(crate) fn read_first(texture: &ID3D12Resource, last: u32, depth: bool) -> Option<[Texture; 2]> {
    let layout = match last {
        0x4 => LAYOUT_RENDER_TARGET,
        0x8 if !depth => LAYOUT_UNORDERED_ACCESS,
        0x10 => LAYOUT_DEPTH_STENCIL_WRITE,
        _ => return None,
    };
    Some(around(texture, [0, 0, 0, 0, 0, 0], layout, ACCESS_COPY_SOURCE))
}

/// The pair of enhanced texture barriers that bridge a whole title texture from
/// its concrete enhanced `layout` into `LAYOUT_COMMON` (flushing all preceding
/// accesses so a legacy `ID3D12GraphicsCommandList::ResourceBarrier` runtime
/// such as AMD FidelityFX may transition it cleanly per Microsoft's
/// `D3D12EnhancedBarriers.md`, "Interop with legacy ResourceBarrier") and back
/// to `layout` afterward.
pub(crate) fn common_bridge(texture: &ID3D12Resource, sub: [u32; 6], layout: u32) -> [Texture; 2] {
    use windows::core::Interface;
    let resource = texture.as_raw();
    let (access, sync) = layout_default_access_sync(layout);
    [
        Texture {
            sync: [sync, SYNC_ALL],
            access: [access, ACCESS_COMMON],
            layout: [layout, LAYOUT_COMMON],
            resource,
            sub,
            flags: 0,
        },
        Texture {
            sync: [SYNC_ALL, sync],
            access: [ACCESS_COMMON, access],
            layout: [LAYOUT_COMMON, layout],
            resource,
            sub,
            flags: 0,
        },
    ]
}

/// One `Barrier` call of the texture barriers `barriers` into `list`, a
/// list of the layer's own (nothing for none).
pub(crate) fn record_textures(list: &ID3D12GraphicsCommandList, barriers: &[Texture]) {
    if barriers.is_empty() {
        return;
    }
    match list.cast::<ID3D12GraphicsCommandList7>() {
        Ok(list7) => record(&list7, &[], barriers),
        Err(e) => crate::host::fail(format_args!("a host list is no ID3D12GraphicsCommandList7 ({e})")),
    }
}

/// The barriers that take selected depth subresources from the common
/// layout to DEPTH_STENCIL_WRITE and back: around the pass that draws a
/// depth plane's twin into the plane (`crate::host::HostList::twin_out`),
/// where an entry takes those subresources out of UNORDERED_ACCESS.
pub(crate) fn depth_written(texture: &crate::resource::HostTexture, sub: [u32; 6]) -> [Texture; 2] {
    use windows::core::Interface;
    plane_barriers(texture.texture.as_raw(), sub)
}

fn plane_barriers(resource: *mut core::ffi::c_void, sub: [u32; 6]) -> [Texture; 2] {
    let (common, write) = (LAYOUT_COMMON, LAYOUT_DEPTH_STENCIL_WRITE);
    [
        Texture {
            sync: [SYNC_ALL, SYNC_DEPTH_STENCIL],
            access: [ACCESS_COMMON, ACCESS_DEPTH_STENCIL_WRITE],
            layout: [common, write],
            resource,
            sub,
            flags: 0,
        },
        Texture {
            sync: [SYNC_DEPTH_STENCIL, SYNC_ALL],
            access: [ACCESS_DEPTH_STENCIL_WRITE, ACCESS_COMMON],
            layout: [write, common],
            resource,
            sub,
            flags: 0,
        },
    ]
}

/// A global barrier: sync before and after, access before and after
/// (`D3D12_GLOBAL_BARRIER`'s layout).
#[repr(C)]
#[derive(Clone, Copy, PartialEq, Eq, Hash, Debug)]
pub(crate) struct Global {
    pub(crate) sync: [u32; 2],
    pub(crate) access: [u32; 2],
}

/// What a group of an unknown type or an entry with a value outside the
/// title's mappings becomes: everything before, everything after.
pub(crate) const FULL: Global = Global { sync: [SYNC_ALL, SYNC_ALL], access: [ACCESS_COMMON, ACCESS_COMMON] };

impl Global {
    /// Whether what follows it reads indirect arguments behind it: SyncAfter
    /// covers execute-indirect and AccessAfter names indirect arguments or
    /// any access (the test vkd3d-proton makes,
    /// `d3d12_barrier_invalidates_indirect_arguments`).
    pub(crate) fn orders_indirect(&self) -> bool {
        self.sync[1] & (SYNC_ALL | SYNC_EXECUTE_INDIRECT) != 0
            && (self.access[1] == ACCESS_COMMON || self.access[1] & ACCESS_INDIRECT_ARGUMENT != 0)
    }

    /// Whether D3D12 takes its access pair in a global barrier. A global
    /// barrier changes no texture's layout, so it "may not be used in
    /// transitions that otherwise would require a layout change"
    /// (Microsoft's D3D12EnhancedBarriers.md, "Global Barriers"; the debug
    /// layer's id 1331, and the list does not close): the accesses a
    /// texture can be given, before and after together, must be ones a
    /// single layout allows ([`LAYOUTS`]; that this is the runtime's test
    /// is read from its two refusals, DEPTH_STENCIL_WRITE to
    /// SHADER_RESOURCE and the rule for COMMON, not from the
    /// specification). Any access before (COMMON) goes with any after
    /// alone, and NO_ACCESS is no global barrier's.
    fn global_takes(&self) -> bool {
        let [before, after] = self.access;
        if before == ACCESS_NO_ACCESS || after == ACCESS_NO_ACCESS {
            return false;
        }
        if before == ACCESS_COMMON {
            return after == ACCESS_COMMON;
        }
        let all_textures = LAYOUTS.iter().fold(0, |all, l| all | l);
        if after == ACCESS_COMMON {
            return (before & all_textures) & !LAYOUTS[0] == 0;
        }
        let textures = (before | after) & all_textures;
        LAYOUTS.iter().any(|layout| textures & !layout == 0)
    }

    /// Whether its values are in the image of the title's mappings.
    fn known(&self) -> bool {
        let access = |a: u32| a == ACCESS_NO_ACCESS || a & !ACCESS_IMAGE == 0;
        self.sync.iter().all(|&s| s & !SYNC_IMAGE == 0) && self.access.iter().all(|&a| access(a))
    }

    #[cfg(feature = "diagnostics")]
    pub(crate) fn text(&self) -> String {
        format!(
            "sync {}>{} access {}>{}",
            sync_name(self.sync[0]),
            sync_name(self.sync[1]),
            access_name(self.access[0]),
            access_name(self.access[1])
        )
    }
}

#[cfg(feature = "diagnostics")]
const SYNC_NAMES: [(u32, &str); 19] = [
    (0x1, "ALL"),
    (0x2, "DRAW"),
    (0x4, "INDEX_INPUT"),
    (0x8, "VERTEX_SHADING"),
    (0x10, "PIXEL_SHADING"),
    (0x20, "DEPTH_STENCIL"),
    (0x40, "RENDER_TARGET"),
    (0x80, "COMPUTE_SHADING"),
    (0x100, "RAYTRACING"),
    (0x200, "COPY"),
    (0x400, "RESOLVE"),
    (0x800, "EXECUTE_INDIRECT"),
    (0x1000, "ALL_SHADING"),
    (0x2000, "NON_PIXEL_SHADING"),
    (0x4000, "EMIT_RTAS_POSTBUILD_INFO"),
    (0x8000, "CLEAR_UAV"),
    (0x80_0000, "BUILD_RTAS"),
    (0x100_0000, "COPY_RTAS"),
    (0x8000_0000, "SPLIT"),
];

#[cfg(feature = "diagnostics")]
const ACCESS_NAMES: [(u32, &str); 18] = [
    (0x1, "VERTEX_BUFFER"),
    (0x2, "CONSTANT_BUFFER"),
    (0x4, "INDEX_BUFFER"),
    (0x8, "RENDER_TARGET"),
    (0x10, "UNORDERED_ACCESS"),
    (0x20, "DEPTH_STENCIL_WRITE"),
    (0x40, "DEPTH_STENCIL_READ"),
    (0x80, "SHADER_RESOURCE"),
    (0x100, "STREAM_OUTPUT"),
    (0x200, "INDIRECT_ARGUMENT"),
    (0x400, "COPY_DEST"),
    (0x800, "COPY_SOURCE"),
    (0x1000, "RESOLVE_DEST"),
    (0x2000, "RESOLVE_SOURCE"),
    (0x4000, "RTAS_READ"),
    (0x8000, "RTAS_WRITE"),
    (0x1_0000, "SHADING_RATE_SOURCE"),
    (0x8000_0000, "NO_ACCESS"),
];

/// The names of the bits of `value`, joined by `|`; bits without a name in
/// hex; `zero` for none.
#[cfg(feature = "diagnostics")]
fn bit_names(value: u32, names: &[(u32, &str)], zero: &str) -> String {
    if value == 0 {
        return zero.to_owned();
    }
    let mut text = String::new();
    let mut left = value;
    for &(bit, name) in names {
        if value & bit != 0 {
            if !text.is_empty() {
                text.push('|');
            }
            text.push_str(name);
            left &= !bit;
        }
    }
    if left != 0 {
        if !text.is_empty() {
            text.push('|');
        }
        text.push_str(&format!("{left:#x}"));
    }
    text
}

#[cfg(feature = "diagnostics")]
fn sync_name(sync: u32) -> String {
    bit_names(sync, &SYNC_NAMES, "NONE")
}

#[cfg(feature = "diagnostics")]
fn access_name(access: u32) -> String {
    bit_names(access, &ACCESS_NAMES, "COMMON")
}

#[cfg(feature = "diagnostics")]
fn layout_name(layout: u32) -> String {
    if layout == u32::MAX { "UNDEFINED".to_owned() } else { layout.to_string() }
}

/// What a title call states, read.
#[derive(Default)]
pub(crate) struct Read {
    /// Entries kept, as global barriers, in the title's order.
    pub(crate) kept: Vec<Global>,
    /// Entries dropped: SyncBefore NONE; SyncAfter NONE (SyncBefore not).
    pub(crate) dropped: [u32; 2],
    /// Whether a kept entry orders execute-indirect after it
    /// ([`Global::orders_indirect`]).
    pub(crate) orders_indirect: bool,
    /// Kept entries given the clamp's read ([`Read::widen`]).
    widened: u32,
    /// Kept entries given any access ([`Read::host_access`]).
    any_access: u32,
    /// The call's texture entries as barriers on the host textures, in the
    /// title's order ([`Read::texture`]), and the host textures they
    /// borrow.
    textures: Vec<Texture>,
    copies: Vec<std::sync::Arc<crate::resource::HostTexture>>,
    /// What each of `textures` says of its texture to the list
    /// (`crate::host::HostList::stated`): its place in `copies`, and
    /// whether the entry goes to a layout the title writes it in.
    says: Vec<(usize, bool)>,
    /// The entries that take a depth texture with a colour twin into
    /// UNORDERED_ACCESS (true) or out of it: the texture's place in
    /// `copies`, its twin and the entry's subresource range. The twin is
    /// given what the depth texture holds behind the first kind, the depth
    /// texture what the twin holds ahead of the second (not where the
    /// other layout is UNDEFINED: nothing is held).
    twins: Vec<(bool, usize, std::sync::Arc<crate::resource::Twin>, [u32; 6])>,
    /// Texture entries whose texture has no host texture (the host refused
    /// it): not passed.
    refused: u32,
    /// Diagnostics: what the call's texture entries that name a whole
    /// texture state of its layout, one entry a texture in the title's
    /// order: the resource and the layout its last entry goes to; and the
    /// textures of the entries that name a range ([`stated`]).
    #[cfg(feature = "diagnostics")]
    told: Vec<(usize, u32)>,
    #[cfg(feature = "diagnostics")]
    ranged_named: Vec<usize>,
}

/// Whether the title's barrier groups `(count, groups)` have a texture
/// barrier on title texture `resource` (one the layer could not read
/// counts as one).
pub(crate) fn names(count: u32, groups: *const u8, resource: usize) -> bool {
    if groups.is_null() || count > MOST_GROUPS {
        return true;
    }
    // SAFETY: the title passes `count` groups.
    let groups = unsafe { std::slice::from_raw_parts(groups.cast::<Group>(), count as usize) };
    groups.iter().any(|group| {
        if group.kind != GROUP_TEXTURE || group.count == 0 {
            return false;
        }
        if group.records.is_null() || group.count > MOST_RECORDS {
            return true;
        }
        // SAFETY: the group holds `count` texture barriers.
        let records = unsafe { std::slice::from_raw_parts(group.records.cast::<TextureRecord>(), group.count as usize) };
        records.iter().any(|r| r.resource == resource)
    })
}

/// The groups of a title call `(count, groups)`, read into `read` (emptied
/// first). A group of an unknown type or with a record count outside
/// 1..=1024, a call of more than 256 groups, and an entry with a value
/// outside the title's mappings, become [`FULL`] (counted).
pub(crate) fn read(count: u32, groups: *const u8, read: &mut Read) {
    read.kept.clear();
    read.dropped = [0; 2];
    read.orders_indirect = false;
    read.widened = 0;
    read.any_access = 0;
    read.textures.clear();
    read.copies.clear();
    read.says.clear();
    read.twins.clear();
    read.refused = 0;
    #[cfg(feature = "diagnostics")]
    {
        read.told.clear();
        read.ranged_named.clear();
    }
    if groups.is_null() || count > MOST_GROUPS {
        #[cfg(feature = "diagnostics")]
        stats::add(stats::UNKNOWN_GROUPS, 1);
        read.keep(FULL);
    } else {
        // SAFETY: the title passes `count` groups.
        let groups = unsafe { std::slice::from_raw_parts(groups.cast::<Group>(), count as usize) };
        #[cfg(feature = "diagnostics")]
        let mut pairs = stats::PAIRS.lock().unwrap_or_else(|e| e.into_inner());
        #[cfg(feature = "diagnostics")]
        let pairs = pairs.get_or_insert_with(Default::default);
        #[cfg(feature = "diagnostics")]
        let mut objects = stats::OBJECTS.lock().unwrap_or_else(|e| e.into_inner());
        #[cfg(feature = "diagnostics")]
        let objects = objects.get_or_insert_with(Default::default);
        for group in groups {
            if group.records.is_null() || group.count == 0 || group.count > MOST_RECORDS {
                #[cfg(feature = "diagnostics")]
                stats::add(stats::UNKNOWN_GROUPS, 1);
                read.keep(FULL);
                continue;
            }
            match group.kind {
                GROUP_BUFFER => {
                    // SAFETY: the group holds `count` buffer barriers.
                    let records = unsafe {
                        std::slice::from_raw_parts(group.records.cast::<BufferRecord>(), group.count as usize)
                    };
                    #[cfg(feature = "diagnostics")]
                    stats::add(stats::BUFFER_ENTRIES, u64::from(group.count));
                    for r in records {
                        let g = Global { sync: r.sync, access: r.access };
                        #[cfg(feature = "diagnostics")]
                        {
                            *pairs.entry(g).or_insert(0) += 1;
                            *objects.entry(r.resource).or_insert(0) += 1;
                        }
                        read.take(g);
                    }
                }
                GROUP_TEXTURE => {
                    // SAFETY: the group holds `count` texture barriers.
                    let records = unsafe {
                        std::slice::from_raw_parts(group.records.cast::<TextureRecord>(), group.count as usize)
                    };
                    #[cfg(feature = "diagnostics")]
                    stats::add(stats::TEXTURE_ENTRIES, u64::from(group.count));
                    for r in records {
                        #[cfg(feature = "diagnostics")]
                        {
                            *pairs.entry(Global { sync: r.sync, access: r.access }).or_insert(0) += 1;
                            if r.sub[1] != 0 || r.sub[0] != ALL_SUBRESOURCES {
                                read.ranged_named.push(r.resource);
                            } else if let Some(t) = read.told.iter_mut().find(|t| t.0 == r.resource) {
                                t.1 = r.layout[1];
                            } else {
                                read.told.push((r.resource, r.layout[1]));
                            }
                        }
                        read.texture(r);
                    }
                }
                _ => {
                    #[cfg(feature = "diagnostics")]
                    stats::add(stats::UNKNOWN_GROUPS, 1);
                    read.keep(FULL);
                }
            }
        }
    }
    #[cfg(feature = "diagnostics")]
    {
        stats::add(stats::PASSED, read.kept.len() as u64);
        stats::add(stats::DROPPED_BEFORE, u64::from(read.dropped[0]));
        stats::add(stats::DROPPED_AFTER, u64::from(read.dropped[1]));
        stats::add(stats::CALLS, 1);
        stats::add(stats::TEXTURES_PASSED, read.textures.len() as u64);
        stats::add(stats::TEXTURES_REFUSED, u64::from(read.refused));
        if read.kept.is_empty() && read.textures.is_empty() {
            stats::add(stats::EMPTY_CALLS, 1);
        }
        if read.orders_indirect {
            stats::add(stats::CALLS_ORDERING_INDIRECT, 1);
        }
    }
}

impl Read {
    /// The kept entries that order execute-indirect after them also order
    /// the clamp's read of the record, a compute shader's (`crate::indirect`)
    /// that stands between them and the fetch: SyncAfter EXECUTE_INDIRECT gets
    /// COMPUTE_SHADING, AccessAfter INDIRECT_ARGUMENT gets SHADER_RESOURCE.
    /// (vkd3d-proton's mapping of the two has both already; D3D12 does not
    /// promise it.)
    /// With direct constants on (`crate::direct`), the kept entries that let
    /// compute shaders read or write after them let them read constants too
    /// (`crate::direct::constants_too`): the direct variants read through
    /// root constant buffers what the title's barriers make visible to its
    /// views (the specification: an access made visible to one access type
    /// is not therefore visible to another). Kept entries are global
    /// barriers, which name no layout; texture entries are left as they are.
    fn widen(&mut self) {
        let direct = crate::direct::on();
        for g in &mut self.kept {
            let before = *g;
            if g.sync[1] & SYNC_EXECUTE_INDIRECT != 0 {
                g.sync[1] |= SYNC_COMPUTE_SHADING;
            }
            if g.access[1] & ACCESS_INDIRECT_ARGUMENT != 0 {
                g.access[1] |= ACCESS_SHADER_RESOURCE;
            }
            self.widened += u32::from(*g != before);
            if direct {
                let access = crate::direct::constants_too(g.sync[1], g.access[1]);
                if access != g.access[1] {
                    crate::direct::WIDENED.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
                    g.access[1] = access;
                }
            }
        }
    }

    /// The kept entries whose access pair D3D12 refuses in a global barrier
    /// ([`Global::global_takes`]: the title states them of one buffer)
    /// keep their syncs, which order, and name any access before and
    /// after.
    fn host_access(&mut self) {
        for g in &mut self.kept {
            if !g.global_takes() {
                g.access = [ACCESS_COMMON, ACCESS_COMMON];
                self.any_access += 1;
            }
        }
        #[cfg(feature = "diagnostics")]
        stats::add(stats::ANY_ACCESS, u64::from(self.any_access));
    }

    /// Deduplicates, same-sync merges, and subsumption-prunes global barriers
    /// within a single `Barrier()` call (`RZ-GPU-02`).
    fn dedup_kept(&mut self) {
        dedup_globals(&mut self.kept);
    }

    /// One texture entry of a group, as a barrier on the texture's host
    /// texture (made now if it is not: the module's notes), with what it
    /// says to the list and to the texture's twin.
    fn texture(&mut self, r: &TextureRecord) {
        use windows::core::Interface;
        let resource = r.resource as crate::object::This;
        let Some((copy, twin)) = (!resource.is_null()).then(|| crate::resource::host_side(resource)).flatten() else {
            self.refused += 1;
            return;
        };
        // A texture of the layer's own (an object at a loaded handle,
        // `crate::resource::HostTexture::rest`): its uses move it.
        if copy.rest().is_some() {
            return;
        }
        let depth_unordered = crate::resource::depth_and_unordered(resource);
        let [before, after] = [0, 1].map(|i| side(r.layout[i], r.access[i], r.sync[i], depth_unordered));
        let at = match self.copies.iter().position(|c| std::sync::Arc::ptr_eq(c, &copy)) {
            Some(at) => at,
            None => {
                self.copies.push(copy.clone());
                self.copies.len() - 1
            }
        };
        if let Some(twin) = twin {
            let (emit_global, copy_dir) = twin_barrier_actions(r.layout[0], r.layout[1], r.flags);
            if emit_global || r.access.iter().any(|a| a & ACCESS_UNORDERED_ACCESS != 0) {
                // Keep explicit UAV access even if the guest layout is less specific.
                self.take(Global { sync: r.sync, access: r.access });
            }
            if let Some(into_twin) = copy_dir {
                self.twins.push((into_twin, at, twin, r.sub));
            }
        }
        self.textures.push(Texture {
            sync: [before.2, after.2],
            access: [before.1, after.1],
            layout: [before.0, after.0],
            resource: copy.texture.as_raw(),
            sub: r.sub,
            flags: r.flags,
        });
        self.says.push((at, written_layout(r.layout[1])));
    }

    fn keep(&mut self, g: Global) {
        self.orders_indirect |= g.orders_indirect();
        self.kept.push(g);
    }

    /// One entry of a group: kept, dropped, or made [`FULL`].
    fn take(&mut self, g: Global) {
        if !g.known() {
            #[cfg(feature = "diagnostics")]
            stats::add(stats::UNKNOWN_VALUES, 1);
            self.keep(FULL);
        } else if g.sync[0] == SYNC_NONE {
            self.dropped[0] += 1;
        } else if g.sync[1] == SYNC_NONE {
            self.dropped[1] += 1;
        } else {
            self.keep(g);
        }
    }
}

/// The ops line of a title call `(count, groups)` that [`read`] read into
/// `read`: each entry in the title's order, then what was kept, and what the
/// host was given (`recorded`).
#[cfg(feature = "diagnostics")]
pub(crate) fn describe(count: u32, groups: *const u8, read: &Read, recorded: &str) -> String {
    let mut text = String::from("title barriers:");
    if groups.is_null() || count > MOST_GROUPS {
        text.push_str(&format!(" {count} groups at {groups:?}: not read"));
    } else {
        // SAFETY: as in `read`.
        let groups = unsafe { std::slice::from_raw_parts(groups.cast::<Group>(), count as usize) };
        let mut first = true;
        for group in groups {
            let mut entry = |s: String| {
                text.push_str(if first { " " } else { "; " });
                text.push_str(&s);
                first = false;
            };
            match group.kind {
                _ if group.records.is_null() || group.count == 0 || group.count > MOST_RECORDS => {
                    entry(format!("group of type {} with {} records: not read", group.kind, group.count))
                }
                GROUP_BUFFER => {
                    // SAFETY: as in `read`.
                    let records = unsafe {
                        std::slice::from_raw_parts(group.records.cast::<BufferRecord>(), group.count as usize)
                    };
                    for r in records {
                        let range = if (r.offset, r.size) == (0, u64::MAX) {
                            String::new()
                        } else {
                            format!(" range {:#x}+{:#x}", r.offset, r.size)
                        };
                        entry(format!(
                            "buffer {:#x}{range} {}",
                            r.resource,
                            Global { sync: r.sync, access: r.access }.text()
                        ));
                    }
                }
                GROUP_TEXTURE => {
                    // SAFETY: as in `read`.
                    let records = unsafe {
                        std::slice::from_raw_parts(group.records.cast::<TextureRecord>(), group.count as usize)
                    };
                    for r in records {
                        let s = r.sub;
                        entry(format!(
                            "texture {:#x} sub {}+{} {}+{} plane {}+{} {} layout {}>{} flags {:#x}",
                            r.resource,
                            s[0],
                            s[1],
                            s[2],
                            s[3],
                            s[4],
                            s[5],
                            Global { sync: r.sync, access: r.access }.text(),
                            layout_name(r.layout[0]),
                            layout_name(r.layout[1]),
                            r.flags
                        ));
                    }
                }
                kind => entry(format!("group of unknown type {kind} with {} records", group.count)),
            }
        }
    }
    let widened = if read.widened > 0 {
        format!(" ({} given COMPUTE_SHADING / SHADER_RESOURCE for the clamp's read)", read.widened)
    } else {
        String::new()
    };
    let widened = if read.any_access > 0 {
        format!("{widened} ({} given any access: pairs no global barrier takes)", read.any_access)
    } else {
        widened
    };
    text.push_str(&format!(
        " -> {} global{widened}, {} dropped (SyncBefore NONE {}, SyncAfter NONE {}){}; {recorded}",
        read.kept.len(),
        read.dropped[0] + read.dropped[1],
        read.dropped[0],
        read.dropped[1],
        if read.orders_indirect { ", orders execute-indirect" } else { "" },
    ));
    text
}

/// A wait of the layer's own: what follows it, and why.
#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) enum Wait {
    /// After the clamp's dispatch, before the executions read its scratch
    /// (`crate::indirect`).
    ClampAfter,
    /// Before a copy on the card (`crate::list` `copy_owned`, the texture
    /// and buffer copies of memory the GPU owns).
    CopyBefore,
    /// Between the two copies through a list buffer of `copy_owned`.
    CopyBetween,
    /// After a copy on the card.
    CopyAfter,
    /// Before the byte dump's copies (`LARP_DUMP_DRAW_BYTES`).
    #[cfg(feature = "diagnostics")]
    Dump,
}

impl Wait {
    /// The global barrier it is: from the accesses that may have written
    /// what follows reads, to the access that follows.
    /// - After the clamp: its compute writes before; the fetch after.
    /// - Before a copy: earlier accesses, including copies and uploads
    ///   recorded outside this helper; the copy after, named by its sync.
    /// - Between the two copies through a list buffer: the first copy's
    ///   read of a range the second writes.
    /// - After a copy: its reads and writes before; anything after.
    /// - Before the dump's copies: anything before; the copies after.
    ///
    /// A global barrier whose access before is any (COMMON) has any after:
    /// D3D12 refuses another (the list does not close; vkd3d-proton takes
    /// it), so such a wait names what follows by its sync.
    fn global(self) -> Global {
        match self {
            Wait::ClampAfter => Global {
                sync: [SYNC_COMPUTE_SHADING, SYNC_EXECUTE_INDIRECT],
                access: [ACCESS_UNORDERED_ACCESS, ACCESS_INDIRECT_ARGUMENT],
            },
            Wait::CopyBefore => Global { sync: [SYNC_ALL, SYNC_COPY], access: [ACCESS_COMMON, ACCESS_COMMON] },
            Wait::CopyBetween => Global { sync: [SYNC_COPY, SYNC_COPY], access: [ACCESS_COPY_SOURCE, ACCESS_COPY_DEST] },
            Wait::CopyAfter => Global { sync: [SYNC_COPY, SYNC_ALL], access: [ACCESS_COPY_SOURCE | ACCESS_COPY_DEST, ACCESS_COMMON] },
            #[cfg(feature = "diagnostics")]
            Wait::Dump => Global { sync: [SYNC_ALL, SYNC_COPY], access: [ACCESS_COMMON, ACCESS_COMMON] },
        }
    }

    #[cfg(feature = "diagnostics")]
    fn name(self) -> &'static str {
        match self {
            Wait::ClampAfter => "after a clamp",
            Wait::CopyBefore => "before a copy on the card",
            Wait::CopyBetween => "between the copies through a list buffer",
            Wait::CopyAfter => "after a copy on the card",
            Wait::Dump => "before the dump's copies of the draw above",
        }
    }

    #[cfg(feature = "diagnostics")]
    fn site(self) -> usize {
        match self {
            Wait::ClampAfter => stats::SITE_CLAMP_AFTER,
            Wait::CopyBefore => stats::SITE_COPY_BEFORE,
            Wait::CopyBetween => stats::SITE_COPY_BETWEEN,
            Wait::CopyAfter => stats::SITE_COPY_AFTER,
            Wait::Dump => stats::SITE_DUMP,
        }
    }
}

/// Records the wait `wait` of the layer's own into `list`: its global
/// barrier ([`Wait::global`]).
pub(crate) fn wait(list: &HostList, wait: Wait) {
    list.noted_barrier();
    #[cfg(feature = "diagnostics")]
    {
        let line = || format!("wait (ours, {}): global {}", wait.name(), wait.global().text());
        if wait == Wait::Dump {
            // (Not the dump's draw's number for what follows.)
            crate::capture::keep_last_op(|| list.note_op(line));
        } else {
            list.note_op(line);
        }
        recorded(list, wait.site());
    }
    #[cfg(feature = "diagnostics")]
    crate::passes::by(wait.site());
    record(list.cmd7(), &[wait.global()], &[]);
}

/// Sanitizes an enhanced-barrier `D3D12_BARRIER_SYNC` mask for a
/// `D3D12_COMMAND_LIST_TYPE_COMPUTE` command list (`LARP_ASYNC_COMPUTE=1`),
/// using the exact Windows SDK `D3D12_BARRIER_SYNC_*` bit values.
fn compute_sync(sync: u32) -> u32 {
    use windows::Win32::Graphics::Direct3D12::*;
    const VALID: u32 = (D3D12_BARRIER_SYNC_ALL.0
        | D3D12_BARRIER_SYNC_COMPUTE_SHADING.0
        | D3D12_BARRIER_SYNC_RAYTRACING.0
        | D3D12_BARRIER_SYNC_COPY.0
        | D3D12_BARRIER_SYNC_EXECUTE_INDIRECT.0
        | D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO.0
        | D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW.0
        | D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE.0
        | D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE.0
        | D3D12_BARRIER_SYNC_SPLIT.0) as u32;
    if sync == SYNC_NONE || sync == SYNC_ALL {
        return sync;
    }
    let kept = sync & VALID;
    if kept & SYNC_ALL != 0 {
        return SYNC_ALL;
    }
    if sync & !VALID != 0 {
        kept | SYNC_COMPUTE_SHADING
    } else {
        kept
    }
}

/// Enhanced Barriers access/sync table. Widen an insufficient scope
/// rather than discarding an access required by the consumer.
fn covering_sync(sync: u32, access: u32) -> u32 {
    use windows::Win32::Graphics::Direct3D12::*;
    if matches!(sync, SYNC_ALL | SYNC_NONE) || sync == D3D12_BARRIER_SYNC_SPLIT.0 as u32 {
        return sync;
    }
    const RAY: u32 = D3D12_BARRIER_SYNC_RAYTRACING.0 as u32;
    const BUILD: u32 = D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE.0 as u32;
    const EMIT: u32 = D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO.0 as u32;
    const CLEAR: u32 = D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW.0 as u32;
    const AS: u32 = RAY | BUILD | SYNC_COMPUTE_SHADING
        | D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE.0 as u32;
    let missing = |bits: u32, allowed: u32| access & bits != 0 && sync & allowed == 0;
    if missing(ACCESS_COPY_SOURCE | ACCESS_COPY_DEST, SYNC_COPY)
        || missing(ACCESS_INDIRECT_ARGUMENT, SYNC_EXECUTE_INDIRECT)
        || missing(ACCESS_UNORDERED_ACCESS, SYNC_COMPUTE_SHADING | RAY | CLEAR | EMIT)
        || missing(ACCESS_SHADER_RESOURCE, SYNC_COMPUTE_SHADING | RAY | BUILD)
        || missing(D3D12_BARRIER_ACCESS_CONSTANT_BUFFER.0 as u32, SYNC_COMPUTE_SHADING)
        || missing(D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ.0 as u32, AS | EMIT)
        || missing(D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE.0 as u32, AS)
    {
        SYNC_ALL
    } else {
        sync
    }
}

/// Sanitizes one `(sync, access)` side of a global barrier for a
/// `D3D12_COMMAND_LIST_TYPE_COMPUTE` command list (`LARP_ASYNC_COMPUTE=1`),
/// using the exact Windows SDK `D3D12_BARRIER_ACCESS_*` bit values.
fn compute_global_side(sync: u32, access: u32) -> (u32, u32) {
    use windows::Win32::Graphics::Direct3D12::*;
    let sync = compute_sync(sync);
    if sync == SYNC_NONE || access == ACCESS_NO_ACCESS {
        return (sync, ACCESS_NO_ACCESS);
    }
    const VALID: u32 = (D3D12_BARRIER_ACCESS_CONSTANT_BUFFER.0
        | D3D12_BARRIER_ACCESS_UNORDERED_ACCESS.0
        | D3D12_BARRIER_ACCESS_SHADER_RESOURCE.0
        | D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT.0
        | D3D12_BARRIER_ACCESS_COPY_DEST.0
        | D3D12_BARRIER_ACCESS_COPY_SOURCE.0
        | D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ.0
        | D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE.0) as u32;
    if access == ACCESS_COMMON {
        return (sync, ACCESS_COMMON);
    }
    let kept = access & VALID;
    if kept == 0 {
        // Purely graphics-stage access (e.g. RENDER_TARGET / DEPTH_STENCIL):
        // drop to NONE/NO_ACCESS rather than emitting ACCESS_COMMON on compute.
        (SYNC_NONE, ACCESS_NO_ACCESS)
    } else {
        (covering_sync(sync, kept), kept)
    }
}

/// Sanitizes an enhanced-barrier `D3D12_BARRIER_LAYOUT` value for a
/// `D3D12_COMMAND_LIST_TYPE_COMPUTE` command list. Maps `DIRECT_QUEUE_*`
/// layouts to queue-agnostic equivalents so textures shared across DIRECT and
/// COMPUTE queues stay valid on both queues.
fn compute_layout(layout: u32) -> u32 {
    use windows::Win32::Graphics::Direct3D12::*;
    const DQ_COMMON: u32 = D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COMMON.0 as u32;
    const DQ_GENERIC_READ: u32 = D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_GENERIC_READ.0 as u32;
    const DQ_UAV: u32 = D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS.0 as u32;
    const DQ_SRV: u32 = D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_SHADER_RESOURCE.0 as u32;
    const DQ_COPY_SRC: u32 = D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_SOURCE.0 as u32;
    const DQ_COPY_DST: u32 = D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_DEST.0 as u32;
    const CQ_COMMON: u32 = D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COMMON.0 as u32;
    const CQ_GENERIC_READ: u32 = D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_GENERIC_READ.0 as u32;
    const CQ_UAV: u32 = D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS.0 as u32;
    const CQ_SRV: u32 = D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_SHADER_RESOURCE.0 as u32;
    const CQ_COPY_SRC: u32 = D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COPY_SOURCE.0 as u32;
    const CQ_COPY_DST: u32 = D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COPY_DEST.0 as u32;
    match layout {
        LAYOUT_UNDEFINED
        | LAYOUT_COMMON
        | LAYOUT_GENERIC_READ
        | LAYOUT_UNORDERED_ACCESS
        | LAYOUT_SHADER_RESOURCE
        | LAYOUT_COPY_SOURCE
        | LAYOUT_COPY_DEST
        | CQ_COMMON
        | CQ_GENERIC_READ
        | CQ_UAV
        | CQ_SRV
        | CQ_COPY_SRC
        | CQ_COPY_DST => layout,
        DQ_COMMON => LAYOUT_COMMON,
        DQ_GENERIC_READ => LAYOUT_GENERIC_READ,
        DQ_UAV => LAYOUT_UNORDERED_ACCESS,
        DQ_SRV => LAYOUT_SHADER_RESOURCE,
        DQ_COPY_SRC => LAYOUT_COPY_SOURCE,
        DQ_COPY_DST => LAYOUT_COPY_DEST,
        // Graphics-only layouts (RENDER_TARGET, DEPTH_STENCIL_*, RESOLVE_*, etc.)
        _ => LAYOUT_COMMON,
    }
}

/// Sanitizes one `(sync, access, layout)` side of a texture barrier for a
/// `D3D12_COMMAND_LIST_TYPE_COMPUTE` command list so every `(sync, access, layout)`
/// combination satisfies D3D12 Enhanced Barrier validation rules.
fn compute_texture_side(sync: u32, access: u32, layout: u32) -> (u32, u32, u32) {
    use windows::Win32::Graphics::Direct3D12::*;
    const CQ_COMMON: u32 = D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COMMON.0 as u32;
    const CQ_GENERIC_READ: u32 = D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_GENERIC_READ.0 as u32;
    const CQ_UAV: u32 = D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS.0 as u32;
    const CQ_SRV: u32 = D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_SHADER_RESOURCE.0 as u32;
    const CQ_COPY_SRC: u32 = D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COPY_SOURCE.0 as u32;
    const CQ_COPY_DST: u32 = D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COPY_DEST.0 as u32;
    let layout = compute_layout(layout);
    if layout == LAYOUT_UNDEFINED {
        return (UNDEFINED_SYNC, ACCESS_NO_ACCESS, LAYOUT_UNDEFINED);
    }
    let layout_mask = match layout {
        LAYOUT_COMMON => ACCESS_SHADER_RESOURCE | ACCESS_COPY_DEST | ACCESS_COPY_SOURCE,
        CQ_COMMON => ACCESS_UNORDERED_ACCESS | ACCESS_SHADER_RESOURCE | ACCESS_COPY_DEST | ACCESS_COPY_SOURCE,
        LAYOUT_GENERIC_READ | CQ_GENERIC_READ => ACCESS_SHADER_RESOURCE | ACCESS_COPY_SOURCE,
        LAYOUT_UNORDERED_ACCESS | CQ_UAV => ACCESS_UNORDERED_ACCESS,
        LAYOUT_SHADER_RESOURCE | CQ_SRV => ACCESS_SHADER_RESOURCE,
        LAYOUT_COPY_SOURCE | CQ_COPY_SRC => ACCESS_COPY_SOURCE,
        LAYOUT_COPY_DEST | CQ_COPY_DST => ACCESS_COPY_DEST,
        _ => 0,
    };
    let is_common_layout = matches!(layout, LAYOUT_COMMON | CQ_COMMON);
    let sync = compute_sync(sync);
    if sync == SYNC_NONE || access == ACCESS_NO_ACCESS {
        let fallback_access = if is_common_layout || layout_mask == 0 { ACCESS_COMMON } else { layout_mask };
        return (SYNC_ALL, fallback_access, layout);
    }
    if access == ACCESS_COMMON {
        return if is_common_layout {
            (sync, ACCESS_COMMON, layout)
        } else {
            (covering_sync(sync, layout_mask), layout_mask, layout)
        };
    }
    // Keep the actual layout and flush all accesses when collapsing a
    // graphics layout to COMMON, including UAV in a mixed input mask.
    if layout == LAYOUT_COMMON && access & ACCESS_UNORDERED_ACCESS != 0 {
        return (SYNC_ALL, ACCESS_COMMON, layout);
    }
    let kept = access & layout_mask;
    if kept != 0 {
        (covering_sync(sync, kept), kept, layout)
    } else if is_common_layout {
        (sync, ACCESS_COMMON, layout)
    } else {
        (SYNC_ALL, if layout_mask == 0 { ACCESS_COMMON } else { layout_mask }, layout)
    }
}

fn sanitize_compute_global(b: &Global) -> Option<Global> {
    let (sb, ab) = compute_global_side(b.sync[0], b.access[0]);
    let (sa, aa) = compute_global_side(b.sync[1], b.access[1]);
    if sb == SYNC_NONE && sa == SYNC_NONE {
        return None;
    }
    if ab == ACCESS_NO_ACCESS || aa == ACCESS_NO_ACCESS {
        // A global barrier has no individual subresource to deactivate. Keep
        // the surviving dependency and cover the missing scope conservatively.
        // COMMON on both sides follows the same rule as Read::host_access.
        let sync = [sb, sa].map(|s| if s == SYNC_NONE { SYNC_ALL } else { s });
        return Some(Global { sync, access: [ACCESS_COMMON; 2] });
    }
    Some(Global { sync: [sb, sa], access: [ab, aa] })
}

fn sanitize_compute_texture(b: &Texture) -> Option<Texture> {
    let (sb, ab, lb) = compute_texture_side(b.sync[0], b.access[0], b.layout[0]);
    let (sa, aa, la) = compute_texture_side(b.sync[1], b.access[1], b.layout[1]);
    if sb == SYNC_NONE && sa == SYNC_NONE && lb == la {
        return None;
    }
    Some(Texture { sync: [sb, sa], access: [ab, aa], layout: [lb, la], ..*b })
}

/// Queue-specific UAV / COMMON enhanced-barrier layout values that may touch a
/// depth texture's colour twin alongside generic `UNORDERED_ACCESS` / `COMMON`.
fn layout_touches_twin(layout: u32) -> bool {
    matches!(
        layout,
        LAYOUT_COMMON
            | LAYOUT_UNORDERED_ACCESS
            | LAYOUT_DIRECT_COMMON
            | LAYOUT_DIRECT_UNORDERED_ACCESS
            | LAYOUT_COMPUTE_COMMON
            | LAYOUT_COMPUTE_UNORDERED_ACCESS
    )
}

/// Pure decision helper for a depth-twin texture barrier (`RZ-GPU-01`, adapted
/// from `skuza-oss/vodka`, GPL-3.0-or-later): returns `(emit_global, twin_copy)`
/// where `twin_copy` is `Some(true)` for `twin_in`, `Some(false)` for `twin_out`,
/// or `None` when non-UAV, `UNDEFINED`, or `BARRIER_FLAG_DISCARD`.
fn twin_barrier_actions(from: u32, to: u32, flags: u32) -> (bool, Option<bool>) {
    let emit_global = layout_touches_twin(from) || layout_touches_twin(to);
    let discarded = flags == BARRIER_FLAG_DISCARD;
    let copy = if to == LAYOUT_UNORDERED_ACCESS
        && !discarded
        && !matches!(from, LAYOUT_UNORDERED_ACCESS | LAYOUT_UNDEFINED)
    {
        Some(true)
    } else if from == LAYOUT_UNORDERED_ACCESS
        && !discarded
        && !matches!(to, LAYOUT_UNORDERED_ACCESS | LAYOUT_UNDEFINED)
    {
        Some(false)
    } else {
        None
    };
    (emit_global, copy)
}

fn has_split(g: Global) -> bool {
    g.sync.iter().any(|&s| s & SYNC_SPLIT != 0)
}

/// Expands aggregate D3D12 enhanced-barrier sync scopes (`DRAW`, `ALL_SHADING`)
/// to their constituent scopes (`RZ-GPU-02`, adapted from OceanDrive / Vodka).
fn expand_sync(s: u32) -> u32 {
    let mut bits = s;
    if s & SYNC_DRAW != 0 {
        bits |= SYNC_INDEX_INPUT
            | SYNC_VERTEX_SHADING
            | SYNC_PIXEL_SHADING
            | SYNC_DEPTH_STENCIL
            | SYNC_RENDER_TARGET;
    }
    if s & SYNC_ALL_SHADING != 0 {
        bits |= SYNC_VERTEX_SHADING | SYNC_PIXEL_SHADING | SYNC_COMPUTE_SHADING;
    }
    bits
}

fn sync_covers(a: u32, b: u32) -> bool {
    a & SYNC_ALL != 0 || expand_sync(a) & expand_sync(b) == expand_sync(b)
}

fn access_covers(a: u32, b: u32) -> bool {
    a == b
        || (a == ACCESS_COMMON && b != ACCESS_NO_ACCESS)
        || (a != ACCESS_NO_ACCESS && b != ACCESS_NO_ACCESS && b != ACCESS_COMMON && a & b == b)
}

fn merge_access(a: u32, b: u32) -> u32 {
    if a == ACCESS_COMMON || b == ACCESS_COMMON { ACCESS_COMMON } else { a | b }
}

/// Combine synchronization scopes only inside one run. A split half,
/// no-access side or absent synchronization always terminates that run.
/// Do not move FULL to the front of a batch. No temporary allocation.
fn dedup_globals(kept: &mut Vec<Global>) {
    if kept.len() < 2 {
        return;
    }
    let boundary = |g: Global| has_split(g) || g.access.contains(&ACCESS_NO_ACCESS) || g.sync.contains(&SYNC_NONE);
    let covers = |a: Global, b: Global| {
        sync_covers(a.sync[0], b.sync[0])
            && sync_covers(a.sync[1], b.sync[1])
            && access_covers(a.access[0], b.access[0])
            && access_covers(a.access[1], b.access[1])
    };
    let (mut start, mut end) = (0, 0);
    for read in 0..kept.len() {
        let g = kept[read];
        if boundary(g) {
            kept[end] = g;
            end += 1;
            start = end;
            continue;
        }
        if kept[start..end].iter().any(|&old| covers(old, g)) {
            continue;
        }
        let mut next = g;
        while end > start {
            let prev = kept[end - 1];
            if covers(next, prev) {
                end -= 1;
                continue;
            }
            // Only join an adjacent pair. Require a common side so we
            // never introduce dependencies between two distinct pairs.
            if prev.sync != next.sync || (prev.access[0] != next.access[0] && prev.access[1] != next.access[1]) {
                break;
            }
            let candidate = Global {
                sync: next.sync,
                access: [0, 1].map(|i| merge_access(prev.access[i], next.access[i])),
            };
            if !candidate.global_takes() {
                break;
            }
            next = candidate;
            end -= 1;
        }
        kept[end] = next;
        end += 1;
    }
    kept.truncate(end);
}

fn texture_ordering_boundary(t: &Texture) -> bool {
    t.flags != 0
        || t.layout.contains(&LAYOUT_UNDEFINED)
        || t.access.contains(&ACCESS_NO_ACCESS)
        || t.sync.iter().any(|s| s & SYNC_SPLIT != 0)
}

/// Joins two consecutive identical-state texture transitions whose subresource
/// rectangles are contiguous along exactly one axis (mip or slice), never
/// touching flat indices (`WHOLE` / `sub[1] == 0`) or ordering boundaries.
fn adjacent_transition(a: &Texture, b: &Texture) -> Option<Texture> {
    if a.resource != b.resource
        || a.sync != b.sync
        || a.layout != b.layout
        || a.access != b.access
        || texture_ordering_boundary(a)
        || b.flags != 0
        || a.sub[4..] != b.sub[4..]
        || a.sub[5] == 0
    {
        return None;
    }
    let mut joined = *a;
    let mut extended = false;
    for i in [0, 2] {
        let (x, n, y, m) = (a.sub[i], a.sub[i + 1], b.sub[i], b.sub[i + 1]);
        if n == 0 || m == 0 {
            return None;
        }
        if (x, n) == (y, m) {
            continue;
        }
        if extended || x.checked_add(n)? != y {
            return None;
        }
        y.checked_add(m)?;
        joined.sub[i + 1] = n.checked_add(m)?;
        extended = true;
    }
    extended.then_some(joined)
}

/// Collapses contiguous mip/slice transition runs in place (`RZ-GPU-02`).
fn transition_runs(textures: &[Texture]) -> std::borrow::Cow<'_, [Texture]> {
    use std::borrow::Cow;
    if textures.len() <= 1 {
        return Cow::Borrowed(textures);
    }
    let Some(start) = textures.windows(2).position(|w| adjacent_transition(&w[0], &w[1]).is_some()) else {
        return Cow::Borrowed(textures);
    };
    let mut runs = Vec::with_capacity(textures.len());
    runs.extend_from_slice(&textures[..=start]);
    for &texture in &textures[start + 1..] {
        let mut next = texture;
        while let Some(joined) = runs.last().and_then(|tail| adjacent_transition(tail, &next)) {
            runs.pop();
            next = joined;
        }
        runs.push(next);
    }
    Cow::Owned(runs)
}

/// `D3D12_BUFFER_BARRIER` in the layout `ID3D12GraphicsCommandList7::Barrier` reads.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct Buffer {
    sync: [u32; 2],
    access: [u32; 2],
    resource: *mut core::ffi::c_void,
    offset: u64,
    size: u64,
}

const _: () = {
    use std::mem::{align_of, offset_of, size_of};
    assert!(size_of::<Buffer>() == size_of::<D3D12_BUFFER_BARRIER>());
    assert!(align_of::<Buffer>() == align_of::<D3D12_BUFFER_BARRIER>());
    assert!(offset_of!(Buffer, sync) == offset_of!(D3D12_BUFFER_BARRIER, SyncBefore));
    assert!(offset_of!(Buffer, access) == offset_of!(D3D12_BUFFER_BARRIER, AccessBefore));
    assert!(offset_of!(Buffer, resource) == offset_of!(D3D12_BUFFER_BARRIER, pResource));
    assert!(offset_of!(Buffer, offset) == offset_of!(D3D12_BUFFER_BARRIER, Offset));
    assert!(offset_of!(Buffer, size) == offset_of!(D3D12_BUFFER_BARRIER, Size));
};

fn record_buffers(list: &ID3D12GraphicsCommandList7, barriers: &[Buffer]) {
    let group = D3D12_BARRIER_GROUP {
        Type: D3D12_BARRIER_TYPE_BUFFER,
        NumBarriers: barriers.len() as u32,
        Anonymous: D3D12_BARRIER_GROUP_0 { pBufferBarriers: barriers.as_ptr().cast() },
    };
    // SAFETY: `Buffer` matches `D3D12_BUFFER_BARRIER` (asserted above). Callers
    // hold the referenced resources and the slice alive across this call on an
    // open command list.
    unsafe { list.Barrier(&[group]) };
}

/// The verify counter of a host list (`crate::direct`): the buffer barriers
/// around zeroing it from a buffer of zeros nothing writes (before the first
/// verify dispatch of a recording) and around copying it into the list's
/// read-back buffer (at the list's close). `ever`: an earlier recording
/// accessed the counter (its dispatches' atomics and the copy out) and the
/// read-back buffer (the copy in). Only dispatches write the counter, by
/// unordered access; the CPU reads the read-back buffer after the list's
/// submission has run, which no barrier orders.
fn direct_check_zero_barriers(counter: *mut core::ffi::c_void, ever: bool) -> [Buffer; 2] {
    let before = if ever {
        ([SYNC_COMPUTE_SHADING | SYNC_COPY, SYNC_COPY], [ACCESS_UNORDERED_ACCESS | ACCESS_COPY_SOURCE, ACCESS_COPY_DEST])
    } else {
        ([SYNC_NONE, SYNC_COPY], [ACCESS_NO_ACCESS, ACCESS_COPY_DEST])
    };
    let barrier = |(sync, access): ([u32; 2], [u32; 2])| Buffer { sync, access, resource: counter, offset: 0, size: u64::MAX };
    [
        barrier(before),
        barrier(([SYNC_COPY, SYNC_COMPUTE_SHADING], [ACCESS_COPY_DEST, ACCESS_UNORDERED_ACCESS])),
    ]
}

/// [`direct_check_zero_barriers`]' companion: before the copy of the counter
/// into the read-back buffer.
fn direct_check_copy_barriers(
    counter: *mut core::ffi::c_void,
    back: *mut core::ffi::c_void,
    ever: bool,
) -> [Buffer; 2] {
    let back_before = if ever { ([SYNC_COPY, SYNC_COPY], [ACCESS_COPY_DEST, ACCESS_COPY_DEST]) } else { ([SYNC_NONE, SYNC_COPY], [ACCESS_NO_ACCESS, ACCESS_COPY_DEST]) };
    [
        Buffer {
            sync: [SYNC_COMPUTE_SHADING, SYNC_COPY],
            access: [ACCESS_UNORDERED_ACCESS, ACCESS_COPY_SOURCE],
            resource: counter,
            offset: 0,
            size: u64::MAX,
        },
        Buffer { sync: back_before.0, access: back_before.1, resource: back, offset: 0, size: u64::MAX },
    ]
}

/// Zeroes the first `bytes` of the verify counter `counter` of `list` from
/// `zeros` ([`direct_check_zero_barriers`]).
pub(crate) fn direct_check_zero(list: &HostList, counter: &ID3D12Resource, zeros: &ID3D12Resource, bytes: u64, ever: bool) {
    let [before, after] = direct_check_zero_barriers(counter.as_raw(), ever);
    record_buffers(list.cmd7(), &[before]);
    // SAFETY: an open list; live buffers of at least `bytes` bytes (the caller's).
    unsafe { list.cmd().CopyBufferRegion(counter, 0, zeros, 0, bytes) };
    record_buffers(list.cmd7(), &[after]);
}

/// Copies the first `bytes` of the verify counter `counter` of `list` into
/// its read-back buffer `back` ([`direct_check_copy_barriers`]).
pub(crate) fn direct_check_copy(list: &HostList, counter: &ID3D12Resource, back: &ID3D12Resource, bytes: u64, ever: bool) {
    let barriers = direct_check_copy_barriers(counter.as_raw(), back.as_raw(), ever);
    record_buffers(list.cmd7(), &barriers);
    // SAFETY: an open list; live buffers of at least `bytes` bytes (the caller's).
    unsafe { list.cmd().CopyBufferRegion(back, 0, counter, 0, bytes) };
}

fn card_copy_barriers_before(
    compute: bool,
    src: Option<*mut core::ffi::c_void>,
    dst: *mut core::ffi::c_void,
    dst_was_readable: bool,
) -> ([Buffer; 2], usize) {
    let shader_sync = if compute { SYNC_COMPUTE_SHADING } else { SYNC_ALL_SHADING };
    // Graphics root/table descriptors use DATA_STATIC_WHILE_SET_AT_EXECUTE, which
    // requires SYNC_DRAW on direct lists in addition to shader/compute stages.
    let dst_read_sync = if compute { SYNC_COMPUTE_SHADING } else { SYNC_DRAW | SYNC_ALL_SHADING };
    // Scope source waits strictly to GPU buffer writers (UAV shaders, ClearUAV,
    // prior copies) — never SYNC_ALL / ACCESS_COMMON, which drains graphics
    // RTV/DSV/OM/RT stages and flushes all caches on every snapshot copy.
    let writer_sync = shader_sync | SYNC_CLEAR_UAV | SYNC_COPY;
    let writer_access = ACCESS_UNORDERED_ACCESS | ACCESS_COPY_DEST;
    let mut barriers = [Buffer {
        sync: [0, 0],
        access: [0, 0],
        resource: std::ptr::null_mut(),
        offset: 0,
        size: u64::MAX,
    }; 2];
    let mut count = 0;
    if dst_was_readable {
        barriers[count] = Buffer {
            sync: [dst_read_sync, SYNC_COPY],
            access: [ACCESS_CONSTANT_BUFFER | ACCESS_SHADER_RESOURCE, ACCESS_COPY_DEST],
            resource: dst,
            offset: 0,
            size: u64::MAX,
        };
        count += 1;
    }
    if let Some(src) = src {
        barriers[count] = Buffer {
            sync: [writer_sync, SYNC_COPY],
            access: [writer_access, ACCESS_COPY_SOURCE],
            resource: src,
            offset: 0,
            size: u64::MAX,
        };
        count += 1;
    }
    (barriers, count)
}

fn card_copy_barriers_after(
    compute: bool,
    src: Option<*mut core::ffi::c_void>,
    dst: *mut core::ffi::c_void,
) -> ([Buffer; 2], usize) {
    let shader_sync = if compute { SYNC_COMPUTE_SHADING } else { SYNC_ALL_SHADING };
    let dst_read_sync = if compute { SYNC_COMPUTE_SHADING } else { SYNC_DRAW | SYNC_ALL_SHADING };
    // CopyBufferRegion only reads `src`; only subsequent GPU buffer writes need
    // WAR ordering after `SYNC_COPY`, never a full-GPU SYNC_ALL / ACCESS_COMMON stall.
    let writer_sync = shader_sync | SYNC_CLEAR_UAV | SYNC_COPY;
    let writer_access = ACCESS_UNORDERED_ACCESS | ACCESS_COPY_DEST;
    let mut barriers = [Buffer {
        sync: [SYNC_COPY, dst_read_sync],
        access: [ACCESS_COPY_DEST, ACCESS_CONSTANT_BUFFER | ACCESS_SHADER_RESOURCE],
        resource: dst,
        offset: 0,
        size: u64::MAX,
    }; 2];
    let mut count = 1;
    if let Some(src) = src {
        barriers[count] = Buffer {
            sync: [SYNC_COPY, writer_sync],
            access: [ACCESS_COPY_SOURCE, writer_access],
            resource: src,
            offset: 0,
            size: u64::MAX,
        };
        count += 1;
    }
    (barriers, count)
}

/// Scoped enhanced buffer barriers before copying a GPU shadow into the list's
/// private `card_constants` slab (`HostList::card_constants_at`, adapted from
/// `skuza-oss/vodka` `7e11294`, GPL-3.0-or-later).
///
/// Legacy `D3D12_RESOURCE_BARRIER_TYPE_UAV` only synchronizes UAV <-> UAV and
/// does not establish `SYNC_COPY` / `ACCESS_COPY_SOURCE` visibility after a
/// compute UAV write or ClearUAV.
pub(crate) fn card_copy_before(
    list: &HostList,
    src: Option<&ID3D12Resource>,
    dst: &ID3D12Resource,
    dst_was_readable: bool,
) {
    let (barriers, count) = card_copy_barriers_before(
        list.is_compute(),
        src.map(Interface::as_raw),
        dst.as_raw(),
        dst_was_readable,
    );
    if count > 0 {
        record_buffers(list.cmd7(), &barriers[..count]);
    }
}

/// Scoped enhanced buffer barriers after copying into the list's private
/// `card_constants` slab: makes the slab readable as a CBV/SRV and orders
/// subsequent GPU buffer writes to `src` after `SYNC_COPY` (WAR).
pub(crate) fn card_copy_after(
    list: &HostList,
    src: Option<&ID3D12Resource>,
    dst: &ID3D12Resource,
) {
    let (barriers, count) = card_copy_barriers_after(
        list.is_compute(),
        src.map(Interface::as_raw),
        dst.as_raw(),
    );
    record_buffers(list.cmd7(), &barriers[..count]);
}

/// Scoped enhanced buffer barriers before `CopyBufferRegion` in a submission
/// prelude for Enhanced-created source shadows (`Shadow::enhanced_barriers()`).
pub(crate) fn prelude_copy_before(
    list: &ID3D12GraphicsCommandList,
    compute: bool,
    sources: &[&ID3D12Resource],
) {
    if sources.is_empty() {
        return;
    }
    let list7 = list.cast::<ID3D12GraphicsCommandList7>().unwrap_or_else(|e| {
        crate::host::fail(format_args!("required prelude buffer barriers are unavailable ({e})"))
    });
    let shader_sync = if compute { SYNC_COMPUTE_SHADING } else { SYNC_ALL_SHADING };
    let writer_sync = shader_sync | SYNC_CLEAR_UAV | SYNC_COPY;
    let writer_access = ACCESS_UNORDERED_ACCESS | ACCESS_COPY_DEST;
    let barriers: Vec<Buffer> = sources
        .iter()
        .map(|src| Buffer {
            sync: [writer_sync, SYNC_COPY],
            access: [writer_access, ACCESS_COPY_SOURCE],
            resource: src.as_raw(),
            offset: 0,
            size: u64::MAX,
        })
        .collect();
    record_buffers(&list7, &barriers);
}

/// Public wrapper around [`record`] for flushing/coalescing buffered barriers.
pub(crate) fn record_raw(list7: &ID3D12GraphicsCommandList7, globals: &[Global], textures: &[Texture]) {
    if globals.is_empty() && textures.is_empty() {
        return;
    }
    record(list7, globals, textures);
}

/// One `Barrier` call of the global barriers `globals` and the texture
/// barriers `textures` (not both empty), a group of each kind there is.
fn record(list7: &ID3D12GraphicsCommandList7, globals: &[Global], textures: &[Texture]) {
    let on_compute = crate::queues::async_compute()
        && unsafe { list7.GetType() }
            == windows::Win32::Graphics::Direct3D12::D3D12_COMMAND_LIST_TYPE_COMPUTE;
    for b in textures {
        crate::r3diag::before(list7, b.resource as usize, b.layout, b.access, b.sync, b.sub);
    }
    if on_compute {
        let g: Vec<Global> = globals.iter().filter_map(sanitize_compute_global).collect();
        let t_san: Vec<Texture> = textures.iter().filter_map(sanitize_compute_texture).collect();
        let t = transition_runs(&t_san);
        for b in t.iter() {
            crate::r3diag::barrier(list7, b.resource as usize, b.layout, b.sub);
        }
        let mut groups = [D3D12_BARRIER_GROUP::default(), D3D12_BARRIER_GROUP::default()];
        let mut count = 0;
        if !g.is_empty() {
            groups[count] = D3D12_BARRIER_GROUP {
                Type: D3D12_BARRIER_TYPE_GLOBAL,
                NumBarriers: g.len() as u32,
                Anonymous: D3D12_BARRIER_GROUP_0 { pGlobalBarriers: g.as_ptr().cast() },
            };
            count += 1;
        }
        if !t.is_empty() {
            groups[count] = D3D12_BARRIER_GROUP {
                Type: D3D12_BARRIER_TYPE_TEXTURE,
                NumBarriers: t.len() as u32,
                Anonymous: D3D12_BARRIER_GROUP_0 { pTextureBarriers: t.as_ptr().cast() },
            };
            count += 1;
        }
        if count > 0 {
            // SAFETY: an open compute list; `g` and `t` outlive the call.
            unsafe { list7.Barrier(&groups[..count]) };
        }
        return;
    }
    let runs = transition_runs(textures);
    let textures = runs.as_ref();
    for b in textures {
        crate::r3diag::barrier(list7, b.resource as usize, b.layout, b.sub);
    }
    let mut groups = [D3D12_BARRIER_GROUP::default(), D3D12_BARRIER_GROUP::default()];
    let mut count = 0;
    if !globals.is_empty() {
        groups[count] = D3D12_BARRIER_GROUP {
            Type: D3D12_BARRIER_TYPE_GLOBAL,
            NumBarriers: globals.len() as u32,
            Anonymous: D3D12_BARRIER_GROUP_0 { pGlobalBarriers: globals.as_ptr().cast() },
        };
        count += 1;
    }
    if !textures.is_empty() {
        groups[count] = D3D12_BARRIER_GROUP {
            Type: D3D12_BARRIER_TYPE_TEXTURE,
            NumBarriers: textures.len() as u32,
            Anonymous: D3D12_BARRIER_GROUP_0 { pTextureBarriers: textures.as_ptr().cast() },
        };
        count += 1;
    }
    // SAFETY: an open list; `Global` has `D3D12_GLOBAL_BARRIER`'s layout
    // and `Texture` `D3D12_TEXTURE_BARRIER`'s, the barriers outlive the
    // call, and the textures they borrow are held by the caller.
    unsafe { list7.Barrier(&groups[..count]) };
}

/// A title call `(count, groups)` on `list`: read, and recorded as one
/// `Barrier` call of its buffer entries as global barriers (those
/// ordering execute-indirect widened for the clamp's read,
/// [`Read::widen`]) and its texture entries as texture barriers (nothing
/// when no entry is left), with the copies of depth textures' twins ahead
/// of and behind it ([`Read::twins`]). The list is told what the entries
/// say of each texture (`HostList::stated`). Whether an entry orders
/// execute-indirect after it.
pub(crate) fn title_groups(this: crate::object::This, count: u32, groups: *const u8) -> bool {
    thread_local! {
        static READ: std::cell::RefCell<Read> = Default::default();
    }
    READ.with_borrow_mut(|read| {
        self::read(count, groups, read);
        read.widen();
        read.host_access();
        read.dedup_kept();
        let Some(list) = crate::list::recording_host(this) else { return false };
        #[cfg(feature = "diagnostics")]
        list.note_op(|| {
            let recorded = if read.kept.is_empty() && read.textures.is_empty() {
                "nothing recorded".to_owned()
            } else {
                format!(
                    "one Barrier call of {} global and {} texture barriers ({} twins given their depth textures, {} depth textures their twins)",
                    read.kept.len(),
                    read.textures.len(),
                    read.twins.iter().filter(|t| t.0).count(),
                    read.twins.iter().filter(|t| !t.0).count(),
                )
            };
            describe(count, groups, read, &recorded)
        });
        #[cfg(feature = "diagnostics")]
        stated(&list, read);
        let is_compute = list.is_compute();
        let copy_out = |target: &HostList| {
            for (_, at, twin, sub) in read.twins.iter().filter(|t| !t.0) {
                target.twin_out(&read.copies[*at], twin, *sub);
            }
        };
        // At UAV exit the actual depth plane is still COMMON. The consumer
        // transition must be on the continuation, after the graphics draw.
        let list = if is_compute && read.twins.iter().any(|(into, _, twin, _)| !into && twin.plane.is_some()) {
            crate::list::bridge_planes(this, copy_out);
            crate::list::recording_host(this).expect("compute continuation")
        } else {
            copy_out(&list);
            list
        };
        for (texture, &(at, says)) in read.textures.iter().zip(&read.says) {
            let after = if is_compute { compute_layout(texture.layout[1]) } else { texture.layout[1] };
            let copy = &read.copies[at];
            let depth = !is_compute && depth_entry(texture, copy.shape(), copy.flags());
            list.stated(copy, texture.sub, after, says, depth);
        }
        if !(read.kept.is_empty() && read.textures.is_empty()) {
            if !read.kept.is_empty() {
                list.noted_barrier();
            }
            #[cfg(feature = "diagnostics")]
            crate::passes::by(stats::SITE_TITLE);
            if !(read.twins.is_empty() && list.try_buffer_barriers(&read.kept, &read.textures)) {
                record(list.cmd7(), &read.kept, &read.textures);
            }
            #[cfg(feature = "diagnostics")]
            recorded(&list, stats::SITE_TITLE);
        }
        for (_, at, twin, sub) in read.twins.iter().filter(|t| t.0) {
            list.twin_in(&read.copies[*at], twin, *sub);
        }
        // (The list holds the textures from here: `HostList::stated`.)
        read.textures.clear();
        read.copies.clear();
        read.twins.clear();
        read.orders_indirect
    })
}

/// A legacy transition of the title's (`ResourceBarrier`) of title texture
/// `resource` from state `before` to `after`, of one subresource or all
/// (`u32::MAX`): the texture barrier between the layouts the specification
/// gives the two states, with every access either holds, recorded as a
/// title entry is ([`title_groups`]). A title texture is driven by
/// enhanced barriers alone.
pub(crate) fn title_transition(this: crate::object::This, resource: usize, subresource: u32, before: u32, after: u32) {
    title_transitions(this, &[(resource, subresource, before, after)]);
}

/// Batched legacy transitions of title textures from one `ResourceBarrier` call,
/// emitted as a single enhanced `Barrier` call via [`title_groups`].
pub(crate) fn title_transitions(this: crate::object::This, entries: &[(usize, u32, u32, u32)]) {
    if entries.is_empty() {
        return;
    }
    let make = |&(resource, subresource, before, after): &(usize, u32, u32, u32)| TextureRecord {
        sync: [SYNC_ALL, SYNC_ALL],
        access: [ACCESS_COMMON, ACCESS_COMMON],
        layout: [state_layout(before), state_layout(after)],
        resource,
        sub: [subresource, 0, 0, 0, 0, 0],
        flags: 0,
        _pad: 0,
    };
    const STACK: usize = 16;
    if entries.len() <= STACK {
        let mut records = [TextureRecord {
            sync: [0; 2],
            access: [0; 2],
            layout: [0; 2],
            resource: 0,
            sub: [0; 6],
            flags: 0,
            _pad: 0,
        }; STACK];
        for (dst, entry) in records.iter_mut().zip(entries) {
            *dst = make(entry);
        }
        let group = Group {
            kind: GROUP_TEXTURE,
            count: entries.len() as u32,
            records: records.as_ptr().cast(),
        };
        title_groups(this, 1, std::ptr::from_ref(&group).cast());
    } else {
        let records: Vec<TextureRecord> = entries.iter().map(make).collect();
        let group = Group {
            kind: GROUP_TEXTURE,
            count: records.len() as u32,
            records: records.as_ptr().cast(),
        };
        title_groups(this, 1, std::ptr::from_ref(&group).cast());
    }
}

/// The title's wait for earlier work (pipeline sync 0x420) on `list`: a
/// global barrier ALL / COMMON to ALL / COMMON.
pub(crate) fn sync_wait(list: &HostList) {
    list.noted_barrier();
    #[cfg(feature = "diagnostics")]
    crate::passes::by(stats::SITE_SYNC);
    if !list.try_buffer_barriers(&[FULL], &[]) {
        record(list.cmd7(), &[FULL], &[]);
    }
    #[cfg(feature = "diagnostics")]
    recorded(list, stats::SITE_SYNC);
}

/// The title's wait for earlier work as [`sync_wait`] records it, into
/// `list`, a list of ours; the error of its cast to
/// `ID3D12GraphicsCommandList7` if that fails (the host device's lists
/// have the interface, `crate::host` `enhanced_barriers`).
pub(crate) fn sync_on(list: &ID3D12GraphicsCommandList) -> windows::core::Result<()> {
    record(&list.cast()?, &[FULL], &[]);
    Ok(())
}

/// What `crate::barriers` keeps of a host list's draws and barrier calls
/// (`crate::host::HostList::barrier_marks`), for the list numbered `id`
/// ([`HostList::id`]): taken anew when the number is not the list's now.
#[cfg(feature = "diagnostics")]
#[derive(Default)]
pub(crate) struct Marks {
    id: u64,
    /// A key of the target set of the list's last draw, and the barrier
    /// calls recorded since ([`drawn`]).
    targets: u64,
    since_draw: u32,
    /// Barrier calls of any kind recorded into the list ([`recorded`],
    /// [`other_barrier`]).
    calls: u64,
    /// The title's barrier calls ordering execute-indirect after them, and
    /// its syncs 0x420 ([`title_ordered_indirect`]).
    ordering: u64,
    /// The layout the title's barriers in this list last stated of each
    /// texture they named ([`stated`]): of the whole texture, or none where
    /// its last entry named a range of subresources.
    stated: std::collections::HashMap<usize, Option<u32>>,
    /// The uses in this list of textures no barrier of the list had named,
    /// each its texture, the host state the use needs and the use's place
    /// in the code: counted when the list is submitted ([`submitted`]).
    pending: Vec<(usize, u32, (&'static str, u32))>,
}

#[cfg(feature = "diagnostics")]
fn marks(list: &HostList) -> std::sync::MutexGuard<'_, Marks> {
    let mut marks = list.barrier_marks();
    let id = list.id();
    if marks.id != id {
        *marks = Marks { id, ..Default::default() };
    }
    marks
}

/// Diagnostics: the layouts a title call states of its textures are kept
/// for the list ([`Marks::stated`]), for [`used`] and
/// [`submitted`]. (A texture a call names both whole and by a range counts
/// as named by the range: the call's order between the two is not kept.)
#[cfg(feature = "diagnostics")]
fn stated(list: &HostList, read: &Read) {
    if read.told.is_empty() && read.ranged_named.is_empty() {
        return;
    }
    let mut marks = marks(list);
    for &(resource, after) in &read.told {
        marks.stated.insert(resource, Some(after));
    }
    for &resource in &read.ranged_named {
        marks.stated.insert(resource, None);
    }
}

/// The host states a texture in layout `layout` (a `D3D12_BARRIER_LAYOUT`)
/// may be used in, by the enhanced barriers specification's table of the
/// accesses each layout is compatible with: shader reads 0x40 | 0x80, depth
/// read 0x20 and write 0x10, render target 0x4, unordered access 0x8, copy
/// destination 0x400 and source 0x800, resolve destination 0x1000 and
/// source 0x2000; as the host has the title's layout ([`side`]). A layout
/// not in the table holds none.
#[cfg(feature = "diagnostics")]
fn layout_holds(layout: u32) -> u32 {
    const SHADER: u32 = 0x40 | 0x80;
    match layout {
        // COMMON; GENERIC_READ.
        0 => SHADER | 0x400 | 0x800,
        1 => SHADER | 0x800,
        // RENDER_TARGET, UNORDERED_ACCESS, DEPTH_STENCIL_WRITE and _READ,
        // SHADER_RESOURCE, COPY_SOURCE, COPY_DEST, RESOLVE_SOURCE and _DEST.
        2 => 0x4,
        3 => 0x8,
        4 => 0x10 | 0x20,
        5 => 0x20,
        // (GENERIC_READ on the host, [`side`].)
        6 => SHADER | 0x800,
        7 => 0x800,
        8 => 0x400,
        9 => 0x2000,
        10 => 0x1000,
        // The back buffer handed to the display: the common layout on the
        // host ([`side`]).
        31 => SHADER | 0x400 | 0x800,
        // The direct queue's COMMON, GENERIC_READ, UNORDERED_ACCESS,
        // SHADER_RESOURCE, COPY_SOURCE, COPY_DEST.
        18 => SHADER | 0x400 | 0x800 | 0x8,
        19 => SHADER | 0x800 | 0x20 | 0x2000,
        20 => 0x8,
        21 => SHADER,
        22 => 0x800,
        23 => 0x400,
        _ => 0,
    }
}

/// Diagnostics: a command of the title's in `list` uses title texture
/// `resource` in a way that needs host state `wanted` (the legacy state of
/// the use: a target, a depth target read or written, a shader's read or
/// unordered access, a copy's or resolve's side), at `at` in the code.
/// Counted by what the title's own barriers said of the texture
/// ([`stats::Moved`]): the layer records no layout change for the use, so
/// the layout the title states must hold it. With a barrier of the texture
/// in the list already, by that; else when the list is submitted
/// ([`submitted`]), by the barriers of the lists submitted before it: the
/// title states a list's first use of a texture in a list of its own,
/// recorded when the lists are submitted and submitted ahead of them
/// (`gctx_barrier_record_transition`'s first uses).
#[cfg(feature = "diagnostics")]
pub(crate) fn used(list: &HostList, resource: usize, wanted: u32, at: &'static std::panic::Location<'static>) {
    use stats::Moved;
    let site = (at.file(), at.line());
    let said = {
        let mut marks = marks(list);
        let Some(&said) = marks.stated.get(&resource) else {
            marks.pending.push((resource, wanted, site));
            return;
        };
        said
    };
    count_move(said, wanted, site, [Moved::Stated, Moved::Other, Moved::Ranged]);
}

/// Diagnostics: `list` is submitted, in the title's order. Its uses of
/// textures no barrier of its own had named ([`used`]) are counted
/// by what the lists submitted before it said, and what its own barriers
/// say is kept for the lists after it ([`stats::NAMED`]).
#[cfg(feature = "diagnostics")]
pub(crate) fn submitted(list: &HostList) {
    use stats::Moved;
    let (pending, stated) = {
        let mut marks = marks(list);
        let stated: Vec<(usize, Option<u32>)> = marks.stated.iter().map(|(&r, &s)| (r, s)).collect();
        (std::mem::take(&mut marks.pending), stated)
    };
    if pending.is_empty() && stated.is_empty() {
        return;
    }
    let said: Vec<Option<Option<u32>>> = {
        let mut named = stats::NAMED.lock().unwrap_or_else(|e| e.into_inner());
        let named = named.get_or_insert_with(Default::default);
        let said = pending.iter().map(|p| named.get(&p.0).copied()).collect();
        named.extend(stated);
        said
    };
    for (&(_, wanted, site), said) in pending.iter().zip(said) {
        match said {
            Some(said) => count_move(said, wanted, site, [Moved::EarlierStated, Moved::EarlierOther, Moved::EarlierRanged]),
            None => count_move(None, wanted, site, [Moved::Never; 3]),
        }
    }
}

/// One use counted ([`stats::MOVED`]): `said`, the layout
/// the title's last barrier left the whole texture in (none: it named a
/// range), holds host state `wanted`, does not, or is none, as `classes`.
#[cfg(feature = "diagnostics")]
fn count_move(said: Option<u32>, wanted: u32, site: (&'static str, u32), classes: [stats::Moved; 3]) {
    // (The common state, no bit: held by the common layouts alone.)
    let holds = |layout: u32| {
        if wanted == 0 { matches!(layout, 0 | 18) } else { layout_holds(layout) & wanted == wanted }
    };
    let class = match said {
        Some(layout) if holds(layout) => classes[0],
        Some(layout) => {
            let mut other = stats::MOVED_OTHER.lock().unwrap_or_else(|e| e.into_inner());
            *other.get_or_insert_with(Default::default).entry((layout, wanted)).or_insert(0) += 1;
            classes[1]
        }
        None => classes[2],
    };
    let mut moved = stats::MOVED.lock().unwrap_or_else(|e| e.into_inner());
    moved.get_or_insert_with(Default::default).entry(site).or_insert([0; 7])[class as usize] += 1;
}

/// A host barrier call of site `site` was recorded into `list`.
#[cfg(feature = "diagnostics")]
pub(crate) fn recorded(list: &HostList, site: usize) {
    stats::add(site, 1);
    let mut marks = marks(list);
    marks.since_draw += 1;
    marks.calls += 1;
}

/// A barrier call of no site above was recorded into `list` (the title's
/// legacy barriers): for [`epochs`] only.
#[cfg(feature = "diagnostics")]
pub(crate) fn other_barrier(list: &HostList) {
    marks(list).calls += 1;
}

/// A title barrier call with an entry ordering execute-indirect after it,
/// or a sync 0x420, was recorded into `list`: for [`epochs`].
#[cfg(feature = "diagnostics")]
pub(crate) fn title_ordered_indirect(list: &HostList) {
    marks(list).ordering += 1;
}

/// The barrier calls of any kind recorded into `list` so far, and the
/// title's calls ordering execute-indirect ([`Marks`]): what
/// `crate::draw::State`'s count of unordered views compares.
#[cfg(feature = "diagnostics")]
pub(crate) fn epochs(list: &HostList) -> (u64, u64) {
    let marks = marks(list);
    (marks.calls, marks.ordering)
}

/// A draw into the target set `targets` (a key of its handles) is
/// recorded into `list`: the barrier calls recorded since the list's last
/// draw into the same set are counted (each may end a render pass that
/// the draws could have shared).
#[cfg(feature = "diagnostics")]
pub(crate) fn drawn(list: &HostList, targets: u64) {
    let mut marks = marks(list);
    if marks.targets == targets {
        stats::add(stats::BETWEEN_DRAWS, u64::from(marks.since_draw));
    }
    marks.targets = targets;
    marks.since_draw = 0;
}

/// What orders the record of an indirect execution of the title's own
/// record on the host (counted).
#[cfg(feature = "diagnostics")]
pub(crate) enum Execution {
    /// Unclamped, the record in an unordered access range bound earlier in
    /// its host list; whether a title barrier ordering execute-indirect
    /// stands after the last such bind.
    Bound(bool),
    /// Unclamped, the record bound as a UAV nowhere earlier in its host
    /// list (written in another list, or not by a shader).
    Elsewhere,
    /// Clamped (the clamp reads the record in a shader).
    Clamped,
}

/// An indirect execution of the title's record, `first` of its host list.
#[cfg(feature = "diagnostics")]
pub(crate) fn execution(e: Execution, first: bool) {
    stats::add(
        match e {
            Execution::Bound(true) => stats::INDIRECT_BOUND_ORDERED,
            Execution::Bound(false) => stats::INDIRECT_BOUND_OPEN,
            Execution::Elsewhere => stats::INDIRECT_ELSEWHERE,
            Execution::Clamped => stats::INDIRECT_CLAMPED,
        },
        1,
    );
    if first {
        stats::add(stats::INDIRECT_FIRST, 1);
    }
}

/// A command binding an unordered access view that a command which may
/// store bound earlier in its host list, with no barrier call between
/// (`indirect`: an indirect execution), counted.
#[cfg(feature = "diagnostics")]
pub(crate) fn unordered(indirect: bool) {
    stats::add(if indirect { stats::UNORDERED_INDIRECT } else { stats::UNORDERED_OTHER }, 1);
}

/// A pipeline sync of the title's: vt+0x418 (`cache`, a cache write-back
/// or invalidate) or vt+0x420 (a wait for earlier work), counted and noted.
#[cfg(feature = "diagnostics")]
pub(crate) fn sync_seen(list: &HostList, cache: bool, flags: u32, control: u32, recorded: &str) {
    stats::add(if cache { stats::SYNC_418 } else { stats::SYNC_420 }, 1);
    list.note_op(|| {
        format!(
            "pipeline sync {} flags {flags:#x} control {control:#x}: {recorded}",
            if cache { "0x418 (caches)" } else { "0x420 (wait for earlier work)" }
        )
    });
}

#[cfg(feature = "diagnostics")]
pub(crate) mod stats {
    use std::collections::HashMap;
    use std::sync::Mutex;
    use std::sync::atomic::{AtomicU64, Ordering::Relaxed};

    use super::Global;

    pub(crate) const CALLS: usize = 0;
    pub(crate) const BUFFER_ENTRIES: usize = 1;
    pub(crate) const TEXTURE_ENTRIES: usize = 2;
    pub(crate) const PASSED: usize = 3;
    pub(crate) const DROPPED_BEFORE: usize = 4;
    pub(crate) const DROPPED_AFTER: usize = 5;
    pub(crate) const EMPTY_CALLS: usize = 6;
    pub(crate) const UNKNOWN_GROUPS: usize = 7;
    pub(crate) const UNKNOWN_VALUES: usize = 8;
    pub(crate) const CALLS_ORDERING_INDIRECT: usize = 9;
    pub(crate) const INDIRECT_FIRST: usize = 10;
    pub(crate) const INDIRECT_BOUND_ORDERED: usize = 11;
    pub(crate) const INDIRECT_BOUND_OPEN: usize = 12;
    pub(crate) const INDIRECT_ELSEWHERE: usize = 13;
    pub(crate) const INDIRECT_CLAMPED: usize = 14;
    pub(crate) const SITE_TITLE: usize = 15;
    pub(crate) const SITE_COPY_BEFORE: usize = 16;
    pub(crate) const SITE_COPY_BETWEEN: usize = 17;
    pub(crate) const SITE_COPY_AFTER: usize = 18;
    pub(crate) const SITE_DUMP: usize = 19;
    pub(crate) const SITE_SYNC: usize = 20;
    pub(crate) const BETWEEN_DRAWS: usize = 21;
    pub(crate) const SYNC_418: usize = 22;
    pub(crate) const SYNC_420: usize = 23;
    pub(crate) const SITE_CLAMP_AFTER: usize = 24;
    pub(crate) const UNORDERED_INDIRECT: usize = 25;
    pub(crate) const UNORDERED_OTHER: usize = 26;
    pub(crate) const ANY_ACCESS: usize = 27;
    pub(crate) const TEXTURES_PASSED: usize = 28;
    pub(crate) const TEXTURES_REFUSED: usize = 29;
    pub(crate) const BRACKETS: usize = 30;
    pub(crate) const TWINS_IN: usize = 31;
    pub(crate) const TWINS_OUT: usize = 32;
    pub(crate) const TWINS_NOT: usize = 33;
    const COUNTERS: usize = 34;

    static COUNT: [AtomicU64; COUNTERS] = [const { AtomicU64::new(0) }; COUNTERS];
    /// Entries by their four values (all read, kept or not).
    pub(crate) static PAIRS: Mutex<Option<HashMap<Global, u64>>> = Mutex::new(None);
    /// Buffer entries by the object they name.
    pub(crate) static OBJECTS: Mutex<Option<HashMap<usize, u64>>> = Mutex::new(None);

    pub(crate) fn add(c: usize, n: u64) {
        COUNT[c].fetch_add(n, Relaxed);
    }

    /// What the title's barriers said of a texture a command of the
    /// title's uses (`super::used`). The last one in the same list: left the
    /// whole texture in a layout that holds the use; in one that does not;
    /// named a range of its subresources. With none in the list yet, the
    /// last one of the lists submitted before it (`super::submitted`), the
    /// same three. Or no barrier of the title's in a list submitted before
    /// named the texture.
    #[derive(Clone, Copy)]
    pub(crate) enum Moved {
        Stated = 0,
        Other = 1,
        Ranged = 2,
        EarlierStated = 3,
        EarlierOther = 4,
        EarlierRanged = 5,
        Never = 6,
    }
    /// The uses by their place in the code and [`Moved`].
    pub(crate) static MOVED: Mutex<Option<HashMap<(&'static str, u32), [u64; 7]>>> = Mutex::new(None);
    /// Those of [`Moved::Other`] and [`Moved::EarlierOther`] by the
    /// title's layout and the host state the use needs.
    pub(crate) static MOVED_OTHER: Mutex<Option<HashMap<(u32, u32), u64>>> = Mutex::new(None);
    /// The textures a title barrier named in a list submitted so far, each
    /// with the layout the last one left the whole of it in (none: it named
    /// a range), in the order of submission. By the resource object's
    /// address: one made again at an address has what was said of the one
    /// before.
    pub(crate) static NAMED: Mutex<Option<HashMap<usize, Option<u32>>>> = Mutex::new(None);

    /// The barrier lines of the diagnostics report, per frame.
    pub(crate) fn report(frames: f64) {
        let c: Vec<f64> = COUNT.iter().map(|a| a.swap(0, Relaxed) as f64 / frames).collect();
        let pairs = PAIRS.lock().unwrap_or_else(|e| e.into_inner()).take().unwrap_or_default();
        let objects = OBJECTS.lock().unwrap_or_else(|e| e.into_inner()).take().unwrap_or_default();
        let mut objects: Vec<(usize, u64)> = objects.into_iter().collect();
        objects.sort_by_key(|&(_, n)| std::cmp::Reverse(n));
        let most = objects.first().map_or_else(
            || "none".to_owned(),
            |&(object, n)| {
                let size = crate::resource::buffer_bytes(object as crate::object::This)
                    .map_or_else(|| "not a title buffer now".to_owned(), |(_, size)| format!("{size:#x} bytes"));
                format!("{:.1} name the most-named object {object:#x} ({size})", n as f64 / frames)
            },
        );
        let others: u64 = objects.iter().skip(1).map(|&(_, n)| n).sum();
        tracing::debug!(
            "  title barriers per frame: {:.1} calls ({:.1} with nothing passed to the host, {:.1} with an entry \
             ordering execute-indirect after it); entries {:.1} buffer, {:.1} texture; of the buffer entries {:.1} \
             kept as global barriers ({:.1} of them given any access, their pair being none a global barrier takes), \
             dropped {:.1} with SyncBefore NONE and {:.1} with SyncAfter NONE; of the texture entries {:.1} passed as \
             texture barriers on their host textures and {:.1} not (the host refused the texture; must be 0); {:.1} \
             groups of an unknown type or count and {:.1} entries with a value outside the title's mappings, each \
             made a full barrier; of the buffer entries {most}, {:.1} name {} other objects",
            c[CALLS],
            c[EMPTY_CALLS],
            c[CALLS_ORDERING_INDIRECT],
            c[BUFFER_ENTRIES],
            c[TEXTURE_ENTRIES],
            c[PASSED],
            c[ANY_ACCESS],
            c[DROPPED_BEFORE],
            c[DROPPED_AFTER],
            c[TEXTURES_PASSED],
            c[TEXTURES_REFUSED],
            c[UNKNOWN_GROUPS],
            c[UNKNOWN_VALUES],
            others as f64 / frames,
            objects.len().saturating_sub(1),
        );
        tracing::debug!(
            "  the layer's own on title textures per frame: {:.1} subresource ranges taken to a copy layout and back at \
             a submission (uploads, the copy back, the capture, the present); at the title's barriers of depth \
             textures with a colour twin, {:.1} twins given what the depth texture holds (entering UNORDERED_ACCESS) \
             and {:.1} depth textures what the twin holds (leaving it), {:.1} not given (a range of a depth texture \
             with a stencil plane; must be 0)",
            c[BRACKETS],
            c[TWINS_IN],
            c[TWINS_OUT],
            c[TWINS_NOT],
        );
        {
            let moved = MOVED.lock().unwrap_or_else(|e| e.into_inner()).take().unwrap_or_default();
            let other = MOVED_OTHER.lock().unwrap_or_else(|e| e.into_inner()).take().unwrap_or_default();
            let mut sites: Vec<((&'static str, u32), [u64; 7])> = moved.into_iter().collect();
            sites.sort_by_key(|(_, n)| std::cmp::Reverse(n.iter().sum::<u64>()));
            let mut all = [0u64; 7];
            for (_, n) in &sites {
                for (a, n) in all.iter_mut().zip(n) {
                    *a += n;
                }
            }
            let per = |n: u64| n as f64 / frames;
            let row = |n: &[u64; 7]| {
                let n: Vec<String> = n.iter().map(|&n| format!("{:.1}", per(n))).collect();
                n.join(" / ")
            };
            let by_site: Vec<String> = sites
                .iter()
                .take(16)
                .map(|((file, line), n)| format!("{}:{line} {}", file.rsplit(['/', '\\']).next().unwrap_or(file), row(n)))
                .collect();
            let mut other: Vec<((u32, u32), u64)> = other.into_iter().collect();
            other.sort_by_key(|&(_, n)| std::cmp::Reverse(n));
            let other: Vec<String> = other
                .iter()
                .take(8)
                .map(|((layout, wanted), n)| {
                    format!("layout {} for state {wanted:#x} {:.1}", super::layout_name(*layout), per(*n))
                })
                .collect();
            tracing::debug!(
                "  uses of title textures by the title's commands per frame (once a list and texture and kind of use), by \
                 what the title's barriers said of the texture (its last one in the same list left the whole texture \
                 in a layout that holds the use / in one that does not / named a range of it / none in the list yet, \
                 and the last one of the lists submitted before it left it in a layout that holds the use / in one \
                 that does not / named a range of it / no title barrier submitted before named it: a texture the \
                 title does not track, in the common layout): {} in all; by the use's place in the code: {}; those \
                 in a layout that does not hold the use (must be none): {}",
                row(&all),
                by_site.join("; "),
                if other.is_empty() { "none".to_owned() } else { other.join(", ") },
            );
        }
        let mut pairs: Vec<(Global, u64)> = pairs.into_iter().collect();
        pairs.sort_by_key(|&(_, n)| std::cmp::Reverse(n));
        let all = pairs.len();
        let top: Vec<String> =
            pairs.iter().take(10).map(|(g, n)| format!("{} {:.1}", g.text(), *n as f64 / frames)).collect();
        tracing::debug!(
            "  title barrier entries per frame by their values, the ten most frequent of {all}: {}",
            top.join(", ")
        );
        tracing::debug!(
            "  indirect executions of the title's own record per frame, by what orders the record: {:.1} unclamped \
             with the record in a UAV range bound earlier in its host list, {:.1} of them with a title barrier \
             ordering execute-indirect after the last such bind and {:.1} with none; {:.1} unclamped with the record \
             bound as a UAV nowhere earlier in its host list (written in another list or not by a shader: the dump's \
             scan places them); {:.1} clamped; {:.1} the first of their host list",
            c[INDIRECT_BOUND_ORDERED] + c[INDIRECT_BOUND_OPEN],
            c[INDIRECT_BOUND_ORDERED],
            c[INDIRECT_BOUND_OPEN],
            c[INDIRECT_ELSEWHERE],
            c[INDIRECT_CLAMPED],
            c[INDIRECT_FIRST],
        );
        tracing::debug!(
            "  commands per frame binding an unordered access view that a command which may store bound earlier in \
             the same host list, with no barrier call between: {:.1} indirect executions, {:.1} draws and dispatches \
             (views: textures by resource, buffers by title range, root views by address and set size, a table \
             entry's first view; views a program picks from the heap by index are not seen)",
            c[UNORDERED_INDIRECT],
            c[UNORDERED_OTHER],
        );
        tracing::debug!(
            "  host barrier calls per frame by site: {:.1} for the title's groups, {:.1} before, {:.1} between and \
             {:.1} after copies on the card, {:.1} before the dump's copies, {:.1} for pipeline syncs, {:.1} after a \
             clamp; {:.1} of these between \
             two draws of one target set in a host list (an upper bound on the render passes they end); pipeline \
             syncs seen: {:.1} 0x420, {:.1} 0x418",
            c[SITE_TITLE],
            c[SITE_COPY_BEFORE],
            c[SITE_COPY_BETWEEN],
            c[SITE_COPY_AFTER],
            c[SITE_DUMP],
            c[SITE_SYNC],
            c[SITE_CLAMP_AFTER],
            c[BETWEEN_DRAWS],
            c[SYNC_420],
            c[SYNC_418],
        );
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn depth_entry_only_accepts_a_whole_two_plane_depth_pass() {
        use windows::Win32::Graphics::Direct3D12::D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        let depth = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL.0 as u32;
        let shape = [1, 1, 2];
        let mut b = Texture {
            sync: [0x1200, 0x20],
            access: [0x880, 0x20],
            layout: [1, 4],
            resource: std::ptr::null_mut(),
            sub: WHOLE,
            flags: 0,
        };
        assert!(depth_entry(&b, shape, depth));
        assert!(!depth_entry(&b, shape, 0));
        assert!(!depth_entry(&b, [1, 1, 1], depth));
        assert!(!depth_entry(&b, [2, 1, 2], depth));
        b.layout[1] = 19;
        assert!(depth_entry(&b, shape, depth));
        b.layout[0] = 19;
        assert!(!depth_entry(&b, shape, depth));
        b.layout[0] = 1;
        b.sub = [0, 1, 0, 1, 0, 1];
        assert!(!depth_entry(&b, shape, depth));
        b.sub = WHOLE;
        b.flags = 1;
        assert!(!depth_entry(&b, shape, depth));
        b.flags = 0;
        b.access[0] = ACCESS_COMMON;
        assert!(!depth_entry(&b, shape, depth));
    }

    #[test]
    fn depth_entry_needs_both_planes_in_direct_read() {
        let stencil = [1, 0, 0, 0, 0, 0];
        let depth = [0; 6];
        assert!(both_direct(&[(WHOLE, 19)]));
        assert!(both_direct(&[(depth, 19), (stencil, 19)]));
        assert!(!both_direct(&[(WHOLE, 1)]));
        assert!(!both_direct(&[(depth, 19), (stencil, 1)]));
        assert!(!both_direct(&[(depth, 4), (stencil, 19)]));
        assert!(!both_direct(&[(depth, 19)]));
        assert!(!both_direct(&[]));
    }

    /// Every layout whose own access is a write counts as written, and no other: the two tables
    /// must not drift apart (the compute queue's two were missing).
    #[test]
    fn a_layout_is_written_exactly_if_its_access_writes() {
        const WRITES: u32 = ACCESS_RENDER_TARGET
            | ACCESS_UNORDERED_ACCESS
            | ACCESS_DEPTH_STENCIL_WRITE
            | ACCESS_COPY_DEST
            | ACCESS_RESOLVE_DEST;
        let written: Vec<u32> = (0..=LAYOUT_DISPLAYED).chain([LAYOUT_UNDEFINED]).filter(|&l| written_layout(l)).collect();
        let writes: Vec<u32> = (0..=LAYOUT_DISPLAYED)
            .chain([LAYOUT_UNDEFINED])
            .filter(|&l| layout_default_access_sync(l).0 & WRITES != 0)
            .collect();
        assert_eq!(written, writes);
        // (`D3D12_BARRIER_LAYOUT`'s numbers)
        assert_eq!(written, [2, 3, 4, 8, 10, 20, 23, 26, 29]);
    }

    #[test]
    fn sync_none_is_kept_only_for_undefined_layout() {
        let concrete_cases = [
            (LAYOUT_COMMON, ACCESS_NO_ACCESS, false, LAYOUT_COMMON, ACCESS_COMMON, SYNC_ALL),
            (
                LAYOUT_SHADER_RESOURCE,
                ACCESS_NO_ACCESS,
                false,
                LAYOUT_GENERIC_READ,
                ACCESS_SHADER_RESOURCE | ACCESS_COPY_SOURCE,
                SYNC_ALL_SHADING | SYNC_COPY,
            ),
            (
                LAYOUT_GENERIC_READ,
                ACCESS_NO_ACCESS,
                false,
                LAYOUT_GENERIC_READ,
                ACCESS_SHADER_RESOURCE | ACCESS_COPY_SOURCE,
                SYNC_ALL_SHADING | SYNC_COPY,
            ),
            (LAYOUT_DIRECT_GENERIC_READ, ACCESS_NO_ACCESS, false, LAYOUT_DIRECT_GENERIC_READ, ACCESS_COMMON, SYNC_ALL),
            (LAYOUT_UNORDERED_ACCESS, ACCESS_NO_ACCESS, true, LAYOUT_COMMON, ACCESS_COMMON, SYNC_ALL),
            (
                LAYOUT_UNORDERED_ACCESS,
                ACCESS_NO_ACCESS,
                false,
                LAYOUT_UNORDERED_ACCESS,
                ACCESS_UNORDERED_ACCESS,
                SYNC_ALL,
            ),
            (
                LAYOUT_DEPTH_STENCIL_WRITE,
                ACCESS_NO_ACCESS,
                false,
                LAYOUT_DEPTH_STENCIL_WRITE,
                ACCESS_DEPTH_STENCIL_WRITE | ACCESS_DEPTH_STENCIL_READ,
                SYNC_DEPTH_STENCIL,
            ),
            (
                LAYOUT_DEPTH_STENCIL_READ,
                ACCESS_NO_ACCESS,
                false,
                LAYOUT_DEPTH_STENCIL_READ,
                ACCESS_DEPTH_STENCIL_READ,
                SYNC_DEPTH_STENCIL,
            ),
            (LAYOUT_RENDER_TARGET, ACCESS_NO_ACCESS, false, LAYOUT_RENDER_TARGET, ACCESS_RENDER_TARGET, SYNC_RENDER_TARGET),
            (LAYOUT_COPY_SOURCE, ACCESS_NO_ACCESS, false, LAYOUT_COPY_SOURCE, ACCESS_COPY_SOURCE, SYNC_COPY),
            (LAYOUT_COPY_DEST, ACCESS_NO_ACCESS, false, LAYOUT_COPY_DEST, ACCESS_COPY_DEST, SYNC_COPY),
            (LAYOUT_RESOLVE_SOURCE, ACCESS_NO_ACCESS, false, LAYOUT_RESOLVE_SOURCE, ACCESS_RESOLVE_SOURCE, SYNC_RESOLVE),
            (LAYOUT_RESOLVE_DEST, ACCESS_NO_ACCESS, false, LAYOUT_RESOLVE_DEST, ACCESS_RESOLVE_DEST, SYNC_RESOLVE),
            (
                LAYOUT_SHADING_RATE_SOURCE,
                ACCESS_NO_ACCESS,
                false,
                LAYOUT_SHADING_RATE_SOURCE,
                ACCESS_SHADING_RATE_SOURCE,
                SYNC_PIXEL_SHADING,
            ),
            (LAYOUT_DISPLAYED, ACCESS_NO_ACCESS, false, LAYOUT_COMMON, ACCESS_COMMON, SYNC_ALL),
        ];
        for (layout, access, depth_unordered, want_layout, want_access, want_sync) in concrete_cases {
            let (actual_layout, actual_access, actual_sync) = side(layout, access, SYNC_NONE, depth_unordered);
            assert_eq!(actual_layout, want_layout, "layout={layout}");
            assert_eq!(actual_access, want_access, "layout={layout}");
            assert_eq!(actual_sync, want_sync, "layout={layout}");
            assert_ne!(actual_access, ACCESS_NO_ACCESS, "concrete layout must never emit NO_ACCESS");
            assert_ne!(actual_sync, SYNC_NONE, "concrete layout must never emit SYNC_NONE");
        }

        // Undefined can be reactivated in another list in the same execution scope.
        assert_eq!(
            side(LAYOUT_UNDEFINED, ACCESS_NO_ACCESS, SYNC_NONE, false),
            (LAYOUT_UNDEFINED, ACCESS_NO_ACCESS, SYNC_ALL),
        );
        assert_eq!(
            side(LAYOUT_UNDEFINED, ACCESS_COMMON, SYNC_ALL, false),
            (LAYOUT_UNDEFINED, ACCESS_NO_ACCESS, SYNC_ALL),
        );
    }

    #[test]
    fn sync_all_is_never_combined_with_other_scopes() {
        let (_, _, sync) = side(
            LAYOUT_SHADER_RESOURCE,
            ACCESS_SHADER_RESOURCE,
            SYNC_ALL | SYNC_COPY,
            false,
        );
        assert_eq!(sync, SYNC_ALL);
    }

    #[test]
    fn the_verify_counter_is_ordered_between_dispatches_and_copies() {
        let (c, b) = (0x10 as *mut core::ffi::c_void, 0x20 as *mut core::ffi::c_void);
        // First recording: nothing before the zeroing; after it, the dispatches' atomics.
        let [zero, ready] = direct_check_zero_barriers(c, false);
        assert_eq!((zero.sync, zero.access), ([SYNC_NONE, SYNC_COPY], [ACCESS_NO_ACCESS, ACCESS_COPY_DEST]));
        assert_eq!((ready.sync, ready.access), ([SYNC_COPY, SYNC_COMPUTE_SHADING], [ACCESS_COPY_DEST, ACCESS_UNORDERED_ACCESS]));
        // A later one: after the atomics and the copy out of the recording before.
        let [zero, _] = direct_check_zero_barriers(c, true);
        assert_eq!(
            (zero.sync, zero.access),
            ([SYNC_COMPUTE_SHADING | SYNC_COPY, SYNC_COPY], [ACCESS_UNORDERED_ACCESS | ACCESS_COPY_SOURCE, ACCESS_COPY_DEST])
        );
        // The copy out: after the atomics; the read-back buffer after its last copy in.
        let [counter, back] = direct_check_copy_barriers(c, b, true);
        assert_eq!((counter.sync, counter.access), ([SYNC_COMPUTE_SHADING, SYNC_COPY], [ACCESS_UNORDERED_ACCESS, ACCESS_COPY_SOURCE]));
        assert_eq!((back.sync, back.access, back.resource), ([SYNC_COPY, SYNC_COPY], [ACCESS_COPY_DEST, ACCESS_COPY_DEST], b));
        let [_, back] = direct_check_copy_barriers(c, b, false);
        assert_eq!((back.sync, back.access), ([SYNC_NONE, SYNC_COPY], [ACCESS_NO_ACCESS, ACCESS_COPY_DEST]));
        assert!([zero, counter, back].iter().all(|x| x.size == u64::MAX && x.offset == 0));
    }

    #[test]
    fn global_takes_rejects_non_common_layout_transitions_to_common() {
        const ACCESS_RENDER_TARGET: u32 = 0x8;
        const ACCESS_DEPTH_STENCIL_READ: u32 = 0x40;
        const ACCESS_RESOLVE_DEST: u32 = 0x1000;
        let g = |access| Global { sync: [SYNC_ALL, SYNC_ALL], access };

        assert!(!g([ACCESS_DEPTH_STENCIL_WRITE, ACCESS_COMMON]).global_takes());
        assert!(!g([ACCESS_DEPTH_STENCIL_READ, ACCESS_COMMON]).global_takes());
        assert!(!g([ACCESS_RENDER_TARGET, ACCESS_COMMON]).global_takes());
        assert!(!g([ACCESS_RESOLVE_DEST, ACCESS_COMMON]).global_takes());
        assert!(!g([ACCESS_COMMON, ACCESS_COPY_SOURCE]).global_takes());

        assert!(g([ACCESS_COMMON, ACCESS_COMMON]).global_takes());
        assert!(g([ACCESS_UNORDERED_ACCESS, ACCESS_COMMON]).global_takes());
        assert!(g([ACCESS_COPY_SOURCE | ACCESS_COPY_DEST, ACCESS_COMMON]).global_takes());
        assert!(g([0x2, ACCESS_COMMON]).global_takes());
    }

    #[test]
    fn host_access_rewrites_depth_stencil_write_to_common_global_barrier() {
        let mut r = Read::default();
        r.take(Global {
            sync: [SYNC_DEPTH_STENCIL, SYNC_ALL],
            access: [ACCESS_DEPTH_STENCIL_WRITE, ACCESS_COMMON],
        });
        r.host_access();
        assert_eq!(r.kept.len(), 1);
        assert_eq!(r.kept[0].sync, [SYNC_DEPTH_STENCIL, SYNC_ALL]);
        assert_eq!(r.kept[0].access, [ACCESS_COMMON, ACCESS_COMMON]);
        assert_eq!(r.any_access, 1);
    }

    #[test]
    fn dedup_kept_collapses_duplicate_globals_preserving_order() {
        let a = Global { sync: [SYNC_COMPUTE_SHADING, SYNC_ALL], access: [ACCESS_UNORDERED_ACCESS, ACCESS_SHADER_RESOURCE] };
        let b = Global { sync: [SYNC_ALL, SYNC_COPY], access: [ACCESS_COMMON, ACCESS_COMMON] };
        let mut r = Read::default();
        r.take(a);
        r.take(a);
        r.take(b);
        r.take(a);
        r.take(b);
        assert_eq!(r.kept.len(), 5);
        r.dedup_kept();
        assert_eq!(r.kept, vec![a, b]);
    }

    #[test]
    fn plane_pass_restores_common_before_compute_consumer_transition() {
        for sub in [WHOLE, [1, 2, 1, 2, 0, 1]] {
            let [write, back] = plane_barriers(std::ptr::null_mut(), sub);
            let exit = side(LAYOUT_UNORDERED_ACCESS, ACCESS_UNORDERED_ACCESS, SYNC_ALL_SHADING, true);
            let consumer = side(LAYOUT_SHADER_RESOURCE, ACCESS_SHADER_RESOURCE, SYNC_ALL_SHADING, true);
            assert_eq!(write.layout, [exit.0, LAYOUT_DEPTH_STENCIL_WRITE]);
            assert_eq!(back.layout, [LAYOUT_DEPTH_STENCIL_WRITE, exit.0]);
            assert_eq!(back.layout[1], LAYOUT_COMMON);
            assert_eq!(consumer.0, LAYOUT_GENERIC_READ);
            assert_eq!((write.sub, back.sub), (sub, sub));
        }
    }

    #[test]
    fn discard_and_reactivate_can_share_an_execute_scope() {
        let sub = [1, 0, 0, 0, 0, 0];
        let (layout, access, sync) = side(LAYOUT_UNDEFINED, ACCESS_NO_ACCESS, SYNC_NONE, false);
        for after in [true, false] {
            let at = usize::from(after);
            let mut t = Texture {
                sync: [SYNC_COPY; 2],
                access: [ACCESS_COPY_DEST; 2],
                layout: [LAYOUT_COPY_DEST; 2],
                resource: std::ptr::null_mut(),
                sub,
                flags: u32::from(!after),
            };
            t.sync[at] = sync;
            t.access[at] = access;
            t.layout[at] = layout;
            let compute = sanitize_compute_texture(&t).unwrap();
            for entry in [&t, &compute] {
                assert_eq!(entry.sync[at], SYNC_ALL);
                assert_eq!(entry.access[at], ACCESS_NO_ACCESS);
                assert_eq!(entry.layout[at], LAYOUT_UNDEFINED);
                assert_eq!(entry.sync[1 - at], SYNC_COPY);
                assert_eq!((entry.flags, entry.sub), (t.flags, sub));
            }
        }
    }

    #[test]
    fn compute_texture_layout_access_scope_matrix() {
        use windows::Win32::Graphics::Direct3D12::*;
        let srv = ACCESS_SHADER_RESOURCE;
        let uav = ACCESS_UNORDERED_ACCESS;
        let src = ACCESS_COPY_SOURCE;
        let dst = ACCESS_COPY_DEST;
        let scopes = [
            SYNC_NONE, SYNC_ALL, SYNC_ALL_SHADING, SYNC_COMPUTE_SHADING, SYNC_COPY,
            SYNC_EXECUTE_INDIRECT, SYNC_PIXEL_SHADING, SYNC_RENDER_TARGET, SYNC_DEPTH_STENCIL,
            SYNC_COMPUTE_SHADING | SYNC_COPY, D3D12_BARRIER_SYNC_RAYTRACING.0 as u32,
            D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW.0 as u32,
            D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE.0 as u32,
            D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE.0 as u32,
            D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO.0 as u32,
        ];
        for (input, layout, mask) in [
            (LAYOUT_UNDEFINED, LAYOUT_UNDEFINED, 0),
            (LAYOUT_COMMON, LAYOUT_COMMON, srv | src | dst),
            (1, 1, srv | src), (3, 3, uav), (6, 6, srv), (7, 7, src), (8, 8, dst),
            (18, 0, srv | src | dst), (19, 1, srv | src), (20, 3, uav),
            (21, 6, srv), (22, 7, src), (23, 8, dst),
            (24, 24, srv | src | dst | uav), (25, 25, srv | src), (26, 26, uav),
            (27, 27, srv), (28, 28, src), (29, 29, dst),
        ] {
            for scope in scopes {
                for access in (0..16).map(|bits| [srv, uav, src, dst].into_iter().enumerate()
                    .filter(|(i, _)| bits & (1 << i) != 0).fold(0, |a, (_, b)| a | b))
                    .chain([ACCESS_NO_ACCESS, ACCESS_RENDER_TARGET, ACCESS_DEPTH_STENCIL_WRITE])
                {
                    let (s, a, l) = compute_texture_side(scope, access, input);
                    assert_eq!(l, layout);
                    if l == LAYOUT_UNDEFINED {
                        assert_eq!((s, a), (SYNC_ALL, ACCESS_NO_ACCESS));
                        continue;
                    }
                    assert_ne!(s, SYNC_NONE);
                    assert_eq!(a & !mask, 0);
                    if a & (src | dst) != 0 {
                        assert_ne!(s & (SYNC_ALL | SYNC_COPY), 0);
                    }
                    if scope == SYNC_COMPUTE_SHADING && access == uav && l == 24 {
                        assert_eq!((s, a), (scope, uav));
                    }
                    if l == 0 && access & uav != 0 {
                        assert_eq!((s, a), (SYNC_ALL, ACCESS_COMMON));
                    }
                }
            }
        }
        let read = D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ.0 as u32;
        let write = D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE.0 as u32;
        for access in [read, write, read | write] {
            for scope in scopes {
                let (s, a) = compute_global_side(scope, access);
                if scope != SYNC_NONE {
                    assert_eq!(a, access);
                    assert_ne!(s, SYNC_NONE);
                }
            }
            assert_eq!(compute_global_side(SYNC_COPY, access), (SYNC_ALL, access));
        }
    }

    #[test]
    fn compute_global_access_combinations_have_covering_scopes() {
        use windows::Win32::Graphics::Direct3D12::*;
        let ray = D3D12_BARRIER_SYNC_RAYTRACING.0 as u32;
        let build = D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE.0 as u32;
        let copy_as = D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE.0 as u32;
        let emit = D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO.0 as u32;
        let clear = D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW.0 as u32;
        let split = D3D12_BARRIER_SYNC_SPLIT.0 as u32;
        let shader = SYNC_COMPUTE_SHADING;
        let rules = [
            (D3D12_BARRIER_ACCESS_CONSTANT_BUFFER.0 as u32, shader),
            (ACCESS_UNORDERED_ACCESS, shader | ray | emit | clear),
            (ACCESS_SHADER_RESOURCE, shader | ray | build),
            (ACCESS_INDIRECT_ARGUMENT, SYNC_EXECUTE_INDIRECT),
            (ACCESS_COPY_SOURCE, SYNC_COPY),
            (ACCESS_COPY_DEST, SYNC_COPY),
            (D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ.0 as u32,
                shader | ray | build | copy_as | emit),
            (D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE.0 as u32,
                shader | ray | build | copy_as),
        ];
        for bits in 0..(1 << rules.len()) {
            let access = rules.iter().enumerate().filter(|(i, _)| bits & (1 << i) != 0)
                .fold(0, |mask, (_, &(bit, _))| mask | bit);
            for input in [
                SYNC_NONE, SYNC_ALL, shader, SYNC_COPY, SYNC_EXECUTE_INDIRECT,
                ray, build, copy_as, emit, clear, split, SYNC_ALL_SHADING,
                SYNC_PIXEL_SHADING, SYNC_RENDER_TARGET, SYNC_DEPTH_STENCIL,
                shader | SYNC_COPY, ray | build | emit,
            ] {
                let (sync, kept) = compute_global_side(input, access);
                if input == SYNC_NONE {
                    assert_eq!((sync, kept), (SYNC_NONE, ACCESS_NO_ACCESS));
                    continue;
                }
                assert_eq!(kept, access);
                if input == split {
                    assert_eq!(sync, split);
                    continue;
                }
                for (bit, covering) in rules {
                    if kept & bit != 0 {
                        assert_ne!(sync & (covering | SYNC_ALL), 0);
                    }
                }
            }
        }
    }

    fn asymmetric_globals() -> [Global; 2] {
        let read = Global {
            sync: [SYNC_ALL_SHADING, SYNC_DEPTH_STENCIL],
            access: [ACCESS_SHADER_RESOURCE, ACCESS_DEPTH_STENCIL_READ],
        };
        [read, Global { sync: [read.sync[1], read.sync[0]], access: [read.access[1], read.access[0]] }]
    }

    #[test]
    fn asymmetric_compute_globals_keep_the_valid_scope_without_deactivation() {
        let expected = [
            [SYNC_COMPUTE_SHADING, SYNC_ALL],
            [SYNC_ALL, SYNC_COMPUTE_SHADING],
        ];
        for (input, sync) in asymmetric_globals().into_iter().zip(expected) {
            assert!(input.global_takes());
            let out = sanitize_compute_global(&input).expect("one compute dependency");
            assert_eq!(out, Global { sync, access: [ACCESS_COMMON; 2] });
            assert!(out.global_takes());
            assert_eq!(sanitize_compute_global(&out), Some(out));
        }
        let mut mixed = asymmetric_globals()[0];
        mixed.sync[1] |= SYNC_COPY;
        mixed.access[1] |= ACCESS_COPY_SOURCE;
        assert_eq!(sanitize_compute_global(&mixed).unwrap().access, [ACCESS_SHADER_RESOURCE, ACCESS_COPY_SOURCE]);
        let explicit = Global { sync: [SYNC_COPY, SYNC_NONE], access: [ACCESS_COPY_DEST, ACCESS_NO_ACCESS] };
        assert_eq!(sanitize_compute_global(&explicit).unwrap().sync, [SYNC_COPY, SYNC_ALL]);
    }

    #[test]
    #[ignore = "run alone with D3D12 Graphics Tools, enhanced barriers and async compute"]
    fn compute_globals_on_debug_queue() -> windows::core::Result<()> {
        use windows::Win32::Graphics::Direct3D::D3D_FEATURE_LEVEL_12_0;
        use windows::Win32::Graphics::Direct3D12::*;
        use windows::Win32::Graphics::Dxgi::*;
        use windows::core::Interface;

        assert!(crate::queues::async_compute(), "must exercise compute sanitization");
        // SAFETY: enable debugging before device creation in this isolated test.
        // Keep allocator, list and queue alive until their fence completes.
        unsafe {
            let mut debug: Option<ID3D12Debug> = None;
            D3D12GetDebugInterface(&mut debug)?;
            debug.unwrap().EnableDebugLayer();
            let factory: IDXGIFactory6 = CreateDXGIFactory1()?;
            let adapter: IDXGIAdapter1 = factory.EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE)?;
            let name = String::from_utf16_lossy(&adapter.GetDesc1()?.Description);
            let mut device: Option<ID3D12Device> = None;
            D3D12CreateDevice(&adapter, D3D_FEATURE_LEVEL_12_0, &mut device)?;
            let device = device.unwrap();
            let info: ID3D12InfoQueue = device.cast()?;
            let kind = D3D12_COMMAND_LIST_TYPE_COMPUTE;
            let queue: ID3D12CommandQueue = device.CreateCommandQueue(&D3D12_COMMAND_QUEUE_DESC {
                Type: kind, ..Default::default()
            })?;
            let fence: ID3D12Fence = device.CreateFence(0, D3D12_FENCE_FLAG_NONE)?;
            // Real GPU work on both sides: an otherwise empty list only tests warning 1356.
            let buffer = |kind, state| -> windows::core::Result<ID3D12Resource> {
                let mut resource = None;
                let desc = D3D12_RESOURCE_DESC {
                    Dimension: D3D12_RESOURCE_DIMENSION_BUFFER,
                    Width: 8,
                    Height: 1,
                    DepthOrArraySize: 1,
                    MipLevels: 1,
                    SampleDesc: Common::DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
                    Layout: D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                    ..Default::default()
                };
                device.CreateCommittedResource(
                    &D3D12_HEAP_PROPERTIES { Type: kind, ..Default::default() },
                    D3D12_HEAP_FLAG_NONE, &desc, state, None, &mut resource,
                )?;
                Ok(resource.unwrap())
            };
            let src = buffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ)?;
            let dst = buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST)?;
            let mut messages = 0;
            for (i, input) in asymmetric_globals().into_iter().enumerate() {
                assert!(sanitize_compute_global(&input).is_some_and(|g| g.global_takes() && !g.sync.contains(&SYNC_NONE)));
                info.ClearStoredMessages();
                let allocator: ID3D12CommandAllocator = device.CreateCommandAllocator(kind)?;
                let list: ID3D12GraphicsCommandList7 = device.CreateCommandList(0, kind, &allocator, None)?;
                assert_eq!(list.GetType(), kind);
                list.CopyBufferRegion(&dst, 0, &src, 0, 4);
                record_raw(&list, &[input], &[]);
                list.CopyBufferRegion(&dst, 4, &src, 4, 4);
                let closed = list.Close();
                if closed.is_ok() {
                    queue.ExecuteCommandLists(&[Some(list.cast()?)]);
                    queue.Signal(&fence, i as u64 + 1)?;
                    fence.SetEventOnCompletion(i as u64 + 1, Default::default())?;
                }
                let n = info.GetNumStoredMessages();
                println!("{} COMPUTE {input:?} -> {:?}, close={closed:?}, messages={n}",
                    name.trim_end_matches('\0'), sanitize_compute_global(&input));
                for j in 0..n {
                    let mut size = 0;
                    info.GetMessage(j, None, &mut size)?;
                    let mut storage = vec![0u64; size.div_ceil(8)];
                    let ptr = storage.as_mut_ptr().cast::<D3D12_MESSAGE>();
                    info.GetMessage(j, Some(ptr), &mut size)?;
                    let m = &*ptr;
                    let description = std::slice::from_raw_parts(m.pDescription, m.DescriptionByteLength);
                    println!("id={} severity={} {}", m.ID.0, m.Severity.0,
                        String::from_utf8_lossy(description).trim_end_matches('\0'));
                }
                messages += n;
                closed?;
                device.GetDeviceRemovedReason()?;
            }
            assert_eq!(messages, 0);
        }
        Ok(())
    }

    #[test]
    fn compute_barrier_sanitization_strips_graphics_states_and_drops_noops() {
        // Purely graphics-only global barrier becomes a no-op and is omitted.
        let gfx_only = Global {
            sync: [SYNC_DEPTH_STENCIL, SYNC_DEPTH_STENCIL],
            access: [ACCESS_DEPTH_STENCIL_WRITE, ACCESS_DEPTH_STENCIL_WRITE],
        };
        assert_eq!(sanitize_compute_global(&gfx_only), None);

        // ALL_SHADING -> COMPUTE_SHADING, UAV/SRV preserved.
        let uav_to_srv = Global {
            sync: [SYNC_ALL_SHADING, SYNC_ALL_SHADING],
            access: [ACCESS_UNORDERED_ACCESS, ACCESS_SHADER_RESOURCE],
        };
        let sanitized = sanitize_compute_global(&uav_to_srv).expect("compute-visible global");
        assert_eq!(sanitized.sync, [SYNC_COMPUTE_SHADING, SYNC_COMPUTE_SHADING]);
        assert_eq!(sanitized.access, [ACCESS_UNORDERED_ACCESS, ACCESS_SHADER_RESOURCE]);

        // Texture barrier: DIRECT_QUEUE_GENERIC_READ (19) -> queue-agnostic GENERIC_READ (1)
        // and RENDER_TARGET (2) -> LAYOUT_COMMON (0), keeping COPY_SOURCE valid.
        let tex = Texture {
            sync: [SYNC_ALL_SHADING, SYNC_ALL_SHADING | SYNC_COPY],
            access: [ACCESS_UNORDERED_ACCESS, ACCESS_SHADER_RESOURCE | ACCESS_COPY_SOURCE],
            layout: [LAYOUT_RENDER_TARGET, LAYOUT_DIRECT_GENERIC_READ],
            resource: std::ptr::null_mut(),
            sub: [0; 6],
            flags: 0,
        };
        let st = sanitize_compute_texture(&tex).expect("valid compute texture transition");
        assert_eq!(st.layout, [LAYOUT_COMMON, LAYOUT_GENERIC_READ]);
        assert_eq!(st.sync, [SYNC_ALL, SYNC_COMPUTE_SHADING | SYNC_COPY]);
        assert_eq!(st.access, [ACCESS_COMMON, ACCESS_SHADER_RESOURCE | ACCESS_COPY_SOURCE]);

        // Every SDK COMPUTE_QUEUE_* layout maps to its exact access compatibility mask
        // and every RTAS / CLEAR_UAV sync & access flag survives compute sanitization.
        {
            use windows::Win32::Graphics::Direct3D12::*;
            let rtas = Global {
                sync: [
                    D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE.0 as u32,
                    D3D12_BARRIER_SYNC_RAYTRACING.0 as u32
                        | D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO.0 as u32
                        | D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW.0 as u32,
                ],
                access: [
                    D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE.0 as u32,
                    D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ.0 as u32,
                ],
            };
            assert_eq!(sanitize_compute_global(&rtas), Some(rtas));

            for (dq, want) in [
                (D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COMMON.0 as u32, LAYOUT_COMMON),
                (D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_GENERIC_READ.0 as u32, LAYOUT_GENERIC_READ),
                (D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS.0 as u32, LAYOUT_UNORDERED_ACCESS),
                (D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_SHADER_RESOURCE.0 as u32, LAYOUT_SHADER_RESOURCE),
                (D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_SOURCE.0 as u32, LAYOUT_COPY_SOURCE),
                (D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_DEST.0 as u32, LAYOUT_COPY_DEST),
            ] {
                assert_eq!(compute_layout(dq), want);
            }

            let cq_gr = Texture {
                sync: [SYNC_COMPUTE_SHADING, SYNC_COMPUTE_SHADING | SYNC_COPY],
                access: [ACCESS_UNORDERED_ACCESS, ACCESS_SHADER_RESOURCE | ACCESS_COPY_SOURCE],
                layout: [
                    D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS.0 as u32,
                    D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_GENERIC_READ.0 as u32,
                ],
                resource: std::ptr::null_mut(),
                sub: [0; 6],
                flags: 0,
            };
            let scq = sanitize_compute_texture(&cq_gr).expect("COMPUTE_QUEUE_UAV -> COMPUTE_QUEUE_GENERIC_READ");
            assert_eq!(scq.layout, cq_gr.layout);
            assert_eq!(scq.access, cq_gr.access);
        }

        // Compute sanitization must preserve the execution scope for UNDEFINED.
        let undef = Texture {
            sync: [SYNC_ALL, SYNC_COPY],
            access: [ACCESS_COMMON, ACCESS_COPY_DEST],
            layout: [LAYOUT_UNDEFINED, LAYOUT_COPY_DEST],
            resource: std::ptr::null_mut(),
            sub: [0; 6],
            flags: 0,
        };
        let su = sanitize_compute_texture(&undef).expect("undefined-to-copy-dest transition");
        assert_eq!(su.sync, [SYNC_ALL, SYNC_COPY]);
        assert_eq!(su.access, [ACCESS_NO_ACCESS, ACCESS_COPY_DEST]);
        assert_eq!(su.layout, [LAYOUT_UNDEFINED, LAYOUT_COPY_DEST]);
    }

    #[test]
    fn global_compaction_keeps_ordering_boundaries_in_place() {
        let no_access = Global { sync: [SYNC_ALL; 2], access: [ACCESS_NO_ACCESS, ACCESS_SHADER_RESOURCE] };
        let split = Global { sync: [SYNC_SPLIT, SYNC_ALL], access: [ACCESS_SHADER_RESOURCE; 2] };
        for fence in [no_access, split] {
            let input = vec![FULL, fence, FULL];
            let mut merged = input.clone();
            dedup_globals(&mut merged);
            assert_eq!(merged, input);
        }
    }

    #[test]
    fn twin_barrier_actions_gates_global_and_discard() {
        assert_eq!(twin_barrier_actions(LAYOUT_DEPTH_STENCIL_WRITE, LAYOUT_SHADER_RESOURCE, 0), (false, None));
        assert_eq!(twin_barrier_actions(LAYOUT_SHADER_RESOURCE, LAYOUT_DEPTH_STENCIL_WRITE, 0), (false, None));
        assert_eq!(twin_barrier_actions(LAYOUT_DEPTH_STENCIL_WRITE, LAYOUT_DEPTH_STENCIL_READ, 0), (false, None));

        assert_eq!(twin_barrier_actions(LAYOUT_DEPTH_STENCIL_WRITE, LAYOUT_UNORDERED_ACCESS, 0), (true, Some(true)));
        assert_eq!(
            twin_barrier_actions(LAYOUT_DEPTH_STENCIL_WRITE, LAYOUT_UNORDERED_ACCESS, BARRIER_FLAG_DISCARD),
            (true, None)
        );
        assert_eq!(twin_barrier_actions(LAYOUT_UNDEFINED, LAYOUT_UNORDERED_ACCESS, 0), (true, None));

        assert_eq!(twin_barrier_actions(LAYOUT_UNORDERED_ACCESS, LAYOUT_DEPTH_STENCIL_WRITE, 0), (true, Some(false)));
        assert_eq!(
            twin_barrier_actions(LAYOUT_UNORDERED_ACCESS, LAYOUT_DEPTH_STENCIL_WRITE, BARRIER_FLAG_DISCARD),
            (true, None)
        );
        assert_eq!(twin_barrier_actions(LAYOUT_UNORDERED_ACCESS, LAYOUT_UNDEFINED, 0), (true, None));
        assert_eq!(twin_barrier_actions(LAYOUT_UNORDERED_ACCESS, LAYOUT_UNORDERED_ACCESS, 0), (true, None));
        assert_eq!(twin_barrier_actions(LAYOUT_DIRECT_UNORDERED_ACCESS, LAYOUT_SHADER_RESOURCE, 0), (true, None));
    }

    #[test]
    fn dedup_globals_merges_same_sync_subsumes_aggregates_and_preserves_split_and_no_access() {
        let g1 = Global {
            sync: [SYNC_COMPUTE_SHADING; 2],
            access: [ACCESS_UNORDERED_ACCESS, ACCESS_SHADER_RESOURCE],
        };
        let g2 = Global {
            sync: [SYNC_COMPUTE_SHADING; 2],
            access: [ACCESS_SHADER_RESOURCE, ACCESS_SHADER_RESOURCE],
        };
        let mut mergeable = vec![g1, g2];
        dedup_globals(&mut mergeable);
        assert_eq!(mergeable.len(), 1);
        assert_eq!(
            mergeable[0].access,
            [ACCESS_UNORDERED_ACCESS | ACCESS_SHADER_RESOURCE, ACCESS_SHADER_RESOURCE]
        );

        let wider = Global {
            sync: [SYNC_ALL_SHADING; 2],
            access: [ACCESS_UNORDERED_ACCESS, ACCESS_SHADER_RESOURCE],
        };
        let mut sub = vec![g1, wider];
        dedup_globals(&mut sub);
        assert_eq!(sub, vec![wider]);

        let split = Global {
            sync: [SYNC_COMPUTE_SHADING, SYNC_SPLIT],
            access: [ACCESS_UNORDERED_ACCESS, ACCESS_SHADER_RESOURCE],
        };
        let mut with_full = vec![g1, split, FULL];
        dedup_globals(&mut with_full);
        assert_eq!(with_full, vec![g1, split, FULL]);

        let no_acc = Global {
            sync: [SYNC_COMPUTE_SHADING; 2],
            access: [ACCESS_NO_ACCESS, ACCESS_SHADER_RESOURCE],
        };
        let mut keep_no_acc = vec![g1, no_acc];
        dedup_globals(&mut keep_no_acc);
        assert_eq!(keep_no_acc.len(), 2);
    }

    #[test]
    fn transition_run_expansion_preserves_per_subresource_order() {
        let make = |mip, slice| Texture {
            sync: [SYNC_COMPUTE_SHADING; 2],
            access: [ACCESS_UNORDERED_ACCESS, ACCESS_SHADER_RESOURCE],
            layout: [LAYOUT_UNORDERED_ACCESS, LAYOUT_SHADER_RESOURCE],
            resource: std::ptr::null_mut(),
            sub: [mip, 1, slice, 1, 0, 1],
            flags: 0,
        };
        let expand = |items: &[Texture]| {
            let mut visits = std::collections::BTreeMap::new();
            for t in items {
                let [m, n, s, k, ..] = t.sub;
                for slice in s..s + k {
                    for mip in m..m + n {
                        visits.entry((slice, mip)).or_insert_with(Vec::new).push((t.layout, t.sync, t.access));
                    }
                }
            }
            visits
        };
        for slices in 1..=4 {
            for mips in 1..=8 {
                let mut src = Vec::new();
                for slice in 0..slices {
                    for mip in 0..mips {
                        src.push(make(mip, slice));
                    }
                }
                let mut reverse = make(0, 0);
                reverse.layout.reverse();
                reverse.access.reverse();
                src.push(reverse);
                let merged = transition_runs(&src);
                assert_eq!(expand(&src), expand(&merged));
                assert_eq!(merged.len(), 2);
            }
        }
        let a = make(0, 0);
        let b = make(1, 0);
        for boundary in [
            Texture { sync: [SYNC_SPLIT, SYNC_ALL], ..a },
            Texture { access: [ACCESS_NO_ACCESS; 2], ..a },
            Texture { layout: [LAYOUT_UNDEFINED; 2], ..a },
            Texture { flags: BARRIER_FLAG_DISCARD, ..a },
        ] {
            assert!(adjacent_transition(&boundary, &Texture { sub: b.sub, ..boundary }).is_none());
        }
        let extreme = Texture { sub: [u32::MAX - 1, 3, 0, 1, 0, 1], ..a };
        assert!(adjacent_transition(&extreme, &b).is_none());
    }

    #[test]
    fn transition_runs_merges_contiguous_mip_and_slice_rectangles_only() {
        let make = |mip: u32, slice: u32| Texture {
            sync: [SYNC_COMPUTE_SHADING; 2],
            access: [ACCESS_UNORDERED_ACCESS, ACCESS_SHADER_RESOURCE],
            layout: [LAYOUT_DIRECT_UNORDERED_ACCESS, LAYOUT_DIRECT_SHADER_RESOURCE],
            resource: std::ptr::null_mut(),
            sub: [mip, 1, slice, 1, 0, 1],
            flags: 0,
        };
        let input = [make(1, 2), make(2, 2), make(1, 3), make(2, 3), make(1, 4)];
        let runs = transition_runs(&input);
        assert_eq!(runs.len(), 2);
        assert_eq!(runs[0].sub, [1, 2, 2, 2, 0, 1]);
        assert_eq!(runs[1].sub, input[4].sub);

        let split = [make(0, 0), Texture { flags: BARRIER_FLAG_DISCARD, ..make(1, 0) }];
        assert_eq!(transition_runs(&split).len(), 2);
        let whole = [make(0, 0), Texture { sub: WHOLE, ..make(1, 0) }];
        assert_eq!(transition_runs(&whole).len(), 2);
    }

    #[test]
    fn card_copy_barriers_scope_raw_and_war_without_sync_all_or_common() {
        let src = 0x1000usize as *mut core::ffi::c_void;
        let dst = 0x2000usize as *mut core::ffi::c_void;

        // Direct list, first copy into slab (dst_was_readable = false): only src RAW barrier.
        let (before_direct_first, n) = card_copy_barriers_before(false, Some(src), dst, false);
        assert_eq!(n, 1);
        assert_eq!(before_direct_first[0].resource, src);
        assert_eq!(before_direct_first[0].sync, [SYNC_ALL_SHADING | SYNC_CLEAR_UAV | SYNC_COPY, SYNC_COPY]);
        assert_eq!(before_direct_first[0].access, [ACCESS_UNORDERED_ACCESS | ACCESS_COPY_DEST, ACCESS_COPY_SOURCE]);

        // Direct list, reuse readable slab: dst + src barriers; dst includes SYNC_DRAW.
        let (before_direct, n) = card_copy_barriers_before(false, Some(src), dst, true);
        assert_eq!(n, 2);
        assert_eq!(before_direct[0].resource, dst);
        assert_eq!(before_direct[0].sync, [SYNC_DRAW | SYNC_ALL_SHADING, SYNC_COPY]);
        assert_eq!(before_direct[0].access, [ACCESS_CONSTANT_BUFFER | ACCESS_SHADER_RESOURCE, ACCESS_COPY_DEST]);

        // Direct list after: dst readable + src WAR barrier.
        let (after_direct, n) = card_copy_barriers_after(false, Some(src), dst);
        assert_eq!(n, 2);
        assert_eq!(after_direct[0].sync, [SYNC_COPY, SYNC_DRAW | SYNC_ALL_SHADING]);
        assert_eq!(after_direct[1].resource, src);
        assert_eq!(after_direct[1].sync, [SYNC_COPY, SYNC_ALL_SHADING | SYNC_CLEAR_UAV | SYNC_COPY]);
        assert_eq!(after_direct[1].access, [ACCESS_COPY_SOURCE, ACCESS_UNORDERED_ACCESS | ACCESS_COPY_DEST]);

        // Compute list: strictly omits SYNC_DRAW and SYNC_ALL_SHADING (uses SYNC_COMPUTE_SHADING).
        let (before_compute, n) = card_copy_barriers_before(true, Some(src), dst, true);
        assert_eq!(n, 2);
        assert_eq!(before_compute[0].sync, [SYNC_COMPUTE_SHADING, SYNC_COPY]);
        assert_eq!(before_compute[1].sync, [SYNC_COMPUTE_SHADING | SYNC_CLEAR_UAV | SYNC_COPY, SYNC_COPY]);
        let (after_compute, n) = card_copy_barriers_after(true, Some(src), dst);
        assert_eq!(n, 2);
        assert_eq!(after_compute[0].sync, [SYNC_COPY, SYNC_COMPUTE_SHADING]);
        assert_eq!(after_compute[1].sync, [SYNC_COPY, SYNC_COMPUTE_SHADING | SYNC_CLEAR_UAV | SYNC_COPY]);

        // Legacy-created src passes `src = None`: only enhanced dst barriers are emitted.
        let (before_dst_only_first, n) = card_copy_barriers_before(false, None, dst, false);
        assert_eq!(n, 0);
        let _ = before_dst_only_first;
        let (before_dst_only_reuse, n) = card_copy_barriers_before(false, None, dst, true);
        assert_eq!(n, 1);
        assert_eq!(before_dst_only_reuse[0].resource, dst);
        let (after_dst_only, n) = card_copy_barriers_after(false, None, dst);
        assert_eq!(n, 1);
        assert_eq!(after_dst_only[0].resource, dst);

        // Never emit SYNC_ALL or ACCESS_COMMON on any card-copy barrier.
        for b in before_direct
            .iter()
            .chain(after_direct.iter())
            .chain(before_compute.iter())
            .chain(after_compute.iter())
        {
            assert_eq!(b.sync[0] & SYNC_ALL, 0);
            assert_eq!(b.sync[1] & SYNC_ALL, 0);
            assert_ne!(b.access[0], ACCESS_COMMON);
            assert_ne!(b.access[1], ACCESS_COMMON);
        }
    }

    #[test]
    fn queue_specific_shader_resource_layouts_promote_to_copy_source_compatible_generic_read() {
        let (l_dir, a_dir, s_dir) = side(LAYOUT_DIRECT_SHADER_RESOURCE, ACCESS_SHADER_RESOURCE, SYNC_PIXEL_SHADING, false);
        assert_eq!(l_dir, LAYOUT_DIRECT_GENERIC_READ);
        assert_eq!(a_dir, ACCESS_SHADER_RESOURCE | ACCESS_COPY_SOURCE);
        assert_eq!(s_dir, SYNC_PIXEL_SHADING | SYNC_COPY);
        assert!(holds_for_queue(l_dir, ACCESS_COPY_SOURCE, false));

        let (l_cmp, a_cmp, s_cmp) = side(LAYOUT_COMPUTE_SHADER_RESOURCE, ACCESS_SHADER_RESOURCE, SYNC_COMPUTE_SHADING, false);
        assert_eq!(l_cmp, LAYOUT_COMPUTE_GENERIC_READ);
        assert_eq!(a_cmp, ACCESS_SHADER_RESOURCE | ACCESS_COPY_SOURCE);
        assert_eq!(s_cmp, SYNC_COMPUTE_SHADING | SYNC_COPY);
        assert!(holds_for_queue(l_cmp, ACCESS_COPY_SOURCE, true));
        assert!(valid_on_compute(l_cmp));
        assert!(!valid_on_compute(LAYOUT_DEPTH_STENCIL_WRITE));
    }
}

#[cfg(test)]
mod card_copy_test;
