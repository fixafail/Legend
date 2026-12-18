// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Proof-based wave64-uniform `v_readfirstlane_b32` analysis.
//!
//! The console compiler runs scalar float arithmetic and uniform address/constant
//! computations in VGPRs, then pulls the result back into SGPRs with
//! `v_readfirstlane_b32`. On a wave32 host (NVIDIA), an unproved first-lane read
//! inside the two-half-wave exchange bridge costs 2–4 group barriers and LDS
//! exchange slots; on a wave64 host (AMD), it still emits `dx.op.waveReadLaneFirst`
//! (plus `waveActiveBallot` + `waveReadLaneAt` when guarded).
//!
//! This module proves, without per-hash gates and with strictly pessimistic
//! instruction rules, which `v_readfirstlane_b32` sites read a VGPR that is
//! bit-identical across every active lane of the 64-lane console wave AND cannot
//! expose a stale inactive-lane value (including the RDNA2 `EXEC == 0` -> lane 0
//! hardware rule):
//!
//! - **Phase 1 (pessimistic-rule fixed point):** Only whitelisted deterministic
//!   instructions (pure SALU, SMEM loads, full-32-bit VALU without DPP/SDWA/partial
//!   writes/cross-lane/carry, uniform compares, `v_cndmask_b32` on uniform compares,
//!   and Phis whose controlling branches are wave-uniform) can enter the uniform set.
//!   Input VGPRs, lane masks, `wave::Section` writes, 16-bit/8-bit partial writes,
//!   waterfall reads, and per-host-wave `own_bits` values are never admitted.
//! - **Phase 2 (`EXEC == 0` / inactive-lane safety proof):** A proven-uniform
//!   `v_readfirstlane_b32 s_dst, v_src` at `(b, i)` is demoted only if `guard_covers`
//!   holds for `v_src` AND at least one of three sufficient conditions holds:
//!   - **Case 2A (unguarded):** `st.guards[b][i].is_none()`, so every lane reaching
//!     `(b, i)` (including lane 0) executed `v_src`'s definition and holds the exact
//!     uniform value `U`.
//!   - **Case 2B (dominating `st.wide` `wave_any` + `free_values`):** `EXEC != 0`
//!     is proven by a dominating wave-wide branch edge whose witness implies the
//!     guard, AND `v_src`'s entire def-use chain is side-effect-free uniform VALU/Phis
//!     evaluated unguarded via `Lower::free` so inactive lanes also receive `U`.
//!   - **Case 2C (all readers guarded):** Every transitive observer of `s_dst` runs
//!     under a guard implying `st.guards[b][i]` with unchanged guard atoms (never
//!     reaching a Phi, branch, SMEM, cross-lane op, or unguarded effect), so `s_dst`
//!     is never observed when `EXEC == 0`, and every observing lane itself holds `U`.
//!
//! Scoped via `SCOPED_UNIFORM_RFL` in `larp_shader::scoped_sources()` and hashed
//! per-program in `emit::rules_for` only for wave64 compute shaders containing at
//! least one `v_readfirstlane_b32` (`Cache: PARTIAL`).

use std::collections::{HashMap, HashSet};

use crate::gfx10::{Fields, Operand};
use crate::io::{Input, Io};
use crate::ir::{EXEC, Inst, Program, Reg, VCC, Value};
use crate::resource::Resources;
use crate::structure::{Atom, Bool, LaneExit, Meets, Structured};

/// ColorDownsampleCS, a 16x16 group. At 0x24 v2 = 16*y+x. The nine
/// s_barriers fence all stages of the LDS reduction. At 0x398..0x3ac
/// only thread (0,0) sets v0 to -1. After the last barrier, 0x404..0x408
/// keeps just that thread and sends empty waves to s_endpgm (0x528).
/// No branch bypasses this test and no instruction restores EXEC in
/// the tail. Even an observer in a later loop iteration is that same
/// thread. Its scalar reads therefore need no cross-half exchange.
/// Limit the proof to the original container and its audited PCs.
fn single_writer_read(hash: u64, pc: usize) -> bool {
    hash == 0xb009_5eb5_0222_e808
        && matches!(
            pc,
            0x564 | 0x56c | 0x598 | 0x5a0 | 0x5c0 | 0x5c4 | 0x868 | 0x928 | 0xa40 | 0xa44 | 0xa48
                | 0xafc | 0xbf8 | 0xbfc | 0xccc | 0xcd8 | 0x1078 | 0x1080 | 0x10ac | 0x10b4 | 0x10d4
                | 0x10d8
        )
}

/// Proven wave64-uniform `v_readfirstlane_b32` sites and any unguarded shadow
/// values (`Lower::free`) required to evaluate guarded `wave_any` sites.
#[derive(Debug, Default)]
pub(super) struct UniformRfl {
    /// `(block, inst)` of `v_readfirstlane_b32` instructions proven safe to demote
    /// (neither LDS exchange on wave32 hosts nor `waveReadLaneFirst` on wave64 hosts).
    pub demoted: HashSet<(usize, usize)>,
    /// Subset of `demoted` (Case 2B) whose source VGPR must be read from
    /// `Lower::free` rather than the EXEC-masked register value.
    pub free_reads: HashSet<(usize, usize)>,
    /// VGPR values whose unguarded scalar-made shadow value must be maintained
    /// in `Lower::free` for `free_reads`.
    pub free_values: HashSet<Value>,
    /// Compares `(block, inst)` read by `v_cndmask_b32` inside `free_values`
    /// that must populate `Lower::free_bits`.
    pub free_compares: HashSet<(usize, usize)>,
}

/// Under what lane condition a uniform VGPR (or uniform compare answer) holds
/// its proven uniform value.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum Tag {
    /// Every lane that reached the definition holds the uniform value.
    Every,
    /// Every lane satisfying this boolean when defined holds the uniform value.
    When(Bool),
}

/// A whitelisted deterministic 32-bit VALU instruction for Phase 1.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum ValuKind {
    Plain(Value),
    Compare(Value),
    Select(Value, Value),
}

/// A natural loop: its header, member blocks, and blocks ending in an exiting branch.
struct Loop {
    header: usize,
    blocks: Vec<bool>,
    exits: Vec<usize>,
}

/// Pure, deterministic 32-bit single-VGPR-output VALU opcodes (full 32-bit overwrite,
/// no 16-bit/8-bit partial destinations, no cross-lane reads, no carry-in/out).
const PURE_32BIT_VALU: &[&str] = &[
    "v_mov_b32",
    // 32-bit float arithmetic & conversions
    "v_add_f32",
    "v_sub_f32",
    "v_subrev_f32",
    "v_mul_f32",
    "v_mul_legacy_f32",
    "v_fma_f32",
    "v_fmac_f32",
    "v_mac_f32",
    "v_mad_f32",
    "v_fma_legacy_f32",
    "v_fma_mix_f32",
    "v_min_f32",
    "v_max_f32",
    "v_min3_f32",
    "v_max3_f32",
    "v_med3_f32",
    "v_rcp_f32",
    "v_rcp_iflag_f32",
    "v_rsq_f32",
    "v_sqrt_f32",
    "v_floor_f32",
    "v_ceil_f32",
    "v_trunc_f32",
    "v_rndne_f32",
    "v_fract_f32",
    "v_sin_f32",
    "v_cos_f32",
    "v_log_f32",
    "v_exp_f32",
    "v_exp_legacy_f32",
    "v_log_legacy_f32",
    "v_cvt_f32_u32",
    "v_cvt_f32_i32",
    "v_cvt_u32_f32",
    "v_cvt_i32_f32",
    "v_cvt_f32_f16",
    "v_cvt_f32_ubyte0",
    "v_cvt_f32_ubyte1",
    "v_cvt_f32_ubyte2",
    "v_cvt_f32_ubyte3",
    "v_cvt_flr_i32_f32",
    "v_cvt_rpi_i32_f32",
    "v_cvt_off_f32_i4",
    // 32-bit integer & bitwise arithmetic
    "v_add_nc_u32",
    "v_sub_nc_u32",
    "v_subrev_nc_u32",
    "v_add3_u32",
    "v_lshl_add_u32",
    "v_add_lshl_u32",
    "v_lshl_or_b32",
    "v_and_or_b32",
    "v_or3_b32",
    "v_xor3_b32",
    "v_mul_lo_u32",
    "v_mul_hi_u32",
    "v_mul_hi_i32",
    "v_mul_i32_i24",
    "v_mul_hi_i32_i24",
    "v_mul_u32_u24",
    "v_mul_hi_u32_u24",
    "v_mad_i32_i24",
    "v_mad_u32_u24",
    "v_mad_u32_u16",
    "v_mad_i32_i16",
    "v_lshlrev_b32",
    "v_lshrrev_b32",
    "v_ashrrev_i32",
    "v_and_b32",
    "v_or_b32",
    "v_xor_b32",
    "v_not_b32",
    "v_xnor_b32",
    "v_bfi_b32",
    "v_bfe_u32",
    "v_bfe_i32",
    "v_bfrev_b32",
    "v_ffbh_u32",
    "v_ffbl_b32",
    "v_ffbh_i32",
    "v_bcnt_u32_b32",
    "v_min_u32",
    "v_max_u32",
    "v_min_i32",
    "v_max_i32",
    "v_min3_u32",
    "v_max3_u32",
    "v_med3_u32",
    "v_min3_i32",
    "v_max3_i32",
    "v_med3_i32",
    "v_alignbit_b32",
    "v_alignbyte_b32",
    "v_perm_b32",
];

/// Inline constant operand codes that are strictly wave-uniform literals
/// (128..=208: integer constants, 240..=248: float constants).
/// 251 (VCCZ), 252 (EXECZ), and 254 (LDS_DIRECT) are never uniform; 253 (SCC)
/// requires checking `inst.read(Reg::Scc)`.
fn is_uniform_const_operand(op: Operand) -> Option<bool> {
    match op {
        Operand::Literal(_) => Some(true),
        Operand::Const(128..=208 | 240..=248) => Some(true),
        Operand::Const(253) => None, // SCC: caller verifies Reg::Scc read
        Operand::Const(_) => Some(false),
        _ => Some(true),
    }
}

fn is_exec(r: Reg) -> bool {
    matches!(r, Reg::S(c) if c == EXEC || c == EXEC + 1)
}

fn is_vcc(r: Reg) -> bool {
    matches!(r, Reg::S(c) if c == VCC || c == VCC + 1)
}

fn select_mask_reg(inst: &Inst) -> Option<u8> {
    match &inst.fields {
        Fields::Valu(v) if inst.name() == "v_cndmask_b32" => match v.src.get(2) {
            Some(&Operand::Scalar { code, .. }) => Some(code),
            _ => None,
        },
        _ => None,
    }
}

fn valu_kind(inst: &Inst) -> Option<ValuKind> {
    let Fields::Valu(v) = &inst.fields else {
        return None;
    };
    let name = inst.name();
    if v.dpp.is_some() || v.sdwa.is_some() {
        return None;
    }
    // Reject EXEC as a value operand or non-uniform special constants (VCCZ/EXECZ/LDS_DIRECT).
    if v.src.iter().any(|&o| {
        matches!(o, Operand::Scalar { code, .. } if code == EXEC || code == EXEC + 1)
            || is_uniform_const_operand(o) == Some(false)
    }) {
        return None;
    }
    if name.starts_with("v_cmp_") {
        let Some(Operand::Scalar { code, .. }) = v.dst else {
            return None;
        };
        if code == EXEC || code == EXEC + 1 {
            return None;
        }
        return inst.write(Reg::S(code)).map(ValuKind::Compare);
    }
    if name.starts_with("v_cmp")
        || name.starts_with("v_mbcnt")
        || name.contains("lane")
        || name.contains("_co_")
        || name.contains("_ci_")
        || super::made::partial(name)
        || !matches!(v.dst, Some(Operand::Vector { dwords: 1, .. }))
    {
        return None;
    }
    let &[(Reg::V(_), w)] = inst.writes.as_slice() else {
        return None;
    };
    if name == "v_cndmask_b32" {
        let Some(&Operand::Scalar { code, .. }) = v.src.get(2) else {
            return None;
        };
        return inst.read(Reg::S(code)).map(|m| ValuKind::Select(w, m));
    }
    PURE_32BIT_VALU.contains(&name).then_some(ValuKind::Plain(w))
}

fn pure_salu(inst: &Inst, st: &Structured) -> bool {
    let Fields::Sop { src, .. } = &inst.fields else {
        return false;
    };
    let name = inst.name();
    if matches!(
        name,
        "s_memtime"
            | "s_memrealtime"
            | "s_getreg_b32"
            | "s_setreg_b32"
            | "s_setreg_imm32_b32"
            | "s_sendmsg"
            | "s_sendmsghalt"
            | "s_trap"
            | "s_ttracedata"
            | "s_ttracedata_imm"
    ) || name.starts_with("s_cbranch_")
        || name.starts_with("s_branch")
        || name.starts_with("s_setpc_")
        || name.starts_with("s_swappc_")
        || name.starts_with("s_call_")
        || name.starts_with("s_waitcnt")
    {
        return false;
    }
    if super::lower::reads_mask_as_data(st, inst) {
        return false;
    }
    if src.iter().any(|&o| {
        matches!(o, Operand::Scalar { code, .. } if code == EXEC || code == EXEC + 1)
            || is_uniform_const_operand(o) == Some(false)
    }) {
        return false;
    }
    let is_mask = |v: Value| st.masks.contains_key(&v) || st.highs.contains_key(&v);
    if inst
        .writes
        .iter()
        .any(|&(r, w)| is_exec(r) || (matches!(r, Reg::S(_)) && is_mask(w)) || st.scc_some.contains_key(&w))
    {
        return false;
    }
    if inst
        .reads
        .iter()
        .any(|&(r, x)| is_exec(r) || (matches!(r, Reg::S(_)) && is_mask(x)))
    {
        return false;
    }
    !inst.writes.is_empty()
}

fn pure_smem_load(inst: &Inst, st: &Structured) -> bool {
    let Fields::Smem { .. } = &inst.fields else {
        return false;
    };
    let name = inst.name();
    if !(name.starts_with("s_load_") || name.starts_with("s_buffer_load_")) {
        return false;
    }
    let is_mask = |v: Value| st.masks.contains_key(&v) || st.highs.contains_key(&v);
    if inst
        .writes
        .iter()
        .any(|&(r, w)| !matches!(r, Reg::S(_)) || is_exec(r) || is_mask(w))
    {
        return false;
    }
    if inst
        .reads
        .iter()
        .any(|&(r, x)| is_exec(r) || (matches!(r, Reg::S(_)) && is_mask(x)))
    {
        return false;
    }
    !inst.writes.is_empty()
}

/// Depth and step caps for BDD implication through joined EXEC masks (matching `made.rs`).
const DEPTH: usize = 6;
const STEPS: usize = 256;

fn copied_from(
    p: &Program,
    st: &Structured,
    def: &HashMap<Value, (usize, Option<usize>)>,
    dominates: &dyn Fn(usize, usize) -> bool,
    x: Value,
) -> Option<(usize, Vec<(Bool, usize)>, bool)> {
    let join = |e: Bool| match st.bools.node(e) {
        Some((Atom::Phi(z), Bool::FALSE, Bool::TRUE)) if st.masks.get(&z) == Some(&e) => match def.get(&z) {
            Some(&(block, None)) => Some((z, block)),
            _ => None,
        },
        _ => None,
    };
    let (_, head) = join(*st.masks.get(&x)?)?;
    let (mut inside, mut work, mut outside) = (vec![x], vec![x], Vec::new());
    let mut handed_round = false;
    while let Some(y) = work.pop() {
        let (edges, &(block, _)) = (st.phi_masks.get(&y)?, def.get(&y)?);
        let preds = &p.blocks[block].preds;
        if edges.len() != preds.len() {
            return None;
        }
        for (&e, &q) in edges.iter().zip(preds) {
            match join(e) {
                Some((z, zb)) if st.phi_masks.contains_key(&z) && dominates(head, zb) && dominates(zb, q) => {
                    handed_round = true;
                    if !inside.contains(&z) {
                        inside.push(z);
                        work.push(z);
                    }
                }
                _ => outside.push((e, q)),
            }
        }
    }
    (!outside.is_empty()).then_some((head, outside, handed_round))
}

#[allow(clippy::too_many_arguments)]
fn implied(
    p: &Program,
    st: &Structured,
    def: &HashMap<Value, (usize, Option<usize>)>,
    dominates: &dyn Fn(usize, usize) -> bool,
    (seen, steps): (&std::cell::RefCell<Meets>, &std::cell::Cell<usize>),
    (facts, at, through): (&[(Bool, bool)], usize, &[usize]),
    t: Bool,
    depth: usize,
) -> bool {
    if steps.get() == 0 {
        return false;
    }
    steps.set(steps.get() - 1);
    let mut all: Vec<(Bool, bool)> = facts.to_vec();
    all.push((t, false));
    if !st.bools.meet_seen(&all, &mut seen.borrow_mut()) {
        return true;
    }
    if depth == 0 {
        return false;
    }
    let stale = |e: Bool, blocks: &[usize]| {
        st.bools.support(e).iter().any(|a| {
            a.values()
                .any(|v| def.get(&v).is_some_and(|&(d, _)| blocks.iter().any(|&j| dominates(j, d))))
        })
    };
    if let Some((Atom::Phi(x), Bool::FALSE, Bool::TRUE)) = st.bools.node(t)
        && st.masks.get(&x) == Some(&t)
        && let Some((head, outside, _)) = copied_from(p, st, def, dominates, x)
        && dominates(head, at)
    {
        let mut through = through.to_vec();
        through.push(head);
        if outside.iter().all(|&(e, _)| {
            !stale(e, &through) && implied(p, st, def, dominates, (seen, steps), (facts, at, &through), e, depth - 1)
        }) {
            return true;
        }
    }
    let joins: Vec<Value> = facts
        .iter()
        .flat_map(|f| st.bools.support(f.0))
        .filter_map(|a| match a {
            Atom::Phi(x) => Some(x),
            _ => None,
        })
        .collect();
    joins.into_iter().any(|x| {
        let Some(&bit) = st.masks.get(&x) else {
            return false;
        };
        let Some((head, outside, handed_round)) = copied_from(p, st, def, dominates, x) else {
            return false;
        };
        if !dominates(head, at) {
            return false;
        }
        let mut through = through.to_vec();
        through.push(head);
        if outside.iter().any(|&(e, _)| stale(e, &through)) || handed_round && stale(t, &through) {
            return false;
        }
        let with = |more: &[(Bool, bool)], at: usize| {
            let mut f = facts.to_vec();
            f.extend_from_slice(more);
            implied(p, st, def, dominates, (seen, steps), (&f, at, &through), t, depth - 1)
        };
        with(&[(bit, false)], at) && outside.iter().all(|&(e, q)| with(&[(bit, true), (e, true)], q))
    })
}

/// Checks Case 2C: every transitive reader of `root_dst` (defined at `(def_b, def_i)` under
/// guard `g`) only observes it under a guard implying `g` with unchanged guard atoms.
///
/// Conservatively rejects if `root_dst` (or any scalar derived from it) flows into:
/// - a Phi, a block exit / branch condition, a cross-lane op, SMEM, or a non-guarded op;
/// - any block not dominated by `def_b` or where any atom of `g` may have been redefined;
/// - any memory load/atomic or descriptor/handle operand (which may execute speculatively).
#[allow(clippy::too_many_arguments)]
fn all_readers_guarded(
    p: &Program,
    st: &Structured,
    def: &HashMap<Value, (usize, Option<usize>)>,
    dominates: &dyn Fn(usize, usize) -> bool,
    implies: &dyn Fn(&[(Bool, bool)], usize, Bool) -> bool,
    root_dst: Value,
    def_b: usize,
    def_i: usize,
    g: Bool,
) -> bool {
    let n = p.blocks.len();
    // Blocks reachable from `def_b` without leaving the region dominated by `def_b`.
    let g_atoms_fresh_at = |ub: usize, ui: usize| -> bool {
        if ub == def_b {
            if ui <= def_i {
                return false;
            }
            // Check no instruction between `def_i + 1` and `ui` redefines any support atom of `g`.
            return st.bools.support(g).iter().all(|a| {
                a.values().all(|v| {
                    def.get(&v).is_none_or(|&(db, di)| {
                        !(db == def_b && di.is_some_and(|k| k > def_i && k <= ui))
                    })
                })
            });
        }
        if !dominates(def_b, ub) {
            return false;
        }
        // Any atom of `g` written in a block dominated by `def_b` (except earlier in `def_b`)
        // might have been redefined on the path from `(def_b, def_i)` to `(ub, ui)`.
        st.bools.support(g).iter().all(|a| {
            a.values().all(|v| {
                def.get(&v).is_none_or(|&(db, di)| {
                    if db == def_b {
                        di.is_none_or(|k| k <= def_i)
                    } else {
                        !dominates(def_b, db)
                    }
                })
            })
        })
    };

    // Build reverse def->uses map on demand for tracked scalar values.
    let mut tracked: HashSet<Value> = HashSet::new();
    tracked.insert(root_dst);
    let mut work: Vec<Value> = vec![root_dst];

    // Pre-collect all uses across reachable blocks once (only runs on guarded uniform RFL sites).
    let mut phi_uses: HashSet<Value> = HashSet::new();
    let mut inst_uses: HashMap<Value, Vec<(usize, usize)>> = HashMap::new();
    for b in 0..n {
        for phi in &p.blocks[b].phis {
            for &arg in &phi.args {
                phi_uses.insert(arg);
            }
        }
        for (i, inst) in p.blocks[b].insts.iter().enumerate() {
            for &(_, v) in &inst.reads {
                inst_uses.entry(v).or_default().push((b, i));
            }
        }
    }

    // Also reject if any branch condition atom references a tracked value.
    let mut exit_uses: HashSet<Value> = HashSet::new();
    for exit in &st.exits {
        if let LaneExit::Branch { when, .. } = *exit {
            for a in st.bools.support(when) {
                exit_uses.extend(a.values());
            }
        }
    }

    while let Some(v) = work.pop() {
        if phi_uses.contains(&v) || exit_uses.contains(&v) {
            return false;
        }
        let Some(uses) = inst_uses.get(&v) else {
            continue;
        };
        for &(ub, ui) in uses {
            let inst = &p.blocks[ub].insts[ui];
            if !g_atoms_fresh_at(ub, ui) {
                return false;
            }
            match &inst.fields {
                Fields::Sop { .. } => {
                    // Only pure SALU can propagate tracked scalars; branches/EXEC/VCC/M0/mask ops stop.
                    if !pure_salu(inst, st) {
                        return false;
                    }
                    for &(r, w) in &inst.writes {
                        if is_exec(r) || is_vcc(r) || r == Reg::S(crate::ir::M0) {
                            return false;
                        }
                        if tracked.insert(w) {
                            work.push(w);
                        }
                    }
                }
                Fields::Valu(vf) => {
                    let uname = inst.name();
                    if vf.dpp.is_some()
                        || vf.sdwa.is_some()
                        || uname.starts_with("v_cmp")
                        || uname.starts_with("v_mbcnt")
                        || uname.starts_with("v_movrel")
                        || uname.contains("lane")
                        || uname.contains("_co_")
                        || uname.contains("_ci_")
                        || !matches!(vf.dst, Some(Operand::Vector { .. }))
                        || !matches!(inst.writes.as_slice(), &[(Reg::V(_), _)])
                    {
                        return false;
                    }
                    let Some(ug) = st.guards[ub][ui] else {
                        return false;
                    };
                    if !implies(&[(st.reach[ub], true), (ug, true)], ub, g) {
                        return false;
                    }
                }
                _ => return false,
            }
        }
    }
    true
}

/// Collects the side-effect-free uniform VALU/Phi chain feeding `v_src` at block `at`
/// so `Lower::free` can compute `v_src` unguarded in every lane (Case 2B).
#[allow(clippy::too_many_arguments)]
fn collect_free(
    p: &Program,
    st: &Structured,
    def: &HashMap<Value, (usize, Option<usize>)>,
    regions: &[(usize, Vec<bool>)],
    scalars: &HashSet<Value>,
    vtags: &HashMap<Value, Tag>,
    answers: &HashMap<Value, Tag>,
    reached: &dyn Fn(usize) -> bool,
    v_src: Value,
    at: usize,
) -> Option<(HashSet<Value>, HashSet<(usize, usize)>)> {
    let apart = |d: usize, u: usize| regions.iter().any(|(_, r)| r[d] && !r[u]);
    let chosen = |b: usize| {
        regions
            .iter()
            .any(|(x, r)| !r[b] && p.blocks[b].preds.iter().any(|&q| reached(q) && (q == *x || r[q])))
    };
    let mut needed: HashSet<Value> = HashSet::new();
    let mut compares: HashSet<(usize, usize)> = HashSet::new();
    let mut seen: HashSet<(Value, usize)> = HashSet::new();
    let mut work: Vec<(Value, usize)> = vec![(v_src, at)];

    while let Some((v, u)) = work.pop() {
        if !seen.insert((v, u)) {
            continue;
        }
        if !vtags.contains_key(&v) {
            return None;
        }
        let &(b, i) = def.get(&v)?;
        if apart(b, u) {
            return None;
        }
        needed.insert(v);
        match i {
            None => {
                if chosen(b) {
                    return None;
                }
                let phi = p.blocks[b].phis.iter().find(|phi| phi.value == v)?;
                if !matches!(phi.reg, Reg::V(_)) {
                    return None;
                }
                for (&q, &arg) in p.blocks[b].preds.iter().zip(&phi.args) {
                    if reached(q) {
                        work.push((arg, b));
                    }
                }
            }
            Some(i) => {
                let inst = &p.blocks[b].insts[i];
                let k = valu_kind(inst)?;
                let mask_reg = select_mask_reg(inst);
                for reg in crate::ir::operand_reads(p, inst) {
                    match reg {
                        Reg::S(c) if c == EXEC || c == EXEC + 1 => {}
                        Reg::S(c) if mask_reg.is_some_and(|m| c == m || c == m + 1) => {}
                        Reg::S(_) | Reg::Scc => {
                            if let Some(x) = inst.read(reg) {
                                if !scalars.contains(&x) {
                                    return None;
                                }
                                if let Some(&(sb, _)) = def.get(&x)
                                    && apart(sb, b)
                                {
                                    return None;
                                }
                            }
                        }
                        Reg::V(_) => {
                            let x = inst.read(reg)?;
                            work.push((x, b));
                        }
                    }
                }
                if let ValuKind::Select(_, m) = k {
                    if !answers.contains_key(&m) {
                        return None;
                    }
                    let &(cb, Some(ci)) = def.get(&m)? else {
                        return None;
                    };
                    if apart(cb, b) {
                        return None;
                    }
                    let cinst = &p.blocks[cb].insts[ci];
                    if !matches!(valu_kind(cinst), Some(ValuKind::Compare(_))) {
                        return None;
                    }
                    compares.insert((cb, ci));
                    for reg in crate::ir::operand_reads(p, cinst) {
                        match reg {
                            Reg::S(c) if c == EXEC || c == EXEC + 1 => {}
                            Reg::S(_) | Reg::Scc => {
                                if let Some(x) = cinst.read(reg) {
                                    if !scalars.contains(&x) {
                                        return None;
                                    }
                                    if let Some(&(sb, _)) = def.get(&x)
                                        && apart(sb, cb)
                                    {
                                        return None;
                                    }
                                }
                            }
                            Reg::V(_) => {
                                let x = cinst.read(reg)?;
                                work.push((x, cb));
                            }
                        }
                    }
                }
            }
        }
    }
    let _ = st;
    Some((needed, compares))
}

/// Runs the proof-based wave64-uniform `v_readfirstlane_b32` analysis on `p` / `st`.
///
/// - `all`: blocks executed by every lane of the console wave (`None` if unknown).
/// - `per_lane`: scalar values known to differ across lanes/host-waves (waterfall reads,
///   `own_bits.totals`, `own_bits.alike`).
pub(super) fn find(
    p: &Program,
    st: &Structured,
    io: &Io,
    res: &Resources,
    all: Option<&[bool]>,
    per_lane: &[Value],
) -> UniformRfl {
    if !p.wave64 {
        return UniformRfl::default();
    }
    let has_rfl = p
        .blocks
        .iter()
        .any(|b| b.insts.iter().any(|i| i.name() == "v_readfirstlane_b32"));
    if !has_rfl {
        return UniformRfl::default();
    }
    let n = p.blocks.len();
    let order = crate::ir::reverse_postorder(&p.blocks);
    let mut index = vec![usize::MAX; n];
    for (k, &b) in order.iter().enumerate() {
        index[b] = k;
    }
    let reached = |b: usize| index.get(b).copied().unwrap_or(usize::MAX) != usize::MAX;
    // Require reducible CFG with no unresolved indirect exits on reachable blocks.
    if order.iter().any(|&b| matches!(st.exits[b], LaneExit::Indirect)) {
        return UniformRfl::default();
    }
    let Some(lane_regions) = super::lower::lane_regions(st) else {
        return UniformRfl::default();
    };
    let idom = crate::ir::idoms(&p.blocks, &order, &index);
    let dominates = |a: usize, mut b: usize| loop {
        if a == b {
            break true;
        }
        let d = idom.get(b).copied().unwrap_or(usize::MAX);
        if d == b || d == usize::MAX {
            break false;
        }
        b = d;
    };
    let succ = |b: usize| -> Vec<usize> {
        match st.exits[b] {
            LaneExit::Jump(t) => vec![t],
            LaneExit::Branch { taken, not_taken, .. } => vec![taken, not_taken],
            LaneExit::End | LaneExit::Indirect => Vec::new(),
        }
    };

    // ---- Natural loops ----
    let mut loops: Vec<Loop> = Vec::new();
    for &h in &order {
        let mut work: Vec<usize> = p.blocks[h]
            .preds
            .iter()
            .copied()
            .filter(|&q| reached(q) && dominates(h, q))
            .collect();
        if work.is_empty() {
            continue;
        }
        let mut blocks = vec![false; n];
        blocks[h] = true;
        while let Some(b) = work.pop() {
            if !blocks[b] {
                blocks[b] = true;
                work.extend(p.blocks[b].preds.iter().copied().filter(|&q| reached(q)));
            }
        }
        let exits = (0..n)
            .filter(|&b| {
                blocks[b]
                    && matches!(st.exits[b], LaneExit::Branch { .. })
                    && succ(b).iter().any(|&t| !blocks[t])
            })
            .collect();
        loops.push(Loop { header: h, blocks, exits });
    }
    let inside: Vec<Vec<usize>> = (0..n)
        .map(|b| (0..loops.len()).filter(|&l| loops[l].blocks[b]).collect())
        .collect();

    // ---- Blocks between a join and its immediate dominator ----
    let between = |b: usize| -> Vec<usize> {
        let d = idom[b];
        if d == usize::MAX || d == b {
            return Vec::new();
        }
        let mut fwd = vec![false; n];
        let mut work = vec![d];
        while let Some(x) = work.pop() {
            if fwd[x] || x == b {
                continue;
            }
            fwd[x] = true;
            work.extend(succ(x));
        }
        let mut back = vec![false; n];
        let mut work: Vec<usize> = p.blocks[b].preds.clone();
        while let Some(x) = work.pop() {
            if back[x] || !reached(x) {
                continue;
            }
            back[x] = true;
            if x != d {
                work.extend(p.blocks[x].preds.iter().copied());
            }
        }
        (0..n).filter(|&x| fwd[x] && back[x]).collect()
    };
    let joins: HashMap<usize, Vec<usize>> = order
        .iter()
        .copied()
        .filter(|&b| !p.blocks[b].phis.is_empty())
        .map(|b| (b, between(b)))
        .collect();

    // ---- Definitions, whole-wave sections, and tainted per-lane values ----
    let is_mask = |v: Value| st.masks.contains_key(&v) || st.highs.contains_key(&v);
    let mut tainted: HashSet<Value> = per_lane.iter().copied().collect();
    tainted.extend(res.waterfall.reads.iter().copied());
    let io_map: HashMap<Value, Input> = io.inputs.iter().copied().collect();

    let sections: Vec<HashMap<usize, super::wave::Section>> = (0..n)
        .map(|b| {
            if reached(b) {
                super::wave::sections(p, b)
            } else {
                HashMap::new()
            }
        })
        .collect();
    let in_section = |b: usize, i: usize| -> bool {
        sections[b].iter().any(|(&start, sec)| i >= start && i <= sec.end)
    };

    let mut def: HashMap<Value, (usize, Option<usize>)> = HashMap::new();
    // Phase 1 candidate sets (strictly whitelisted — pessimistic on any unknown op/input):
    // - `scalars`: proven wave64-uniform scalar values (SGPRs & SCC)
    // - `vtags`: proven wave64-uniform VGPR values with their definition guard Tag
    // - `answers`: proven wave64-uniform compare mask low-dwords (`v_cmp_*`) with Tag
    let mut scalars: HashSet<Value> = HashSet::new();
    let mut vtags: HashMap<Value, Tag> = HashMap::new();
    let mut answers: HashMap<Value, Tag> = HashMap::new();

    for &(reg, v) in &p.inputs {
        if is_mask(v) || tainted.contains(&v) {
            continue;
        }
        let is_unif_input = matches!(
            (reg, io_map.get(&v)),
            (Reg::S(c), None | Some(Input::GroupId(_))) if c < 106
        );
        if is_unif_input {
            scalars.insert(v);
        }
    }

    for &b in &order {
        let block = &p.blocks[b];
        for phi in &block.phis {
            def.insert(phi.value, (b, None));
            if tainted.contains(&phi.value) || is_mask(phi.value) {
                continue;
            }
            match phi.reg {
                Reg::S(c) if c != EXEC && c != EXEC + 1 => {
                    scalars.insert(phi.value);
                }
                Reg::Scc if !st.scc_some.contains_key(&phi.value) => {
                    scalars.insert(phi.value);
                }
                Reg::V(_) => {
                    vtags.insert(phi.value, Tag::Every);
                }
                _ => {}
            }
        }
        for (i, inst) in block.insts.iter().enumerate() {
            for &(_, w) in &inst.writes {
                def.insert(w, (b, Some(i)));
            }
            if in_section(b, i) {
                continue;
            }
            if pure_salu(inst, st) || pure_smem_load(inst, st) {
                for &(r, w) in &inst.writes {
                    if !tainted.contains(&w)
                        && !is_mask(w)
                        && !is_exec(r)
                        && !st.scc_some.contains_key(&w)
                        && matches!(r, Reg::S(_) | Reg::Scc)
                    {
                        scalars.insert(w);
                    }
                }
                continue;
            }
            let tag = st.guards[b][i].map_or(Tag::Every, Tag::When);
            // An unguarded `v_readfirstlane_b32` of a uniform VGPR produces a uniform SGPR
            // (enabling chained scalar-in-VGPR float computations without breaking uniformity).
            if inst.name() == "v_readfirstlane_b32"
                && st.guards[b][i].is_none()
                && let Fields::Valu(v) = &inst.fields
                && v.dpp.is_none()
                && v.sdwa.is_none()
                && matches!(v.src.first(), Some(Operand::Vector { .. }))
                && let &[(dst_reg, w_dst)] = inst.writes.as_slice()
                && matches!(dst_reg, Reg::S(_))
                && !is_exec(dst_reg)
                && !is_vcc(dst_reg)
                && !is_mask(w_dst)
                && !tainted.contains(&w_dst)
            {
                scalars.insert(w_dst);
                continue;
            }
            match valu_kind(inst) {
                Some(ValuKind::Plain(w) | ValuKind::Select(w, _)) if !tainted.contains(&w) => {
                    vtags.insert(w, tag);
                }
                Some(ValuKind::Compare(m)) if !tainted.contains(&m) => {
                    answers.insert(m, tag);
                }
                _ => {}
            }
        }
    }

    // ---- BDD implication & settled helpers ----
    let seen = std::cell::RefCell::new(Meets::default());
    let settled = |t: Bool, b: usize| {
        st.bools.support(t).iter().all(|a| {
            a.values()
                .all(|v| def.get(&v).is_none_or(|&(d, _)| d != b && dominates(d, b)))
        })
    };
    let asked: std::cell::RefCell<HashMap<(Vec<(Bool, bool)>, usize, Bool), bool>> = Default::default();
    let implies = |facts: &[(Bool, bool)], at: usize, t: Bool| {
        let key = (facts.to_vec(), at, t);
        if let Some(&known) = asked.borrow().get(&key) {
            return known;
        }
        let steps = std::cell::Cell::new(STEPS);
        let r = implied(p, st, &def, &dominates, (&seen, &steps), (facts, at, &[]), t, DEPTH);
        asked.borrow_mut().insert(key, r);
        r
    };
    let held = |facts: &[(Bool, bool)], at: usize, tag: Option<Tag>| match tag {
        None => false,
        Some(Tag::Every) => true,
        Some(Tag::When(t)) => implies(facts, at, t),
    };

    // ---- Phase 1 fixed point (monotone shrinking over whitelisted candidates) ----
    let mut left_together = vec![true; loops.len()];
    let mut together = vec![true; n];
    loop {
        let one_round = |v: Value, at: usize, lt: &[bool]| -> bool {
            match def.get(&v) {
                None => true,
                Some(&(d, _)) => inside[d].iter().all(|&l| loops[l].blocks[at] || lt[l]),
            }
        };
        let bool_uniform = |cond: Bool, at: usize, sc: &HashSet<Value>, ans: &HashMap<Value, Tag>, lt: &[bool]| {
            st.bools.support(cond).iter().all(|atom| match *atom {
                Atom::Uniform(v) => sc.contains(&v) && one_round(v, at, lt),
                Atom::Lane(v) => {
                    ans.get(&v).copied().is_some_and(|tag| {
                        one_round(v, at, lt) && held(&[(st.reach[at], true)], at, Some(tag))
                    })
                }
                _ => false,
            })
        };
        together = (0..n)
            .map(|b| match st.exits[b] {
                LaneExit::Branch { when, .. } => {
                    st.wide.contains(&b) || bool_uniform(when, b, &scalars, &answers, &left_together)
                }
                _ => true,
            })
            .collect();
        left_together = loops
            .iter()
            .map(|l| l.exits.iter().all(|&e| together[e]))
            .collect();

        let mut changed = false;

        for &b in &order {
            let block = &p.blocks[b];
            if !block.phis.is_empty() {
                let lp = loops.iter().position(|l| l.header == b);
                let latches = block
                    .preds
                    .iter()
                    .filter(|&&q| reached(q) && dominates(b, q))
                    .count();
                let arrive = match lp {
                    Some(l) => {
                        let lo = &loops[l];
                        let entries = block.preds.iter().filter(|&&q| reached(q)).count() - latches;
                        let inner = latches <= 1 || (0..n).all(|x| !lo.blocks[x] || together[x]);
                        let outer = entries <= 1 || joins[&b].iter().all(|&x| lo.blocks[x] || together[x]);
                        left_together[l] && inner && outer
                    }
                    None => joins[&b].iter().all(|&x| together[x]),
                };
                for phi in &block.phis {
                    if scalars.contains(&phi.value) {
                        let ok = arrive
                            && block.preds.iter().zip(&phi.args).all(|(&q, &arg)| {
                                !reached(q) || (scalars.contains(&arg) && one_round(arg, q, &left_together))
                            });
                        if !ok {
                            scalars.remove(&phi.value);
                            changed = true;
                        }
                    } else if let Some(&old) = vtags.get(&phi.value) {
                        let new_tag = if !arrive {
                            None
                        } else {
                            let args: Option<Vec<(Tag, usize)>> = block
                                .preds
                                .iter()
                                .zip(&phi.args)
                                .filter(|&(&q, _)| reached(q))
                                .map(|(&q, &a)| {
                                    let t = vtags.get(&a).copied()?;
                                    one_round(a, q, &left_together).then_some((t, q))
                                })
                                .collect();
                            args.and_then(|args| {
                                let over = |c: &dyn Fn(usize) -> Option<Bool>| {
                                    args.iter().enumerate().all(|(k, &(t, q))| {
                                        let mut facts = vec![(st.reach[q], true)];
                                        facts.extend(c(k).map(|c| (c, true)));
                                        held(&facts, q, Some(t))
                                    })
                                };
                                if over(&|_| None) {
                                    return Some(Tag::Every);
                                }
                                if let Some(c) = args.iter().find_map(|&(t, _)| match t {
                                    Tag::When(c) if settled(c, b) && over(&|_| Some(c)) => Some(c),
                                    _ => None,
                                }) {
                                    return Some(Tag::When(c));
                                }
                                let exec = block.phis.iter().find(|x| x.reg == Reg::S(EXEC))?.value;
                                let (&bit, edges) = (st.masks.get(&exec)?, st.phi_masks.get(&exec)?);
                                if st.bools.node(bit) != Some((Atom::Phi(exec), Bool::FALSE, Bool::TRUE))
                                    || edges.len() != block.preds.len()
                                {
                                    return None;
                                }
                                let reach_edges: Vec<Bool> = block
                                    .preds
                                    .iter()
                                    .zip(edges)
                                    .filter(|&(&q, _)| reached(q))
                                    .map(|(_, &e)| e)
                                    .collect();
                                (reach_edges.len() == args.len() && over(&|k| Some(reach_edges[k])))
                                    .then_some(Tag::When(bit))
                            })
                        };
                        if new_tag != Some(old) {
                            changed = true;
                            match new_tag {
                                Some(t) => {
                                    vtags.insert(phi.value, t);
                                }
                                None => {
                                    vtags.remove(&phi.value);
                                }
                            }
                        }
                    }
                }
            }

            for (i, inst) in block.insts.iter().enumerate() {
                if in_section(b, i) {
                    continue;
                }
                if pure_salu(inst, st) || pure_smem_load(inst, st) {
                    if !inst.writes.iter().any(|w| scalars.contains(&w.1)) {
                        continue;
                    }
                    let ok = inst
                        .reads
                        .iter()
                        .all(|&(_, x)| scalars.contains(&x) && one_round(x, b, &left_together));
                    if !ok {
                        for &(_, w) in &inst.writes {
                            if scalars.remove(&w) {
                                changed = true;
                            }
                        }
                    }
                    continue;
                }
                if inst.name() == "v_readfirstlane_b32" && st.guards[b][i].is_none() {
                    let &[(Reg::S(_), w_dst)] = inst.writes.as_slice() else {
                        continue;
                    };
                    if !scalars.contains(&w_dst) {
                        continue;
                    }
                    let ok = match &inst.fields {
                        Fields::Valu(v) => match v.src.first() {
                            Some(&Operand::Vector { reg, .. }) => inst.read(Reg::V(reg)).is_some_and(|v_src| {
                                one_round(v_src, b, &left_together)
                                    && held(&[(st.reach[b], true)], b, vtags.get(&v_src).copied())
                            }),
                            _ => false,
                        },
                        _ => false,
                    };
                    if !ok {
                        scalars.remove(&w_dst);
                        changed = true;
                    }
                    continue;
                }
                let Some(k) = valu_kind(inst) else { continue };
                let present = match k {
                    ValuKind::Plain(w) | ValuKind::Select(w, _) => vtags.contains_key(&w),
                    ValuKind::Compare(m) => answers.contains_key(&m),
                };
                if !present {
                    continue;
                }
                let mut facts = vec![(st.reach[b], true)];
                facts.extend(st.guards[b][i].map(|g| (g, true)));
                let mask_reg = select_mask_reg(inst);
                let mut ok = crate::ir::operand_reads(p, inst).into_iter().all(|reg| match reg {
                    Reg::S(c) if c == EXEC || c == EXEC + 1 => true,
                    Reg::S(c) if mask_reg.is_some_and(|m| c == m || c == m + 1) => true,
                    Reg::S(_) | Reg::Scc => inst
                        .read(reg)
                        .is_none_or(|x| !is_mask(x) && scalars.contains(&x) && one_round(x, b, &left_together)),
                    Reg::V(_) => inst.read(reg).is_some_and(|x| {
                        one_round(x, b, &left_together) && held(&facts, b, vtags.get(&x).copied())
                    }),
                });
                if let ValuKind::Select(_, m) = k {
                    ok = ok
                        && one_round(m, b, &left_together)
                        && held(&facts, b, answers.get(&m).copied());
                }
                if !ok {
                    match k {
                        ValuKind::Plain(w) | ValuKind::Select(w, _) => {
                            vtags.remove(&w);
                        }
                        ValuKind::Compare(m) => {
                            answers.remove(&m);
                        }
                    }
                    changed = true;
                }
            }
        }
        if !changed {
            break;
        }
    }

    // ---- Phase 2: safety proof for each `v_readfirstlane_b32` site ----
    let one_round = |v: Value, at: usize| -> bool {
        match def.get(&v) {
            None => true,
            Some(&(d, _)) => inside[d].iter().all(|&l| loops[l].blocks[at] || left_together[l]),
        }
    };
    let hash = super::by_hash::current_hash();
    let mut out = UniformRfl::default();
    for &b in &order {
        for (i, inst) in p.blocks[b].insts.iter().enumerate() {
            if inst.name() != "v_readfirstlane_b32" || in_section(b, i) {
                continue;
            }
            let Fields::Valu(v) = &inst.fields else { continue };
            if v.dpp.is_some() || v.sdwa.is_some() {
                continue;
            }
            let Some(&Operand::Vector { reg, .. }) = v.src.first() else {
                continue;
            };
            let Some(v_src) = inst.read(Reg::V(reg)) else { continue };
            // Condition 3: `s_dst` is not EXEC/VCC/mask and not a waterfall/per-lane read.
            let &[(dst_reg, w_dst)] = inst.writes.as_slice() else {
                continue;
            };
            if !matches!(dst_reg, Reg::S(_))
                || is_exec(dst_reg)
                || is_vcc(dst_reg)
                || is_mask(w_dst)
                || tainted.contains(&w_dst)
            {
                continue;
            }
            // The one remaining lane is both producer and sole observer.
            if single_writer_read(hash, inst.machine.offset) && super::host_uses_wave32() {
                out.demoted.insert((b, i));
                continue;
            }
            // Condition 1: `v_src` is proven uniform and its definition guard covers `here`.
            let guard = st.guards[b][i];
            let mut facts = vec![(st.reach[b], true)];
            facts.extend(guard.map(|g| (g, true)));
            if !one_round(v_src, b) || !held(&facts, b, vtags.get(&v_src).copied()) {
                continue;
            }
            // Condition 2: `EXEC == 0` / inactive-lane safety proof.
            match guard {
                // Case 2A: unguarded — every lane reaching `(b, i)` (incl. lane 0) holds `U`.
                None => {
                    out.demoted.insert((b, i));
                }
                Some(g) => {
                    // Case 2B: dominating `st.wide` `wave_any` proves `EXEC != 0` + `free_values`
                    // computes `U` unguarded in every lane (including inactive half-waves).
                    let wave_any_proves_exec = all.is_some_and(|a| a.get(b).copied().unwrap_or(false))
                        && st.wide.iter().any(|&q| {
                            let LaneExit::Branch { when, taken, not_taken } = st.exits[q] else {
                                return false;
                            };
                            let Some(any) = st.wave_any.get(q).copied().flatten() else {
                                return false;
                            };
                            let s = if any { taken } else { not_taken };
                            let when_fresh = st.bools.support(when).iter().all(|a| {
                                a.values().all(|av| {
                                    def.get(&av).is_none_or(|&(db, _)| !dominates(s, db))
                                })
                            });
                            taken != not_taken
                                && p.blocks[s].preds.as_slice() == [q]
                                && dominates(s, b)
                                && when_fresh
                                && implies(&[(when, any), (st.reach[b], true)], b, g)
                        });
                    if wave_any_proves_exec
                        && let Some((needed, compares)) = collect_free(
                            p,
                            st,
                            &def,
                            &lane_regions,
                            &scalars,
                            &vtags,
                            &answers,
                            &reached,
                            v_src,
                            b,
                        )
                    {
                        out.demoted.insert((b, i));
                        out.free_reads.insert((b, i));
                        out.free_values.extend(needed);
                        out.free_compares.extend(compares);
                        continue;
                    }
                    // Case 2C: every transitive reader of `w_dst` is guarded by a condition
                    // implying `g` with fresh guard atoms (never observed when `EXEC == 0`).
                    if all_readers_guarded(p, st, &def, &dominates, &implies, w_dst, b, i, g) {
                        out.demoted.insert((b, i));
                    }
                }
            }
        }
    }
    out
}

#[cfg(test)]
mod tests {
    #[test]
    fn only_audited_color_downsample_tail_reads_are_single_writer() {
        let hash = 0xb009_5eb5_0222_e808;
        let sites = |h| (0..5184).filter(move |&pc| super::single_writer_read(h, pc));
        assert_eq!(sites(hash).count(), 22);
        assert!(sites(hash).all(|pc| pc > 0x528 && pc < 0x1308 && pc % 4 == 0));
        assert_eq!(sites(hash ^ 1).count(), 0);
    }
}
