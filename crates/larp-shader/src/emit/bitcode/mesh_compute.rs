// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Standalone alternative for a full mesh signature that cannot fit in 32 KiB.
//! Keep the mesh programme through optimisation. Only replace its three export
//! operations, in place. A vertex shader replays the exact 32-bit components.
//!
//! Dispatch (groups,1,1) once. Bind a private raw buffer at u247 space1.
//! Transition it from UAV to INDEX_BUFFER | INDIRECT_ARGUMENT | NON_PIXEL_SHADER_RESOURCE.
//! Bind it as the R32_UINT index buffer (offset zero) and at t247 space1.
//! Execute one DRAW_INDEXED per group, command stride Layout::group_bytes(),
//! triangle list, no restart. Retire the buffer after the last graphics read.
//! This is an offline emission path. Runtime PSOs continue to use mesh_link.

use super::{Attr, Bin, Cast, Op, Term, V};
use crate::emit::{
    HostShader, HwStage, ShaderError, container::SigElement, mesh_link, shader::Shader,
};
use std::cell::RefCell;
use std::rc::Rc;

pub const SCRATCH: u8 = 247;
const LANES: u32 = 128;
// Counts are uniform. Each thread writes its own complete copy without
// racing other lanes or introducing divergent control flow around barriers.
// Only the first command is executed. Word 5 records the vertex count.
const COMMAND: u32 = 24;
const VERTICES: u32 = LANES * COMMAND;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Layout {
    vertex_bytes: u32,
}

impl Layout {
    pub fn vertex_bytes(self) -> u32 {
        self.vertex_bytes
    }
    pub fn vertex_offset(self) -> u32 {
        VERTICES
    }
    pub fn index_offset(self) -> u32 {
        VERTICES + self.vertex_bytes * LANES
    }
    pub fn group_bytes(self) -> u32 {
        self.index_offset() + 12 * LANES
    }

    /// Reject a dispatch that would overflow an address or hit the raw
    /// access guard. Splitting would require preserving the original GroupID.
    pub fn bytes_for_groups(self, groups: u32) -> Option<u32> {
        self.group_bytes()
            .checked_mul(groups)
            .filter(|&n| groups <= 65535 && n <= 0x7fff_ffc0)
    }
}

pub struct Pair {
    pub compute: HostShader,
    pub vertex: HostShader,
    pub layout: Layout,
}

pub(in crate::emit) type Capture = Rc<RefCell<Option<(HostShader, Layout)>>>;

/// Reuse the normal translation and its binding plan, with all retries scoped
/// to this thread. The scratch UAV is added after the original plan was read.
pub fn translate(source: &[u8]) -> Result<Pair, ShaderError> {
    emit(|| crate::emit::translate(source))
}

pub fn emit(run: impl FnOnce() -> Result<HostShader, ShaderError>) -> Result<Pair, ShaderError> {
    let out = Capture::default();
    let mut compute = mesh_link::with_compute(out.clone(), run)?;
    let Some((vertex, layout)) = out.take() else {
        return Err(ShaderError::Malformed("no compute mesh exports"));
    };
    if compute.stage != HwStage::Ms || compute.root_uavs.contains(&SCRATCH) {
        return Err(ShaderError::Malformed("unexpected compute mesh bindings"));
    }
    compute.stage = HwStage::Cs;
    compute.root_uavs.push(SCRATCH);
    Ok(Pair {
        compute,
        vertex,
        layout,
    })
}

fn affine(s: &mut Shader, block: usize, base: V, index: V, stride: u32) -> V {
    let step = s.m.i32(stride);
    let offset = s.m.bin(block, Bin::Mul, index, step);
    s.m.bin(block, Bin::Add, base, offset)
}

fn add(s: &mut Shader, b: usize, v: V, n: u32) -> V {
    let k = s.m.i32(n);
    s.m.bin(b, Bin::Add, v, k)
}

fn store(s: &mut Shader, b: usize, handle: V, addr: V, data: &[V]) {
    let undef = s.m.undef(s.t.i32);
    let mut values = [undef; 4];
    values[..data.len()].copy_from_slice(data);
    let mask = s.m.i8((1 << data.len()) - 1);
    let align = s.m.i32(4);
    s.op(
        b,
        "rawBufferStore.i32",
        Attr::NoUnwind,
        s.t.void,
        140,
        &[
            handle, addr, undef, values[0], values[1], values[2], values[3], mask, align,
        ],
    );
}

fn vertex(outputs: Vec<SigElement>, layout: Layout) -> HostShader {
    let mut s = Shader::new(false);
    let b = s.entry;
    s.inputs.push(SigElement {
        name: "SV_VertexID".into(),
        kind: 1,
        comp: 5,
        interp: 0,
        row: Some(0),
        col: 0,
        cols: 1,
        usage: 1,
        index: 0,
        half: false,
    });
    let handle = s.root_srv_handle(SCRATCH);
    let zero = s.m.i32(0);
    let col = s.m.i8(0);
    let undef = s.m.undef(s.t.i32);
    let id = s.op(
        b,
        "loadInput.i32",
        Attr::ReadNone,
        s.t.i32,
        4,
        &[zero, zero, col, undef],
    );
    let shift = s.m.i32(LANES.trailing_zeros());
    let group = s.m.bin(b, Bin::LShr, id, shift);
    let mask = s.m.i32(LANES - 1);
    let lane = s.m.bin(b, Bin::And, id, mask);
    let start = s.m.i32(VERTICES);
    let base = affine(&mut s, b, start, group, layout.group_bytes());
    let base = affine(&mut s, b, base, lane, layout.vertex_bytes);
    let mut offset = 0;
    for (id, e) in outputs.iter().enumerate() {
        let field = s.m.i32(id as u32);
        let addr = add(&mut s, b, base, offset);
        let data = s.raw_buffer_load_i32(b, handle, addr, (1 << e.cols) - 1, 4, false);
        for col in 0..e.cols {
            let word = s.m.extract(b, data, u32::from(col));
            let (op, value) = if e.comp == 9 {
                ("storeOutput.f32", s.m.cast(b, Cast::Bitcast, word, s.t.f32))
            } else {
                ("storeOutput.i32", word)
            };
            let channel = s.m.i8(col);
            s.op(
                b,
                op,
                Attr::NoUnwind,
                s.t.void,
                5,
                &[field, zero, channel, value],
            );
        }
        offset += 4 * u32::from(e.cols);
    }
    s.outputs = outputs;
    s.m.terminate(b, Term::Ret);
    HostShader {
        stage: HwStage::Vs,
        dxil: s.finish(),
        root_srvs: vec![SCRATCH],
        user_data: Vec::new(),
        samplers: Vec::new(),
        static_samplers: Vec::new(),
        root_cbvs: Vec::new(),
        root_uavs: Vec::new(),
        root_indexed_views: Vec::new(),
        half_views: Vec::new(),
        half_accesses: 0,
        constant_reads: Vec::new(),
        slot_views: Vec::new(),
        direct_views: Vec::new(),
        lds_meetings: [0; 2],
    }
}

pub(in crate::emit) fn convert(s: &mut Shader, capture: &Capture) -> Result<(), &'static str> {
    let mesh = s.mesh.take().ok_or("expected mesh stage")?;
    if mesh.max_vertices != LANES
        || mesh.max_primitives != LANES
        || mesh.topology != 2
        || s.threads != Some([LANES, 1, 1])
        || !s.prims.is_empty()
        || !s.inputs.is_empty()
        || s.root_uavs.iter().any(|&(slot, _)| slot == SCRATCH)
    {
        return Err("unsupported compute mesh interface");
    }
    let outputs = std::mem::take(&mut s.outputs);
    let mut offsets = Vec::new();
    let mut size = 0;
    for e in &outputs {
        if !(1..=4).contains(&e.cols)
            || !matches!(e.comp, 4 | 5 | 9)
            || e.usage != (1 << e.cols) - 1
            || e.row.is_none()
        {
            return Err("unsupported compute mesh component");
        }
        offsets.push(size);
        size += 4 * u32::from(e.cols);
    }
    if size == 0 || size > 32 * 16 {
        return Err("invalid compute mesh vertex size");
    }
    let layout = Layout { vertex_bytes: size };
    // Keep phi nodes and terminators in place. New entry values dominate all
    // old instructions, including any exports already in the entry block.
    let bodies: Vec<_> =
        s.m.blocks
            .iter_mut()
            .map(|b| std::mem::take(&mut b.body))
            .collect();
    let entry = s.entry;
    let uav = s.root_uav_handle(SCRATCH);
    let zero = s.m.i32(0);
    let group = s.op(entry, "groupId.i32", Attr::ReadNone, s.t.i32, 94, &[zero]);
    let flat = s.op(
        entry,
        "flattenedThreadIdInGroup.i32",
        Attr::ReadNone,
        s.t.i32,
        96,
        &[],
    );
    let base = affine(s, entry, zero, group, layout.group_bytes());
    let first = affine(s, entry, zero, group, LANES);
    let vertices = add(s, entry, base, VERTICES);
    let indices = add(s, entry, base, layout.index_offset());
    let mut counts = 0;
    let mut writes = vec![0u8; outputs.len()];
    let mut triangles = false;
    for (b, body) in bodies.into_iter().enumerate() {
        for inst in body {
            let code = match &s.m.insts[inst as usize].op {
                Op::Call(f, args) => match s.m.funcs[*f as usize].name.as_str() {
                    "dx.op.setMeshOutputCounts" => Some((168, args.clone())),
                    "dx.op.emitIndices" => Some((169, args.clone())),
                    "dx.op.storeVertexOutput.i32" | "dx.op.storeVertexOutput.f32" => {
                        Some((171, args.clone()))
                    }
                    _ => None,
                },
                _ => None,
            };
            let Some((op, args)) = code else {
                s.m.blocks[b].body.push(inst);
                continue;
            };
            match (op, args.as_slice()) {
                (168, &[_, v, p]) => {
                    counts += 1;
                    let command = affine(s, b, base, flat, COMMAND);
                    let three = s.m.i32(3);
                    let n = s.m.bin(b, Bin::Mul, p, three);
                    let one = s.m.i32(1);
                    let shift = s.m.i32(2);
                    let start = s.m.bin(b, Bin::LShr, indices, shift);
                    store(s, b, uav, command, &[n, one, start, zero]);
                    let tail = add(s, b, command, 16);
                    store(s, b, uav, tail, &[zero, v]);
                }
                (169, &[_, prim, x, y, z]) => {
                    triangles = true;
                    let addr = affine(s, b, indices, prim, 12);
                    let triangle = [x, y, z].map(|v| s.m.bin(b, Bin::Add, first, v));
                    store(s, b, uav, addr, &triangle);
                }
                (171, &[_, id, row, col, value, idx]) => {
                    let id =
                        s.m.int_value(id)
                            .and_then(|v| usize::try_from(v).ok())
                            .ok_or("dynamic vertex field")?;
                    let field = outputs.get(id).ok_or("invalid vertex field")?;
                    let col =
                        s.m.int_value(col)
                            .and_then(|v| u8::try_from(v).ok())
                            .ok_or("dynamic vertex channel")?;
                    if col >= field.cols || s.m.int_value(row) != Some(0) {
                        return Err("invalid vertex component");
                    }
                    writes[id] |= 1 << col;
                    let bits = if field.comp == 9 {
                        s.m.cast(b, Cast::Bitcast, value, s.t.i32)
                    } else {
                        value
                    };
                    let addr = affine(s, b, vertices, idx, size);
                    let addr = add(s, b, addr, offsets[id] + 4 * u32::from(col));
                    store(s, b, uav, addr, &[bits]);
                }
                _ => return Err("unexpected mesh export"),
            }
        }
    }
    if counts != 1 || !triangles || outputs.iter().zip(writes).any(|(e, mask)| e.usage != mask) {
        return Err("incomplete compute mesh exports");
    }
    s.m.drop_unused_functions();
    capture.replace(Some((vertex(outputs, layout), layout)));
    Ok(())
}

#[cfg(all(test, windows))]
mod gpu_tests;

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn scratch_address_range() {
        for n in 65..=71 {
            let layout = Layout {
                vertex_bytes: 4 * n,
            };
            let step = layout.group_bytes();
            assert_eq!(step, LANES * (24 + 4 * n + 12));
            let max = 0x7fff_ffc0 / step;
            assert_eq!(layout.bytes_for_groups(max), Some(max * step));
            for bad in [max + 1, 65536, u32::MAX] {
                assert_eq!(layout.bytes_for_groups(bad), None);
            }
        }
    }
}
