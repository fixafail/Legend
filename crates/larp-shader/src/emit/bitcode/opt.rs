//! Clean-up of a finished module before it is written: the lowering emits
//! one instruction after another as the console code names them, and
//! nothing stands between it and the driver's compiler. Every pass here is
//! exact: the module computes the same values and has the same effects for
//! every input.
//!
//! - [`DEAD`]: instructions without an effect whose result nothing reads
//!   are left out (the lowering computes every dword of every register a
//!   console instruction writes; a guarded write reads the register's old
//!   value whether anything reads the new one or not).
//! - [`FOLD`]: integer arithmetic on constants is done here, and identities
//!   (`x + 0`, `x & -1`, a select between a value and itself, a cast there
//!   and back, a join of one value) give their operand. Float arithmetic is
//!   left alone: `x + 0.0` and `x * 1.0` are not `x` for every `x`.
//! - [`REUSE`]: an instruction without an effect whose operands are those
//!   of an earlier one that every path to it has run gives that one's
//!   result (a descriptor handle made again in each block, an index clamped
//!   again, a register read as a float again).
//! - [`FACTS`]: in the blocks only one side of a branch leads to, the
//!   branch's condition is that side's constant, and so is what the
//!   condition was made of (both terms of an `and` that held, the opposite
//!   comparison). The lowering branches on a lane's condition and then
//!   guards each instruction behind the branch with the same condition.
//! - [`LOADS`]: within a block, a read of the same place as an earlier read
//!   gives that one's result while no store, atomic, barrier or other call
//!   with an effect stands between them (another thread's unsynchronised
//!   store may fall between any two reads or before both: the title's code
//!   cannot tell which).
//! - [`FIXED`]: a read of a buffer the program cannot change gives the
//!   result of the same read in a block above it (one every path to it has
//!   run), as a value without an effect does: in a program that stores to
//!   no buffer, every buffer read; in any program, the reads of the host's
//!   own tables (the lists of view slots, the views' shifts and strides).
//!   The handles and bounds made from a slot so read are then one value
//!   for [`REUSE`]. A read whose first place is inside a branch or a loop
//!   stays there. Not by the view's kind alone: a program can hold a
//!   writable view of memory its read-only views lie in (one of the whole
//!   graphics heap, where its constants are).
//!
//! Which passes run is `emit::shader_opt()` (`LARP_SHADER_OPT`), part of
//! the translation and so of the shader cache's key.

use std::hash::{Hash, Hasher};

use super::{
    Attr, Bin, Cast, Const, Func, FxHashMap, FxHasher, Inst, MdDef, Module, Op, Term, Ty, TypeDef,
    V, for_each_operand, pred, successors,
};
use crate::emit::shader::{
    ROOT_CBV_SPACE, SLOT_MEMORY, SLOT_SHIFTS, SLOT_STRIDES, SLOT_TABLES, heap_view_slot,
};

/// Dead-code elimination.
pub const DEAD: u32 = 1;
/// Constants folded, identities removed.
pub const FOLD: u32 = 2;
/// One instruction for one value.
pub const REUSE: u32 = 4;
/// What a branch taken says about its condition.
pub const FACTS: u32 = 8;
/// One read for one place within a block, while nothing is stored.
pub const LOADS: u32 = 16;
/// One read for one place of a buffer the program cannot change, over the
/// blocks above it.
pub const FIXED: u32 = 64;
/// One read for one place of a raw SRV over dominating blocks within the same
/// write-free memory region.
pub const DOM_LOADS: u32 = 128;
/// Exact integer range analysis and non-wrapping address/mask/cast simplifications.
pub const INT_RANGE: u32 = 256;
/// Backward demand and dominating-branch guard elimination for redundant selects.
pub const GUARDS: u32 = 512;
/// Bit-exact integer idioms (`Ubfe`/`Ibfe`, `countbits`/`mbcnt`) and select-tree simplification.
pub const IDIOMS: u32 = 1024;
/// Conservative loop-invariant code motion for pure, non-trapping ops with a live-in VGPR budget.
pub const LICM: u32 = 2048;
/// Not a pass over the module: the lowering of a first-lane read in a
/// wave64 program run as two host waves skips the exchange that asks which
/// half has a lane where every lane is in EXEC (`lower.rs`,
/// `v_readfirstlane_b32`).
pub const FIRST: u32 = 32;
/// The passes over the module.
pub const MODULE: u32 =
    DEAD | FOLD | REUSE | FACTS | LOADS | FIXED | DOM_LOADS | INT_RANGE | GUARDS | IDIOMS | LICM;
/// Every pass.
pub const ALL: u32 = MODULE | FIRST;

/// What the instructions a module writes use, of the features a shader
/// declares by flag (the validator's "flags must match usage").
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub(crate) struct Usage {
    /// A wave or quad operation.
    pub wave_ops: bool,
    /// A 64-bit integer, as a result or an operand.
    pub int64: bool,
    /// A typed load of several components from a UAV.
    pub typed_uav_loads: bool,
    /// A handle from the view heap.
    pub heap_views: bool,
    /// A handle from the sampler heap.
    pub heap_samplers: bool,
    /// A 64-bit atomic.
    pub atomic64: bool,
}

const EMPTY_SLOT: u32 = u32::MAX;

/// Result of looking up (and inserting on miss) an instruction in [`InstSet`].
#[derive(Debug)]
enum Lookup {
    /// Identical earlier instruction already present in the set.
    Hit(V),
    /// Newly inserted with this hash (pass `(hash, inst_idx)` to [`InstSet::remove`]).
    Inserted(u64),
    /// Instruction kind is not value-numbered (Phi, Store, AtomicRmw, CmpXchg).
    Unkeyable,
}

/// Open-addressed hash set of instruction indices (`u32`) keyed by structural
/// value-numbering equality over `insts` and `types`, with backward-shift
/// deletion (zero tombstones, zero `Key`/`Vec<V>` heap allocations).
#[derive(Default)]
struct InstSet {
    slots: Vec<(u64, u32)>,
    len: usize,
}

#[inline]
fn inst_key_hash(insts: &[Inst], types: &[TypeDef], i: u32) -> Option<u64> {
    let inst = &insts[i as usize];
    let mut h = FxHasher::default();
    match &inst.op {
        Op::Bin(op, a, b) => {
            // Integer sums, products and bit operations whichever way round;
            // float ones as written (which NaN an operation of two NaNs gives
            // is the hardware's choice by operand).
            let commutes = matches!(op, Bin::Add | Bin::Mul | Bin::And | Bin::Or | Bin::Xor)
                && matches!(types[inst.ty.0 as usize], TypeDef::Int(_));
            let (a, b) = if commutes && b < a { (*b, *a) } else { (*a, *b) };
            h.add(0);
            h.add(u64::from(*op as u8));
            a.hash(&mut h);
            b.hash(&mut h);
        }
        Op::Cast(op, v) => {
            h.add(1);
            h.add(u64::from(*op as u8));
            h.add(u64::from(inst.ty.0));
            v.hash(&mut h);
        }
        Op::Cmp(p, a, b) => {
            h.add(2);
            h.add(u64::from(*p));
            a.hash(&mut h);
            b.hash(&mut h);
        }
        Op::Select(c, t, f) => {
            h.add(3);
            c.hash(&mut h);
            t.hash(&mut h);
            f.hash(&mut h);
        }
        Op::Extract(a, n) => {
            h.add(4);
            a.hash(&mut h);
            h.add(u64::from(*n));
        }
        Op::Call(f, args) => {
            h.add(5);
            h.add(u64::from(*f));
            h.add(args.len() as u64);
            for a in args {
                a.hash(&mut h);
            }
        }
        Op::Gep(ty, p, idx) => {
            h.add(6);
            h.add(u64::from(ty.0));
            p.hash(&mut h);
            h.add(idx.len() as u64);
            for x in idx {
                x.hash(&mut h);
            }
        }
        Op::Load(p) => {
            h.add(7);
            p.hash(&mut h);
        }
        _ => return None,
    }
    Some(h.finish())
}

#[inline]
fn inst_key_eq(insts: &[Inst], types: &[TypeDef], a_idx: u32, b_idx: u32) -> bool {
    let ia = &insts[a_idx as usize];
    let ib = &insts[b_idx as usize];
    match (&ia.op, &ib.op) {
        (Op::Bin(op1, x1, y1), Op::Bin(op2, x2, y2)) => {
            if op1 != op2 {
                return false;
            }
            let c1 = matches!(op1, Bin::Add | Bin::Mul | Bin::And | Bin::Or | Bin::Xor)
                && matches!(types[ia.ty.0 as usize], TypeDef::Int(_));
            let c2 = matches!(op2, Bin::Add | Bin::Mul | Bin::And | Bin::Or | Bin::Xor)
                && matches!(types[ib.ty.0 as usize], TypeDef::Int(_));
            let (x1, y1) = if c1 && y1 < x1 { (*y1, *x1) } else { (*x1, *y1) };
            let (x2, y2) = if c2 && y2 < x2 { (*y2, *x2) } else { (*x2, *y2) };
            x1 == x2 && y1 == y2
        }
        (Op::Cast(op1, v1), Op::Cast(op2, v2)) => op1 == op2 && ia.ty == ib.ty && v1 == v2,
        (Op::Cmp(p1, x1, y1), Op::Cmp(p2, x2, y2)) => p1 == p2 && x1 == x2 && y1 == y2,
        (Op::Select(c1, t1, f1), Op::Select(c2, t2, f2)) => c1 == c2 && t1 == t2 && f1 == f2,
        (Op::Extract(x1, n1), Op::Extract(x2, n2)) => x1 == x2 && n1 == n2,
        (Op::Call(f1, args1), Op::Call(f2, args2)) => f1 == f2 && args1 == args2,
        (Op::Gep(ty1, p1, idx1), Op::Gep(ty2, p2, idx2)) => {
            ty1 == ty2 && p1 == p2 && idx1 == idx2
        }
        (Op::Load(p1), Op::Load(p2)) => p1 == p2,
        _ => false,
    }
}

impl InstSet {
    fn grow(&mut self) {
        let new_cap = (self.slots.len() * 2).max(16);
        let mask = new_cap - 1;
        let mut next = vec![(0u64, EMPTY_SLOT); new_cap];
        for &(h, cur) in &self.slots {
            if cur == EMPTY_SLOT {
                continue;
            }
            let mut idx = (h as usize) & mask;
            while next[idx].1 != EMPTY_SLOT {
                idx = (idx + 1) & mask;
            }
            next[idx] = (h, cur);
        }
        self.slots = next;
    }

    fn get_or_insert(&mut self, insts: &[Inst], types: &[TypeDef], i: u32) -> Lookup {
        let Some(hash) = inst_key_hash(insts, types, i) else {
            return Lookup::Unkeyable;
        };
        if !self.slots.is_empty() {
            let mask = self.slots.len() - 1;
            let mut idx = (hash as usize) & mask;
            loop {
                let (h, cur) = self.slots[idx];
                if cur == EMPTY_SLOT {
                    if (self.len + 1) * 10 < self.slots.len() * 7 {
                        self.slots[idx] = (hash, i);
                        self.len += 1;
                        return Lookup::Inserted(hash);
                    }
                    break;
                }
                if h == hash && inst_key_eq(insts, types, cur, i) {
                    return Lookup::Hit(V::Inst(cur));
                }
                idx = (idx + 1) & mask;
            }
        }
        self.grow();
        let mask = self.slots.len() - 1;
        let mut idx = (hash as usize) & mask;
        while self.slots[idx].1 != EMPTY_SLOT {
            idx = (idx + 1) & mask;
        }
        self.slots[idx] = (hash, i);
        self.len += 1;
        Lookup::Inserted(hash)
    }

    fn remove(&mut self, hash: u64, i: u32) {
        if self.slots.is_empty() {
            return;
        }
        let mask = self.slots.len() - 1;
        let mut idx = (hash as usize) & mask;
        loop {
            let cur = self.slots[idx].1;
            debug_assert_ne!(cur, EMPTY_SLOT, "InstSet::remove of absent entry");
            if cur == EMPTY_SLOT {
                return;
            }
            if cur == i {
                break;
            }
            idx = (idx + 1) & mask;
        }
        let mut hole = idx;
        let mut next = (hole + 1) & mask;
        loop {
            let (h, cur) = self.slots[next];
            if cur == EMPTY_SLOT {
                break;
            }
            let ideal = (h as usize) & mask;
            let dist_hole = hole.wrapping_sub(ideal) & mask;
            let dist_next = next.wrapping_sub(ideal) & mask;
            if dist_hole < dist_next {
                self.slots[hole] = (h, cur);
                hole = next;
            }
            next = (next + 1) & mask;
        }
        self.slots[hole] = (0, EMPTY_SLOT);
        self.len -= 1;
    }

    #[inline]
    fn clear(&mut self) {
        if self.len > 0 {
            self.slots.fill((0, EMPTY_SLOT));
            self.len = 0;
        }
    }
}

/// Precomputed per-function flags for [`Module::merge`]'s [`FIXED`] pass so
/// instruction loops compare integer IDs instead of matching `dx.op.` strings.
struct FixedFuncs {
    buf_load: Vec<bool>,
    annotate: Option<u32>,
    binding: Option<u32>,
}

/// Per-module function metadata and reusable scratch buffers shared across
/// rounds of [`Module::merge`] inside [`Module::optimise`], eliminating
/// repeated `dx.op.` string lookups and per-round heap reallocations.
struct MergeCache {
    create_handle_from_heap_fn: Option<u32>,
    annotate_fn: Option<u32>,
    binary_i32_fn: Option<u32>,
    tertiary_i32_fn: Option<u32>,
    unary_bits_i32_fn: Option<u32>,
    raw_buf_load_fn: Vec<bool>,
    raw_srv_load_fn: Vec<bool>,
    is_buf_store_fn: Vec<bool>,
    has_raw_load: bool,
    has_raw_srv_load: bool,
    has_buf_store_fn: bool,
    fixed_funcs: FixedFuncs,
    index_kinds: Vec<u8>,
    region_entry: Vec<usize>,
    region_exit: Vec<usize>,
    raw_load_unsafe_narrow: Vec<bool>,
    repl: Vec<Option<V>>,
    known_dom_loads: FxHashMap<(usize, u32, [V; 5]), V>,
    dom_loads_undo: Vec<(usize, u32, [V; 5])>,
    known_raw: FxHashMap<(u32, V, V, V), (u8, u32)>,
    known_raw_undo: Vec<((u32, V, V, V), Option<(u8, u32)>)>,
    read_raw: FxHashMap<(u32, V, V, V), (u8, u32)>,
    joins: FxHashMap<Vec<(usize, V)>, V>,
}

impl MergeCache {
    fn new(m: &Module) -> Self {
        let n = m.funcs.len();
        let mut create_handle_from_heap_fn = None;
        let mut annotate_fn = None;
        let mut binding_fn = None;
        let mut binary_i32_fn = None;
        let mut tertiary_i32_fn = None;
        let mut unary_bits_i32_fn = None;
        let mut raw_buf_load_fn = Vec::with_capacity(n);
        let mut raw_srv_load_fn = Vec::with_capacity(n);
        let mut buf_load = Vec::with_capacity(n);
        let mut is_buf_store_fn = Vec::with_capacity(n);
        let mut has_raw_load = false;
        let mut has_raw_srv_fn = false;
        let mut has_buf_store_fn = false;
        for (idx, f) in m.funcs.iter().enumerate() {
            let name = f.name.as_str();
            let short = name.strip_prefix("dx.op.").unwrap_or(name);
            let is_raw = short.starts_with("rawBufferLoad.");
            let is_raw_srv = name.starts_with("dx.op.rawBufferLoad.");
            let is_buf = short.starts_with("rawBufferLoad") || short.starts_with("bufferLoad");
            let is_store = short.starts_with("bufferStore")
                || short.starts_with("rawBufferStore")
                || short.starts_with("atomic");
            has_raw_load |= is_raw;
            has_raw_srv_fn |= is_raw_srv;
            has_buf_store_fn |= is_store;
            raw_buf_load_fn.push(is_raw);
            raw_srv_load_fn.push(is_raw_srv);
            buf_load.push(is_buf);
            is_buf_store_fn.push(is_store);
            if name == "dx.op.createHandleFromHeap" {
                create_handle_from_heap_fn = Some(idx as u32);
            } else if name == "dx.op.annotateHandle" {
                annotate_fn = Some(idx as u32);
            } else if name == "dx.op.createHandleFromBinding" {
                binding_fn = Some(idx as u32);
            } else if name == "dx.op.binary.i32" {
                binary_i32_fn = Some(idx as u32);
            } else if name == "dx.op.tertiary.i32" {
                tertiary_i32_fn = Some(idx as u32);
            } else if name == "dx.op.unaryBits.i32" {
                unary_bits_i32_fn = Some(idx as u32);
            }
        }
        Self {
            create_handle_from_heap_fn,
            annotate_fn,
            binary_i32_fn,
            tertiary_i32_fn,
            unary_bits_i32_fn,
            raw_buf_load_fn,
            raw_srv_load_fn,
            is_buf_store_fn,
            has_raw_load,
            has_raw_srv_load: annotate_fn.is_some() && has_raw_srv_fn,
            has_buf_store_fn,
            fixed_funcs: FixedFuncs {
                buf_load,
                annotate: annotate_fn,
                binding: binding_fn,
            },
            index_kinds: Vec::new(),
            region_entry: Vec::new(),
            region_exit: Vec::new(),
            raw_load_unsafe_narrow: Vec::new(),
            repl: Vec::new(),
            known_dom_loads: FxHashMap::default(),
            dom_loads_undo: Vec::new(),
            known_raw: FxHashMap::default(),
            known_raw_undo: Vec::new(),
            read_raw: FxHashMap::default(),
            joins: FxHashMap::default(),
        }
    }

    /// Keeps per-function tables in sync when a pass adds a pure intrinsic declaration.
    fn push_pure_fn(&mut self, effects: &mut Vec<Effect>) {
        self.raw_buf_load_fn.push(false);
        self.raw_srv_load_fn.push(false);
        self.is_buf_store_fn.push(false);
        self.fixed_funcs.buf_load.push(false);
        effects.push(Effect::Pure);
    }
}

/// Handle category for guarded same-BB `rawBufferLoad.i32(mask=1)` coalescing.
#[derive(Clone, Copy, PartialEq, Eq)]
enum CoalesceHandle {
    /// Host-managed fixed raw tables (`t252`, `t253`, `t255`): non-straddling.
    HostTable,
    /// `SLOT_MEMORY` (`t254`, 64 KiB pages) or a direct `heap_view_slot()`
    /// heap raw SRV: coalesce strictly inside one 16B-aligned granule.
    AlignedGranule16,
}

/// Precomputed per-function category for [`Module::usage`].
#[derive(Clone, Copy)]
enum UsageCall {
    Other,
    Wave,
    Heap,
    Atomic64,
    TypedLoad,
}

/// The blocks reached from the entry, each after the blocks that dominate
/// it, and each block's children in the dominator tree.
struct Tree {
    order: Vec<usize>,
    children: Vec<Vec<usize>>,
    /// Per block: the reached blocks that branch to it, once per edge.
    preds: Vec<Vec<usize>>,
    /// Per block: immediate dominator (`usize::MAX` for unreachable blocks, `0` for entry).
    idom: Vec<usize>,
    /// Per block: depth in the dominator tree (`0` for entry).
    depth: Vec<u32>,
}

/// The comparison that holds exactly when `p` does not (floats 0-15,
/// integers 32-41).
fn opposite(p: u8) -> u8 {
    match p {
        0..=15 => 15 - p,
        pred::EQ => pred::NE,
        pred::NE => pred::EQ,
        pred::IUGT => pred::IULE,
        pred::IULE => pred::IUGT,
        pred::IUGE => pred::IULT,
        pred::IULT => pred::IUGE,
        pred::SGT => pred::SLE,
        pred::SLE => pred::SGT,
        pred::SGE => pred::SLT,
        _ => pred::SGE,
    }
}

/// What holds in the block being walked: values that are a known bit there
/// (direct-indexed by instruction ID: `0 = unknown, 1 = false, 2 = true`), and
/// comparisons (by their operands) with a known outcome, backed by flat undo
/// stacks to avoid per-block heap allocations during the dominator-tree walk.
struct Facts {
    bits: Vec<u8>,
    bits_undo: Vec<u32>,
    compares: FxHashMap<(u8, V, V), bool>,
    compares_undo: Vec<(u8, V, V)>,
}

impl Facts {
    fn new(num_insts: usize) -> Self {
        Self {
            bits: vec![0; num_insts],
            bits_undo: Vec::new(),
            compares: FxHashMap::default(),
            compares_undo: Vec::new(),
        }
    }
}

#[derive(Clone, Copy, Default, PartialEq, Eq)]
enum Demand {
    #[default]
    Unused,
    When(V, bool),
    Always,
}

impl Demand {
    #[inline]
    fn record(self, demands: &mut [Self], operand: V) {
        if let V::Inst(i) = operand {
            let prev = &mut demands[i as usize];
            if *prev == Self::Unused {
                *prev = self;
            } else if *prev != self && self != Self::Unused {
                *prev = Self::Always;
            }
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum CallDemandKind {
    Propagates,
    UnaryCheck,
    LaneLocal,
    CrossLane,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum HoistCallKind {
    Never,
    UnaryCheck,
    HeapHandle,
    HeaderOnlyFree,
    HeaderOnly,
    PureAlu,
}

/// Conservative cap on distinct non-free live-in SSA values crossing into a
/// natural loop after LICM. Hoisting instructions whose net live-in delta is
/// `<= 0` (or zero-VGPR metadata like bitcasts/handles) is always permitted;
/// instructions that would push a loop above this live-in threshold stay inside
/// the loop to protect wave occupancy and avoid VGPR spills on AMD & NVIDIA.
const MAX_LOOP_LIVE_INS: usize = 24;

#[inline]
fn dom_lca(idom: &[usize], depth: &[u32], mut a: usize, mut b: usize) -> usize {
    if a == usize::MAX {
        return b;
    }
    if b == usize::MAX || a == b {
        return a;
    }
    if a == 0 || b == 0 {
        return 0;
    }
    while depth[a] > depth[b] {
        a = idom[a];
    }
    while depth[b] > depth[a] {
        b = idom[b];
    }
    while a != b {
        a = idom[a];
        b = idom[b];
    }
    a
}

#[inline]
fn record_dom(use_dom: &mut [usize], idom: &[usize], depth: &[u32], operand: V, blk: usize) {
    if let V::Inst(i) = operand {
        let cur = use_dom[i as usize];
        use_dom[i as usize] = dom_lca(idom, depth, cur, blk);
    }
}

fn mask(bits: u32) -> u64 {
    if bits >= 64 { !0 } else { (1 << bits) - 1 }
}

/// `x` of `bits` bits as a signed number.
fn signed(bits: u32, x: u64) -> i64 {
    if bits < 64 && x >> (bits - 1) & 1 != 0 {
        (x | !mask(bits)) as i64
    } else {
        x as i64
    }
}

/// What `v` stands for after the replacements so far.
fn resolve(repl: &[Option<V>], mut v: V) -> V {
    while let V::Inst(i) = v {
        match repl[i as usize] {
            Some(r) => v = r,
            None => break,
        }
    }
    v
}

/// Replaces every value `op` reads by `f` of it.
fn map_operands(op: &mut Op, mut f: impl FnMut(V) -> V) {
    match op {
        Op::Bin(_, a, b) | Op::Cmp(_, a, b) | Op::Store(a, b) | Op::AtomicRmw(_, a, b) => {
            *a = f(*a);
            *b = f(*b);
        }
        Op::Cast(_, v) | Op::Extract(v, _) | Op::Load(v) => *v = f(*v),
        Op::Select(a, b, c) | Op::CmpXchg(a, b, c) => {
            *a = f(*a);
            *b = f(*b);
            *c = f(*c);
        }
        Op::Call(_, args) => args.iter_mut().for_each(|a| *a = f(*a)),
        Op::Phi(inc) => inc.iter_mut().for_each(|x| x.0 = f(x.0)),
        Op::Gep(_, p, idx) => {
            *p = f(*p);
            idx.iter_mut().for_each(|i| *i = f(*i));
        }
    }
}

/// What a call does besides returning its result.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) enum Effect {
    /// Nothing, and the result depends on the arguments alone for the whole
    /// run of the shader (arithmetic, handles, inputs, constant buffers,
    /// resource sizes).
    Pure,
    /// Nothing, but the result depends on memory a store may change
    /// (buffer and texture reads).
    Reads,
    /// Nothing, but the result depends on which lanes run the instruction
    /// (wave and quad operations).
    Lanes,
    /// Stores, atomics, barriers, outputs, discards: always kept.
    Writes,
}

pub(super) fn effect(f: &Func) -> Effect {
    let name = f.name.strip_prefix("dx.op.").unwrap_or(&f.name);
    match f.attr {
        Some(Attr::ReadNone) => Effect::Pure,
        // A shader cannot write a constant buffer or resize a resource.
        Some(Attr::ReadOnly)
            if name.starts_with("cbufferLoadLegacy") || name.starts_with("getDimensions") =>
        {
            Effect::Pure
        }
        Some(Attr::ReadOnly) if name.starts_with("wave") => Effect::Lanes,
        Some(Attr::ReadOnly) => Effect::Reads,
        // Declared with the attribute of calls that have effects, and have
        // none: they read the other lanes' values.
        _ if name.starts_with("wave") || name.starts_with("quad") => Effect::Lanes,
        _ => Effect::Writes,
    }
}

impl Module {
    /// Runs the clean-up passes named in `passes` ([`ALL`]: every one).
    pub(crate) fn optimise(&mut self, passes: u32) {
        let merge_passes = FOLD | REUSE | FACTS | LOADS | FIXED | DOM_LOADS | INT_RANGE | IDIOMS;
        let mut effects =
            (passes & (merge_passes | GUARDS | LICM | DEAD) != 0).then(|| self.effects());
        let mut dead_clean = false;
        if passes & (merge_passes | GUARDS | LICM) != 0 {
            let effects = effects.as_mut().expect("effects computed");
            let mut merge_cache = MergeCache::new(self);
            // Values merged in one round can make two joins the same in
            // the next (a loop's registers that only go round), and a
            // branch that goes one way leaves blocks with one way in.
            for _ in 0..8 {
                let mut changed = false;
                if passes & FOLD != 0 {
                    changed |= self.factor_select_i1();
                }
                if passes & merge_passes != 0 {
                    changed |= self.merge(passes, effects, &mut merge_cache);
                }
                if passes & IDIOMS != 0 {
                    changed |= self.simplify_select_trees();
                }
                if passes & LOADS != 0 {
                    changed |= self.coalesce_raw_loads(effects);
                }
                if passes & LICM != 0 {
                    changed |= self.hoist_loop_invariant(effects, &merge_cache);
                }
                let mut reached = None;
                if passes & FOLD != 0 {
                    changed |= self.retype_float_phis();
                    let pruned = self.prune();
                    changed |= pruned;
                    if changed {
                        dead_clean = false;
                    }
                    if passes & DEAD != 0 && !dead_clean {
                        // Drop dead ALU and unread phis first so dead diamonds
                        // become empty trampolines for `simplify_cfg`.
                        reached = Some(self.drop_dead_insts(effects));
                        dead_clean = true;
                    }
                    let simplified = self.simplify_cfg(reached);
                    if simplified {
                        dead_clean = false;
                    }
                    changed |= simplified;
                } else if changed {
                    dead_clean = false;
                }
                if !changed && passes & GUARDS != 0 && !self.blocks.is_empty() {
                    if passes & DEAD != 0 && !dead_clean {
                        self.drop_dead_insts(effects);
                        dead_clean = true;
                    }
                    if self.remove_guarded_selects(effects) {
                        dead_clean = false;
                        changed = true;
                    }
                }
                if !changed {
                    break;
                }
            }
        }
        if passes & DEAD != 0 {
            let effects = effects.as_deref().expect("effects computed");
            if !dead_clean {
                self.drop_dead_insts(effects);
            }
            self.dedup_barriers(effects);
        }
        if passes & LOADS != 0 {
            self.narrow_raw_loads();
        }
        if passes & DEAD != 0 {
            self.drop_unused_functions();
            self.drop_unused_tables();
        } else if passes & (FOLD | INT_RANGE | GUARDS | IDIOMS | FIXED | LOADS | DOM_LOADS) != 0 {
            // Folding or range simplification can remove the last call to an
            // intrinsic; leaving an unused declaration fails DXIL validation.
            self.drop_unused_functions();
        }
    }

    /// [`LOADS`]: trims unused trailing components from wide
    /// `dx.op.rawBufferLoad.{i32,f32}` calls (`mask` in `{3, 7, 15}`), reducing
    /// VGPR return-tuple pressure and memory bandwidth.
    ///
    /// Strictly trailing-only: unused leading components stay and the load's
    /// byte offset is never shifted forward (protecting RTX 50 / 610.x drivers
    /// where shifting a 3-float load forward broke `LuminanceMinMaxDownsampleInitCS`).
    /// Never narrows when `extractvalue(..., 4)` (OOB/residency status) or any
    /// non-extract user observes the aggregate.
    fn narrow_raw_loads(&mut self) {
        if self.blocks.is_empty()
            || !self
                .funcs
                .iter()
                .any(|f| matches!(f.name.as_str(), "dx.op.rawBufferLoad.i32" | "dx.op.rawBufferLoad.f32"))
        {
            return;
        }
        let reached = self.reached();
        // Bitmask of extracted lanes 0..=3; `0xFF` locks the load (lane >= 4 or non-extract use).
        let mut used_lanes = vec![0u8; self.insts.len()];
        for (b, blk) in self.blocks.iter().enumerate() {
            if !reached[b] {
                continue;
            }
            for &p in &blk.phis {
                for_each_operand(&self.insts[p as usize].op, |v| {
                    if let V::Inst(src) = v {
                        used_lanes[src as usize] = 0xFF;
                    }
                });
            }
            for &id in &blk.body {
                if let Op::Extract(V::Inst(src), lane) = self.insts[id as usize].op {
                    if lane <= 3 {
                        if used_lanes[src as usize] != 0xFF {
                            used_lanes[src as usize] |= 1u8 << lane;
                        }
                    } else {
                        used_lanes[src as usize] = 0xFF;
                    }
                    continue;
                }
                for_each_operand(&self.insts[id as usize].op, |v| {
                    if let V::Inst(src) = v {
                        used_lanes[src as usize] = 0xFF;
                    }
                });
            }
            if let Some(Term::CondBr(V::Inst(src), _, _)) = blk.term {
                used_lanes[src as usize] = 0xFF;
            }
        }
        for b in 0..self.blocks.len() {
            if !reached[b] {
                continue;
            }
            for pos in 0..self.blocks[b].body.len() {
                let id = self.blocks[b].body[pos];
                let lanes = used_lanes[id as usize];
                if lanes == 0 || lanes == 0xFF {
                    continue;
                }
                let orig_mask = {
                    let Op::Call(f, args) = &self.insts[id as usize].op else {
                        continue;
                    };
                    if !matches!(
                        self.funcs[*f as usize].name.as_str(),
                        "dx.op.rawBufferLoad.i32" | "dx.op.rawBufferLoad.f32"
                    ) || args.len() != 6
                        || self.int_k(args[0]) != Some((32, 139))
                    {
                        continue;
                    }
                    match self.int_k(args[4]) {
                        Some((8, m @ (3 | 7 | 15))) => m as u8,
                        _ => continue,
                    }
                };
                let max_lane = 31 - u32::from(lanes).leading_zeros();
                let new_mask = ((1u32 << (max_lane + 1)) - 1) as u8;
                if new_mask < orig_mask {
                    let mask_v = self.i8(new_mask);
                    if let Op::Call(_, ref mut args) = self.insts[id as usize].op {
                        args[4] = mask_v;
                    }
                }
            }
        }
    }

    /// Returns the constant fence bitmask of a `dx.op.barrier` (opcode 80) call.
    fn barrier_mode(&self, inst_idx: u32) -> Option<u32> {
        let Op::Call(f, args) = &self.insts[inst_idx as usize].op else {
            return None;
        };
        if self.funcs[*f as usize].name == "dx.op.barrier"
            && args.len() == 2
            && self.int_k(args[0]) == Some((32, 80))
            && let Some((_, bits)) = self.int_k(args[1])
        {
            return Some(bits as u32);
        }
        None
    }

    /// [`DEAD`]: drops provably redundant back-to-back `dx.op.barrier` calls
    /// within a block when no memory read, write, atomic, or dynamic barrier
    /// stands between them and one barrier's fence bitmask completely subsumes
    /// the other.
    fn dedup_barriers(&mut self, effects: &[Effect]) {
        if self.blocks.is_empty()
            || !self.funcs.iter().any(|f| f.name == "dx.op.barrier")
        {
            return;
        }
        let reached = self.reached();
        for b in 0..self.blocks.len() {
            if !reached[b] || self.blocks[b].body.len() < 2 {
                continue;
            }
            let mut body = std::mem::take(&mut self.blocks[b].body);
            let mut keep = vec![true; body.len()];
            let mut last: Option<(usize, u32)> = None;
            let mut changed = false;
            for (pos, &inst_idx) in body.iter().enumerate() {
                if let Some(mode) = self.barrier_mode(inst_idx) {
                    if let Some((prev_pos, prev_mode)) = last {
                        if (prev_mode & mode) == mode {
                            keep[pos] = false;
                            changed = true;
                        } else if (prev_mode & mode) == prev_mode {
                            keep[prev_pos] = false;
                            last = Some((pos, mode));
                            changed = true;
                        } else {
                            // Incomparable fence flags: keep both barriers.
                            last = Some((pos, mode));
                        }
                    } else {
                        last = Some((pos, mode));
                    }
                } else {
                    let sync_break = match &self.insts[inst_idx as usize].op {
                        Op::Load(..) | Op::Store(..) | Op::AtomicRmw(..) | Op::CmpXchg(..) => true,
                        Op::Call(f, _) => {
                            self.funcs[*f as usize].name == "dx.op.barrier"
                                || matches!(
                                    self.class(effects, inst_idx),
                                    Effect::Reads | Effect::Writes
                                )
                        }
                        _ => false,
                    };
                    if sync_break {
                        last = None;
                    }
                }
            }
            if changed {
                let mut k = 0;
                body.retain(|_| {
                    let r = keep[k];
                    k += 1;
                    r
                });
            }
            self.blocks[b].body = body;
        }
    }

    /// Per function: what a call of it does.
    pub(super) fn effects(&self) -> Vec<Effect> {
        self.funcs.iter().map(effect).collect()
    }

    /// The blocks reached from the entry.
    pub(super) fn reached(&self) -> Vec<bool> {
        let mut seen = vec![false; self.blocks.len()];
        if self.blocks.is_empty() {
            return seen;
        }
        let mut stack = vec![0usize];
        seen[0] = true;
        while let Some(b) = stack.pop() {
            for &s in successors(self.blocks[b].term).iter() {
                if !seen[s] {
                    seen[s] = true;
                    stack.push(s);
                }
            }
        }
        seen
    }

    fn dominator_tree(&self) -> Tree {
        let n = self.blocks.len();
        let succs = |b: usize| successors(self.blocks[b].term);
        // Reverse postorder, as `write` lays the blocks out.
        let mut seen = vec![false; n];
        let mut post = Vec::new();
        let mut stack = vec![(0usize, 0usize)];
        seen[0] = true;
        while let Some(top) = stack.last_mut() {
            let (b, k) = *top;
            top.1 += 1;
            match succs(b).get(k) {
                Some(&s) if !seen[s] => {
                    seen[s] = true;
                    stack.push((s, 0));
                }
                Some(_) => {}
                None => {
                    post.push(b);
                    stack.pop();
                }
            }
        }
        post.reverse();
        let order = post;
        let mut number = vec![usize::MAX; n];
        for (k, &b) in order.iter().enumerate() {
            number[b] = k;
        }
        let mut preds = vec![Vec::new(); n];
        for &b in &order {
            for &s in succs(b).iter() {
                preds[s].push(b);
            }
        }
        // Immediate dominators (Cooper, Harvey and Kennedy's iteration).
        let mut idom = vec![usize::MAX; n];
        idom[0] = 0;
        let mut changed = true;
        while changed {
            changed = false;
            for &b in &order[1..] {
                let mut new = usize::MAX;
                for &p in &preds[b] {
                    if idom[p] == usize::MAX {
                        continue;
                    }
                    if new == usize::MAX {
                        new = p;
                        continue;
                    }
                    let (mut x, mut y) = (p, new);
                    while x != y {
                        while number[x] > number[y] {
                            x = idom[x];
                        }
                        while number[y] > number[x] {
                            y = idom[y];
                        }
                    }
                    new = x;
                }
                if idom[b] != new {
                    idom[b] = new;
                    changed = true;
                }
            }
        }
        let mut children = vec![Vec::new(); n];
        let mut depth = vec![0u32; n];
        for &b in &order[1..] {
            children[idom[b]].push(b);
            depth[b] = depth[idom[b]] + 1;
        }
        Tree {
            order,
            children,
            preds,
            idom,
            depth,
        }
    }

    /// Rewrites every instruction operand, branch condition, and value metadata
    /// node through `repl`.
    fn rewrite_values(&mut self, repl: &[Option<V>]) {
        for blk in &mut self.blocks {
            if let Some(Term::CondBr(c, t, f)) = blk.term {
                blk.term = Some(Term::CondBr(resolve(repl, c), t, f));
            }
        }
        let (blocks, insts) = (&self.blocks, &mut self.insts);
        for blk in blocks {
            for &i in blk.phis.iter().chain(&blk.body) {
                map_operands(&mut insts[i as usize].op, |v| resolve(repl, v));
            }
        }
        for md in &mut self.mds {
            if let MdDef::Value(_, v) = md {
                *v = resolve(repl, *v);
            }
        }
    }

    /// Checks whether a dominating branch fact (`bc == side`) implies `cond == holds`.
    fn branch_fact_implies(&self, bc: V, side: bool, cond: V) -> Option<bool> {
        if bc == cond {
            return Some(side);
        }
        if self.is_i1_not(bc) == Some(cond) || self.is_i1_not(cond) == Some(bc) {
            return Some(!side);
        }
        let V::Inst(bi) = bc else { return None };
        match self.insts[bi as usize].op {
            Op::Bin(Bin::And, a, b) if side => {
                if a == cond || b == cond {
                    Some(true)
                } else if self.is_i1_not(a) == Some(cond) || self.is_i1_not(b) == Some(cond) {
                    Some(false)
                } else {
                    None
                }
            }
            Op::Bin(Bin::Or, a, b) if !side => {
                if a == cond || b == cond {
                    Some(false)
                } else if self.is_i1_not(a) == Some(cond) || self.is_i1_not(b) == Some(cond) {
                    Some(true)
                } else {
                    None
                }
            }
            _ => None,
        }
    }

    /// [`GUARDS`]: eliminates redundant `select(c, t, f)` instructions whose
    /// live consumers only observe the result in lanes where `c` is already
    /// known — either via an enclosing `select(c, ...)` (propagated through
    /// pure, non-trapping, lane-local ALU chains) or because every live
    /// consumer lies inside a dominator subtree guarded by a dominating
    /// single-predecessor `CondBr` implying `c`.
    ///
    /// Strictly conservative:
    /// - Never propagates guard demand through integer `UDiv`/`SDiv`/`URem`
    ///   (protects div-by-zero guards like `select(c, d, 1)`).
    /// - Never narrows dominating-branch visibility through cross-lane ops
    ///   (`Effect::Lanes`, derivatives `dx.op.unary` 83..=86, or implicit-LOD
    ///   texture sampling) so wave/quad helper lanes remain untouched.
    /// - Multi-predecessor joins and non-dominating/divergent branches yield an
    ///   LCA above the guard branch and keep the `select` intact.
    fn remove_guarded_selects(&mut self, effects: &[Effect]) -> bool {
        if self.blocks.is_empty() {
            return false;
        }
        let tree = self.dominator_tree();
        // Fast early-out: skip allocations when no reachable `Select` exists.
        let has_select = tree.order.iter().any(|&b| {
            self.blocks[b]
                .body
                .iter()
                .any(|&i| matches!(self.insts[i as usize].op, Op::Select(..)))
        });
        if !has_select {
            return false;
        }
        let call_kinds: Vec<CallDemandKind> = self
            .funcs
            .iter()
            .enumerate()
            .map(|(fi, f)| {
                if effects[fi] == Effect::Lanes {
                    return CallDemandKind::CrossLane;
                }
                let Some(name) = f.name.strip_prefix("dx.op.") else {
                    return CallDemandKind::CrossLane;
                };
                let family = name.split('.').next().unwrap_or("");
                match family {
                    "unary" => CallDemandKind::UnaryCheck,
                    "binary"
                    | "tertiary"
                    | "unaryBits"
                    | "isSpecialFloat"
                    | "legacyF16ToF32"
                    | "legacyF32ToF16"
                    | "dot2"
                    | "dot3"
                    | "dot4" => CallDemandKind::Propagates,
                    "cbufferLoadLegacy"
                    | "getDimensions"
                    | "createHandleFromHeap"
                    | "createHandleFromBinding"
                    | "createHandle"
                    | "annotateHandle"
                    | "rawBufferLoad"
                    | "rawBufferStore"
                    | "bufferLoad"
                    | "bufferStore"
                    | "textureLoad"
                    | "textureStore"
                    | "sampleLevel"
                    | "sampleGrad"
                    | "sampleCmpLevelZero"
                    | "atomicBinOp"
                    | "atomicCompareExchange"
                    | "storeOutput"
                    | "discard"
                    | "checkAccessFullyMapped"
                    | "threadId"
                    | "groupId"
                    | "threadIdInGroup"
                    | "flattenedThreadIdInGroup"
                    | "loadInput"
                    | "emitIndices"
                    | "storeVertexOutput"
                    | "storePrimitiveOutput"
                    | "tempRegLoad"
                    | "tempRegStore" => CallDemandKind::LaneLocal,
                    _ => CallDemandKind::CrossLane,
                }
            })
            .collect();

        let n_blocks = self.blocks.len();
        let n_insts = self.insts.len();
        let mut demands = vec![Demand::Unused; n_insts];
        let mut use_dom = vec![usize::MAX; n_insts];
        let mut repl = vec![None; n_insts];

        // Seed terminators, phis (which can reference back-edge values), and metadata.
        for &b in &tree.order {
            if let Some(Term::CondBr(c, ..)) = self.blocks[b].term {
                Demand::Always.record(&mut demands, c);
                record_dom(&mut use_dom, &tree.idom, &tree.depth, c, b);
            }
            for &p in &self.blocks[b].phis {
                if let Op::Phi(incoming) = &self.insts[p as usize].op {
                    for &(v, pred_b) in incoming {
                        Demand::Always.record(&mut demands, v);
                        let dom_b = if pred_b < n_blocks && tree.idom[pred_b] != usize::MAX {
                            pred_b
                        } else {
                            0
                        };
                        record_dom(&mut use_dom, &tree.idom, &tree.depth, v, dom_b);
                    }
                }
            }
        }
        for md in &self.mds {
            if let MdDef::Value(_, v) = *md {
                Demand::Always.record(&mut demands, v);
                record_dom(&mut use_dom, &tree.idom, &tree.depth, v, 0);
            }
        }

        let mut changed = false;
        for &b in tree.order.iter().rev() {
            for &i in self.blocks[b].body.iter().rev() {
                let demand = demands[i as usize];
                let u_dom = use_dom[i as usize];
                if demand == Demand::Unused && !self.has_effect(effects, i) {
                    continue;
                }
                let inst = &self.insts[i as usize];
                if let Op::Select(c, t, f) = inst.op {
                    let eff_dom = if u_dom != usize::MAX { u_dom } else { b };
                    // 1. Check select-guard demand (same or negated guard).
                    let mut known = match demand {
                        Demand::When(guard, holds) if guard == c => Some(holds),
                        Demand::When(guard, holds)
                            if self.is_i1_not(guard) == Some(c)
                                || self.is_i1_not(c) == Some(guard) =>
                        {
                            Some(!holds)
                        }
                        _ => None,
                    };
                    // 2. Check dominating single-predecessor CondBr facts at `eff_dom`.
                    if known.is_none() && eff_dom != 0 {
                        let mut cur = eff_dom;
                        while cur != 0 {
                            if let [p] = tree.preds[cur][..]
                                && let Some(Term::CondBr(bc, bt, bf)) = self.blocks[p].term
                                && bt != bf
                                && let Some(holds) = self.branch_fact_implies(bc, cur == bt, c)
                            {
                                known = Some(holds);
                                break;
                            }
                            let parent = tree.idom[cur];
                            if parent == cur || parent >= n_blocks {
                                break;
                            }
                            cur = parent;
                        }
                    }
                    if let Some(holds) = known {
                        let chosen = if holds { t } else { f };
                        demand.record(&mut demands, chosen);
                        record_dom(&mut use_dom, &tree.idom, &tree.depth, chosen, eff_dom);
                        repl[i as usize] = Some(chosen);
                        changed = true;
                    } else {
                        demand.record(&mut demands, c);
                        record_dom(&mut use_dom, &tree.idom, &tree.depth, c, eff_dom);
                        Demand::When(c, true).record(&mut demands, t);
                        record_dom(&mut use_dom, &tree.idom, &tree.depth, t, eff_dom);
                        Demand::When(c, false).record(&mut demands, f);
                        record_dom(&mut use_dom, &tree.idom, &tree.depth, f, eff_dom);
                    }
                } else {
                    let eff_dom = if u_dom != usize::MAX { u_dom } else { b };
                    let (op_demand, op_dom) = match &inst.op {
                        Op::Bin(bop, ..)
                            if matches!(bop, Bin::UDiv | Bin::SDiv | Bin::URem)
                                && self.int_bits(inst.ty).is_some() =>
                        {
                            (Demand::Always, b)
                        }
                        Op::Bin(..) | Op::Cast(..) | Op::Cmp(..) | Op::Extract(..) => {
                            (demand, eff_dom)
                        }
                        Op::Call(f, args) => match call_kinds[*f as usize] {
                            CallDemandKind::Propagates => (demand, eff_dom),
                            CallDemandKind::UnaryCheck => {
                                let ok = args
                                    .first()
                                    .and_then(|&v| self.int_k(v))
                                    .is_some_and(|(_, code)| matches!(code, 6..=29));
                                if ok {
                                    (demand, eff_dom)
                                } else {
                                    (Demand::Always, 0)
                                }
                            }
                            CallDemandKind::LaneLocal => (Demand::Always, b),
                            CallDemandKind::CrossLane => (Demand::Always, 0),
                        },
                        Op::Load(..)
                        | Op::Store(..)
                        | Op::AtomicRmw(..)
                        | Op::CmpXchg(..)
                        | Op::Gep(..) => (Demand::Always, b),
                        Op::Select(..) | Op::Phi(_) => unreachable!(),
                    };
                    for_each_operand(&inst.op, |v| {
                        op_demand.record(&mut demands, v);
                        record_dom(&mut use_dom, &tree.idom, &tree.depth, v, op_dom);
                    });
                }
            }
        }

        if changed {
            for blk in &mut self.blocks {
                blk.body.retain(|&i| repl[i as usize].is_none());
            }
            self.rewrite_values(&repl);
        }
        changed
    }

    #[inline]
    fn dominates(idom: &[usize], a: usize, mut b: usize) -> bool {
        loop {
            if b == a {
                return true;
            }
            let p = idom[b];
            if p == b || p == usize::MAX {
                return false;
            }
            b = p;
        }
    }

    fn load_base_global(&self, mut p: V) -> Option<u32> {
        for _ in 0..8 {
            match p {
                V::Global(g) => return Some(g),
                V::Inst(id) => match self.insts[id as usize].op {
                    Op::Gep(_, base, _) => p = base,
                    _ => return None,
                },
                _ => return None,
            }
        }
        None
    }

    /// Marks every non-constant global that any reachable `Store`, `AtomicRmw`,
    /// or `CmpXchg` in the module can write (or all non-constant globals if any
    /// write uses a pointer whose base global cannot be resolved).
    fn written_globals(&self, order: &[usize]) -> Vec<bool> {
        let mut written = vec![false; self.globals.len()];
        if self.globals.is_empty() {
            return written;
        }
        for &b in order {
            for &id in &self.blocks[b].body {
                let ptr = match self.insts[id as usize].op {
                    Op::Store(p, _) | Op::AtomicRmw(_, p, _) | Op::CmpXchg(p, _, _) => Some(p),
                    _ => None,
                };
                if let Some(p) = ptr {
                    if let Some(g) = self.load_base_global(p) {
                        written[g as usize] = true;
                    } else {
                        for (gi, glob) in self.globals.iter().enumerate() {
                            if glob.init.is_none() {
                                written[gi] = true;
                            }
                        }
                        return written;
                    }
                }
            }
        }
        written
    }

    /// Transitive liveness over reachable blocks, matching [`Self::drop_dead_insts`]
    /// plus metadata value references, so LICM never synthesizes a preheader or
    /// spends live-in budget on transitively dead chains.
    fn live_insts(&self, effects: &[Effect], order: &[usize]) -> Vec<bool> {
        let mut live = vec![false; self.insts.len()];
        let mut work: Vec<u32> = Vec::new();
        let mark = |live: &mut [bool], work: &mut Vec<u32>, v: V| {
            if let V::Inst(i) = v
                && !live[i as usize]
            {
                live[i as usize] = true;
                work.push(i);
            }
        };
        for &b in order {
            let blk = &self.blocks[b];
            for &i in &blk.body {
                if self.has_effect(effects, i) {
                    mark(&mut live, &mut work, V::Inst(i));
                }
            }
            if let Some(Term::CondBr(c, ..)) = blk.term {
                mark(&mut live, &mut work, c);
            }
        }
        for md in &self.mds {
            if let MdDef::Value(_, v) = *md {
                mark(&mut live, &mut work, v);
            }
        }
        while let Some(i) = work.pop() {
            for_each_operand(&self.insts[i as usize].op, |v| {
                mark(&mut live, &mut work, v);
            });
        }
        live
    }

    #[allow(clippy::too_many_arguments)]
    fn is_hoistable(
        &self,
        effects: &[Effect],
        call_kinds: &[HoistCallKind],
        fixed_funcs: &FixedFuncs,
        fixed_every: bool,
        written_globals: &[bool],
        idx: u32,
        in_header: bool,
    ) -> bool {
        let class = self.class(effects, idx);
        let inst = &self.insts[idx as usize];
        match &inst.op {
            // Never hoist stores, atomics, or phis.
            Op::Store(..) | Op::AtomicRmw(..) | Op::CmpXchg(..) | Op::Phi(_) => false,
            // Never speculatively hoist loads out of non-header blocks (0-trip safety).
            // In the header, allow loads from constant globals (`init.is_some()`) or
            // globals provably never written anywhere in the module (mutable groupshared
            // LDS written in any branch is intentionally excluded to protect spin-waits
            // and concurrent workgroup threads).
            Op::Load(p) => {
                in_header
                    && self.load_base_global(*p).is_some_and(|g| {
                        self.globals[g as usize].init.is_some() || !written_globals[g as usize]
                    })
            }
            // Integer division/remainder can trap on zero divisor (or INT_MIN / -1);
            // hoist only when the divisor is a provably safe constant.
            Op::Bin(op, _, rhs)
                if matches!(op, Bin::UDiv | Bin::SDiv | Bin::URem)
                    && self.int_bits(inst.ty).is_some() =>
            {
                class == Effect::Pure
                    && self
                        .int_k(*rhs)
                        .is_some_and(|(bits, k)| k != 0 && (*op != Bin::SDiv || k != mask(bits)))
            }
            Op::Bin(..) | Op::Cast(..) | Op::Cmp(..) | Op::Select(..) | Op::Extract(..) | Op::Gep(..) => {
                class == Effect::Pure
            }
            Op::Call(f, args) => match class {
                Effect::Pure => match call_kinds[*f as usize] {
                    HoistCallKind::Never => false,
                    HoistCallKind::PureAlu => true,
                    // Explicitly exclude `dx.op.unary.f32` quad derivatives (opcodes 83..=86).
                    HoistCallKind::UnaryCheck => args
                        .first()
                        .and_then(|&v| self.int_k(v))
                        .is_some_and(|(_, code)| matches!(code, 6..=29)),
                    HoistCallKind::HeapHandle => {
                        // Never hoist non-uniform or dynamically-flagged heap handles.
                        let provably_uniform =
                            args.get(3).and_then(|&v| self.int_k(v)) == Some((1, 0));
                        provably_uniform
                            && (in_header || args.get(1).is_some_and(|&v| self.int_k(v).is_some()))
                    }
                    HoistCallKind::HeaderOnlyFree | HoistCallKind::HeaderOnly => in_header,
                },
                // In the loop header only (0-trip safe, never speculative): allow reads of
                // immutable host tables (`t252`..`t255`) and, in store-free shaders
                // (`fixed_every`), immutable buffer reads.
                Effect::Reads => in_header && self.fixed_read(idx, fixed_every, fixed_funcs),
                Effect::Lanes | Effect::Writes => false,
            },
        }
    }

    fn is_free_for_vgpr_budget(&self, call_kinds: &[HoistCallKind], idx: u32) -> bool {
        match &self.insts[idx as usize].op {
            Op::Cast(Cast::Bitcast, _) => true,
            Op::Call(f, _) => matches!(
                call_kinds[*f as usize],
                HoistCallKind::HeapHandle | HoistCallKind::HeaderOnlyFree
            ),
            _ => false,
        }
    }

    /// [`LICM`]: conservatively hoists pure, non-trapping, loop-invariant
    /// instructions — plus `in_header`-only immutable host-table / store-free
    /// buffer / constant-global loads — out of reducible natural loops into a
    /// dedicated entry-edge preheader, with a live-in VGPR-pressure cap.
    ///
    /// Safety guarantees:
    /// - Pure ALU only in non-header blocks dominating every back-edge latch
    ///   (never speculatively hoists `cbufferLoadLegacy`, dynamic heap handles,
    ///   memory loads, unknown-divisor divisions, `Effect::Lanes` wave/quad ops,
    ///   quad derivatives 83..=86, or barriers out of 0-trip bodies or divergent
    ///   branches).
    /// - For reducible natural loops without a dedicated `Term::Br` preheader
    ///   (e.g. `if (n > 0) do..while` or multi-entry loops), synthesizes a
    ///   dedicated entry-edge preheader strictly on the loop-external entry
    ///   edges — and ONLY when at least one live hoistable invariant exists —
    ///   keeping 0-trip guards and header PHIs 100% SSA-exact.
    /// - Enforces [`MAX_LOOP_LIVE_INS`] on distinct non-free SSA values live-in
    ///   to the loop (while always permitting net-delta `<= 0` chains and
    ///   zero-VGPR bitcasts/uniform handles), keeping the pass 100% idempotent.
    fn hoist_loop_invariant(&mut self, effects: &[Effect], cache: &MergeCache) -> bool {
        if self.blocks.len() < 2 {
            return false;
        }
        let discard_fn = self
            .funcs
            .iter()
            .position(|f| f.name == "dx.op.discard")
            .map(|i| i as u32);
        let mut call_kinds: Option<Vec<HoistCallKind>> = None;
        let mut op_counts: Vec<(u32, u32)> = Vec::new();
        let mut any_changed = false;

        let mut tree: Option<Tree> = None;
        let mut headers: FxHashMap<usize, Vec<usize>> = FxHashMap::default();
        let mut written_globals: Vec<bool> = Vec::new();
        let mut live: Vec<bool> = Vec::new();
        let mut def_block: Vec<usize> = Vec::new();
        let mut fixed_every = false;

        for _ in 0..8 {
            if tree.is_none() {
                let n = self.blocks.len();
                if n < 2 {
                    break;
                }
                let t = self.dominator_tree();
                let mut rpo_num = vec![usize::MAX; n];
                for (pos, &b) in t.order.iter().enumerate() {
                    rpo_num[b] = pos;
                }
                headers.clear();
                for &h in &t.order {
                    let h_pos = rpo_num[h];
                    for &p in &t.preds[h] {
                        if rpo_num[p] >= h_pos && Self::dominates(&t.idom, h, p) {
                            headers.entry(h).or_default().push(p);
                        }
                    }
                }
                if headers.is_empty() {
                    break;
                }
                fixed_every =
                    !self.stores_to_buffers(&cache.is_buf_store_fn, cache.has_buf_store_fn);
                written_globals = self.written_globals(&t.order);
                live = self.live_insts(effects, &t.order);
                def_block.clear();
                def_block.resize(self.insts.len(), usize::MAX);
                for &b in &t.order {
                    let blk = &self.blocks[b];
                    for &p in &blk.phis {
                        def_block[p as usize] = b;
                    }
                    for &id in &blk.body {
                        def_block[id as usize] = b;
                    }
                }
                tree = Some(t);
            }
            let cur_tree = tree.as_ref().expect("dominator tree populated");
            let n = cur_tree.idom.len();
            let kinds = call_kinds.get_or_insert_with(|| {
                self.funcs
                    .iter()
                    .enumerate()
                    .map(|(fi, f)| {
                        if effects[fi] != Effect::Pure {
                            return HoistCallKind::Never;
                        }
                        let Some(name) = f.name.strip_prefix("dx.op.") else {
                            return HoistCallKind::Never;
                        };
                        let family = name.split('.').next().unwrap_or("");
                        match family {
                            "unary" => HoistCallKind::UnaryCheck,
                            "createHandleFromHeap" => HoistCallKind::HeapHandle,
                            "createHandleFromBinding" | "createHandle" | "annotateHandle" => {
                                HoistCallKind::HeaderOnlyFree
                            }
                            "cbufferLoadLegacy" | "getDimensions" => HoistCallKind::HeaderOnly,
                            "binary"
                            | "tertiary"
                            | "unaryBits"
                            | "isSpecialFloat"
                            | "legacyF16ToF32"
                            | "legacyF32ToF16"
                            | "dot2"
                            | "dot3"
                            | "dot4"
                            | "threadId"
                            | "groupId"
                            | "threadIdInGroup"
                            | "flattenedThreadIdInGroup"
                            | "loadInput" => HoistCallKind::PureAlu,
                            _ => HoistCallKind::Never,
                        }
                    })
                    .collect()
            });

            let mut round_changed = false;
            let mut round_synthesized = false;
            let mut cfg_touched = vec![false; n];

            // Innermost headers come latest in reverse postorder so outer loops
            // inherit invariants hoisted out of inner loops.
            for &h in cur_tree.order.iter().rev() {
                if h == 0 || cfg_touched[h] {
                    continue;
                }
                let Some(tails) = headers.get(&h) else {
                    continue;
                };
                if cur_tree.idom[h] == h || cur_tree.idom[h] >= n {
                    continue;
                }
                let mut in_loop = vec![false; n];
                in_loop[h] = true;
                let mut work = Vec::new();
                for &t in tails {
                    if !in_loop[t] {
                        in_loop[t] = true;
                        work.push(t);
                    }
                }
                let mut reducible = true;
                while let Some(b) = work.pop() {
                    for &p in &cur_tree.preds[b] {
                        if p >= n || !Self::dominates(&cur_tree.idom, h, p) {
                            reducible = false;
                            break;
                        }
                        if !in_loop[p] {
                            in_loop[p] = true;
                            work.push(p);
                        }
                    }
                    if !reducible {
                        break;
                    }
                }
                if !reducible {
                    continue;
                }
                let mut outside_preds: Vec<usize> = cur_tree.preds[h]
                    .iter()
                    .copied()
                    .filter(|&p| p < n && !in_loop[p])
                    .collect();
                outside_preds.sort_unstable();
                outside_preds.dedup();
                if outside_preds.is_empty() {
                    continue;
                }

                let existing_preheader = if outside_preds.len() == 1 {
                    let p = outside_preds[0];
                    (p == cur_tree.idom[h]
                        && matches!(self.blocks[p].term, Some(Term::Br(t)) if t == h))
                    .then_some(p)
                } else {
                    None
                };
                let target_preheader = existing_preheader.unwrap_or(self.blocks.len());

                let loop_blocks: Vec<usize> = cur_tree
                    .order
                    .iter()
                    .copied()
                    .filter(|&b| in_loop[b])
                    .collect();

                // Measure live-in SSA values crossing from outside the loop into
                // `in_loop` and internal use counts (over live instructions and
                // terminators) so the hoist budget tracks real register pressure.
                let mut ext_use_count: FxHashMap<u32, u32> = FxHashMap::default();
                let mut in_loop_uses: FxHashMap<u32, u32> = FxHashMap::default();
                for &b in &loop_blocks {
                    let blk = &self.blocks[b];
                    let mut count_v = |v: V| {
                        if let V::Inst(d) = v {
                            let db = def_block[d as usize];
                            if db < n && in_loop[db] {
                                *in_loop_uses.entry(d).or_default() += 1;
                            } else if db != usize::MAX {
                                *ext_use_count.entry(d).or_default() += 1;
                            }
                        }
                    };
                    for &id in blk.phis.iter().chain(&blk.body) {
                        if live[id as usize] {
                            for_each_operand(&self.insts[id as usize].op, &mut count_v);
                        }
                    }
                    if let Some(Term::CondBr(c, ..)) = blk.term {
                        count_v(c);
                    }
                }
                let mut live_ins_count = ext_use_count
                    .keys()
                    .filter(|&&d| !self.is_free_for_vgpr_budget(kinds, d))
                    .count();

                let mut hoisted = Vec::new();
                for &b in &loop_blocks {
                    let in_header = b == h;
                    // Never speculatively hoist out of divergent branches inside the loop.
                    let always_in_iter = in_header
                        || tails.iter().all(|&t| Self::dominates(&cur_tree.idom, b, t));
                    if !always_in_iter || self.blocks[b].body.is_empty() {
                        continue;
                    }
                    let body = std::mem::take(&mut self.blocks[b].body);
                    let mut keep = Vec::with_capacity(body.len());
                    let mut past_discard = false;
                    for id in body {
                        if in_header
                            && matches!(
                                self.insts[id as usize].op,
                                Op::Call(f, _) if Some(f) == discard_fn
                            )
                        {
                            past_discard = true;
                        }
                        if !live[id as usize]
                            || !self.is_hoistable(
                                effects,
                                kinds,
                                &cache.fixed_funcs,
                                fixed_every,
                                &written_globals,
                                id,
                                in_header && !past_discard,
                            )
                        {
                            keep.push(id);
                            continue;
                        }
                        let mut outside = true;
                        op_counts.clear();
                        for_each_operand(&self.insts[id as usize].op, |v| {
                            if let V::Inst(d) = v {
                                let db = def_block[d as usize];
                                let is_outside =
                                    db == target_preheader || (db < n && !in_loop[db]);
                                if !is_outside {
                                    outside = false;
                                } else if let Some(entry) =
                                    op_counts.iter_mut().find(|(k, _)| *k == d)
                                {
                                    entry.1 += 1;
                                } else {
                                    op_counts.push((d, 1));
                                }
                            }
                        });
                        if !outside {
                            keep.push(id);
                            continue;
                        }
                        let free_id = self.is_free_for_vgpr_budget(kinds, id);
                        let rem_in_loop = in_loop_uses.get(&id).copied().unwrap_or(0);
                        let added = usize::from(!free_id && rem_in_loop > 0);
                        let freed = op_counts
                            .iter()
                            .filter(|&&(d, occ)| {
                                !self.is_free_for_vgpr_budget(kinds, d)
                                    && ext_use_count.get(&d).copied().unwrap_or(0) == occ
                            })
                            .count();
                        if added > freed && live_ins_count + added - freed > MAX_LOOP_LIVE_INS {
                            keep.push(id);
                            continue;
                        }
                        for &(d, occ) in &op_counts {
                            if let Some(cnt) = ext_use_count.get_mut(&d) {
                                *cnt = cnt.saturating_sub(occ);
                                if *cnt == 0 {
                                    ext_use_count.remove(&d);
                                    if !self.is_free_for_vgpr_budget(kinds, d) {
                                        live_ins_count = live_ins_count.saturating_sub(1);
                                    }
                                }
                            }
                        }
                        in_loop_uses.remove(&id);
                        if rem_in_loop > 0 {
                            ext_use_count.insert(id, rem_in_loop);
                            if !free_id {
                                live_ins_count += 1;
                            }
                        }
                        def_block[id as usize] = target_preheader;
                        hoisted.push(id);
                    }
                    self.blocks[b].body = keep;
                }

                if !hoisted.is_empty() {
                    round_changed = true;
                    any_changed = true;
                    if let Some(preheader) = existing_preheader {
                        self.blocks[preheader].body.extend(hoisted);
                    } else {
                        let preheader = self.new_block();
                        debug_assert_eq!(preheader, target_preheader);
                        self.blocks[preheader].body = hoisted;
                        self.terminate(preheader, Term::Br(h));
                        for p in self.blocks[h].phis.clone() {
                            let ty = self.insts[p as usize].ty;
                            let Op::Phi(incoming) = self.insts[p as usize].op.clone() else {
                                continue;
                            };
                            let (enter, mut kept): (Vec<_>, Vec<_>) = incoming
                                .into_iter()
                                .partition(|x| outside_preds.contains(&x.1));
                            let Some(&(first, _)) = enter.first() else {
                                continue;
                            };
                            let v = if enter.iter().all(|x| x.0 == first) {
                                first
                            } else {
                                let q = self.phi(preheader, ty);
                                self.set_phi(q, enter);
                                def_block.push(preheader);
                                live.push(live[p as usize]);
                                q
                            };
                            kept.push((v, preheader));
                            self.set_phi(V::Inst(p), kept);
                        }
                        for &p in &outside_preds {
                            self.blocks[p].term = match self.blocks[p].term {
                                Some(Term::Br(t)) if t == h => Some(Term::Br(preheader)),
                                Some(Term::CondBr(c, t, f)) => Some(Term::CondBr(
                                    c,
                                    if t == h { preheader } else { t },
                                    if f == h { preheader } else { f },
                                )),
                                other => other,
                            };
                        }
                        round_synthesized = true;
                        let mut mark_ancestors = |mut cur: usize| {
                            while cur < n && !cfg_touched[cur] {
                                cfg_touched[cur] = true;
                                let parent = cur_tree.idom[cur];
                                if parent == cur || parent >= n {
                                    break;
                                }
                                cur = parent;
                            }
                        };
                        mark_ancestors(h);
                        for &p in &outside_preds {
                            mark_ancestors(p);
                        }
                    }
                }
            }

            if round_synthesized {
                // Recompute dominator tree and liveness before visiting outer loops
                // that enclose a newly synthesized preheader.
                tree = None;
            } else if !round_changed {
                break;
            }
        }
        any_changed
    }

    /// Notes that `v` (an i1) is `holds` in the block being walked, and what
    /// follows from it for the values `v` was made of.
    fn learn(&self, v: V, holds: bool, facts: &mut Facts, depth: u32) {
        let V::Inst(i) = v else { return };
        if facts.bits[i as usize] != 0 {
            return;
        }
        facts.bits[i as usize] = if holds { 2 } else { 1 };
        facts.bits_undo.push(i);
        if depth == 0 {
            return;
        }
        match self.insts[i as usize].op {
            // Both terms of an `and` that holds hold; neither of an `or`
            // that does not.
            Op::Bin(Bin::And, a, b) if holds => {
                self.learn(a, true, facts, depth - 1);
                self.learn(b, true, facts, depth - 1);
            }
            Op::Bin(Bin::Or, a, b) if !holds => {
                self.learn(a, false, facts, depth - 1);
                self.learn(b, false, facts, depth - 1);
            }
            Op::Bin(Bin::Xor, a, b) => {
                let (x, k) = match (self.int_k(a), self.int_k(b)) {
                    (None, Some((1, k))) => (a, k),
                    (Some((1, k)), None) => (b, k),
                    _ => return,
                };
                self.learn(x, holds != (k != 0), facts, depth - 1);
            }
            Op::Select(c, t, f) if self.int_bits(self.insts[i as usize].ty) == Some(1) => {
                // If exactly one arm is a constant equal to `!holds`, the select
                // can evaluate to `holds` only by taking the other arm.
                let is_bool_k = |val: V, expected: bool| {
                    self.int_k(val) == Some((1, u64::from(expected)))
                };
                match (is_bool_k(t, !holds), is_bool_k(f, !holds)) {
                    (true, false) => {
                        self.learn(c, false, facts, depth - 1);
                        self.learn(f, holds, facts, depth - 1);
                    }
                    (false, true) => {
                        self.learn(c, true, facts, depth - 1);
                        self.learn(t, holds, facts, depth - 1);
                    }
                    (false, false) => {
                        if t == f {
                            self.learn(t, holds, facts, depth - 1);
                        } else if !holds && t == c {
                            self.learn(c, false, facts, depth - 1);
                            self.learn(f, false, facts, depth - 1);
                        } else if holds && f == c {
                            self.learn(c, true, facts, depth - 1);
                            self.learn(t, true, facts, depth - 1);
                        } else {
                            // Common-conjunct (`holds == true`, `Bin::And`) or
                            // common-disjunct (`holds == false`, `Bin::Or`) learning:
                            // any value implied by BOTH arms must equal `holds`
                            // regardless of `c`.
                            let want_op = if holds { Bin::And } else { Bin::Or };
                            let implied = |v: V| -> [Option<V>; 3] {
                                if let V::Inst(j) = v
                                    && let Op::Bin(op, x, y) = self.insts[j as usize].op
                                    && op == want_op
                                {
                                    [Some(v), Some(x), Some(y)]
                                } else {
                                    [Some(v), None, None]
                                }
                            };
                            let ts = implied(t);
                            let fs = implied(f);
                            for tv in ts.into_iter().flatten() {
                                if fs.contains(&Some(tv)) {
                                    self.learn(tv, holds, facts, depth - 1);
                                }
                            }
                        }
                    }
                    (true, true) => {}
                }
            }
            // The opposite comparison of the same operands.
            Op::Cmp(p, a, b) => {
                let key = (opposite(p), a, b);
                if let std::collections::hash_map::Entry::Vacant(e) = facts.compares.entry(key) {
                    e.insert(!holds);
                    facts.compares_undo.push(key);
                }
            }
            _ => {}
        }
    }

    fn int_bits(&self, ty: Ty) -> Option<u32> {
        match self.types[ty.0 as usize] {
            TypeDef::Int(bits) => Some(bits),
            _ => None,
        }
    }

    /// Whether constant `v` (`from -> to`) can be bitcast without emitting an instruction.
    fn can_const_bitcast(&self, v: V, from: Ty, to: Ty) -> bool {
        let V::Const(c) = v else { return false };
        let Some(to_ty) = self.types.get(to.0 as usize) else {
            return false;
        };
        let to_float = matches!(to_ty, TypeDef::Float);
        match self.consts.get(c as usize).map(|(_, k)| k) {
            Some(Const::Int(bits)) if to_float && self.int_bits(from) == Some(32) => {
                let b32 = *bits as u32;
                !((b32 & 0x7fc0_0000) == 0x7f80_0000 && (b32 & 0x003f_ffff) != 0)
            }
            Some(Const::Float(_)) if self.int_bits(to) == Some(32) => true,
            Some(Const::Undef) => true,
            _ => false,
        }
    }

    /// Whether `v` (`from -> to`) can be reinterpreted without emitting a bitcast instruction.
    fn can_free_bitcast(&self, v: V, from: Ty, to: Ty) -> bool {
        if let V::Inst(j) = v
            && let Op::Cast(Cast::Bitcast, z) = self.insts[j as usize].op
            && self.type_of(z) == to
        {
            return true;
        }
        self.can_const_bitcast(v, from, to)
    }

    /// Constant bitcast `from -> to` without emitting an instruction,
    /// rejecting signaling-NaN integer bit patterns into `f32`.
    fn const_bitcast(&mut self, v: V, from: Ty, to: Ty) -> Option<V> {
        let V::Const(c) = v else { return None };
        let to_float = matches!(self.types.get(to.0 as usize)?, TypeDef::Float);
        match self.consts.get(c as usize)?.1 {
            Const::Int(bits) if to_float && self.int_bits(from) == Some(32) => {
                let b32 = bits as u32;
                if (b32 & 0x7fc0_0000) == 0x7f80_0000 && (b32 & 0x003f_ffff) != 0 {
                    return None;
                }
                Some(self.f32(b32))
            }
            Const::Float(bits) if self.int_bits(to) == Some(32) => {
                Some(self.int_const(to, i64::from(bits as i32)))
            }
            Const::Undef => Some(self.undef(to)),
            _ => None,
        }
    }

    /// Reinterprets `v` (`from -> to`) for free when `v` is an inverse bitcast
    /// from `to` or a bitcastable constant.
    fn free_bitcast(&mut self, v: V, from: Ty, to: Ty) -> Option<V> {
        if let V::Inst(j) = v
            && let Op::Cast(Cast::Bitcast, z) = self.insts[j as usize].op
            && self.type_of(z) == to
        {
            return Some(z);
        }
        self.const_bitcast(v, from, to)
    }

    /// An integer constant's width and value (the bits of that width).
    pub(crate) fn int_k(&self, v: V) -> Option<(u32, u64)> {
        let V::Const(i) = v else { return None };
        let (ty, Const::Int(x)) = &self.consts[i as usize] else {
            return None;
        };
        let bits = self.int_bits(*ty)?;
        Some((bits, *x as u64 & mask(bits)))
    }

    /// The constant `x` of the integer type `ty`, kept sign-extended as
    /// [`Module::i32`] and [`Module::bool`] keep theirs.
    fn k(&mut self, ty: Ty, bits: u32, x: u64) -> V {
        self.int_const(ty, signed(bits, x & mask(bits)))
    }

    /// Whether `f` with `args` is `dx.op.binary.i32` `UMin` (opcode 40),
    /// returning its two operands `(a, b)`.
    fn umin_args(&self, f: u32, args: &[V]) -> Option<(V, V)> {
        if args.len() == 3
            && self.int_k(args[0]) == Some((32, 40))
            && self.funcs[f as usize].name == "dx.op.binary.i32"
        {
            Some((args[1], args[2]))
        } else {
            None
        }
    }

    /// Whether `f` with `args` is `dx.op.binary.i32` integer min/max
    /// (`IMax=37`, `IMin=38`, `UMax=39`, `UMin=40`), returning `(op, a, b)`.
    fn int_minmax_args(&self, f: u32, args: &[V]) -> Option<(u32, V, V)> {
        if args.len() != 3 || self.funcs[f as usize].name != "dx.op.binary.i32" {
            return None;
        }
        let (32, op) = self.int_k(args[0])? else {
            return None;
        };
        let op = op as u32;
        matches!(op, 37..=40).then_some((op, args[1], args[2]))
    }

    /// Whether `v` is a `Const::Undef`.
    fn is_undef(&self, v: V) -> bool {
        matches!(v, V::Const(i) if self.consts[i as usize].1 == Const::Undef)
    }

    /// If `v` is an `i1` boolean NOT (`xor x, true`), returns `Some(x)`.
    fn is_i1_not(&self, v: V) -> Option<V> {
        let V::Inst(j) = v else { return None };
        let inst = &self.insts[j as usize];
        if self.int_bits(inst.ty) != Some(1) {
            return None;
        }
        let Op::Bin(Bin::Xor, a, b) = inst.op else {
            return None;
        };
        if self.int_k(b) == Some((1, 1)) {
            Some(a)
        } else if self.int_k(a) == Some((1, 1)) {
            Some(b)
        } else {
            None
        }
    }

    /// Sound unsigned upper bound on integer value `v` at bit-width `bits`.
    /// Stops conservatively at unknown producers and arithmetic that can wrap.
    fn unsigned_max(&self, v: V, bits: u32, depth: u32) -> u64 {
        let mut visiting = Vec::new();
        self.unsigned_max_inner(v, bits, depth, &mut visiting)
    }

    fn unsigned_max_inner(&self, v: V, bits: u32, depth: u32, visiting: &mut Vec<u32>) -> u64 {
        if let Some((_, k)) = self.int_k(v) {
            return k & mask(bits);
        }
        let full = mask(bits);
        let V::Inst(i) = v else { return full };
        if depth == 0 {
            return full;
        }
        let next = depth - 1;
        let op = &self.insts[i as usize].op;
        match *op {
            Op::Bin(Bin::And, a, b) => {
                let am = self.unsigned_max_inner(a, bits, next, visiting);
                if am == 0 {
                    0
                } else {
                    am.min(self.unsigned_max_inner(b, bits, next, visiting))
                }
            }
            Op::Bin(Bin::Or | Bin::Xor, a, b) => {
                let possible = |x: V, visiting: &mut Vec<u32>| {
                    self.int_k(x).map(|(_, k)| k & full).unwrap_or_else(|| {
                        let m = self.unsigned_max_inner(x, bits, next, visiting);
                        u64::MAX.checked_shr(m.leading_zeros()).unwrap_or(0) & full
                    })
                };
                let am = possible(a, visiting);
                if am == full {
                    full
                } else {
                    (am | possible(b, visiting)).min(full)
                }
            }
            Op::Bin(Bin::Add, a, b) => self
                .unsigned_max_inner(a, bits, next, visiting)
                .saturating_add(self.unsigned_max_inner(b, bits, next, visiting))
                .min(full),
            Op::Bin(Bin::Mul, a, b) => self
                .unsigned_max_inner(a, bits, next, visiting)
                .saturating_mul(self.unsigned_max_inner(b, bits, next, visiting))
                .min(full),
            Op::Bin(Bin::LShr | Bin::Shl, a, b) => {
                let Some((_, n)) = self.int_k(b).filter(|&(_, n)| n < u64::from(bits)) else {
                    return full;
                };
                let max = self.unsigned_max_inner(a, bits, next, visiting);
                if matches!(op, Op::Bin(Bin::LShr, ..)) {
                    max >> n
                } else if max <= full >> n {
                    max << n
                } else {
                    full & (full << n)
                }
            }
            Op::Bin(Bin::UDiv, a, b) => match self.int_k(b) {
                Some((_, d)) if d > 0 => self.unsigned_max_inner(a, bits, next, visiting) / d,
                _ => full,
            },
            Op::Bin(Bin::URem, _, b) => match self.int_k(b) {
                Some((_, d)) if d > 0 => (d - 1).min(full),
                _ => full,
            },
            Op::Cast(Cast::ZExt, x) => {
                let Some(from) = self.int_bits(self.type_of(x)) else {
                    return full;
                };
                self.unsigned_max_inner(x, from, next, visiting).min(full)
            }
            Op::Select(_, a, b) => {
                let am = self.unsigned_max_inner(a, bits, next, visiting);
                if am == full {
                    full
                } else {
                    am.max(self.unsigned_max_inner(b, bits, next, visiting))
                }
            }
            Op::Phi(ref incoming) if !incoming.is_empty() => {
                if visiting.contains(&i) {
                    return full;
                }
                visiting.push(i);
                let mut max = 0u64;
                for &(x, _) in incoming {
                    max = max.max(self.unsigned_max_inner(x, bits, next, visiting));
                    if max == full {
                        break;
                    }
                }
                visiting.pop();
                max
            }
            Op::Call(f, ref args) => {
                let name = self.funcs[f as usize].name.as_str();
                if name == "dx.op.legacyF32ToF16"
                    && args.first().and_then(|&o| self.int_value(o)) == Some(130)
                {
                    0xFFFFu64.min(full)
                } else if name == "dx.op.tertiary.i32"
                    && args.len() == 4
                    && self.int_value(args[0]) == Some(52)
                    && let Some((_, w)) = self.int_k(args[1])
                {
                    // DXIL Ubfe (opcode 52): extracts `width = w & 31` unsigned bits.
                    let w = (w as u32) & 31;
                    ((1u64 << w) - 1).min(full)
                } else if name == "dx.op.tertiary.i32"
                    && let &[opcode, a, b, c] = args.as_slice()
                    && self.int_value(opcode) == Some(49)
                {
                    // DXIL UMad (opcode 49): `a * b + c`.
                    self.unsigned_max_inner(a, bits, next, visiting)
                        .saturating_mul(self.unsigned_max_inner(b, bits, next, visiting))
                        .saturating_add(self.unsigned_max_inner(c, bits, next, visiting))
                        .min(full)
                } else if name == "dx.op.binary.i32" && args.len() == 3 {
                    match self.int_value(args[0]) {
                        Some(40) => self
                            .unsigned_max_inner(args[1], bits, next, visiting)
                            .min(self.unsigned_max_inner(args[2], bits, next, visiting)),
                        Some(39) => self
                            .unsigned_max_inner(args[1], bits, next, visiting)
                            .max(self.unsigned_max_inner(args[2], bits, next, visiting)),
                        _ => full,
                    }
                } else if name == "dx.op.unaryBits.i32"
                    && args.len() == 2
                    && self.int_value(args[0]) == Some(31)
                {
                    32u64.min(full)
                } else if (name == "dx.op.flattenedThreadIdInGroup.i32"
                    || name == "dx.op.flattenedThreadIdInGroup")
                    && args.first().and_then(|&o| self.int_value(o)) == Some(96)
                {
                    1023u64.min(full)
                } else if (name == "dx.op.threadIdInGroup.i32" || name == "dx.op.threadIdInGroup")
                    && args.first().and_then(|&o| self.int_value(o)) == Some(95)
                {
                    1023u64.min(full)
                } else if name == "dx.op.waveGetLaneIndex"
                    && args.first().and_then(|&o| self.int_value(o)) == Some(111)
                {
                    127u64.min(full)
                } else {
                    full
                }
            }
            _ => full,
        }
    }

    fn add_cannot_wrap(&self, a: V, b: V, bits: u32, depth: u32) -> bool {
        self.unsigned_max(a, bits, depth)
            .checked_add(self.unsigned_max(b, bits, depth))
            .is_some_and(|max| max <= mask(bits))
    }

    fn low_bits_zero(&self, v: V, count: u32, depth: u32) -> bool {
        if count == 0 {
            return true;
        }
        if let Some((_, k)) = self.int_k(v) {
            return k.trailing_zeros() >= count;
        }
        if depth == 0 {
            return false;
        }
        let V::Inst(idx) = v else { return false };
        let next = depth - 1;
        match self.insts[idx as usize].op {
            Op::Bin(Bin::Shl, x, s) => self.int_k(s).is_some_and(|(bits, s)| {
                s < u64::from(bits) && self.low_bits_zero(x, count.saturating_sub(s as u32), next)
            }),
            Op::Bin(Bin::Add | Bin::Sub | Bin::Or | Bin::Xor, a, b) | Op::Select(_, a, b) => {
                self.low_bits_zero(a, count, next) && self.low_bits_zero(b, count, next)
            }
            Op::Bin(Bin::And | Bin::Mul, a, b) => {
                self.low_bits_zero(a, count, next) || self.low_bits_zero(b, count, next)
            }
            _ => false,
        }
    }

    /// [`INT_RANGE`]: exact unsigned-range, non-wrapping carry/bound, redundant
    /// bitmask, and integer cast-composition simplifications.
    fn simplify_integer(
        &mut self,
        i: u32,
        binary_i32_fn: Option<u32>,
        changed: &mut bool,
    ) -> Option<V> {
        let ty = self.insts[i as usize].ty;
        match self.insts[i as usize].op {
            Op::Cmp(p, lhs, rhs) if (pred::EQ..=pred::IULE).contains(&p) => {
                // Non-wrapping addition carry checks: `a + b < a` is false and
                // `a + b >= a` is true whenever `max(a) + max(b) <= mask(bits)`.
                let nonwrapping_add_cmp = |sum: V, base: V| -> bool {
                    let V::Inst(s_idx) = sum else { return false };
                    let Op::Bin(Bin::Add, a, b) = self.insts[s_idx as usize].op else {
                        return false;
                    };
                    let Some(bits) = self.int_bits(self.insts[s_idx as usize].ty) else {
                        return false;
                    };
                    (base == a || base == b) && self.add_cannot_wrap(a, b, bits, 8)
                };
                match p {
                    pred::IULT if nonwrapping_add_cmp(lhs, rhs) => return Some(self.bool(false)),
                    pred::IUGT if nonwrapping_add_cmp(rhs, lhs) => return Some(self.bool(false)),
                    pred::IUGE if nonwrapping_add_cmp(lhs, rhs) => return Some(self.bool(true)),
                    pred::IULE if nonwrapping_add_cmp(rhs, lhs) => return Some(self.bool(true)),
                    _ => {}
                }
                // Constant upper-bound comparisons (`x` vs constant `c`).
                if let Some((bits, c)) = self.int_k(rhs) {
                    let max = self.unsigned_max(lhs, bits, 6);
                    match p {
                        pred::IULT | pred::NE if max < c => return Some(self.bool(true)),
                        pred::IUGE | pred::EQ if max < c => return Some(self.bool(false)),
                        pred::IULE if max <= c => return Some(self.bool(true)),
                        pred::IUGT if max <= c => return Some(self.bool(false)),
                        _ => {}
                    }
                } else if let Some((bits, c)) = self.int_k(lhs) {
                    let max = self.unsigned_max(rhs, bits, 6);
                    match p {
                        pred::IUGT | pred::NE if max < c => return Some(self.bool(true)),
                        pred::IULE | pred::EQ if max < c => return Some(self.bool(false)),
                        pred::IUGE if max <= c => return Some(self.bool(true)),
                        pred::IULT if max <= c => return Some(self.bool(false)),
                        _ => {}
                    }
                }
                None
            }
            Op::Call(f, ref args) if Some(f) == binary_i32_fn && args.len() == 3 => {
                if self.int_bits(ty) != Some(32) {
                    return None;
                }
                let (op_code, a, b) = (self.int_value(args[0])?, args[1], args[2]);
                match op_code {
                    // UMax (39)
                    39 => {
                        for (sum, term) in [(a, b), (b, a)] {
                            if let V::Inst(s_idx) = sum
                                && let Op::Bin(Bin::Add, x, y) = self.insts[s_idx as usize].op
                                && (term == x || term == y)
                                && self.add_cannot_wrap(x, y, 32, 8)
                            {
                                return Some(sum);
                            }
                        }
                        if let Some((_, k)) = self.int_k(b)
                            && self.unsigned_max(a, 32, 6) <= k
                        {
                            return Some(b);
                        }
                        if let Some((_, k)) = self.int_k(a)
                            && self.unsigned_max(b, 32, 6) <= k
                        {
                            return Some(a);
                        }
                        None
                    }
                    // UMin (40): tighter bounds from `unsigned_max` (UMad/Ubfe52/legacyF32ToF16).
                    40 => {
                        if let Some((_, k)) = self.int_k(b)
                            && self.unsigned_max(a, 32, 6) <= k
                        {
                            return Some(a);
                        }
                        if let Some((_, k)) = self.int_k(a)
                            && self.unsigned_max(b, 32, 6) <= k
                        {
                            return Some(b);
                        }
                        None
                    }
                    _ => None,
                }
            }
            Op::Bin(Bin::And, a, b) => {
                let (x, bits, k) = self
                    .int_k(b)
                    .map(|(w, k)| (a, w, k))
                    .or_else(|| self.int_k(a).map(|(w, k)| (b, w, k)))?;
                let max = self.unsigned_max(x, bits, 6);
                let possible = u64::MAX.checked_shr(max.leading_zeros()).unwrap_or(0);
                let cleared = possible & !k;
                let count = u64::BITS - cleared.leading_zeros();
                self.low_bits_zero(x, count, 4).then_some(x)
            }
            Op::Cast(outer @ (Cast::Trunc | Cast::ZExt | Cast::SExt), V::Inst(inner)) => {
                let Op::Cast(extension @ (Cast::ZExt | Cast::SExt), x) =
                    self.insts[inner as usize].op
                else {
                    return None;
                };
                let mid = self.int_bits(self.insts[inner as usize].ty)?;
                let from = self.int_bits(self.type_of(x))?;
                if from >= mid {
                    return None;
                }
                let cast = match outer {
                    Cast::Trunc => {
                        let to = self.int_bits(ty)?;
                        match to.cmp(&from) {
                            std::cmp::Ordering::Less => Cast::Trunc,
                            std::cmp::Ordering::Equal => return Some(x),
                            std::cmp::Ordering::Greater => extension,
                        }
                    }
                    Cast::SExt => extension,
                    Cast::ZExt if extension == Cast::ZExt => Cast::ZExt,
                    _ => return None,
                };
                self.insts[i as usize].op = Op::Cast(cast, x);
                *changed = true;
                None
            }
            _ => None,
        }
    }

    fn op_of(&self, v: V) -> Option<&Op> {
        match v {
            V::Inst(i) => Some(&self.insts[i as usize].op),
            _ => None,
        }
    }

    fn and_mask_i32(&self, v: V, k: u32) -> Option<V> {
        let &Op::Bin(Bin::And, a, b) = self.op_of(v)? else {
            return None;
        };
        if self.int_k(b) == Some((32, u64::from(k))) {
            Some(a)
        } else if self.int_k(a) == Some((32, u64::from(k))) {
            Some(b)
        } else {
            None
        }
    }

    /// Matches `(1u32 << n) - 1u32`, returning `n`.
    fn low_ones_width(&self, v: V) -> Option<V> {
        let &Op::Bin(Bin::Sub, shifted, one) = self.op_of(v)? else {
            return None;
        };
        let &Op::Bin(Bin::Shl, base, n) = self.op_of(shifted)? else {
            return None;
        };
        (self.int_k(one) == Some((32, 1)) && base == one).then_some(n)
    }

    /// Matches unsigned `x >= 32` (`x >= 32`, `32 <= x`, `x > 31`, `31 < x`).
    fn at_least_32(&self, test: V) -> Option<V> {
        match *self.op_of(test)? {
            Op::Cmp(pred::IUGE, x, n) | Op::Cmp(pred::IULE, n, x)
                if self.int_k(n) == Some((32, 32)) =>
            {
                Some(x)
            }
            Op::Cmp(pred::IUGT, x, n) | Op::Cmp(pred::IULT, n, x)
                if self.int_k(n) == Some((32, 31)) =>
            {
                Some(x)
            }
            _ => None,
        }
    }

    /// Matches unsigned `x < 32` (`x < 32`, `32 > x`, `x <= 31`, `31 >= x`).
    fn below_32(&self, test: V) -> Option<V> {
        match *self.op_of(test)? {
            Op::Cmp(pred::IULT, x, n) | Op::Cmp(pred::IUGT, n, x)
                if self.int_k(n) == Some((32, 32)) =>
            {
                Some(x)
            }
            Op::Cmp(pred::IULE, x, n) | Op::Cmp(pred::IUGE, n, x)
                if self.int_k(n) == Some((32, 31)) =>
            {
                Some(x)
            }
            _ => None,
        }
    }

    /// Matches `umin(x, 32)` whether written as `dx.op.binary.i32(40, ...)` or
    /// as `select(x >= 32, 32, x)` / `select(x < 32, x, 32)`.
    fn match_mbcnt_clamped_32(&self, v: V, binary_i32_fn: Option<u32>) -> Option<V> {
        let V::Inst(idx) = v else { return None };
        match &self.insts[idx as usize].op {
            Op::Select(cond, t, f) => {
                if let Some(x) = self.at_least_32(*cond)
                    && self.int_k(*t) == Some((32, 32))
                    && *f == x
                {
                    return Some(x);
                }
                if let Some(x) = self.below_32(*cond)
                    && self.int_k(*f) == Some((32, 32))
                    && *t == x
                {
                    return Some(x);
                }
                None
            }
            Op::Call(f, args) if Some(*f) == binary_i32_fn => {
                let [code, a, b] = args.as_slice() else {
                    return None;
                };
                if self.int_k(*code) != Some((32, 40)) {
                    return None;
                }
                if self.int_k(*b) == Some((32, 32)) {
                    Some(*a)
                } else if self.int_k(*a) == Some((32, 32)) {
                    Some(*b)
                } else {
                    None
                }
            }
            _ => None,
        }
    }

    /// Matches `select(x >= 32, 0xFFFF_FFFF, (1 << (x & 31)) - 1)` (either
    /// comparison polarity), whose `countbits` is bit-identical to `umin(x, 32)`.
    fn countbits_clamp(&self, bits: V) -> Option<V> {
        let &Op::Select(test, t, f) = self.op_of(bits)? else {
            return None;
        };
        let (x, full, partial) = if let Some(x) = self.at_least_32(test) {
            (x, t, f)
        } else if let Some(x) = self.below_32(test) {
            (x, f, t)
        } else {
            return None;
        };
        if self.int_k(full) != Some((32, u64::from(u32::MAX))) {
            return None;
        }
        let n = self.low_ones_width(partial)?;
        if self.and_mask_i32(n, 31) == Some(x) || (n == x && self.unsigned_max(x, 32, 6) <= 31) {
            return Some(x);
        }
        // Earlier GVN/mask folding may have narrowed `(base & 63) & 31` to `base & 31`.
        let base = self.and_mask_i32(x, 63)?;
        (self.and_mask_i32(n, 31) == Some(base)).then_some(x)
    }

    /// Matches `umin(x, 32) + umin(select(x < 32, 0, x - 32), 32)` (the lowered
    /// Wave64 `v_mbcnt_lo + v_mbcnt_hi` pair), which is bit-identical to `umin(x, 64)`.
    fn lane_count_pair(&self, a: V, b: V, binary_i32_fn: Option<u32>) -> Option<V> {
        for (low, high) in [(a, b), (b, a)] {
            let candidate = |low: V, high: V| -> Option<V> {
                let y = self.match_mbcnt_clamped_32(high, binary_i32_fn)?;
                let &Op::Select(test, t, f) = self.op_of(y)? else {
                    return None;
                };
                let (x_test, zero, sub) = if let Some(x) = self.below_32(test) {
                    (x, t, f)
                } else if let Some(x) = self.at_least_32(test) {
                    (x, f, t)
                } else {
                    return None;
                };
                if self.int_k(zero) != Some((32, 0)) {
                    return None;
                }
                let &Op::Bin(Bin::Sub, x, n) = self.op_of(sub)? else {
                    return None;
                };
                if x != x_test || self.int_k(n) != Some((32, 32)) {
                    return None;
                }
                let clamped = self.match_mbcnt_clamped_32(low, binary_i32_fn) == Some(x);
                if !clamped && !(low == x && self.unsigned_max(x, 32, 6) <= 32) {
                    return None;
                }
                Some(x)
            };
            if let Some(x) = candidate(low, high) {
                return Some(x);
            }
        }
        None
    }

    fn ensure_binary_i32_fn(&mut self, effects: &mut Vec<Effect>, cache: &mut MergeCache) -> u32 {
        if let Some(f) = cache.binary_i32_fn {
            return f;
        }
        let prev_len = self.funcs.len();
        let i32t = self.int(32);
        let sig = self.func_ty(i32t, vec![i32t; 3]);
        self.ptr(sig);
        let V::Func(f) = self.function("dx.op.binary.i32", sig, Some(Attr::ReadNone), false) else {
            unreachable!()
        };
        if self.funcs.len() > prev_len {
            cache.push_pure_fn(effects);
        }
        cache.binary_i32_fn = Some(f);
        f
    }

    fn ensure_tertiary_i32_fn(&mut self, effects: &mut Vec<Effect>, cache: &mut MergeCache) -> u32 {
        if let Some(f) = cache.tertiary_i32_fn {
            return f;
        }
        let prev_len = self.funcs.len();
        let i32t = self.int(32);
        let sig = self.func_ty(i32t, vec![i32t; 4]);
        self.ptr(sig);
        let V::Func(f) = self.function("dx.op.tertiary.i32", sig, Some(Attr::ReadNone), false) else {
            unreachable!()
        };
        if self.funcs.len() > prev_len {
            cache.push_pure_fn(effects);
        }
        cache.tertiary_i32_fn = Some(f);
        f
    }

    fn replace_with_umin(
        &mut self,
        i: u32,
        x: V,
        limit: u32,
        effects: &mut Vec<Effect>,
        cache: &mut MergeCache,
        changed: &mut bool,
    ) -> Option<V> {
        if self.unsigned_max(x, 32, 8) <= u64::from(limit) {
            return Some(x);
        }
        let f = self.ensure_binary_i32_fn(effects, cache);
        let code = self.i32(40);
        let k = self.i32(limit);
        self.insts[i as usize].op = Op::Call(f, vec![code, x, k]);
        *changed = true;
        None
    }

    /// Recognises bit-exact two-instruction 32-bit bitfield extracts:
    /// - `(val >>u offset) & ((1 << width) - 1)` (`width` in `1..=31`, `max(offset) <= 31`) -> `Ubfe(52)`
    /// - `(val << l) >>u r` (`1 <= l < r <= 31`) -> `Ubfe(52, 32 - r, r - l, val)`
    /// - `(val << l) >>u l` (`1 <= l <= 31`) -> `val & ((1 << (32 - l)) - 1)` (simpler 2-op mask)
    /// - `(val << l) >>a r` (`1 <= l <= r <= 31`) -> `Ibfe(51, 32 - r, r - l, val)`
    fn bitfield_extract(
        &mut self,
        i: u32,
        effects: &mut Vec<Effect>,
        cache: &mut MergeCache,
        changed: &mut bool,
    ) -> bool {
        if self.int_bits(self.insts[i as usize].ty) != Some(32) {
            return false;
        }
        let shift = |v| match self.int_k(v) {
            Some((32, n @ 0..=31)) => Some(n as u32),
            _ => None,
        };
        let extracted = match self.insts[i as usize].op {
            Op::Bin(Bin::And, a, b) => {
                let Some((x, bits)) = self
                    .int_k(b)
                    .map(|bits| (a, bits))
                    .or_else(|| self.int_k(a).map(|bits| (b, bits)))
                else {
                    return false;
                };
                let (32, bits) = bits else { return false };
                let width = bits.trailing_ones();
                if !(1..=31).contains(&width) || mask(width) != bits {
                    return false;
                }
                let Some(&Op::Bin(Bin::LShr, value, offset)) = self.op_of(x) else {
                    return false;
                };
                // DXIL Ubfe (52) masks offset by 31; only rewrite when offset <= 31 is proven.
                if self.unsigned_max(offset, 32, 6) <= 31 {
                    Some((52u32, width, offset, value))
                } else {
                    None
                }
            }
            Op::Bin(right @ (Bin::LShr | Bin::AShr), x, r) => {
                let Some(&Op::Bin(Bin::Shl, value, l)) = self.op_of(x) else {
                    return false;
                };
                let (Some(l), Some(r)) = (shift(l), shift(r)) else {
                    return false;
                };
                if l == 0 || r < l {
                    return false;
                }
                if right == Bin::LShr && r == l {
                    // `(val << l) >>u l` is a zero-offset unsigned extract = plain bitmask.
                    let m = self.i32(mask(32 - r) as u32);
                    self.insts[i as usize].op = Op::Bin(Bin::And, value, m);
                    *changed = true;
                    return true;
                }
                let opcode = if right == Bin::AShr { 51u32 } else { 52u32 };
                let offset = self.i32(r - l);
                Some((opcode, 32 - r, offset, value))
            }
            _ => None,
        };
        let Some((opcode, width, offset, value)) = extracted else {
            return false;
        };
        let f = self.ensure_tertiary_i32_fn(effects, cache);
        let code = self.i32(opcode);
        let width_v = self.i32(width);
        self.insts[i as usize].op = Op::Call(f, vec![code, width_v, offset, value]);
        *changed = true;
        true
    }

    /// [`IDIOMS`]: bit-exact integer idioms (`Ubfe`/`Ibfe`, `countbits`, `mbcnt`
    /// clamps and Wave64 lane-count pairs). Strictly integer-only; never touches
    /// floating-point or `fast_fp` semantics.
    fn fold_int_idiom(
        &mut self,
        i: u32,
        effects: &mut Vec<Effect>,
        cache: &mut MergeCache,
        changed: &mut bool,
    ) -> Option<V> {
        if self.bitfield_extract(i, effects, cache, changed) {
            return None;
        }
        if let Op::Bin(Bin::Add, a, b) = self.insts[i as usize].op
            && let Some(x) = self.lane_count_pair(a, b, cache.binary_i32_fn)
        {
            return self.replace_with_umin(i, x, 64, effects, cache, changed);
        }
        if let Some(ub_fn) = cache.unary_bits_i32_fn
            && let Op::Call(f, args) = &self.insts[i as usize].op
            && *f == ub_fn
            && let [code, bits] = args.as_slice()
            && self.int_k(*code) == Some((32, 31))
        {
            let bits = *bits;
            if let Some((32, k)) = self.int_k(bits) {
                return Some(self.i32((k as u32).count_ones()));
            }
            if let Some(x) = self.countbits_clamp(bits) {
                return self.replace_with_umin(i, x, 32, effects, cache, changed);
            }
            if let Some(n) = self.low_ones_width(bits)
                && self.unsigned_max(n, 32, 6) <= 31
            {
                return Some(n);
            }
        }
        None
    }

    /// The value instruction `i` is known to have without it, if any: a
    /// constant or an earlier value. May instead give `i` simpler operands
    /// (`changed` says so).
    fn simplify(&mut self, i: u32, changed: &mut bool) -> Option<V> {
        let ty = self.insts[i as usize].ty;
        match self.insts[i as usize].op {
            Op::Bin(op, a, b) => {
                // Floats: `x + 0.0`, `x * 1.0` and the like are not `x` for
                // every `x` (a negative zero, a signalling NaN).
                let bits = self.int_bits(ty)?;
                let (ka, kb) = (self.int_k(a).map(|k| k.1), self.int_k(b).map(|k| k.1));
                let all = mask(bits);
                if let (Some(x), Some(y)) = (ka, kb) {
                    // A shift by the width or more and a division by zero
                    // have no defined result: left as they are.
                    let amount = u32::try_from(y).ok().filter(|&y| y < bits);
                    let r = match op {
                        Bin::Add => x.wrapping_add(y),
                        Bin::Sub => x.wrapping_sub(y),
                        Bin::Mul => x.wrapping_mul(y),
                        Bin::And => x & y,
                        Bin::Or => x | y,
                        Bin::Xor => x ^ y,
                        Bin::Shl => x << amount?,
                        Bin::LShr => x >> amount?,
                        Bin::AShr => (signed(bits, x) >> amount?) as u64,
                        Bin::UDiv if y != 0 => x / y,
                        Bin::URem if y != 0 => x % y,
                        _ => return None,
                    };
                    return Some(self.k(ty, bits, r));
                }
                match (op, ka, kb) {
                    (
                        Bin::Add | Bin::Sub | Bin::Or | Bin::Xor | Bin::Shl | Bin::LShr | Bin::AShr,
                        _,
                        Some(0),
                    ) => return Some(a),
                    (Bin::Add | Bin::Or | Bin::Xor, Some(0), _) => return Some(b),
                    (Bin::Mul | Bin::UDiv, _, Some(1)) => return Some(a),
                    (Bin::Mul, Some(1), _) => return Some(b),
                    (Bin::Mul | Bin::And, _, Some(0)) => return Some(b),
                    (Bin::Mul | Bin::And, Some(0), _) => return Some(a),
                    (Bin::And, _, Some(m)) if m == all => return Some(a),
                    (Bin::And, Some(m), _) if m == all => return Some(b),
                    (Bin::Or, _, Some(m)) if m == all => return Some(b),
                    (Bin::Or, Some(m), _) if m == all => return Some(a),
                    (Bin::And | Bin::Or, _, _) if a == b => return Some(a),
                    _ => {}
                }
                match op {
                    Bin::Add => {
                        // `(x - y) + y -> x` and `y + (x - y) -> x` (mod 2^bits).
                        if let V::Inst(j) = a
                            && j != i
                            && let Op::Bin(Bin::Sub, x, y) = self.insts[j as usize].op
                            && y == b
                            && !self.is_undef(b)
                        {
                            return Some(x);
                        }
                        if let V::Inst(j) = b
                            && j != i
                            && let Op::Bin(Bin::Sub, x, y) = self.insts[j as usize].op
                            && y == a
                            && !self.is_undef(a)
                        {
                            return Some(x);
                        }
                        let (other, k_outer) = match (ka, kb) {
                            (None, Some(k)) => (a, k),
                            (Some(k), None) => (b, k),
                            _ => return None,
                        };
                        if let V::Inst(j) = other
                            && j != i
                        {
                            match self.insts[j as usize].op {
                                Op::Bin(Bin::Add, x, y) => {
                                    let inner = match (self.int_k(x), self.int_k(y)) {
                                        (None, Some((_, k_inner))) => Some((x, k_inner)),
                                        (Some((_, k_inner)), None) => Some((y, k_inner)),
                                        _ => None,
                                    };
                                    if let Some((base, k_inner)) = inner
                                        && base != V::Inst(i)
                                    {
                                        let combined = k_outer.wrapping_add(k_inner) & all;
                                        if combined == 0 {
                                            return Some(base);
                                        }
                                        let kc = self.k(ty, bits, combined);
                                        self.insts[i as usize].op = Op::Bin(Bin::Add, base, kc);
                                        *changed = true;
                                        return self.simplify(i, changed);
                                    }
                                }
                                Op::Bin(Bin::Sub, x, y) => {
                                    if let (None, Some((_, k_inner))) =
                                        (self.int_k(x), self.int_k(y))
                                        && x != V::Inst(i)
                                    {
                                        // `(x - c1) + c2 -> x + (c2 - c1)` (mod 2^bits).
                                        let combined = k_outer.wrapping_sub(k_inner) & all;
                                        if combined == 0 {
                                            return Some(x);
                                        }
                                        let kc = self.k(ty, bits, combined);
                                        self.insts[i as usize].op = Op::Bin(Bin::Add, x, kc);
                                        *changed = true;
                                        return self.simplify(i, changed);
                                    }
                                    if let (Some((_, k_inner)), None) =
                                        (self.int_k(x), self.int_k(y))
                                        && y != V::Inst(i)
                                    {
                                        // `(c1 - y) + c2 -> (c1 + c2) - y` (mod 2^bits).
                                        let combined = k_inner.wrapping_add(k_outer) & all;
                                        let kc = self.k(ty, bits, combined);
                                        self.insts[i as usize].op = Op::Bin(Bin::Sub, kc, y);
                                        *changed = true;
                                        return self.simplify(i, changed);
                                    }
                                }
                                _ => {}
                            }
                        }
                        None
                    }
                    Bin::Sub => {
                        if a == b && !self.is_undef(a) {
                            return Some(self.k(ty, bits, 0));
                        }
                        // `(x + y) - y -> x` and `(y + x) - y -> x` (mod 2^bits).
                        if let V::Inst(j) = a
                            && j != i
                            && let Op::Bin(Bin::Add, x, y) = self.insts[j as usize].op
                            && !self.is_undef(b)
                        {
                            if y == b {
                                return Some(x);
                            }
                            if x == b {
                                return Some(y);
                            }
                        }
                        if let (None, Some(k_outer)) = (ka, kb)
                            && let V::Inst(j) = a
                            && j != i
                        {
                            match self.insts[j as usize].op {
                                Op::Bin(Bin::Add, x, y) => {
                                    let inner = match (self.int_k(x), self.int_k(y)) {
                                        (None, Some((_, k_inner))) => Some((x, k_inner)),
                                        (Some((_, k_inner)), None) => Some((y, k_inner)),
                                        _ => None,
                                    };
                                    if let Some((base, k_inner)) = inner
                                        && base != V::Inst(i)
                                    {
                                        // `(base + c1) - c2 -> base + (c1 - c2)`.
                                        let combined = k_inner.wrapping_sub(k_outer) & all;
                                        if combined == 0 {
                                            return Some(base);
                                        }
                                        let kc = self.k(ty, bits, combined);
                                        self.insts[i as usize].op = Op::Bin(Bin::Add, base, kc);
                                        *changed = true;
                                        return self.simplify(i, changed);
                                    }
                                }
                                Op::Bin(Bin::Sub, x, y) => {
                                    if let (None, Some((_, k_inner))) =
                                        (self.int_k(x), self.int_k(y))
                                        && x != V::Inst(i)
                                    {
                                        // `(x - c1) - c2 -> x - (c1 + c2)`.
                                        let combined = k_inner.wrapping_add(k_outer) & all;
                                        if combined == 0 {
                                            return Some(x);
                                        }
                                        let kc = self.k(ty, bits, combined);
                                        self.insts[i as usize].op = Op::Bin(Bin::Sub, x, kc);
                                        *changed = true;
                                        return self.simplify(i, changed);
                                    }
                                    if let (Some((_, k_inner)), None) =
                                        (self.int_k(x), self.int_k(y))
                                        && y != V::Inst(i)
                                    {
                                        // `(c1 - y) - c2 -> (c1 - c2) - y`.
                                        let combined = k_inner.wrapping_sub(k_outer) & all;
                                        let kc = self.k(ty, bits, combined);
                                        self.insts[i as usize].op = Op::Bin(Bin::Sub, kc, y);
                                        *changed = true;
                                        return self.simplify(i, changed);
                                    }
                                }
                                _ => {}
                            }
                        } else if let (Some(k_outer), None) = (ka, kb)
                            && let V::Inst(j) = b
                            && j != i
                        {
                            match self.insts[j as usize].op {
                                Op::Bin(Bin::Add, x, y) => {
                                    let inner = match (self.int_k(x), self.int_k(y)) {
                                        (None, Some((_, k_inner))) => Some((x, k_inner)),
                                        (Some((_, k_inner)), None) => Some((y, k_inner)),
                                        _ => None,
                                    };
                                    if let Some((base, k_inner)) = inner
                                        && base != V::Inst(i)
                                    {
                                        // `c1 - (base + c2) -> (c1 - c2) - base`.
                                        let combined = k_outer.wrapping_sub(k_inner) & all;
                                        let kc = self.k(ty, bits, combined);
                                        self.insts[i as usize].op = Op::Bin(Bin::Sub, kc, base);
                                        *changed = true;
                                        return self.simplify(i, changed);
                                    }
                                }
                                Op::Bin(Bin::Sub, x, y) => {
                                    if let (Some((_, k_inner)), None) =
                                        (self.int_k(x), self.int_k(y))
                                        && y != V::Inst(i)
                                    {
                                        // `c1 - (c2 - y) -> y + (c1 - c2)`.
                                        let combined = k_outer.wrapping_sub(k_inner) & all;
                                        if combined == 0 {
                                            return Some(y);
                                        }
                                        let kc = self.k(ty, bits, combined);
                                        self.insts[i as usize].op = Op::Bin(Bin::Add, y, kc);
                                        *changed = true;
                                        return self.simplify(i, changed);
                                    }
                                    if let (None, Some((_, k_inner))) =
                                        (self.int_k(x), self.int_k(y))
                                        && x != V::Inst(i)
                                    {
                                        // `c1 - (x - c2) -> (c1 + c2) - x`.
                                        let combined = k_outer.wrapping_add(k_inner) & all;
                                        let kc = self.k(ty, bits, combined);
                                        self.insts[i as usize].op = Op::Bin(Bin::Sub, kc, x);
                                        *changed = true;
                                        return self.simplify(i, changed);
                                    }
                                }
                                _ => {}
                            }
                        }
                        None
                    }
                    Bin::Mul => {
                        let (other, k_outer) = match (ka, kb) {
                            (None, Some(k)) => (a, k),
                            (Some(k), None) => (b, k),
                            _ => return None,
                        };
                        if let V::Inst(j) = other
                            && j != i
                            && let Op::Bin(Bin::Mul, x, y) = self.insts[j as usize].op
                        {
                            let inner = match (self.int_k(x), self.int_k(y)) {
                                (None, Some((_, k_inner))) => Some((x, k_inner)),
                                (Some((_, k_inner)), None) => Some((y, k_inner)),
                                _ => None,
                            };
                            if let Some((base, k_inner)) = inner
                                && base != V::Inst(i)
                            {
                                let combined = k_outer.wrapping_mul(k_inner) & all;
                                if combined == 0 {
                                    return Some(self.k(ty, bits, 0));
                                }
                                if combined == 1 {
                                    return Some(base);
                                }
                                let kc = self.k(ty, bits, combined);
                                self.insts[i as usize].op = Op::Bin(Bin::Mul, base, kc);
                                *changed = true;
                                return self.simplify(i, changed);
                            }
                        }
                        // Wrapping integer `x * 2^k -> x << k` (bit-exact mod 2^bits).
                        if k_outer > 1 && k_outer.is_power_of_two() {
                            let shift = u64::from(k_outer.trailing_zeros());
                            if shift < u64::from(bits) {
                                let ks = self.k(ty, bits, shift);
                                self.insts[i as usize].op = Op::Bin(Bin::Shl, other, ks);
                                *changed = true;
                                return self.simplify(i, changed);
                            }
                        }
                        None
                    }
                    Bin::UDiv => {
                        if let Some(k) = kb
                            && k > 1
                            && k.is_power_of_two()
                        {
                            let shift = u64::from(k.trailing_zeros());
                            let ks = self.k(ty, bits, shift);
                            self.insts[i as usize].op = Op::Bin(Bin::LShr, a, ks);
                            *changed = true;
                        }
                        None
                    }
                    Bin::URem => {
                        if let Some(k) = kb {
                            if k == 1 {
                                return Some(self.k(ty, bits, 0));
                            }
                            if k > 1 && k.is_power_of_two() {
                                let km = self.k(ty, bits, k - 1);
                                self.insts[i as usize].op = Op::Bin(Bin::And, a, km);
                                *changed = true;
                            }
                        }
                        None
                    }
                    Bin::Xor => {
                        if a == b && !self.is_undef(a) {
                            return Some(self.k(ty, bits, 0));
                        }
                        let (other, k_outer) = match (ka, kb) {
                            (None, Some(k)) => (a, k),
                            (Some(k), None) => (b, k),
                            _ => return None,
                        };
                        if let V::Inst(j) = other
                            && j != i
                            && let Op::Bin(Bin::Xor, x, y) = self.insts[j as usize].op
                        {
                            let inner = match (self.int_k(x), self.int_k(y)) {
                                (None, Some((_, k_inner))) => Some((x, k_inner)),
                                (Some((_, k_inner)), None) => Some((y, k_inner)),
                                _ => None,
                            };
                            if let Some((base, k_inner)) = inner
                                && base != V::Inst(i)
                            {
                                let combined = (k_outer ^ k_inner) & all;
                                if combined == 0 {
                                    return Some(base);
                                }
                                let kc = self.k(ty, bits, combined);
                                self.insts[i as usize].op = Op::Bin(Bin::Xor, base, kc);
                                *changed = true;
                            }
                        }
                        None
                    }
                    Bin::And => {
                        let is_and_with = |m: &Self, inner: V, needle: V| -> bool {
                            matches!(
                                inner,
                                V::Inst(j) if matches!(
                                    m.insts[j as usize].op,
                                    Op::Bin(Bin::And, x, y) if x == needle || y == needle
                                )
                            )
                        };
                        if is_and_with(self, b, a) {
                            return Some(b);
                        }
                        if is_and_with(self, a, b) {
                            return Some(a);
                        }
                        let is_or_with = |m: &Self, inner: V, needle: V| -> bool {
                            !m.is_undef(needle)
                                && matches!(
                                    inner,
                                    V::Inst(j) if matches!(
                                        m.insts[j as usize].op,
                                        Op::Bin(Bin::Or, x, y)
                                            if (x == needle && !m.is_undef(y))
                                                || (y == needle && !m.is_undef(x))
                                    )
                                )
                        };
                        if is_or_with(self, b, a) {
                            return Some(a);
                        }
                        if is_or_with(self, a, b) {
                            return Some(b);
                        }
                        let is_not_of = |m: &Self, v: V, target: V| -> bool {
                            if m.is_undef(target) {
                                return false;
                            }
                            let V::Inst(j) = v else { return false };
                            let Op::Bin(Bin::Xor, x, y) = m.insts[j as usize].op else {
                                return false;
                            };
                            (x == target && m.int_k(y).is_some_and(|(_, k)| k == all))
                                || (y == target && m.int_k(x).is_some_and(|(_, k)| k == all))
                        };
                        if is_not_of(self, b, a) || is_not_of(self, a, b) {
                            return Some(self.k(ty, bits, 0));
                        }
                        let (other, m_outer) = match (ka, kb) {
                            (None, Some(k)) => (a, k),
                            (Some(k), None) => (b, k),
                            _ => return None,
                        };
                        if let V::Inst(j) = other
                            && j != i
                        {
                            match self.insts[j as usize].op {
                                Op::Bin(Bin::And, x, y) => {
                                    let inner = match (self.int_k(x), self.int_k(y)) {
                                        (None, Some((_, m_inner))) => Some((x, m_inner)),
                                        (Some((_, m_inner)), None) => Some((y, m_inner)),
                                        _ => None,
                                    };
                                    if let Some((base, m_inner)) = inner
                                        && base != V::Inst(i)
                                    {
                                        let combined = m_outer & m_inner & all;
                                        if combined == 0 {
                                            return Some(self.k(ty, bits, 0));
                                        }
                                        if combined == (m_inner & all) {
                                            return Some(other);
                                        }
                                        let kc = self.k(ty, bits, combined);
                                        self.insts[i as usize].op = Op::Bin(Bin::And, base, kc);
                                        *changed = true;
                                        return self.simplify(i, changed);
                                    }
                                }
                                Op::Bin(Bin::Shl, x, s) => {
                                    if let Some((_, sh)) = self.int_k(s)
                                        && sh < u64::from(bits)
                                    {
                                        let live = (all << sh) & all;
                                        if (m_outer & live) == 0 && !self.is_undef(x) {
                                            return Some(self.k(ty, bits, 0));
                                        }
                                        if (m_outer & live) == live {
                                            return Some(other);
                                        }
                                    }
                                }
                                Op::Bin(Bin::LShr, x, s) => {
                                    if let Some((_, sh)) = self.int_k(s)
                                        && sh < u64::from(bits)
                                    {
                                        let live = all >> sh;
                                        if (m_outer & live) == 0 && !self.is_undef(x) {
                                            return Some(self.k(ty, bits, 0));
                                        }
                                        if (m_outer & live) == live {
                                            return Some(other);
                                        }
                                    }
                                }
                                _ => {}
                            }
                        }
                        None
                    }
                    Bin::Or => {
                        let is_or_with = |m: &Self, inner: V, needle: V| -> bool {
                            matches!(
                                inner,
                                V::Inst(j) if matches!(
                                    m.insts[j as usize].op,
                                    Op::Bin(Bin::Or, x, y) if x == needle || y == needle
                                )
                            )
                        };
                        if is_or_with(self, b, a) {
                            return Some(b);
                        }
                        if is_or_with(self, a, b) {
                            return Some(a);
                        }
                        let is_and_with = |m: &Self, inner: V, needle: V| -> bool {
                            !m.is_undef(needle)
                                && matches!(
                                    inner,
                                    V::Inst(j) if matches!(
                                        m.insts[j as usize].op,
                                        Op::Bin(Bin::And, x, y)
                                            if (x == needle && !m.is_undef(y))
                                                || (y == needle && !m.is_undef(x))
                                    )
                                )
                        };
                        if is_and_with(self, b, a) {
                            return Some(a);
                        }
                        if is_and_with(self, a, b) {
                            return Some(b);
                        }
                        let is_not_of = |m: &Self, v: V, target: V| -> bool {
                            if m.is_undef(target) {
                                return false;
                            }
                            let V::Inst(j) = v else { return false };
                            let Op::Bin(Bin::Xor, x, y) = m.insts[j as usize].op else {
                                return false;
                            };
                            (x == target && m.int_k(y).is_some_and(|(_, k)| k == all))
                                || (y == target && m.int_k(x).is_some_and(|(_, k)| k == all))
                        };
                        if is_not_of(self, b, a) || is_not_of(self, a, b) {
                            return Some(self.k(ty, bits, all));
                        }
                        let (other, m_outer) = match (ka, kb) {
                            (None, Some(k)) => (a, k),
                            (Some(k), None) => (b, k),
                            _ => return None,
                        };
                        if let V::Inst(j) = other
                            && j != i
                            && let Op::Bin(Bin::Or, x, y) = self.insts[j as usize].op
                        {
                            let inner = match (self.int_k(x), self.int_k(y)) {
                                (None, Some((_, m_inner))) => Some((x, m_inner)),
                                (Some((_, m_inner)), None) => Some((y, m_inner)),
                                _ => None,
                            };
                            if let Some((base, m_inner)) = inner
                                && base != V::Inst(i)
                            {
                                let combined = (m_outer | m_inner) & all;
                                if combined == all {
                                    return Some(self.k(ty, bits, all));
                                }
                                if combined == (m_inner & all) {
                                    return Some(other);
                                }
                                let kc = self.k(ty, bits, combined);
                                self.insts[i as usize].op = Op::Bin(Bin::Or, base, kc);
                                *changed = true;
                                return self.simplify(i, changed);
                            }
                        }
                        None
                    }
                    Bin::Shl => {
                        if let Some(s2) = kb
                            && s2 > 0
                            && s2 < u64::from(bits)
                            && let V::Inst(j) = a
                            && j != i
                        {
                            match self.insts[j as usize].op {
                                Op::Bin(Bin::Shl, x, s1v) if x != V::Inst(i) => {
                                    if let Some((_, s1)) = self.int_k(s1v)
                                        && s1 < u64::from(bits)
                                    {
                                        let total = s1 + s2;
                                        if total >= u64::from(bits) {
                                            if !self.is_undef(x) {
                                                return Some(self.k(ty, bits, 0));
                                            }
                                        } else {
                                            let ks = self.k(ty, bits, total);
                                            self.insts[i as usize].op = Op::Bin(Bin::Shl, x, ks);
                                            *changed = true;
                                            return self.simplify(i, changed);
                                        }
                                    }
                                }
                                Op::Bin(Bin::LShr | Bin::AShr, x, s1v) if x != V::Inst(i) => {
                                    // `(x >>u/a s) << s -> x & (all << s)`: clears low `s` bits.
                                    if let Some((_, s1)) = self.int_k(s1v)
                                        && s1 == s2
                                    {
                                        let keep_mask = (all << s2) & all;
                                        let km = self.k(ty, bits, keep_mask);
                                        self.insts[i as usize].op = Op::Bin(Bin::And, x, km);
                                        *changed = true;
                                        return self.simplify(i, changed);
                                    }
                                }
                                _ => {}
                            }
                        }
                        None
                    }
                    Bin::LShr => {
                        if let Some(s2) = kb
                            && s2 > 0
                            && s2 < u64::from(bits)
                            && let V::Inst(j) = a
                            && j != i
                        {
                            match self.insts[j as usize].op {
                                Op::Bin(Bin::LShr, x, s1v) if x != V::Inst(i) => {
                                    if let Some((_, s1)) = self.int_k(s1v)
                                        && s1 < u64::from(bits)
                                    {
                                        let total = s1 + s2;
                                        if total >= u64::from(bits) {
                                            if !self.is_undef(x) {
                                                return Some(self.k(ty, bits, 0));
                                            }
                                        } else {
                                            let ks = self.k(ty, bits, total);
                                            self.insts[i as usize].op = Op::Bin(Bin::LShr, x, ks);
                                            *changed = true;
                                            return self.simplify(i, changed);
                                        }
                                    }
                                }
                                Op::Bin(Bin::And, x, y) => {
                                    let inner = match (self.int_k(x), self.int_k(y)) {
                                        (None, Some((_, m))) => Some((x, m)),
                                        (Some((_, m)), None) => Some((y, m)),
                                        _ => None,
                                    };
                                    if let Some((base, m)) = inner
                                        && ((m & all) >> s2) == 0
                                        && !self.is_undef(base)
                                    {
                                        return Some(self.k(ty, bits, 0));
                                    }
                                }
                                _ => {}
                            }
                        }
                        None
                    }
                    Bin::AShr => {
                        if let Some(s2) = kb
                            && s2 > 0
                            && s2 < u64::from(bits)
                            && let V::Inst(j) = a
                            && j != i
                            && let Op::Bin(Bin::AShr, x, s1v) = self.insts[j as usize].op
                            && x != V::Inst(i)
                            && let Some((_, s1)) = self.int_k(s1v)
                            && s1 < u64::from(bits)
                        {
                            let total = (s1 + s2).min(u64::from(bits - 1));
                            if total == s1 {
                                return Some(a);
                            }
                            let ks = self.k(ty, bits, total);
                            self.insts[i as usize].op = Op::Bin(Bin::AShr, x, ks);
                            *changed = true;
                            return self.simplify(i, changed);
                        }
                        None
                    }
                    _ => None,
                }
            }
            Op::Cmp(p, a, b) if p <= pred::TRUE => {
                // Two float constants compare one way (`v_mul_legacy` asks
                // whether its constant factor is zero).
                if let (V::Const(x), V::Const(y)) = (a, b)
                    && let (Const::Float(x), Const::Float(y)) =
                        (&self.consts[x as usize].1, &self.consts[y as usize].1)
                {
                    let (x, y) = (f32::from_bits(*x), f32::from_bits(*y));
                    let unordered = x.is_nan() || y.is_nan();
                    // Bits 0-2 of a predicate: equal, greater, less; bit 3:
                    // or unordered.
                    let holds = if unordered {
                        p & 8 != 0
                    } else {
                        (p & 1 != 0 && x == y) || (p & 2 != 0 && x > y) || (p & 4 != 0 && x < y)
                    };
                    return Some(self.bool(holds));
                }
                // `fcmp oeq x, 0.0` is unconditionally false when `x` is provably
                // normal, non-zero, and finite (e.g. `clamp(v, 1e-6, 1.0)`).
                if p == pred::OEQ {
                    let other = if self.float_k(b).is_some_and(|k| k == 0.0) {
                        Some(a)
                    } else if self.float_k(a).is_some_and(|k| k == 0.0) {
                        Some(b)
                    } else {
                        None
                    };
                    if other.is_some_and(|v| self.is_provably_nonzero_finite_f32(v)) {
                        return Some(self.bool(false));
                    }
                }
                None
            }
            Op::Cmp(p, a, b) => {
                if !(pred::EQ..=pred::SLE).contains(&p) {
                    return None;
                }
                let holds = |x: u64, y: u64, bits: u32| {
                    let (sx, sy) = (signed(bits, x), signed(bits, y));
                    match p {
                        pred::EQ => x == y,
                        pred::NE => x != y,
                        pred::IUGT => x > y,
                        pred::IUGE => x >= y,
                        pred::IULT => x < y,
                        pred::IULE => x <= y,
                        pred::SGT => sx > sy,
                        pred::SGE => sx >= sy,
                        pred::SLT => sx < sy,
                        _ => sx <= sy,
                    }
                };
                if let (Some((bits, x)), Some((_, y))) = (self.int_k(a), self.int_k(b)) {
                    return Some(self.bool(holds(x, y, bits)));
                }
                if a == b {
                    return Some(self.bool(holds(0, 0, 32)));
                }
                // A bit widened and tested again is the bit.
                if p == pred::NE
                    && self.int_k(b).is_some_and(|k| k.1 == 0)
                    && let V::Inst(z) = a
                    && let Op::Cast(Cast::ZExt, x) = self.insts[z as usize].op
                    && self.type_of(x) == ty
                {
                    return Some(x);
                }
                None
            }
            Op::Select(mut c, mut t, mut f) => {
                if let Some((_, c_val)) = self.int_k(c) {
                    return Some(if c_val != 0 { t } else { f });
                }
                if t == f {
                    return Some(t);
                }
                if self.int_bits(ty) == Some(1)
                    && self.int_k(t) == Some((1, 1))
                    && self.int_k(f) == Some((1, 0))
                {
                    return Some(c);
                }
                let mut inner = false;
                // Invert `select(xor(c, true), t, f)` -> `select(c, f, t)` for any type.
                while let Some(inner_c) = self.is_i1_not(c) {
                    if inner_c == c {
                        break;
                    }
                    c = inner_c;
                    std::mem::swap(&mut t, &mut f);
                    inner = true;
                }
                if let Some((_, c_val)) = self.int_k(c) {
                    return Some(if c_val != 0 { t } else { f });
                }
                // Under the same condition an inner select is one of its
                // operands (two guarded writes of one register in a row).
                while let V::Inst(x) = t
                    && let Op::Select(c2, t2, _) = self.insts[x as usize].op
                    && c2 == c
                {
                    (t, inner) = (t2, true);
                }
                while let V::Inst(x) = f
                    && let Op::Select(c2, _, f2) = self.insts[x as usize].op
                    && c2 == c
                {
                    (f, inner) = (f2, true);
                }
                if t == f {
                    return Some(t);
                }
                if self.int_bits(ty) == Some(1) {
                    if !self.is_undef(c) {
                        // Under `c == true`: `and(c, x) == x` and `or(!c, x) == x`.
                        for _ in 0..8 {
                            let V::Inst(x) = t else { break };
                            let next = match self.insts[x as usize].op {
                                Op::Select(c2, t2, _) if c2 == c => Some(t2),
                                Op::Bin(Bin::And, a, b) if a == c && !self.is_undef(b) => Some(b),
                                Op::Bin(Bin::And, a, b) if b == c && !self.is_undef(a) => Some(a),
                                Op::Bin(Bin::Or, a, b)
                                    if self.is_i1_not(a) == Some(c) && !self.is_undef(b) =>
                                {
                                    Some(b)
                                }
                                Op::Bin(Bin::Or, a, b)
                                    if self.is_i1_not(b) == Some(c) && !self.is_undef(a) =>
                                {
                                    Some(a)
                                }
                                _ => None,
                            };
                            match next {
                                Some(n) if n != t => {
                                    t = n;
                                    inner = true;
                                }
                                _ => break,
                            }
                        }
                        // Under `c == false`: `or(c, x) == x` and `and(!c, x) == x`.
                        for _ in 0..8 {
                            let V::Inst(x) = f else { break };
                            let next = match self.insts[x as usize].op {
                                Op::Select(c2, _, f2) if c2 == c => Some(f2),
                                Op::Bin(Bin::Or, a, b) if a == c && !self.is_undef(b) => Some(b),
                                Op::Bin(Bin::Or, a, b) if b == c && !self.is_undef(a) => Some(a),
                                Op::Bin(Bin::And, a, b)
                                    if self.is_i1_not(a) == Some(c) && !self.is_undef(b) =>
                                {
                                    Some(b)
                                }
                                Op::Bin(Bin::And, a, b)
                                    if self.is_i1_not(b) == Some(c) && !self.is_undef(a) =>
                                {
                                    Some(a)
                                }
                                _ => None,
                            };
                            match next {
                                Some(n) if n != f => {
                                    f = n;
                                    inner = true;
                                }
                                _ => break,
                            }
                        }
                        // Under `c == true`: `c` and `or(c, x)` evaluate to `true`.
                        let t_implied_true = t == c
                            || matches!(
                                t,
                                V::Inst(x) if matches!(
                                    self.insts[x as usize].op,
                                    Op::Bin(Bin::Or, a, b)
                                        if (a == c && !self.is_undef(b))
                                            || (b == c && !self.is_undef(a))
                                )
                            );
                        if t_implied_true {
                            t = self.bool(true);
                            inner = true;
                        }
                        // Under `c == false`: `c` and `and(c, x)` evaluate to `false`.
                        let f_implied_false = f == c
                            || matches!(
                                f,
                                V::Inst(x) if matches!(
                                    self.insts[x as usize].op,
                                    Op::Bin(Bin::And, a, b)
                                        if (a == c && !self.is_undef(b))
                                            || (b == c && !self.is_undef(a))
                                )
                            );
                        if f_implied_false {
                            f = self.bool(false);
                            inner = true;
                        }
                        if t == f {
                            return Some(t);
                        }
                    }
                    let t_true = self.int_k(t) == Some((1, 1));
                    let t_false = self.int_k(t) == Some((1, 0));
                    let f_true = self.int_k(f) == Some((1, 1));
                    let f_false = self.int_k(f) == Some((1, 0));
                    if t_true && f_false {
                        return Some(c);
                    }
                    if t_false && f_true {
                        let yes = self.bool(true);
                        self.insts[i as usize].op = Op::Bin(Bin::Xor, c, yes);
                        *changed = true;
                        return self.simplify(i, changed);
                    }
                    if !self.is_undef(c) {
                        // `select(c, !c, f)` / `select(c, and(!c, x), f)` -> `and(!c, f)`
                        // (zero-alloc: `!c` already exists).
                        let t_not_c = if self.is_i1_not(t) == Some(c) {
                            Some(t)
                        } else if let V::Inst(x) = t
                            && let Op::Bin(Bin::And, a, b) = self.insts[x as usize].op
                        {
                            if self.is_i1_not(a) == Some(c) && !self.is_undef(b) {
                                Some(a)
                            } else if self.is_i1_not(b) == Some(c) && !self.is_undef(a) {
                                Some(b)
                            } else {
                                None
                            }
                        } else {
                            None
                        };
                        if let Some(not_c) = t_not_c
                            && !self.is_undef(f)
                        {
                            self.insts[i as usize].op = Op::Bin(Bin::And, not_c, f);
                            *changed = true;
                            return self.simplify(i, changed);
                        }
                        // `select(c, t, !c)` / `select(c, t, or(!c, x))` -> `or(t, !c)`
                        // (zero-alloc: `!c` already exists).
                        let f_not_c = if self.is_i1_not(f) == Some(c) {
                            Some(f)
                        } else if let V::Inst(x) = f
                            && let Op::Bin(Bin::Or, a, b) = self.insts[x as usize].op
                        {
                            if self.is_i1_not(a) == Some(c) && !self.is_undef(b) {
                                Some(a)
                            } else if self.is_i1_not(b) == Some(c) && !self.is_undef(a) {
                                Some(b)
                            } else {
                                None
                            }
                        } else {
                            None
                        };
                        if let Some(not_c) = f_not_c
                            && !self.is_undef(t)
                        {
                            self.insts[i as usize].op = Op::Bin(Bin::Or, t, not_c);
                            *changed = true;
                            return self.simplify(i, changed);
                        }
                    }
                    if f_false && !self.is_undef(t) {
                        if t == c {
                            return Some(c);
                        }
                        self.insts[i as usize].op = Op::Bin(Bin::And, c, t);
                        *changed = true;
                        return self.simplify(i, changed);
                    }
                    if t_true && !self.is_undef(f) {
                        if f == c {
                            return Some(c);
                        }
                        self.insts[i as usize].op = Op::Bin(Bin::Or, c, f);
                        *changed = true;
                        return self.simplify(i, changed);
                    }
                }
                if self.types[ty.0 as usize] == TypeDef::Float
                    && self.float_k(t).is_some_and(|k| k.to_bits() == 0)
                    && let V::Inst(m_id) = f
                    && self.insts[m_id as usize].ty == ty
                    && let Op::Bin(Bin::Mul, ma, mb) = self.insts[m_id as usize].op
                {
                    let eq_zero_operand = |m: &Self, v: V| -> Option<V> {
                        let V::Inst(ci) = v else { return None };
                        let Op::Cmp(pred::OEQ, x, y) = m.insts[ci as usize].op else {
                            return None;
                        };
                        if m.float_k(y).is_some_and(|k| k == 0.0) {
                            Some(x)
                        } else if m.float_k(x).is_some_and(|k| k == 0.0) {
                            Some(y)
                        } else {
                            None
                        }
                    };
                    // Each rule below gives the select's own value, the sign of a zero
                    // product included: a finite or nonzero factor alone does not, as
                    // `-3 * 0` is -0 where the select gives +0.
                    if let Some(z_arg) = eq_zero_operand(self, c)
                        && (z_arg == ma || z_arg == mb)
                    {
                        // Half-finite legacy_mul: `select(fcmp oeq z_arg, 0.0, 0.0, fmul(ma, mb))`.
                        if self.is_provably_nonzero_finite_f32(z_arg) {
                            return Some(f);
                        }
                        let fin_a = self.is_provably_finite_f32(ma, 6);
                        let fin_b = self.is_provably_finite_f32(mb, 6);
                        if fin_a
                            && fin_b
                            && self.is_provably_nonneg_f32(ma, 6)
                            && self.is_provably_nonneg_f32(mb, 6)
                        {
                            return Some(f);
                        }
                    } else if let V::Inst(oi) = c
                        && let Op::Bin(Bin::Or, c1, c2) = self.insts[oi as usize].op
                        && let (Some(z1), Some(z2)) =
                            (eq_zero_operand(self, c1), eq_zero_operand(self, c2))
                        && ((z1 == ma && z2 == mb) || (z1 == mb && z2 == ma))
                    {
                        // Full legacy_mul: `select(or(fcmp oeq a, 0.0, fcmp oeq b, 0.0), 0.0, fmul(a, b))`.
                        let nz_a = self.is_provably_nonzero_finite_f32(ma);
                        let nz_b = self.is_provably_nonzero_finite_f32(mb);
                        if nz_a && nz_b {
                            return Some(f);
                        }
                        let fin_a = self.is_provably_finite_f32(ma, 6);
                        let fin_b = self.is_provably_finite_f32(mb, 6);
                        if fin_a
                            && fin_b
                            && self.is_provably_nonneg_f32(ma, 6)
                            && self.is_provably_nonneg_f32(mb, 6)
                        {
                            return Some(f);
                        }
                        let (c_ma, c_mb) = if z1 == ma { (c1, c2) } else { (c2, c1) };
                        if nz_a {
                            c = c_mb;
                            inner = true;
                        } else if nz_b {
                            c = c_ma;
                            inner = true;
                        }
                    }
                }
                if inner {
                    self.insts[i as usize].op = Op::Select(c, t, f);
                    *changed = true;
                }
                None
            }
            Op::Cast(op, x) => {
                let from = self.type_of(x);
                let through = match x {
                    V::Inst(y) => match self.insts[y as usize].op {
                        Op::Cast(op2, z) => Some((op2, z)),
                        _ => None,
                    },
                    _ => None,
                };
                match op {
                    Cast::Bitcast => {
                        if from == ty {
                            return Some(x);
                        }
                        // There and back: the bits are the same.
                        if let Some((Cast::Bitcast, z)) = through
                            && self.type_of(z) == ty
                        {
                            return Some(z);
                        }
                        let is_i32_f32_pair = (self.int_bits(from) == Some(32)
                            && self.types[ty.0 as usize] == TypeDef::Float)
                            || (self.types[from.0 as usize] == TypeDef::Float
                                && self.int_bits(ty) == Some(32));
                        if is_i32_f32_pair
                            && let V::Inst(s) = x
                            && let Op::Select(c, a, b) = self.insts[s as usize].op
                            && self.can_free_bitcast(a, from, ty)
                            && self.can_free_bitcast(b, from, ty)
                        {
                            let a2 = self.free_bitcast(a, from, ty).expect("pre-checked a");
                            let b2 = self.free_bitcast(b, from, ty).expect("pre-checked b");
                            self.insts[i as usize].op = Op::Select(c, a2, b2);
                            *changed = true;
                            return None;
                        }
                        self.const_bitcast(x, from, ty)
                    }
                    Cast::ZExt | Cast::SExt | Cast::Trunc => {
                        let to = self.int_bits(ty)?;
                        if let Some((bits, k)) = self.int_k(x) {
                            let k = if op == Cast::SExt {
                                signed(bits, k) as u64
                            } else {
                                k
                            };
                            return Some(self.k(ty, to, k));
                        }
                        // Widened and narrowed again.
                        if op == Cast::Trunc
                            && let Some((Cast::ZExt | Cast::SExt, z)) = through
                            && self.type_of(z) == ty
                        {
                            return Some(z);
                        }
                        None
                    }
                    _ => None,
                }
            }
            Op::Call(f, ref args) => {
                if self.int_bits(ty) != Some(32) {
                    return None;
                }
                if let Some((op, a, b)) = self.int_minmax_args(f, args) {
                    if a == b {
                        return Some(a);
                    }
                    let ka = self.int_k(a).map(|k| k.1 as u32);
                    let kb = self.int_k(b).map(|k| k.1 as u32);
                    if let (Some(x), Some(y)) = (ka, kb) {
                        let r = match op {
                            37 => (x as i32).max(y as i32) as u32,
                            38 => (x as i32).min(y as i32) as u32,
                            39 => x.max(y),
                            _ => x.min(y),
                        };
                        return Some(self.k(ty, 32, u64::from(r)));
                    }
                    let (identity, absorbing) = match op {
                        37 => (i32::MIN as u32, i32::MAX as u32), // IMax
                        38 => (i32::MAX as u32, i32::MIN as u32), // IMin
                        39 => (0u32, u32::MAX),                   // UMax
                        _ => (u32::MAX, 0u32),                    // UMin
                    };
                    if kb == Some(identity) {
                        return Some(a);
                    }
                    if ka == Some(identity) {
                        return Some(b);
                    }
                    if kb == Some(absorbing) {
                        return Some(b);
                    }
                    if ka == Some(absorbing) {
                        return Some(a);
                    }
                    if op == 40 {
                        if let Some(k) = kb
                            && self.known_u32_max(a, 12) <= k
                        {
                            return Some(a);
                        }
                        if let Some(k) = ka
                            && self.known_u32_max(b, 12) <= k
                        {
                            return Some(b);
                        }
                    } else if op == 39 {
                        if let Some(k) = kb
                            && self.known_u32_max(a, 12) <= k
                        {
                            return Some(b);
                        }
                        if let Some(k) = ka
                            && self.known_u32_max(b, 12) <= k
                        {
                            return Some(a);
                        }
                    }
                    // Collapse nested same-op min/max with constants:
                    // `op(op(x, c1), c2)` -> `op(x, c2)` if `c2` is tighter, else `op(x, c1)`.
                    let inner_const = |m: &Self, v: V| -> Option<(V, u32)> {
                        let V::Inst(j) = v else { return None };
                        let Op::Call(jf, jargs) = &m.insts[j as usize].op else {
                            return None;
                        };
                        let (jop, x, y) = m.int_minmax_args(*jf, jargs)?;
                        if jop != op {
                            return None;
                        }
                        if let Some((_, c)) = m.int_k(y) {
                            Some((x, c as u32))
                        } else if let Some((_, c)) = m.int_k(x) {
                            Some((y, c as u32))
                        } else {
                            None
                        }
                    };
                    let outer_tighter = |k_out: u32, k_in: u32| -> bool {
                        match op {
                            37 => (k_out as i32) > (k_in as i32),
                            38 => (k_out as i32) < (k_in as i32),
                            39 => k_out > k_in,
                            _ => k_out < k_in,
                        }
                    };
                    if let Some(k) = kb
                        && let Some((x, kc)) = inner_const(self, a)
                    {
                        if outer_tighter(k, kc) {
                            if let Op::Call(_, args) = &mut self.insts[i as usize].op {
                                args[1] = x;
                            }
                            *changed = true;
                            return None;
                        }
                        return Some(a);
                    }
                    if let Some(k) = ka
                        && let Some((x, kc)) = inner_const(self, b)
                    {
                        if outer_tighter(k, kc) {
                            if let Op::Call(_, args) = &mut self.insts[i as usize].op {
                                args[2] = x;
                            }
                            *changed = true;
                            return None;
                        }
                        return Some(b);
                    }
                    return None;
                }
                // DXIL `Ibfe` (51) / `Ubfe` (52): `dx.op.tertiary.i32(op, width, offset, value)`.
                if args.len() == 4
                    && self.funcs[f as usize].name == "dx.op.tertiary.i32"
                    && let Some((32, op @ (51 | 52))) = self.int_k(args[0])
                {
                    let (w, off, val) = (args[1], args[2], args[3]);
                    if let Some((_, wv)) = self.int_k(w) {
                        let w5 = (wv as u32) & 31;
                        if w5 == 0 {
                            return Some(self.k(ty, 32, 0));
                        }
                        if let Some((_, ov)) = self.int_k(off) {
                            let off5 = (ov as u32) & 31;
                            if let Some((_, vv)) = self.int_k(val) {
                                let v32 = vv as u32;
                                let res = if w5 + off5 < 32 {
                                    let shl = v32 << (32 - w5 - off5);
                                    if op == 51 {
                                        ((shl as i32) >> (32 - w5)) as u32
                                    } else {
                                        shl >> (32 - w5)
                                    }
                                } else if op == 51 {
                                    ((v32 as i32) >> off5) as u32
                                } else {
                                    v32 >> off5
                                };
                                return Some(self.k(ty, 32, u64::from(res)));
                            }
                            if off5 + w5 >= 32 {
                                // Since `w5 <= 31`, `off5 >= 1`, so a single shift is bit-exact.
                                let shift_op = if op == 51 { Bin::AShr } else { Bin::LShr };
                                let off_k = self.k(ty, 32, u64::from(off5));
                                self.insts[i as usize].op = Op::Bin(shift_op, val, off_k);
                                *changed = true;
                                return self.simplify(i, changed);
                            }
                            if op == 52 && off5 == 0 {
                                // `Ubfe(w5, 0, val)` (`1 <= w5 <= 31`) is a single bitmask.
                                let mask_k = self.k(ty, 32, u64::from((1u32 << w5) - 1));
                                self.insts[i as usize].op = Op::Bin(Bin::And, val, mask_k);
                                *changed = true;
                                return self.simplify(i, changed);
                            }
                        }
                    }
                    if self.int_k(val) == Some((32, 0))
                        && !self.is_undef(w)
                        && !self.is_undef(off)
                    {
                        return Some(val);
                    }
                }
                None
            }
            _ => None,
        }
    }

    /// What kind of instruction `i` is for merging.
    fn class(&self, effects: &[Effect], i: u32) -> Effect {
        match &self.insts[i as usize].op {
            Op::Bin(..)
            | Op::Cast(..)
            | Op::Cmp(..)
            | Op::Select(..)
            | Op::Extract(..)
            | Op::Gep(..) => Effect::Pure,
            Op::Load(p) => {
                // A constant table reads the same whatever is stored.
                let base = match *p {
                    V::Inst(g) => match &self.insts[g as usize].op {
                        Op::Gep(_, base, _) => *base,
                        _ => *p,
                    },
                    _ => *p,
                };
                match base {
                    V::Global(g) if self.globals[g as usize].init.is_some() => Effect::Pure,
                    _ => Effect::Reads,
                }
            }
            Op::Store(..) | Op::AtomicRmw(..) | Op::CmpXchg(..) => Effect::Writes,
            Op::Phi(_) => Effect::Lanes,
            Op::Call(f, _) => effects[*f as usize],
        }
    }

    /// Whether the program holds a store to a buffer or an atomic (texture
    /// stores change no buffer), using precomputed per-function store flags.
    fn stores_to_buffers(&self, is_store: &[bool], has_store_fn: bool) -> bool {
        if !has_store_fn {
            return false;
        }
        self.blocks.iter().flat_map(|blk| &blk.body).any(|&i| {
            matches!(self.insts[i as usize].op, Op::Call(f, _) if is_store[f as usize])
        })
    }

    fn fixed_funcs(&self) -> FixedFuncs {
        let mut buf_load = Vec::with_capacity(self.funcs.len());
        let mut annotate = None;
        let mut binding = None;
        for (idx, f) in self.funcs.iter().enumerate() {
            let name = f.name.as_str();
            let short = name.strip_prefix("dx.op.").unwrap_or(name);
            buf_load.push(short.starts_with("rawBufferLoad") || short.starts_with("bufferLoad"));
            if name == "dx.op.annotateHandle" {
                annotate = Some(idx as u32);
            } else if name == "dx.op.createHandleFromBinding" {
                binding = Some(idx as u32);
            }
        }
        FixedFuncs { buf_load, annotate, binding }
    }

    /// [`FIXED`]: whether `i` reads a buffer the program cannot change:
    /// any buffer read where the program stores to none (`every`), else a
    /// read of one of the host's own tables, which no view of the title's
    /// lies in.
    fn fixed_read(&self, i: u32, every: bool, ff: &FixedFuncs) -> bool {
        let call = |v: V, expected_fn: Option<u32>| -> Option<&[V]> {
            let target = expected_fn?;
            let V::Inst(a) = v else { return None };
            let Op::Call(f, args) = &self.insts[a as usize].op else {
                return None;
            };
            (*f == target).then_some(&args[..])
        };
        let Op::Call(f, args) = &self.insts[i as usize].op else {
            return false;
        };
        if !ff.buf_load[*f as usize] {
            return false;
        }
        if every {
            return true;
        }
        // The handle's binding: (first, last, space, class), class 0 an SRV.
        let binding = || -> Option<bool> {
            let annotated = call(*args.get(1)?, ff.annotate)?;
            let made = call(*annotated.get(1)?, ff.binding)?;
            let V::Const(bind) = *made.get(1)? else {
                return None;
            };
            let Const::Aggregate(fields) = &self.consts[bind as usize].1 else {
                return None;
            };
            let field = |n: usize| match self.consts[*fields.get(n)? as usize].1 {
                Const::Int(x) => Some(x as u64 & 0xffff_ffff),
                _ => None,
            };
            let tables = [SLOT_TABLES, SLOT_SHIFTS, SLOT_MEMORY, SLOT_STRIDES].map(u64::from);
            Some(tables.contains(&field(0)?) && field(2)? == u64::from(ROOT_CBV_SPACE) && field(3)? == 0)
        };
        binding().unwrap_or(false)
    }

    /// Extracts `((func_id, handle, index, elem_off), mask)` from a
    /// `dx.op.rawBufferLoad.*` (opcode 139) call with a valid constant mask `1..=15`.
    fn raw_buf_load_info(&self, i: u32, raw_buf_load_fn: &[bool]) -> Option<((u32, V, V, V), u8)> {
        let Op::Call(f, args) = &self.insts[i as usize].op else {
            return None;
        };
        if !raw_buf_load_fn[*f as usize] || args.len() != 6 {
            return None;
        }
        if self.int_k(args[0]) != Some((32, 139)) {
            return None;
        }
        let (_, m) = self.int_k(args[4])?;
        let m = m as u8;
        if m == 0 || m > 15 {
            return None;
        }
        Some(((*f, args[1], args[2], args[3]), m))
    }

    /// Populates `kinds` per instruction with how `dx.op.createHandleFromHeap`
    /// calls use it as their heap index (`1` = uniform, `2` = non-uniform,
    /// `0` = not a heap index).
    ///
    /// Early-outs with `kinds.clear()` when the module has no
    /// `createHandleFromHeap` or when every heap handle in the module shares a
    /// single uniformity kind (making `kinds_apart` impossible).
    ///
    /// Keeps a non-uniform handle's index (such as `size_view_handle` for
    /// `getDimensions`) separate from a uniform handle's index in [`Self::merge`]
    /// so AMD's `amdxc64` driver does not crash (`+0x861b9f`, LarpCity `#1723`).
    fn fill_heap_index_kinds(&self, order: &[usize], heap_fn: Option<u32>, kinds: &mut Vec<u8>) {
        const UNIFORM_INDEX: u8 = 1;
        const NON_UNIFORM_INDEX: u8 = 2;
        kinds.clear();
        let Some(heap_fn) = heap_fn else {
            return;
        };
        kinds.resize(self.insts.len(), 0);
        let mut seen = 0u8;
        for &b in order {
            for &id in &self.blocks[b].body {
                let Some(inst) = self.insts.get(id as usize) else {
                    continue;
                };
                let Op::Call(f, args) = &inst.op else {
                    continue;
                };
                if *f != heap_fn {
                    continue;
                }
                let (Some(&V::Inst(index)), Some(&flag)) = (args.get(1), args.get(3)) else {
                    continue;
                };
                if let Some(slot) = kinds.get_mut(index as usize) {
                    let bit = match self.int_k(flag) {
                        Some((_, 0)) => UNIFORM_INDEX,
                        _ => NON_UNIFORM_INDEX,
                    };
                    *slot |= bit;
                    seen |= bit;
                }
            }
        }
        if seen != (UNIFORM_INDEX | NON_UNIFORM_INDEX) {
            kinds.clear();
        }
    }

    /// For a `dx.op.rawBufferLoad.*` (opcode 139) whose handle is an
    /// `annotateHandle` with `ResourceProperties` kind `11` (RawBuffer SRV, no
    /// UAV/coherent/ROV flags), returns `(func_id, args)`.
    fn raw_srv_load(&self, i: u32, raw_srv_load_fn: &[bool], annotate_fn: u32) -> Option<(u32, &[V])> {
        let Op::Call(f, args) = &self.insts[i as usize].op else {
            return None;
        };
        if !raw_srv_load_fn[*f as usize]
            || args.len() != 6
            || self.int_k(args[0]) != Some((32, 139))
        {
            return None;
        }
        let V::Inst(handle) = args[1] else {
            return None;
        };
        let Op::Call(annotate, a) = &self.insts[handle as usize].op else {
            return None;
        };
        if *annotate != annotate_fn {
            return None;
        }
        let V::Const(props) = *a.get(2)? else {
            return None;
        };
        let Const::Aggregate(words) = &self.consts[props as usize].1 else {
            return None;
        };
        // RawBuffer SRV (11), with no UAV (0x1000) / coherent / ROV bits set.
        (self.int_k(V::Const(*words.first()?)) == Some((32, 11))).then_some((*f, args.as_slice()))
    }

    /// Conservative write-free memory regions per block entry into `entry`
    /// (reusing `exit` with `usize::MAX` as the unvisited sentinel): a block
    /// inherits its predecessors' exit region only when every predecessor has
    /// already been visited in RPO and agrees on the exact same region. Any
    /// write, atomic, or barrier (`Effect::Writes`) starts a fresh region
    /// (`n + inst`), and any loop header (unvisited back-edge) or join after a
    /// writing branch starts a fresh region (`b`).
    fn fill_memory_regions(
        &self,
        tree: &Tree,
        effects: &[Effect],
        entry: &mut Vec<usize>,
        exit: &mut Vec<usize>,
    ) {
        let n = self.blocks.len();
        entry.clear();
        entry.extend(0..n);
        exit.clear();
        exit.resize(n, usize::MAX);
        for &b in &tree.order {
            if let Some((&first_p, rest)) = tree.preds[b].split_first() {
                let region = exit[first_p];
                if region != usize::MAX && rest.iter().all(|&p| exit[p] == region) {
                    entry[b] = region;
                }
            }
            exit[b] = self.blocks[b]
                .body
                .iter()
                .rev()
                .find(|&&i| self.class(effects, i) == Effect::Writes)
                .map_or(entry[b], |&i| n + i as usize);
        }
    }

    /// [`FOLD`], [`REUSE`], [`FACTS`], [`LOADS`], [`FIXED`] and [`DOM_LOADS`]:
    /// one walk over the dominator tree. Returns whether anything changed.
    fn merge(&mut self, passes: u32, effects: &mut Vec<Effect>, cache: &mut MergeCache) -> bool {
        if self.blocks.is_empty() {
            return false;
        }
        let tree = self.dominator_tree();
        self.fill_heap_index_kinds(&tree.order, cache.create_handle_from_heap_fn, &mut cache.index_kinds);
        let kinds_apart = |kinds: &[u8], i: u32, first: V| {
            if kinds.is_empty() {
                return false;
            }
            let V::Inst(f) = first else {
                return false;
            };
            let (a, b) = (kinds[i as usize], kinds[f as usize]);
            a != 0 && b != 0 && a != b
        };
        let fixed_every =
            passes & FIXED != 0 && !self.stores_to_buffers(&cache.is_buf_store_fn, cache.has_buf_store_fn);
        let fixed_on = passes & FIXED != 0;
        // When `FIXED` already covers every buffer load (`fixed_every`), no
        // `rawBufferLoad` reaches the non-unchanging `DOM_LOADS` branch; and in
        // a single-block module with `LOADS` enabled, intra-block `read` already
        // covers every same-region load.
        let do_dom_loads = passes & DOM_LOADS != 0
            && cache.has_raw_srv_load
            && !fixed_every
            && (tree.order.len() > 1 || passes & LOADS == 0);
        if do_dom_loads {
            self.fill_memory_regions(&tree, effects, &mut cache.region_entry, &mut cache.region_exit);
        }
        let annotate_fn = cache.annotate_fn.unwrap_or(u32::MAX);
        let has_raw_load = cache.has_raw_load;
        // A narrower `rawBufferLoad` may reuse an earlier wider-mask load only
        // when it has no `extractvalue(..., 4)` (residency/OOB status) or
        // non-extract use, because OOB status can differ across widths.
        cache.raw_load_unsafe_narrow.clear();
        if has_raw_load && passes & (FIXED | LOADS) != 0 {
            cache.raw_load_unsafe_narrow.resize(self.insts.len(), false);
            for blk in &self.blocks {
                for &u in blk.phis.iter().chain(&blk.body) {
                    match &self.insts[u as usize].op {
                        Op::Extract(V::Inst(src), lane) => {
                            if *lane >= 4 {
                                cache.raw_load_unsafe_narrow[*src as usize] = true;
                            }
                        }
                        op => {
                            for_each_operand(op, |v| {
                                if let V::Inst(src) = v {
                                    cache.raw_load_unsafe_narrow[src as usize] = true;
                                }
                            });
                        }
                    }
                }
                if let Some(Term::CondBr(V::Inst(src), ..)) = blk.term {
                    cache.raw_load_unsafe_narrow[src as usize] = true;
                }
            }
        }
        cache.repl.clear();
        cache.repl.resize(self.insts.len(), None);
        let mut changed = false;
        // Joins of one value: until none is left (one gone can leave
        // another with one value).
        if passes & FOLD != 0 {
            let mut again = true;
            while again {
                again = false;
                for &b in &tree.order {
                    for &p in &self.blocks[b].phis {
                        if cache.repl[p as usize].is_some() {
                            continue;
                        }
                        let Op::Phi(incoming) = &self.insts[p as usize].op else {
                            continue;
                        };
                        let mut one = None;
                        let mut same = true;
                        for &(v, _) in incoming {
                            let v = resolve(&cache.repl, v);
                            if v == V::Inst(p) {
                                continue;
                            }
                            match one {
                                None => one = Some(v),
                                Some(o) if o == v => {}
                                Some(_) => same = false,
                            }
                        }
                        if let (true, Some(v)) = (same, one) {
                            cache.repl[p as usize] = Some(v);
                            again = true;
                            changed = true;
                        }
                    }
                }
            }
        }
        // The values every path to the block being walked has computed
        // (those of the blocks above it in the tree, and its own so far).
        let mut known = InstSet::default();
        let mut known_undo: Vec<(u64, u32)> = Vec::new();
        cache.known_dom_loads.clear();
        cache.dom_loads_undo.clear();
        cache.known_raw.clear();
        cache.known_raw_undo.clear();
        // The reads of the block being walked since its last store.
        let mut read = InstSet::default();
        cache.read_raw.clear();
        let mut facts = Facts::new(self.insts.len());
        cache.joins.clear();
        let (yes, no) = (self.bool(true), self.bool(false));
        enum Step {
            Enter(usize),
            Leave(usize, usize, usize, usize, usize),
        }
        let mut steps = vec![Step::Enter(0)];
        while let Some(step) = steps.pop() {
            let b = match step {
                Step::Enter(b) => b,
                Step::Leave(known_mark, dom_mark, raw_mark, bits_mark, cmp_mark) => {
                    for (hash, idx) in known_undo.drain(known_mark..) {
                        known.remove(hash, idx);
                    }
                    for key in cache.dom_loads_undo.drain(dom_mark..) {
                        cache.known_dom_loads.remove(&key);
                    }
                    for (key, prev) in cache.known_raw_undo.drain(raw_mark..).rev() {
                        match prev {
                            Some(val) => {
                                cache.known_raw.insert(key, val);
                            }
                            None => {
                                cache.known_raw.remove(&key);
                            }
                        }
                    }
                    for idx in facts.bits_undo.drain(bits_mark..) {
                        facts.bits[idx as usize] = 0;
                    }
                    for k in facts.compares_undo.drain(cmp_mark..) {
                        facts.compares.remove(&k);
                    }
                    continue;
                }
            };
            let known_mark = known_undo.len();
            let dom_mark = cache.dom_loads_undo.len();
            let raw_mark = cache.known_raw_undo.len();
            let bits_mark = facts.bits_undo.len();
            let cmp_mark = facts.compares_undo.len();
            // Reached from one block alone, by one side of its branch: the
            // condition is that side's, here and in every block below.
            if passes & FACTS != 0
                && let [p] = tree.preds[b][..]
                && let Some(Term::CondBr(c, t, f)) = self.blocks[p].term
                && t != f
            {
                self.learn(resolve(&cache.repl, c), b == t, &mut facts, 32);
            }
            let has_bits = !facts.bits_undo.is_empty();
            let known_bit = |facts_bits: &[u8], v: V| match v {
                V::Inst(idx) => match facts_bits[idx as usize] {
                    2 => yes,
                    1 => no,
                    _ => v,
                },
                _ => v,
            };
            let mut region = if do_dom_loads { cache.region_entry[b] } else { 0 };
            let track_dom_here = do_dom_loads && (!tree.children[b].is_empty() || passes & LOADS == 0);
            read.clear();
            cache.read_raw.clear();
            // Two joins of the same values from the same blocks are one.
            if passes & REUSE != 0 && self.blocks[b].phis.len() > 1 {
                cache.joins.clear();
                for &p in &self.blocks[b].phis {
                    if cache.repl[p as usize].is_some() {
                        continue;
                    }
                    let ty = self.insts[p as usize].ty;
                    let Op::Phi(incoming) = &self.insts[p as usize].op else {
                        continue;
                    };
                    let mut key: Vec<(usize, V)> = Vec::with_capacity(incoming.len() + 1);
                    for &(v, from) in incoming {
                        key.push((from, resolve(&cache.repl, v)));
                    }
                    key.sort_unstable();
                    // The type too: an undefined value of one type is not
                    // that of another.
                    key.push((ty.0 as usize, V::Global(u32::MAX)));
                    match cache.joins.get(&key) {
                        Some(&first) if !kinds_apart(&cache.index_kinds, p, first) => {
                            if let V::Inst(f) = first && !cache.index_kinds.is_empty() {
                                cache.index_kinds[f as usize] |= cache.index_kinds[p as usize];
                            }
                            cache.repl[p as usize] = Some(first);
                            changed = true;
                        }
                        Some(_) => {}
                        None => {
                            cache.joins.insert(key, V::Inst(p));
                        }
                    }
                }
            }
            let body = std::mem::take(&mut self.blocks[b].body);
            let mut kept = Vec::with_capacity(body.len());
            for i in body {
                map_operands(&mut self.insts[i as usize].op, |v| {
                    let v = resolve(&cache.repl, v);
                    if !has_bits {
                        return v;
                    }
                    let bit = known_bit(&facts.bits, v);
                    changed |= bit != v;
                    bit
                });
                if !facts.compares.is_empty()
                    && let Op::Cmp(p, x, y) = self.insts[i as usize].op
                    && let Some(&holds) = facts.compares.get(&(p, x, y))
                {
                    cache.repl[i as usize] = Some(if holds { yes } else { no });
                    changed = true;
                    continue;
                }
                if passes & FOLD != 0
                    && let Some(v) = self.simplify(i, &mut changed)
                {
                    cache.repl[i as usize] = Some(v);
                    changed = true;
                    continue;
                }
                if passes & INT_RANGE != 0
                    && let Some(v) = self.simplify_integer(i, cache.binary_i32_fn, &mut changed)
                {
                    cache.repl[i as usize] = Some(v);
                    changed = true;
                    continue;
                }
                if passes & IDIOMS != 0
                    && let Some(v) = self.fold_int_idiom(i, effects, cache, &mut changed)
                {
                    cache.repl[i as usize] = Some(v);
                    changed = true;
                    continue;
                }
                let class = self.class(effects, i);
                let unchanging = match class {
                    Effect::Pure => passes & REUSE != 0,
                    Effect::Reads => fixed_on && self.fixed_read(i, fixed_every, &cache.fixed_funcs),
                    _ => false,
                };
                let raw_info = if has_raw_load && passes & (FIXED | LOADS) != 0 && class == Effect::Reads {
                    self.raw_buf_load_info(i, &cache.raw_buf_load_fn)
                } else {
                    None
                };
                if unchanging {
                    if let Some((rkey, cur_mask)) = raw_info
                        && let Some(&(prev_mask, prev_id)) = cache.known_raw.get(&rkey)
                        && (prev_mask & cur_mask) == cur_mask
                        && (prev_mask == cur_mask || !cache.raw_load_unsafe_narrow[i as usize])
                    {
                        cache.repl[i as usize] = Some(V::Inst(prev_id));
                        changed = true;
                        continue;
                    }
                    match known.get_or_insert(&self.insts, &self.types, i) {
                        Lookup::Hit(first) if !kinds_apart(&cache.index_kinds, i, first) => {
                            if let V::Inst(f) = first && !cache.index_kinds.is_empty() {
                                cache.index_kinds[f as usize] |= cache.index_kinds[i as usize];
                            }
                            cache.repl[i as usize] = Some(first);
                            changed = true;
                            continue;
                        }
                        Lookup::Hit(_) => {}
                        Lookup::Inserted(hash) => known_undo.push((hash, i)),
                        Lookup::Unkeyable => {}
                    }
                    if let Some((rkey, cur_mask)) = raw_info {
                        let prev = cache.known_raw.get(&rkey).copied();
                        if prev.is_none_or(|(pm, _)| cur_mask.count_ones() > pm.count_ones()) {
                            cache.known_raw.insert(rkey, (cur_mask, i));
                            cache.known_raw_undo.push((rkey, prev));
                        }
                    }
                } else {
                    let dom_key = if do_dom_loads
                        && class == Effect::Reads
                        && (!cache.known_dom_loads.is_empty() || track_dom_here)
                    {
                        self.raw_srv_load(i, &cache.raw_srv_load_fn, annotate_fn)
                            .map(|(f, args)| (region, f, [args[1], args[2], args[3], args[4], args[5]]))
                    } else {
                        None
                    };
                    if let Some(key) = dom_key
                        && let Some(&first) = cache.known_dom_loads.get(&key)
                        && !kinds_apart(&cache.index_kinds, i, first)
                    {
                        if let V::Inst(f) = first && !cache.index_kinds.is_empty() {
                            cache.index_kinds[f as usize] |= cache.index_kinds[i as usize];
                        }
                        cache.repl[i as usize] = Some(first);
                        changed = true;
                        continue;
                    }
                    if passes & LOADS != 0 && matches!(class, Effect::Reads | Effect::Lanes) {
                        // Reads of memory, and wave operations (the same lanes run
                        // the whole block): the block's own earlier one.
                        if let Some((rkey, cur_mask)) = raw_info
                            && let Some(&(prev_mask, prev_id)) = cache.read_raw.get(&rkey)
                            && (prev_mask & cur_mask) == cur_mask
                            && (prev_mask == cur_mask || !cache.raw_load_unsafe_narrow[i as usize])
                        {
                            cache.repl[i as usize] = Some(V::Inst(prev_id));
                            changed = true;
                            continue;
                        }
                        if let Lookup::Hit(first) = read.get_or_insert(&self.insts, &self.types, i)
                            && !kinds_apart(&cache.index_kinds, i, first)
                        {
                            if let V::Inst(f) = first && !cache.index_kinds.is_empty() {
                                cache.index_kinds[f as usize] |= cache.index_kinds[i as usize];
                            }
                            cache.repl[i as usize] = Some(first);
                            changed = true;
                            continue;
                        }
                        if let Some((rkey, cur_mask)) = raw_info {
                            let prev = cache.read_raw.get(&rkey).copied();
                            if prev.is_none_or(|(pm, _)| cur_mask.count_ones() > pm.count_ones()) {
                                cache.read_raw.insert(rkey, (cur_mask, i));
                            }
                        }
                    }
                    // Insert only when vacant so a child block kept apart by
                    // `kinds_apart` never overwrites a dominator's entry (which
                    // `dom_loads_undo` would then delete on leave for siblings).
                    if track_dom_here
                        && let Some(key) = dom_key
                        && let std::collections::hash_map::Entry::Vacant(slot) =
                            cache.known_dom_loads.entry(key)
                    {
                        slot.insert(V::Inst(i));
                        cache.dom_loads_undo.push(key);
                    }
                }
                if class == Effect::Writes {
                    region = self.blocks.len() + i as usize;
                    read.clear();
                    cache.read_raw.clear();
                }
                kept.push(i);
            }
            self.blocks[b].body = kept;
            if let Some(Term::CondBr(c, mut t, mut f)) = self.blocks[b].term {
                let mut c = resolve(&cache.repl, c);
                if has_bits {
                    c = known_bit(&facts.bits, c);
                }
                if passes & FOLD != 0 {
                    while let Some(inner_c) = self.is_i1_not(c) {
                        let next_c = resolve(&cache.repl, inner_c);
                        let next_c = if has_bits {
                            known_bit(&facts.bits, next_c)
                        } else {
                            next_c
                        };
                        if next_c == c {
                            break;
                        }
                        c = next_c;
                        std::mem::swap(&mut t, &mut f);
                        changed = true;
                    }
                }
                self.blocks[b].term = Some(Term::CondBr(c, t, f));
            }
            steps.push(Step::Leave(known_mark, dom_mark, raw_mark, bits_mark, cmp_mark));
            for &c in tree.children[b].iter().rev() {
                steps.push(Step::Enter(c));
            }
        }
        if !changed {
            return false;
        }
        // Everything that read a replaced value reads its replacement
        // (joins read values from blocks walked after them).
        for blk in &mut self.blocks {
            blk.phis.retain(|&p| cache.repl[p as usize].is_none());
            if let Some(Term::CondBr(c, t, f)) = blk.term {
                blk.term = Some(Term::CondBr(resolve(&cache.repl, c), t, f));
            }
        }
        let (blocks, insts) = (&self.blocks, &mut self.insts);
        for blk in blocks {
            for &i in blk.phis.iter().chain(&blk.body) {
                map_operands(&mut insts[i as usize].op, |v| resolve(&cache.repl, v));
            }
        }
        true
    }

    /// Classifies handles provably safe from straddling for same-BB scalar
    /// `rawBufferLoad.i32(mask=1)` coalescing.
    fn coalesce_handle_kind(
        &self,
        h: V,
        ff: &FixedFuncs,
        heap_fn: Option<u32>,
    ) -> Option<CoalesceHandle> {
        let call = |v: V, expected_fn: Option<u32>| -> Option<&[V]> {
            let target = expected_fn?;
            let V::Inst(a) = v else { return None };
            let Op::Call(f, args) = &self.insts[a as usize].op else {
                return None;
            };
            (*f == target).then_some(&args[..])
        };
        let annotated = call(h, ff.annotate)?;
        let raw_h = *annotated.get(1)?;
        if let Some(made) = call(raw_h, ff.binding) {
            let V::Const(bind) = *made.get(1)? else {
                return None;
            };
            let Const::Aggregate(fields) = &self.consts[bind as usize].1 else {
                return None;
            };
            let field = |n: usize| match self.consts[*fields.get(n)? as usize].1 {
                Const::Int(x) => Some(x as u64 & 0xffff_ffff),
                _ => None,
            };
            if field(2)? != u64::from(ROOT_CBV_SPACE) || field(3)? != 0 {
                return None;
            }
            let slot = field(0)?;
            if slot == u64::from(SLOT_TABLES)
                || slot == u64::from(SLOT_SHIFTS)
                || slot == u64::from(SLOT_STRIDES)
            {
                return Some(CoalesceHandle::HostTable);
            }
            if slot == u64::from(SLOT_MEMORY) {
                return Some(CoalesceHandle::AlignedGranule16);
            }
            return None;
        }
        if let Some(made) = call(raw_h, heap_fn) {
            // Must be view heap (`sampler == false`) and raw SRV (`props0 == 11`, not UAV).
            if self.int_k(*made.get(2)?) != Some((1, 0)) {
                return None;
            }
            let V::Const(props) = *annotated.get(2)? else {
                return None;
            };
            let Const::Aggregate(fields) = &self.consts[props as usize].1 else {
                return None;
            };
            let props0 = match self.consts[*fields.first()? as usize].1 {
                Const::Int(x) => x as u64 & 0xffff_ffff,
                _ => return None,
            };
            if props0 != 11 {
                return None;
            }
            let heap_slot = u64::from(heap_view_slot());
            let mut idx = *made.get(1)?;
            // Unwrap optional `UMin(idx, VIEW_LIMIT)` clamp emitted by `Shader::heap_handle`.
            if let V::Inst(u) = idx
                && let Op::Call(uf, uargs) = &self.insts[u as usize].op
                && let Some((a, b)) = self.umin_args(*uf, uargs)
            {
                if self.int_k(b).is_some_and(|(_, lim)| lim >= heap_slot) {
                    idx = a;
                } else if self.int_k(a).is_some_and(|(_, lim)| lim >= heap_slot) {
                    idx = b;
                }
            }
            if self.int_k(idx) == Some((32, heap_slot)) {
                return Some(CoalesceHandle::AlignedGranule16);
            }
        }
        None
    }

    /// Decomposes a post-clamp byte offset into `(base, delta)` by unwrapping
    /// only `Bin::Add` with a constant and `Bin::Or` with a constant strictly
    /// below the base's provable alignment (NEVER looking through `UMin` or
    /// `Select`/`shifted` clamps).
    fn decompose_raw_offset(&self, mut v: V) -> (Option<V>, u32) {
        let mut delta = 0u32;
        for _ in 0..8 {
            if let Some((32, k)) = self.int_k(v) {
                return (None, delta.wrapping_add(k as u32));
            }
            let V::Inst(idx) = v else {
                return (Some(v), delta);
            };
            match self.insts[idx as usize].op {
                Op::Bin(Bin::Add, a, b) => {
                    if let Some((32, k)) = self.int_k(b) {
                        delta = delta.wrapping_add(k as u32);
                        v = a;
                    } else if let Some((32, k)) = self.int_k(a) {
                        delta = delta.wrapping_add(k as u32);
                        v = b;
                    } else {
                        return (Some(v), delta);
                    }
                }
                Op::Bin(Bin::Or, a, b) => {
                    if let Some((32, k)) = self.int_k(b) {
                        let k32 = k as u32;
                        if k32 < self.known_align(a, 12) {
                            delta = delta.wrapping_add(k32);
                            v = a;
                            continue;
                        }
                    } else if let Some((32, k)) = self.int_k(a) {
                        let k32 = k as u32;
                        if k32 < self.known_align(b, 12) {
                            delta = delta.wrapping_add(k32);
                            v = b;
                            continue;
                        }
                    }
                    return (Some(v), delta);
                }
                _ => return (Some(v), delta),
            }
        }
        (Some(v), delta)
    }

    /// Guarded same-BB post-clamp coalescing of adjacent scalar
    /// `rawBufferLoad.i32(mask=1)` calls on provably non-straddling handles
    /// into 2/3/4-dword vector loads (`mask = 3/7/15`) with true alignment.
    fn coalesce_raw_loads(&mut self, effects: &[Effect]) -> bool {
        let Some(raw_load_i32_fn) = self
            .funcs
            .iter()
            .position(|f| f.name == "dx.op.rawBufferLoad.i32")
            .map(|i| i as u32)
        else {
            return false;
        };
        let ff = self.fixed_funcs();
        let heap_fn = self
            .funcs
            .iter()
            .position(|f| f.name == "dx.op.createHandleFromHeap")
            .map(|i| i as u32);
        let n_insts = self.insts.len();
        let mut unsafe_coalesce = vec![false; n_insts];
        let mut has_extract0 = vec![false; n_insts];
        for blk in &self.blocks {
            for &u in blk.phis.iter().chain(&blk.body) {
                match &self.insts[u as usize].op {
                    Op::Extract(V::Inst(src), 0) => has_extract0[*src as usize] = true,
                    Op::Extract(V::Inst(src), _) => unsafe_coalesce[*src as usize] = true,
                    op => for_each_operand(op, |v| {
                        if let V::Inst(src) = v {
                            unsafe_coalesce[src as usize] = true;
                        }
                    }),
                }
            }
            if let Some(Term::CondBr(V::Inst(src), ..)) = blk.term {
                unsafe_coalesce[src as usize] = true;
            }
        }

        const COALESCE_MAX_DIST: usize = 24;

        #[derive(Clone, Copy)]
        struct Cand {
            id: u32,
            pos: usize,
            handle: V,
            elem_off: V,
            off: V,
            base: Option<V>,
            delta: u32,
            orig_align: u32,
            kind: CoalesceHandle,
        }

        let reached = self.reached();
        let mut widened: Vec<(u32, u8, u32)> = Vec::new();
        let mut rewrites: Vec<Option<(u32, u32)>> = vec![None; n_insts];
        let mut seg: Vec<Cand> = Vec::new();

        let flush_seg = |m: &Self,
                         seg: &mut Vec<Cand>,
                         widened: &mut Vec<(u32, u8, u32)>,
                         rewrites: &mut [Option<(u32, u32)>]| {
            if seg.len() < 2 {
                seg.clear();
                return;
            }
            let mut consumed = vec![false; seg.len()];
            for i in 0..seg.len() {
                if consumed[i] {
                    continue;
                }
                let c0 = seg[i];
                if m.known_u32_max(c0.off, 12) > 0x7fff_ffc0 {
                    continue;
                }
                if c0.kind == CoalesceHandle::AlignedGranule16
                    && c0.base.is_some_and(|b| m.known_align(b, 12) < 16)
                {
                    continue;
                }
                let mut lanes: [Vec<usize>; 3] = [Vec::new(), Vec::new(), Vec::new()];
                let mut n = 1usize;
                for k in 1..4usize {
                    if c0.kind == CoalesceHandle::AlignedGranule16
                        && (c0.delta % 16) + 4 * (k as u32 + 1) > 16
                    {
                        break;
                    }
                    let want_delta = c0.delta.wrapping_add(4 * (k as u32));
                    let mut found = false;
                    for j in (i + 1)..seg.len() {
                        if seg[j].pos - c0.pos > COALESCE_MAX_DIST {
                            break;
                        }
                        if !consumed[j]
                            && seg[j].handle == c0.handle
                            && seg[j].elem_off == c0.elem_off
                            && seg[j].base == c0.base
                            && seg[j].delta == want_delta
                        {
                            lanes[k - 1].push(j);
                            found = true;
                        }
                    }
                    if !found {
                        break;
                    }
                    n = k + 1;
                }
                if n >= 2 {
                    consumed[i] = true;
                    for k in 1..n {
                        for &j in &lanes[k - 1] {
                            consumed[j] = true;
                            rewrites[seg[j].id as usize] = Some((c0.id, k as u32));
                        }
                    }
                    let new_mask = (1u8 << n) - 1;
                    let prov_align = m.known_align(c0.off, 12).max(c0.orig_align);
                    let new_align = if prov_align >= 16 {
                        16
                    } else if prov_align >= 8 {
                        8
                    } else {
                        4
                    };
                    widened.push((c0.id, new_mask, new_align));
                }
            }
            seg.clear();
        };

        for (b, blk) in self.blocks.iter().enumerate() {
            if !reached[b] {
                continue;
            }
            seg.clear();
            for (pos, &id) in blk.body.iter().enumerate() {
                if self.class(effects, id) == Effect::Writes {
                    flush_seg(self, &mut seg, &mut widened, &mut rewrites);
                    continue;
                }
                if unsafe_coalesce[id as usize] || !has_extract0[id as usize] {
                    continue;
                }
                let Op::Call(f, args) = &self.insts[id as usize].op else {
                    continue;
                };
                if *f != raw_load_i32_fn
                    || args.len() != 6
                    || self.int_k(args[0]) != Some((32, 139))
                    || !self.is_undef(args[3])
                    || self.int_k(args[4]) != Some((8, 1))
                {
                    continue;
                }
                let Some(kind) = self.coalesce_handle_kind(args[1], &ff, heap_fn) else {
                    continue;
                };
                let orig_align = self.int_k(args[5]).map_or(4, |(_, a)| a as u32);
                let (base, delta) = self.decompose_raw_offset(args[2]);
                seg.push(Cand {
                    id,
                    pos,
                    handle: args[1],
                    elem_off: args[3],
                    off: args[2],
                    base,
                    delta,
                    orig_align,
                    kind,
                });
            }
            flush_seg(self, &mut seg, &mut widened, &mut rewrites);
        }

        if widened.is_empty() {
            return false;
        }
        for (id, new_mask, new_align) in widened {
            let m_val = self.i8(new_mask);
            let a_val = self.i32(new_align);
            if let Op::Call(_, args) = &mut self.insts[id as usize].op {
                args[4] = m_val;
                args[5] = a_val;
            }
        }
        for blk in &mut self.blocks {
            blk.body.retain(|&id| rewrites[id as usize].is_none());
        }
        let (blocks, insts) = (&self.blocks, &mut self.insts);
        for blk in blocks {
            for &u in &blk.body {
                if let Op::Extract(V::Inst(src), 0) = insts[u as usize].op
                    && let Some((target, lane)) = rewrites[src as usize]
                {
                    insts[u as usize].op = Op::Extract(V::Inst(target), lane);
                }
            }
        }
        true
    }

    /// Rewrites single-use `select i1 (c, a, and(a, b))` into `and(a, or(c, b))`
    /// and `select i1 (c, or(a, b), a)` into `or(a, and(c, b))` in place (2 -> 2
    /// ops, zero new allocations) when the inner `and`/`or` is in the same block
    /// and `c` dominates it, unlocking `FACTS` `learn(And/Or)` and CSE.
    fn factor_select_i1(&mut self) -> bool {
        let n_insts = self.insts.len();
        if self.blocks.is_empty() || n_insts == 0 {
            return false;
        }
        let reached = self.reached();
        let mut use_count = vec![0u32; n_insts];
        for blk in &self.blocks {
            for &id in blk.phis.iter().chain(&blk.body) {
                for_each_operand(&self.insts[id as usize].op, |v| {
                    if let V::Inst(src) = v {
                        use_count[src as usize] = use_count[src as usize].saturating_add(1);
                    }
                });
            }
            if let Some(Term::CondBr(V::Inst(c), ..)) = blk.term {
                use_count[c as usize] = use_count[c as usize].saturating_add(1);
            }
        }
        let mut def_block = vec![usize::MAX; n_insts];
        let mut def_pos = vec![0usize; n_insts];
        for (b, blk) in self.blocks.iter().enumerate() {
            if !reached[b] {
                continue;
            }
            for &p in &blk.phis {
                def_block[p as usize] = b;
                def_pos[p as usize] = 0;
            }
            for (k, &id) in blk.body.iter().enumerate() {
                def_block[id as usize] = b;
                def_pos[id as usize] = k + 1;
            }
        }

        let mut mutated = vec![false; n_insts];
        let mut changed = false;

        for b in 0..self.blocks.len() {
            if !reached[b] {
                continue;
            }
            let body_len = self.blocks[b].body.len();
            for idx in 0..body_len {
                let id = self.blocks[b].body[idx];
                let ty = self.insts[id as usize].ty;
                if mutated[id as usize] || self.int_bits(ty) != Some(1) {
                    continue;
                }
                let Op::Select(c, t, f) = self.insts[id as usize].op else {
                    continue;
                };
                if self.is_undef(c)
                    || self.int_k(c).is_some()
                    || self.is_undef(t)
                    || self.is_undef(f)
                {
                    continue;
                }
                let c_doms_u = |u: u32| -> bool {
                    match c {
                        V::Inst(cid) => {
                            let cb = def_block[cid as usize];
                            if cb == usize::MAX {
                                false
                            } else if cb == b {
                                def_pos[cid as usize] < def_pos[u as usize]
                            } else {
                                true
                            }
                        }
                        _ => true,
                    }
                };

                // Pattern 1: `select(c, a, u)` where single-use `u = and(a, b)` ->
                // `u = or(c, b)`, `id = and(a, u)`.
                if let V::Inst(u) = f
                    && u != id
                    && use_count[u as usize] == 1
                    && !mutated[u as usize]
                    && def_block[u as usize] == b
                    && self.insts[u as usize].ty == ty
                    && c_doms_u(u)
                    && let Op::Bin(Bin::And, x, y) = self.insts[u as usize].op
                {
                    let other = if x == t {
                        Some(y)
                    } else if y == t {
                        Some(x)
                    } else {
                        None
                    };
                    if let Some(other) = other
                        && !self.is_undef(other)
                    {
                        self.insts[u as usize].op = Op::Bin(Bin::Or, c, other);
                        self.insts[id as usize].op = Op::Bin(Bin::And, t, V::Inst(u));
                        mutated[u as usize] = true;
                        mutated[id as usize] = true;
                        changed = true;
                        continue;
                    }
                }

                // Pattern 2: `select(c, u, a)` where single-use `u = or(a, b)` ->
                // `u = and(c, b)`, `id = or(a, u)`.
                if let V::Inst(u) = t
                    && u != id
                    && use_count[u as usize] == 1
                    && !mutated[u as usize]
                    && def_block[u as usize] == b
                    && self.insts[u as usize].ty == ty
                    && c_doms_u(u)
                    && let Op::Bin(Bin::Or, x, y) = self.insts[u as usize].op
                {
                    let other = if x == f {
                        Some(y)
                    } else if y == f {
                        Some(x)
                    } else {
                        None
                    };
                    if let Some(other) = other
                        && !self.is_undef(other)
                    {
                        self.insts[u as usize].op = Op::Bin(Bin::And, c, other);
                        self.insts[id as usize].op = Op::Bin(Bin::Or, f, V::Inst(u));
                        mutated[u as usize] = true;
                        mutated[id as usize] = true;
                        changed = true;
                    }
                }
            }
        }
        changed
    }

    /// [`IDIOMS`]: collapses nested `select` chains and factors shared outer
    /// `select` / integer `and` / integer `or` operations out of `select` arms.
    ///
    /// Harmonized with [`Module::factor_select_i1`]: strictly `undef`-safe,
    /// avoids rotating equivalent outer conditions, skips dead selects, and
    /// exits early with zero allocations when no select has an instruction arm.
    fn simplify_select_trees(&mut self) -> bool {
        if self.blocks.is_empty() {
            return false;
        }
        let reached = self.reached();
        let has_candidate = self.blocks.iter().enumerate().any(|(b, blk)| {
            reached[b]
                && blk.body.iter().any(|&i| {
                    matches!(
                        self.insts[i as usize].op,
                        Op::Select(_, V::Inst(_), _) | Op::Select(_, _, V::Inst(_))
                    )
                })
        });
        if !has_candidate {
            return false;
        }
        let mut any_changed = false;
        let i1_ty = self.int(1);
        for _ in 0..4 {
            let mut uses = vec![0u32; self.insts.len()];
            for (b, blk) in self.blocks.iter().enumerate() {
                if !reached[b] {
                    continue;
                }
                for &id in blk.phis.iter().chain(&blk.body) {
                    for_each_operand(&self.insts[id as usize].op, |v| {
                        if let V::Inst(u) = v {
                            uses[u as usize] = uses[u as usize].saturating_add(1);
                        }
                    });
                }
                if let Some(Term::CondBr(V::Inst(u), _, _)) = blk.term {
                    uses[u as usize] = uses[u as usize].saturating_add(1);
                }
            }
            for md in &self.mds {
                if let MdDef::Value(_, V::Inst(u)) = *md {
                    uses[u as usize] = uses[u as usize].saturating_add(1);
                }
            }
            let mut round_changed = false;
            let num_blocks = self.blocks.len();
            for b in 0..num_blocks {
                if !reached[b] || self.blocks[b].body.is_empty() {
                    continue;
                }
                let old_body = std::mem::take(&mut self.blocks[b].body);
                let mut new_body = Vec::with_capacity(old_body.len());
                for i in old_body {
                    let ty = self.insts[i as usize].ty;
                    if uses[i as usize] > 0
                        && let Op::Select(c, t, f) = self.insts[i as usize].op
                        && !self.is_undef(c)
                        && !self.is_undef(t)
                        && !self.is_undef(f)
                    {
                        // 1. `select(c1, select(c2, a, b), b)` -> `select(c1 & c2, a, b)`
                        if let V::Inst(ti) = t
                            && uses[ti as usize] == 1
                            && let Op::Select(c2, a, b_arm) = self.insts[ti as usize].op
                            && b_arm == f
                            && !self.is_undef(c2)
                            && !self.is_undef(a)
                        {
                            let m_id = self.insts.len() as u32;
                            self.insts.push(Inst {
                                ty: i1_ty,
                                op: Op::Bin(Bin::And, c, c2),
                            });
                            uses.push(1);
                            uses[ti as usize] = 0;
                            self.insts[i as usize].op = Op::Select(V::Inst(m_id), a, f);
                            new_body.push(m_id);
                            new_body.push(i);
                            round_changed = true;
                            continue;
                        }
                        // 2. `select(c1, a, select(c2, a, b))` -> `select(c1 | c2, a, b)`
                        if let V::Inst(fi) = f
                            && uses[fi as usize] == 1
                            && let Op::Select(c2, a, b_arm) = self.insts[fi as usize].op
                            && a == t
                            && !self.is_undef(c2)
                            && !self.is_undef(b_arm)
                        {
                            let m_id = self.insts.len() as u32;
                            self.insts.push(Inst {
                                ty: i1_ty,
                                op: Op::Bin(Bin::Or, c, c2),
                            });
                            uses.push(1);
                            uses[fi as usize] = 0;
                            self.insts[i as usize].op = Op::Select(V::Inst(m_id), t, b_arm);
                            new_body.push(m_id);
                            new_body.push(i);
                            round_changed = true;
                            continue;
                        }
                        // 3a. `select(c1, or(c2, x), x)` (i1) -> `or(c1 & c2, x)`
                        if ty == i1_ty
                            && let V::Inst(ti) = t
                            && uses[ti as usize] == 1
                            && let Op::Bin(Bin::Or, oa, ob) = self.insts[ti as usize].op
                            && (oa == f || ob == f)
                        {
                            let c2 = if oa == f { ob } else { oa };
                            if !self.is_undef(c2) {
                                let m_id = self.insts.len() as u32;
                                self.insts.push(Inst {
                                    ty: i1_ty,
                                    op: Op::Bin(Bin::And, c, c2),
                                });
                                uses.push(1);
                                uses[ti as usize] = 0;
                                self.insts[i as usize].op = Op::Bin(Bin::Or, V::Inst(m_id), f);
                                new_body.push(m_id);
                                new_body.push(i);
                                round_changed = true;
                                continue;
                            }
                        }
                        // 3b. `select(c1, x, and(c2, x))` (i1) -> `and(c1 | c2, x)`
                        if ty == i1_ty
                            && let V::Inst(fi) = f
                            && uses[fi as usize] == 1
                            && let Op::Bin(Bin::And, aa, ab) = self.insts[fi as usize].op
                            && (aa == t || ab == t)
                        {
                            let c2 = if aa == t { ab } else { aa };
                            if !self.is_undef(c2) {
                                let m_id = self.insts.len() as u32;
                                self.insts.push(Inst {
                                    ty: i1_ty,
                                    op: Op::Bin(Bin::Or, c, c2),
                                });
                                uses.push(1);
                                uses[fi as usize] = 0;
                                self.insts[i as usize].op = Op::Bin(Bin::And, V::Inst(m_id), t);
                                new_body.push(m_id);
                                new_body.push(i);
                                round_changed = true;
                                continue;
                            }
                        }
                        // 4. Factor identical outer `select` / integer `and` / integer `or` out
                        //    of both arms when at least one arm is single-use.
                        if let (V::Inst(ti), V::Inst(fi)) = (t, f)
                            && ti != fi
                            && (uses[ti as usize] == 1 || uses[fi as usize] == 1)
                        {
                            let factored_sel = match (
                                self.insts[ti as usize].op.clone(),
                                self.insts[fi as usize].op.clone(),
                            ) {
                                (Op::Select(d1, a1, b1), Op::Select(d2, a2, b2))
                                    if d1 == d2
                                        && d1 != c
                                        && !self.is_undef(d1)
                                        && !self.is_undef(a1)
                                        && !self.is_undef(b1)
                                        && !self.is_undef(a2)
                                        && !self.is_undef(b2) =>
                                {
                                    let avoids_cycle = |k: V| {
                                        !matches!(
                                            k,
                                            V::Inst(ki) if matches!(self.insts[ki as usize].op, Op::Select(ck, ..) if ck == c)
                                        )
                                    };
                                    if a1 == a2 && avoids_cycle(a1) {
                                        Some((Op::Select(c, b1, b2), true, d1, a1))
                                    } else if b1 == b2 && avoids_cycle(b1) {
                                        Some((Op::Select(c, a1, a2), false, d1, b1))
                                    } else {
                                        None
                                    }
                                }
                                _ => None,
                            };
                            if let Some((inner_op, shared_true, d1, k)) = factored_sel {
                                let s_id = self.insts.len() as u32;
                                self.insts.push(Inst { ty, op: inner_op });
                                uses.push(1);
                                uses[ti as usize] = uses[ti as usize].saturating_sub(1);
                                uses[fi as usize] = uses[fi as usize].saturating_sub(1);
                                self.insts[i as usize].op = if shared_true {
                                    Op::Select(d1, k, V::Inst(s_id))
                                } else {
                                    Op::Select(d1, V::Inst(s_id), k)
                                };
                                new_body.push(s_id);
                                new_body.push(i);
                                round_changed = true;
                                continue;
                            }
                            if self.int_bits(ty).is_some()
                                && let (Op::Bin(bop1, a1, b1), Op::Bin(bop2, a2, b2)) = (
                                    self.insts[ti as usize].op.clone(),
                                    self.insts[fi as usize].op.clone(),
                                )
                                && bop1 == bop2
                                && matches!(bop1, Bin::And | Bin::Or)
                                && !self.is_undef(a1)
                                && !self.is_undef(b1)
                                && !self.is_undef(a2)
                                && !self.is_undef(b2)
                            {
                                let shared = if a1 == a2 {
                                    Some((a1, b1, b2))
                                } else if a1 == b2 {
                                    Some((a1, b1, a2))
                                } else if b1 == a2 {
                                    Some((b1, a1, b2))
                                } else if b1 == b2 {
                                    Some((b1, a1, a2))
                                } else {
                                    None
                                };
                                if let Some((k, o1, o2)) = shared {
                                    let s_id = self.insts.len() as u32;
                                    self.insts.push(Inst {
                                        ty,
                                        op: Op::Select(c, o1, o2),
                                    });
                                    uses.push(1);
                                    uses[ti as usize] = uses[ti as usize].saturating_sub(1);
                                    uses[fi as usize] = uses[fi as usize].saturating_sub(1);
                                    self.insts[i as usize].op = Op::Bin(bop1, k, V::Inst(s_id));
                                    new_body.push(s_id);
                                    new_body.push(i);
                                    round_changed = true;
                                    continue;
                                }
                            }
                        }
                    }
                    new_body.push(i);
                }
                self.blocks[b].body = new_body;
            }
            if !round_changed {
                break;
            }
            any_changed = true;
        }
        any_changed
    }

    /// [`FOLD`]: a branch on a constant goes one way. The side not taken
    /// loses the branching block's values at its joins, and so do the joins
    /// of blocks that nothing reaches any more. Returns whether a branch
    /// changed.
    fn prune(&mut self) -> bool {
        let mut changed = false;
        for b in 0..self.blocks.len() {
            let Some(Term::CondBr(c, t, f)) = self.blocks[b].term else {
                continue;
            };
            // Both sides one block: two edges into it, left as they are.
            if t == f {
                continue;
            }
            let Some((_, k)) = self.int_k(c) else {
                continue;
            };
            let (taken, not) = if k != 0 { (t, f) } else { (f, t) };
            self.blocks[b].term = Some(Term::Br(taken));
            changed = true;
            for n in 0..self.blocks[not].phis.len() {
                let p = self.blocks[not].phis[n];
                if let Op::Phi(incoming) = &mut self.insts[p as usize].op {
                    incoming.retain(|&(_, from)| from != b);
                }
            }
        }
        if !changed {
            return false;
        }
        let reached = self.reached();
        let (blocks, insts) = (&self.blocks, &mut self.insts);
        for (_, blk) in blocks.iter().enumerate().filter(|(b, _)| reached[*b]) {
            for &p in &blk.phis {
                if let Op::Phi(incoming) = &mut insts[p as usize].op {
                    incoming.retain(|&(_, from)| reached[from]);
                }
            }
        }
        true
    }

    /// Simplifies the CFG in place by folding identical-target conditional
    /// branches (`CondBr(_, t, t)` -> `Br(t)`), threading empty phi-free
    /// trampolines into phi-free targets, and coalescing single-predecessor
    /// unconditional chains (`a: Br(b)` into `a`).
    fn simplify_cfg(&mut self, reached: Option<Vec<bool>>) -> bool {
        let n = self.blocks.len();
        if n <= 1 {
            return false;
        }
        let mut reached = reached.unwrap_or_else(|| self.reached());
        let mut pred_count = vec![0usize; n];
        for b in 0..n {
            if !reached[b] {
                continue;
            }
            for &s in successors(self.blocks[b].term).iter() {
                pred_count[s] += 1;
            }
        }
        let resolve_opt = |repl: &[Option<V>], v: V| -> V {
            if repl.is_empty() { v } else { resolve(repl, v) }
        };
        let mut repl: Vec<Option<V>> = Vec::new();
        let mut phi_marks = vec![0u32; self.insts.len()];
        let mut phi_gen = 0u32;
        let mut any_changed = false;
        let mut any_phi_replaced = false;

        loop {
            let mut round = false;

            // 1. Fold `CondBr(_, t, t)` -> `Br(t)` when every phi in `t`
            // agrees on a single incoming value for `b`.
            for b in 0..n {
                if !reached[b] {
                    continue;
                }
                let Some(Term::CondBr(_, t, f)) = self.blocks[b].term else {
                    continue;
                };
                if t != f {
                    continue;
                }
                let mut can_fold = true;
                for &p in &self.blocks[t].phis {
                    let Op::Phi(incoming) = &self.insts[p as usize].op else {
                        can_fold = false;
                        break;
                    };
                    let mut vals = incoming
                        .iter()
                        .filter(|&&(_, from)| from == b)
                        .map(|&(v, _)| resolve_opt(&repl, v));
                    if let Some(first) = vals.next()
                        && !vals.all(|v| v == first)
                    {
                        can_fold = false;
                        break;
                    }
                }
                if !can_fold {
                    continue;
                }
                for &p in &self.blocks[t].phis {
                    if let Op::Phi(incoming) = &mut self.insts[p as usize].op {
                        let mut kept_one = false;
                        incoming.retain(|&(_, from)| {
                            if from == b {
                                if kept_one {
                                    return false;
                                }
                                kept_one = true;
                            }
                            true
                        });
                    }
                }
                self.blocks[b].term = Some(Term::Br(t));
                pred_count[t] -= 1;
                round = true;
                any_changed = true;
            }

            // 2. Coalesce single-predecessor unconditional fallthrough `a -> b`.
            for a in 0..n {
                if !reached[a] {
                    continue;
                }
                while let Some(Term::Br(b)) = self.blocks[a].term {
                    if b == 0 || b == a || pred_count[b] != 1 {
                        break;
                    }
                    let mut phi_vals: Vec<(u32, V)> = Vec::new();
                    let mut ok = true;
                    if !self.blocks[b].phis.is_empty() {
                        phi_gen += 1;
                        for &pid in &self.blocks[b].phis {
                            phi_marks[pid as usize] = phi_gen;
                        }
                    }
                    for &p in &self.blocks[b].phis {
                        let Op::Phi(incoming) = &self.insts[p as usize].op else {
                            ok = false;
                            break;
                        };
                        let mut from_a = incoming
                            .iter()
                            .filter(|&&(_, from)| from == a)
                            .map(|&(v, _)| resolve_opt(&repl, v));
                        let Some(first) = from_a.next() else {
                            ok = false;
                            break;
                        };
                        if !from_a.all(|v| v == first) {
                            ok = false;
                            break;
                        }
                        if let V::Inst(id) = first {
                            if phi_marks[id as usize] == phi_gen {
                                ok = false;
                                break;
                            }
                            #[cfg(debug_assertions)]
                            debug_assert!(
                                !self.blocks[b].body.contains(&id),
                                "coalesced block {b} phi references instruction {id} in its own body"
                            );
                        }
                        phi_vals.push((p, first));
                    }
                    if !ok {
                        break;
                    }
                    if !phi_vals.is_empty() && repl.is_empty() {
                        repl.resize(self.insts.len(), None);
                    }
                    for (p, v) in phi_vals {
                        repl[p as usize] = Some(v);
                        any_phi_replaced = true;
                    }
                    let b_body = std::mem::take(&mut self.blocks[b].body);
                    let b_term = self.blocks[b].term.take();
                    self.blocks[b].phis.clear();
                    self.blocks[a].body.extend(b_body);
                    self.blocks[a].term = b_term;
                    reached[b] = false;
                    pred_count[b] = 0;

                    let succs = successors(b_term);
                    for (idx, &s) in succs.iter().enumerate() {
                        if succs[..idx].contains(&s) {
                            continue;
                        }
                        for &q in &self.blocks[s].phis {
                            if let Op::Phi(incoming) = &mut self.insts[q as usize].op {
                                for (_, from) in incoming.iter_mut() {
                                    if *from == b {
                                        *from = a;
                                    }
                                }
                            }
                        }
                    }
                    round = true;
                    any_changed = true;
                }
            }

            // 3. Thread jumps through empty phi-free trampolines (`e: Br(t)` with
            //    phi-free `t != 0`): `CondBr` threading preserves critical-edge
            //    splitters (dedicated exits and preheaders), while `Br` threading
            //    may point multiple predecessors at a phi-free target (repaired by
            //    `single_latches()` before `write()`):
            //    - Fold dead diamonds (`CondBr(_, a, b)` where both arms reach the
            //      same phi-free target `t`) -> `Br(t)`.
            //    - Thread `Br(dst)` -> `Br(t)`.
            //    - Thread a `CondBr` arm only when it holds the unique entry chain
            //      to a single-predecessor `t`.
            let mut thread_next = vec![None; n];
            for e in 1..n {
                if reached[e]
                    && self.blocks[e].phis.is_empty()
                    && self.blocks[e].body.is_empty()
                    && let Some(Term::Br(t)) = self.blocks[e].term
                    && t != 0
                    && t != e
                    && self.blocks[t].phis.is_empty()
                {
                    thread_next[e] = Some(t);
                }
            }
            let mut state = vec![0u8; n];
            state[0] = 2;
            let mut dest: Vec<usize> = (0..n).collect();
            let mut stack: Vec<usize> = Vec::new();
            for start in 1..n {
                if state[start] != 0 || thread_next[start].is_none() {
                    state[start] = 2;
                    continue;
                }
                stack.clear();
                let mut cur = start;
                let final_dest = loop {
                    if state[cur] == 2 {
                        break dest[cur];
                    }
                    if state[cur] == 1 {
                        let cyc_start =
                            stack.iter().position(|&b| b == cur).expect("cycle node on stack");
                        let rep = stack[cyc_start..]
                            .iter()
                            .copied()
                            .min_by_key(|&b| (pred_count[b] <= 1, b))
                            .expect("non-empty cycle");
                        if let Some(old_next) = thread_next[rep].take() {
                            self.blocks[rep].term = Some(Term::Br(rep));
                            pred_count[old_next] -= 1;
                            pred_count[rep] += 1;
                            round = true;
                            any_changed = true;
                        }
                        break rep;
                    }
                    if let Some(nxt) = thread_next[cur] {
                        state[cur] = 1;
                        stack.push(cur);
                        cur = nxt;
                    } else {
                        state[cur] = 2;
                        dest[cur] = cur;
                        break cur;
                    }
                };
                for b in stack.drain(..) {
                    state[b] = 2;
                    dest[b] = final_dest;
                }
            }

            let can_single_thread = |arm: usize, target: usize, pred_count: &[usize]| -> bool {
                if arm == target || !reached[target] || pred_count[target] != 1 {
                    return false;
                }
                let mut cur = arm;
                let mut steps = 0usize;
                while cur != target {
                    if pred_count[cur] != 1 || steps >= n {
                        return false;
                    }
                    let Some(nxt) = thread_next[cur] else {
                        return false;
                    };
                    cur = nxt;
                    steps += 1;
                }
                true
            };

            // Phase 3A: rewrite non-trampoline predecessors first so trampolines keep
            // stable terminators until Phase 3B reaps dead ones.
            for p in 0..n {
                if !reached[p] || thread_next[p].is_some() {
                    continue;
                }
                match self.blocks[p].term {
                    Some(Term::Br(dst)) => {
                        let ta = dest[dst];
                        if ta != dst {
                            self.blocks[p].term = Some(Term::Br(ta));
                            pred_count[dst] -= 1;
                            pred_count[ta] += 1;
                            round = true;
                            any_changed = true;
                        }
                    }
                    Some(Term::CondBr(c, a, b)) => {
                        let (ta, tb) = (dest[a], dest[b]);
                        if ta == tb && self.blocks[ta].phis.is_empty() {
                            self.blocks[p].term = Some(Term::Br(ta));
                            pred_count[a] -= 1;
                            pred_count[b] -= 1;
                            pred_count[ta] += 1;
                            round = true;
                            any_changed = true;
                        } else if ta != tb {
                            let mut na = a;
                            let mut nb = b;
                            let mut term_changed = false;
                            if a != ta && can_single_thread(a, ta, &pred_count) {
                                na = ta;
                                pred_count[a] -= 1;
                                pred_count[ta] += 1;
                                term_changed = true;
                            }
                            if b != tb && can_single_thread(b, tb, &pred_count) {
                                nb = tb;
                                pred_count[b] -= 1;
                                pred_count[tb] += 1;
                                term_changed = true;
                            }
                            if term_changed {
                                self.blocks[p].term = Some(Term::CondBr(c, na, nb));
                                round = true;
                                any_changed = true;
                            }
                        }
                    }
                    _ => {}
                }
            }

            let reap_dead_trampolines = |blocks: &mut [super::Block],
                                         reached: &mut [bool],
                                         pred_count: &mut [usize],
                                         thread_next: &[Option<usize>],
                                         round: &mut bool,
                                         any_changed: &mut bool| {
                let mut dead_q = Vec::new();
                for e in 1..n {
                    if reached[e] && pred_count[e] == 0 && thread_next[e].is_some() {
                        dead_q.push(e);
                    }
                }
                let mut qi = 0;
                while qi < dead_q.len() {
                    let e = dead_q[qi];
                    qi += 1;
                    if !reached[e] {
                        continue;
                    }
                    if let Some(Term::Br(nxt)) = blocks[e].term {
                        reached[e] = false;
                        blocks[e].term = None;
                        pred_count[nxt] -= 1;
                        if reached[nxt] && pred_count[nxt] == 0 && thread_next[nxt].is_some() {
                            dead_q.push(nxt);
                        }
                        *round = true;
                        *any_changed = true;
                    }
                }
            };

            // Phase 3B: reap dead trampolines using live terminators.
            reap_dead_trampolines(
                &mut self.blocks,
                &mut reached,
                &mut pred_count,
                &thread_next,
                &mut round,
                &mut any_changed,
            );

            // Phase 3C: shorten any surviving trampoline chains (critical-edge splitters).
            for e in 1..n {
                if !reached[e] || thread_next[e].is_none() {
                    continue;
                }
                if let Some(Term::Br(dst)) = self.blocks[e].term {
                    let ta = dest[dst];
                    if ta != dst {
                        self.blocks[e].term = Some(Term::Br(ta));
                        pred_count[dst] -= 1;
                        pred_count[ta] += 1;
                        round = true;
                        any_changed = true;
                    }
                }
            }

            // Phase 3D: reap interior trampolines orphaned by Phase 3C.
            reap_dead_trampolines(
                &mut self.blocks,
                &mut reached,
                &mut pred_count,
                &thread_next,
                &mut round,
                &mut any_changed,
            );

            // 4. Thread single-predecessor empty trampolines `p -> e -> t` into
            //    PHI-bearing target blocks `t` when all five safety preconditions hold:
            //    (1) `e` is a live, empty, phi-free `Br(t)` (`e != 0`, `t != 0`, `t != e`,
            //        `!t.phis.is_empty()`) with unique live predecessor `p != e` ending in `CondBr`.
            //    (2) `p` is not already a predecessor of `t` (other arm != `t` and no PHI in `t`
            //        already references `p`).
            //    (3) `t` does not dominate `p` (prevents back-edge / shared-latch creation).
            //    (4) `p -> e -> t` does not exit any natural loop `h` that does not dominate `t`
            //        (preserves dedicated loop exits into multi-predecessor blocks).
            //    (5) Rewrite `p`'s terminator, update `(v, e) -> (v, p)` in `t`'s PHIs, and reap `e`.
            let phi_trampolines: Vec<(usize, usize)> = (1..n)
                .filter_map(|e| {
                    if reached[e]
                        && pred_count[e] == 1
                        && self.blocks[e].phis.is_empty()
                        && self.blocks[e].body.is_empty()
                        && let Some(Term::Br(t)) = self.blocks[e].term
                        && t != 0
                        && t != e
                        && reached[t]
                        && !self.blocks[t].phis.is_empty()
                    {
                        Some((e, t))
                    } else {
                        None
                    }
                })
                .collect();

            if !phi_trampolines.is_empty() {
                let (rpo, preds, idom) = self.analyze();
                let dominates = |a: usize, mut b: usize| loop {
                    if a == b {
                        return true;
                    }
                    if b == 0 || idom[b] == usize::MAX {
                        return false;
                    }
                    b = idom[b];
                };
                let mut latches: Vec<Vec<usize>> = vec![Vec::new(); n];
                for &h in &rpo {
                    for &u in &preds[h] {
                        if dominates(h, u) {
                            latches[h].push(u);
                        }
                    }
                }
                let mut vis_mark = vec![0u32; n];
                let mut vis_gen = 0u32;
                let mut stk: Vec<usize> = Vec::new();
                let mut exits_loop = |p: usize, t: usize| -> bool {
                    let mut h = p;
                    loop {
                        if dominates(h, t) {
                            return false;
                        }
                        if !latches[h].is_empty() {
                            if p == h {
                                return true;
                            }
                            vis_gen += 1;
                            vis_mark[h] = vis_gen;
                            stk.clear();
                            for &u in &latches[h] {
                                if u == p {
                                    return true;
                                }
                                if vis_mark[u] != vis_gen {
                                    vis_mark[u] = vis_gen;
                                    stk.push(u);
                                }
                            }
                            while let Some(cur) = stk.pop() {
                                for &pr in &preds[cur] {
                                    if pr == p {
                                        return true;
                                    }
                                    if vis_mark[pr] != vis_gen {
                                        vis_mark[pr] = vis_gen;
                                        stk.push(pr);
                                    }
                                }
                            }
                        }
                        if h == 0 || idom[h] == usize::MAX || idom[h] == h {
                            return false;
                        }
                        h = idom[h];
                    }
                };

                for (e, t) in phi_trampolines {
                    if !reached[e] || !reached[t] || preds[e].len() != 1 {
                        continue;
                    }
                    let p = preds[e][0];
                    if p == e || !reached[p] {
                        continue;
                    }
                    let Some(Term::CondBr(c, a, b)) = self.blocks[p].term else {
                        continue;
                    };
                    let (new_term, other) = if a == e && b != e {
                        (Term::CondBr(c, t, b), b)
                    } else if b == e && a != e {
                        (Term::CondBr(c, a, t), a)
                    } else {
                        continue;
                    };
                    if other == t {
                        continue;
                    }
                    let already_in_phi = self.blocks[t].phis.iter().any(|&phi| {
                        matches!(
                            &self.insts[phi as usize].op,
                            Op::Phi(inc) if inc.iter().any(|&(_, from)| from == p)
                        )
                    });
                    if already_in_phi {
                        continue;
                    }
                    if dominates(t, p) || exits_loop(p, t) {
                        continue;
                    }
                    self.blocks[p].term = Some(new_term);
                    for &phi in &self.blocks[t].phis {
                        if let Op::Phi(incoming) = &mut self.insts[phi as usize].op {
                            for (_, from) in incoming.iter_mut() {
                                if *from == e {
                                    *from = p;
                                }
                            }
                        }
                    }
                    reached[e] = false;
                    self.blocks[e].term = None;
                    pred_count[e] = 0;
                    round = true;
                    any_changed = true;
                }
            }

            if !round {
                break;
            }
        }

        if any_phi_replaced {
            for b in 0..n {
                if !reached[b] {
                    continue;
                }
                if let Some(Term::CondBr(c, t, f)) = self.blocks[b].term {
                    self.blocks[b].term = Some(Term::CondBr(resolve(&repl, c), t, f));
                }
            }
            let (blocks, insts) = (&self.blocks, &mut self.insts);
            for (b, blk) in blocks.iter().enumerate() {
                if !reached[b] {
                    continue;
                }
                for &i in blk.phis.iter().chain(&blk.body) {
                    map_operands(&mut insts[i as usize].op, |v| resolve(&repl, v));
                }
            }
        }

        any_changed
    }

    /// Whether instruction `i` must stay whatever reads it.
    fn has_effect(&self, effects: &[Effect], i: u32) -> bool {
        match &self.insts[i as usize].op {
            Op::Store(..) | Op::AtomicRmw(..) | Op::CmpXchg(..) => true,
            Op::Call(f, _) => effects[*f as usize] == Effect::Writes,
            _ => false,
        }
    }

    /// Keeps the instructions with an effect, the branch conditions, and what
    /// they read, transitively; empties unreachable blocks and returns
    /// reachability (leaving function/table cleanup to [`Self::optimise`]).
    fn drop_dead_insts(&mut self, effects: &[Effect]) -> Vec<bool> {
        let reached = self.reached();
        let mut live = vec![false; self.insts.len()];
        let mut work: Vec<u32> = Vec::new();
        let mark = |live: &mut [bool], work: &mut Vec<u32>, v: V| {
            if let V::Inst(i) = v
                && !live[i as usize]
            {
                live[i as usize] = true;
                work.push(i);
            }
        };
        for (b, blk) in self.blocks.iter().enumerate() {
            if !reached[b] {
                continue;
            }
            for &i in &blk.body {
                if self.has_effect(effects, i) {
                    mark(&mut live, &mut work, V::Inst(i));
                }
            }
            if let Some(Term::CondBr(c, ..)) = blk.term {
                mark(&mut live, &mut work, c);
            }
        }
        while let Some(i) = work.pop() {
            for_each_operand(&self.insts[i as usize].op, |v| {
                mark(&mut live, &mut work, v)
            });
        }
        for (b, blk) in self.blocks.iter_mut().enumerate() {
            if reached[b] {
                blk.body.retain(|&i| live[i as usize]);
                blk.phis.retain(|&i| live[i as usize]);
            } else {
                blk.body.clear();
                blk.phis.clear();
            }
        }
        reached
    }

    /// Retypes `i32` PHI nodes whose only incoming edges and non-PHI uses are
    /// `bitcast f32 <-> i32` (or constant float bit patterns / peer candidates)
    /// directly to `f32`, eliminating loop-edge bitcasts.
    fn retype_float_phis(&mut self) -> bool {
        let Some(i32t) = self
            .types
            .iter()
            .position(|t| *t == TypeDef::Int(32))
            .map(|i| Ty(i as u32))
        else {
            return false;
        };
        let Some(f32t) = self
            .types
            .iter()
            .position(|t| *t == TypeDef::Float)
            .map(|i| Ty(i as u32))
        else {
            return false;
        };

        let n_insts = self.insts.len();
        let mut is_cand = vec![false; n_insts];
        let mut init_cands: Vec<u32> = Vec::new();
        for blk in &self.blocks {
            for &p in &blk.phis {
                if self.insts[p as usize].ty == i32t
                    && matches!(&self.insts[p as usize].op, Op::Phi(inc) if !inc.is_empty())
                {
                    is_cand[p as usize] = true;
                    init_cands.push(p);
                }
            }
        }
        if init_cands.is_empty() {
            return false;
        }

        let mut non_phi_users: FxHashMap<u32, Vec<u32>> = FxHashMap::default();
        let mut phi_consumers: FxHashMap<u32, Vec<u32>> = FxHashMap::default();
        let mut phi_inputs: FxHashMap<u32, Vec<u32>> = FxHashMap::default();
        for blk in &self.blocks {
            for &p in &blk.phis {
                if let Op::Phi(inc) = &self.insts[p as usize].op {
                    for &(v, _) in inc {
                        if let V::Inst(src) = v
                            && is_cand[src as usize]
                        {
                            phi_consumers.entry(src).or_default().push(p);
                            if is_cand[p as usize] {
                                phi_inputs.entry(p).or_default().push(src);
                            }
                        }
                    }
                }
            }
            for &id in &blk.body {
                for_each_operand(&self.insts[id as usize].op, |v| {
                    if let V::Inst(src) = v
                        && is_cand[src as usize]
                    {
                        non_phi_users.entry(src).or_default().push(id);
                    }
                });
            }
        }

        let is_bitcast_f32_to_i32 = |m: &Self, v: V| -> Option<V> {
            let V::Inst(src) = v else { return None };
            match m.insts[src as usize].op {
                Op::Cast(Cast::Bitcast, f_val) if m.type_of(f_val) == f32t => Some(f_val),
                _ => None,
            }
        };
        let is_bitcast_i32_to_f32 = |m: &Self, uid: u32, pid: u32| -> bool {
            matches!(
                m.insts[uid as usize].op,
                Op::Cast(Cast::Bitcast, V::Inst(src)) if src == pid && m.insts[uid as usize].ty == f32t
            )
        };

        for &p in &init_cands {
            let ok = non_phi_users
                .get(&p)
                .is_none_or(|us| us.iter().all(|&u| is_bitcast_i32_to_f32(self, u, p)));
            if !ok {
                is_cand[p as usize] = false;
            }
        }

        let prune = |m: &Self, is_cand: &mut [bool]| {
            let mut work = std::collections::VecDeque::new();
            let mut in_q = vec![false; n_insts];
            for &p in &init_cands {
                if is_cand[p as usize] {
                    work.push_back(p);
                    in_q[p as usize] = true;
                }
            }
            while let Some(p) = work.pop_front() {
                in_q[p as usize] = false;
                if !is_cand[p as usize] {
                    continue;
                }
                let consumers_ok = phi_consumers
                    .get(&p)
                    .is_none_or(|qs| qs.iter().all(|&q| is_cand[q as usize]));
                let inputs_ok = consumers_ok
                    && match &m.insts[p as usize].op {
                        Op::Phi(inc) => inc.iter().all(|&(v, _)| match v {
                            V::Inst(src) => is_cand[src as usize] || is_bitcast_f32_to_i32(m, v).is_some(),
                            V::Const(c) => match m.consts[c as usize].1 {
                                Const::Int(bits) => {
                                    let b32 = bits as u32;
                                    !((b32 & 0x7fc0_0000) == 0x7f80_0000 && (b32 & 0x003f_ffff) != 0)
                                }
                                Const::Undef => true,
                                _ => false,
                            },
                            _ => false,
                        }),
                        _ => false,
                    };
                if !inputs_ok {
                    is_cand[p as usize] = false;
                    for &q in phi_consumers.get(&p).into_iter().flatten() {
                        if is_cand[q as usize] && !in_q[q as usize] {
                            in_q[q as usize] = true;
                            work.push_back(q);
                        }
                    }
                    for &src in phi_inputs.get(&p).into_iter().flatten() {
                        if is_cand[src as usize] && !in_q[src as usize] {
                            in_q[src as usize] = true;
                            work.push_back(src);
                        }
                    }
                }
            }
        };
        prune(self, &mut is_cand);

        let mut reaches_bitcast = vec![false; n_insts];
        let mut rq = std::collections::VecDeque::new();
        for &p in &init_cands {
            if is_cand[p as usize] && !non_phi_users.get(&p).is_none_or(Vec::is_empty) {
                reaches_bitcast[p as usize] = true;
                rq.push_back(p);
            }
        }
        while let Some(q) = rq.pop_front() {
            for &src in phi_inputs.get(&q).into_iter().flatten() {
                if is_cand[src as usize] && !reaches_bitcast[src as usize] {
                    reaches_bitcast[src as usize] = true;
                    rq.push_back(src);
                }
            }
        }
        for &p in &init_cands {
            is_cand[p as usize] &= reaches_bitcast[p as usize];
        }
        prune(self, &mut is_cand);

        let mut cand_list: Vec<u32> = init_cands
            .iter()
            .copied()
            .filter(|&p| is_cand[p as usize])
            .collect();
        if cand_list.is_empty() {
            return false;
        }
        cand_list.sort_unstable();

        let mut repl: Vec<Option<V>> = vec![None; n_insts];
        for &p in &cand_list {
            if let Some(users) = non_phi_users.get(&p) {
                for &u in users {
                    repl[u as usize] = Some(V::Inst(p));
                }
            }
        }
        let mut new_phis: Vec<(u32, Vec<(V, usize)>)> = Vec::with_capacity(cand_list.len());
        for &p in &cand_list {
            let Op::Phi(inc) = self.insts[p as usize].op.clone() else {
                continue;
            };
            let mut next_inc = Vec::with_capacity(inc.len());
            for (v, pred_blk) in inc {
                let mapped = match v {
                    V::Inst(src) if is_cand[src as usize] => V::Inst(src),
                    V::Inst(src) => match self.insts[src as usize].op {
                        Op::Cast(Cast::Bitcast, f_val) => resolve(&repl, f_val),
                        _ => unreachable!(),
                    },
                    V::Const(c) => match self.consts[c as usize].1 {
                        Const::Int(bits) => self.f32(bits as u32),
                        Const::Undef => self.undef(f32t),
                        _ => unreachable!(),
                    },
                    _ => unreachable!(),
                };
                next_inc.push((mapped, pred_blk));
            }
            new_phis.push((p, next_inc));
        }
        for (p, next_inc) in new_phis {
            self.insts[p as usize].ty = f32t;
            self.insts[p as usize].op = Op::Phi(next_inc);
        }
        for blk in &mut self.blocks {
            blk.body.retain(|&id| repl[id as usize].is_none());
            if let Some(Term::CondBr(c, t, f)) = blk.term {
                blk.term = Some(Term::CondBr(resolve(&repl, c), t, f));
            }
        }
        let (blocks, insts) = (&self.blocks, &mut self.insts);
        for blk in blocks {
            for &i in blk.phis.iter().chain(&blk.body) {
                map_operands(&mut insts[i as usize].op, |v| resolve(&repl, v));
            }
        }
        true
    }

    /// See [`Usage`]: over the blocks reached from the entry.
    pub(crate) fn usage(&self) -> Usage {
        let mut u = Usage::default();
        let reached = self.reached();
        let wide = |ty: Ty| self.types[ty.0 as usize] == TypeDef::Int(64);
        let mut call_kind = Vec::with_capacity(self.funcs.len());
        let mut annotate_id = None;
        for (idx, f) in self.funcs.iter().enumerate() {
            let full = f.name.as_str();
            if full == "dx.op.annotateHandle" {
                annotate_id = Some(idx as u32);
            }
            let name = full.strip_prefix("dx.op.").unwrap_or(full);
            let kind = if name.starts_with("wave") || name.starts_with("quad") {
                UsageCall::Wave
            } else if name == "createHandleFromHeap" {
                UsageCall::Heap
            } else if name.starts_with("atomic") && name.ends_with(".i64") {
                UsageCall::Atomic64
            } else if name.starts_with("textureLoad") || name.starts_with("bufferLoad") {
                UsageCall::TypedLoad
            } else {
                UsageCall::Other
            };
            call_kind.push(kind);
        }
        // The first field of a handle's annotation: its kind, with the UAV
        // bit; the second: the component type and count.
        let annotation = |h: V| -> Option<(i64, i64)> {
            let target = annotate_id?;
            let V::Inst(a) = h else { return None };
            let Op::Call(f, args) = &self.insts[a as usize].op else {
                return None;
            };
            if *f != target {
                return None;
            }
            let V::Const(props) = *args.get(2)? else {
                return None;
            };
            let Const::Aggregate(fields) = &self.consts[props as usize].1 else {
                return None;
            };
            match (
                &self.consts[fields[0] as usize].1,
                &self.consts[fields[1] as usize].1,
            ) {
                (Const::Int(kind), Const::Int(components)) => Some((*kind, *components)),
                _ => None,
            }
        };
        for (_, blk) in self.blocks.iter().enumerate().filter(|(b, _)| reached[*b]) {
            for &i in blk.phis.iter().chain(&blk.body) {
                let inst = &self.insts[i as usize];
                u.int64 |= wide(inst.ty);
                for_each_operand(&inst.op, |v| u.int64 |= wide(self.type_of(v)));
                let Op::Call(f, args) = &inst.op else {
                    continue;
                };
                match call_kind[*f as usize] {
                    UsageCall::Wave => u.wave_ops = true,
                    UsageCall::Heap => match args.get(2).and_then(|&s| self.int_k(s)) {
                        Some((_, 0)) => u.heap_views = true,
                        _ => u.heap_samplers = true,
                    },
                    UsageCall::Atomic64 => u.atomic64 = true,
                    UsageCall::TypedLoad => {
                        u.typed_uav_loads |= args.get(1).and_then(|&h| annotation(h)).is_none_or(
                            |(kind, components)| kind & 0x1000 != 0 && components >> 8 & 0xff > 1,
                        );
                    }
                    UsageCall::Other => {}
                }
            }
        }
        u
    }

    /// A constant table no remaining load reads leaves the module (the
    /// validator refuses an internal declaration nothing uses). Shared
    /// memory stays declared whether it is read or not.
    fn drop_unused_tables(&mut self) {
        let mut used: Vec<bool> = self.globals.iter().map(|g| g.init.is_none()).collect();
        if used.iter().all(|&u| u) {
            return;
        }
        for blk in &self.blocks {
            for &i in blk.phis.iter().chain(&blk.body) {
                for_each_operand(&self.insts[i as usize].op, |v| {
                    if let V::Global(g) = v {
                        used[g as usize] = true;
                    }
                });
            }
        }
        for md in &self.mds {
            if let MdDef::Value(_, V::Global(g)) = md {
                used[*g as usize] = true;
            }
        }
        if used.iter().all(|&u| u) {
            return;
        }
        let mut new = vec![u32::MAX; used.len()];
        for (next, (old, _)) in used.iter().enumerate().filter(|u| *u.1).enumerate() {
            new[old] = next as u32;
        }
        let mut old = 0;
        self.globals.retain(|_| {
            old += 1;
            used[old - 1]
        });
        let renumber = |v: V| match v {
            V::Global(g) if used[g as usize] => V::Global(new[g as usize]),
            v => v,
        };
        for inst in &mut self.insts {
            map_operands(&mut inst.op, renumber);
        }
        for md in &mut self.mds {
            if let MdDef::Value(_, v) = md {
                *v = renumber(*v);
            }
        }
    }

    /// Declarations no remaining call names leave the module (the validator
    /// refuses an external function nothing uses); the others keep their
    /// order, so `main` stays function 0.
    fn drop_unused_functions(&mut self) {
        let mut used: Vec<bool> = self.funcs.iter().map(|f| f.body).collect();
        for blk in &self.blocks {
            for &i in blk.phis.iter().chain(&blk.body) {
                if let Op::Call(f, _) = self.insts[i as usize].op {
                    used[f as usize] = true;
                }
            }
        }
        for md in &self.mds {
            if let MdDef::Value(_, V::Func(f)) = md {
                used[*f as usize] = true;
            }
        }
        if used.iter().all(|&u| u) {
            return;
        }
        let mut new = vec![u32::MAX; used.len()];
        for (next, (old, _)) in used.iter().enumerate().filter(|u| *u.1).enumerate() {
            new[old] = next as u32;
        }
        let mut old = 0;
        self.funcs.retain(|_| {
            old += 1;
            used[old - 1]
        });
        self.func_ids = self
            .funcs
            .iter()
            .enumerate()
            .map(|(i, f)| (f.name.clone(), i as u32))
            .collect();
        // Instructions that left their block keep a stale number: nothing
        // reads them again.
        for inst in &mut self.insts {
            if let Op::Call(f, _) = &mut inst.op
                && used[*f as usize]
            {
                *f = new[*f as usize];
            }
        }
        for md in &mut self.mds {
            if let MdDef::Value(_, V::Func(f)) = md {
                *f = new[*f as usize];
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use std::collections::HashMap;

    use super::*;

    #[derive(Debug, Clone, PartialEq, Eq, Hash)]
    enum RefKey {
        Bin(u8, V, V),
        Cast(u8, Ty, V),
        Cmp(u8, V, V),
        Select(V, V, V),
        Extract(V, u32),
        Call(u32, Vec<V>),
        Gep(Ty, V, Vec<V>),
        Load(V),
    }

    fn ref_key(insts: &[Inst], types: &[TypeDef], i: u32) -> Option<RefKey> {
        let inst = &insts[i as usize];
        Some(match &inst.op {
            Op::Bin(op, a, b) => {
                let commutes = matches!(op, Bin::Add | Bin::Mul | Bin::And | Bin::Or | Bin::Xor)
                    && matches!(types[inst.ty.0 as usize], TypeDef::Int(_));
                let (a, b) = if commutes && b < a { (*b, *a) } else { (*a, *b) };
                RefKey::Bin(*op as u8, a, b)
            }
            Op::Cast(op, v) => RefKey::Cast(*op as u8, inst.ty, *v),
            Op::Cmp(p, a, b) => RefKey::Cmp(*p, *a, *b),
            Op::Select(c, t, f) => RefKey::Select(*c, *t, *f),
            Op::Extract(a, n) => RefKey::Extract(*a, *n),
            Op::Call(f, args) => RefKey::Call(*f, args.clone()),
            Op::Gep(ty, p, idx) => RefKey::Gep(*ty, *p, idx.clone()),
            Op::Load(p) => RefKey::Load(*p),
            _ => return None,
        })
    }

    #[test]
    fn inst_set_backward_shift_matches_hashmap_across_stress_ops() {
        let types = vec![TypeDef::Int(32), TypeDef::Float, TypeDef::Int(1)];
        let (i32t, f32t, i1t) = (Ty(0), Ty(1), Ty(2));

        // Build a diverse pool of instructions covering all 8 keyable Op variants
        // (including commutative int vs non-commutative float Bin, duplicate Calls/Geps)
        // plus unkeyable Phi/Store.
        let mut insts = Vec::new();
        let vals = [V::Const(0), V::Const(1), V::Const(2), V::Const(3), V::Const(4), V::Const(5)];
        for round in 0..3 {
            for &a in &vals {
                for &b in &vals {
                    // Commutative int Add (reversed on round 1 -> must collide!)
                    let (x, y) = if round == 1 { (b, a) } else { (a, b) };
                    insts.push(Inst { ty: i32t, op: Op::Bin(Bin::Add, x, y) });
                    // Non-commutative float Add (reversed -> must NOT collide when a != b!)
                    insts.push(Inst { ty: f32t, op: Op::Bin(Bin::Add, x, y) });
                    // Non-commutative int Sub
                    insts.push(Inst { ty: i32t, op: Op::Bin(Bin::Sub, x, y) });
                }
            }
            for k in 0..16u32 {
                insts.push(Inst { ty: f32t, op: Op::Cast(Cast::Bitcast, vals[(k % 6) as usize]) });
                insts.push(Inst { ty: i1t, op: Op::Cmp(pred::EQ, vals[(k % 6) as usize], vals[((k + 1) % 6) as usize]) });
                insts.push(Inst { ty: i32t, op: Op::Select(vals[0], vals[(k % 6) as usize], vals[((k + 2) % 6) as usize]) });
                insts.push(Inst { ty: i32t, op: Op::Extract(vals[(k % 6) as usize], k % 4) });
                insts.push(Inst { ty: i32t, op: Op::Call(k % 3, vec![vals[0], vals[(k % 6) as usize], vals[((k + 3) % 6) as usize]]) });
                insts.push(Inst { ty: i32t, op: Op::Gep(i32t, V::Global(0), vec![vals[0], vals[(k % 6) as usize]]) });
                insts.push(Inst { ty: i32t, op: Op::Load(vals[(k % 6) as usize]) });
            }
            insts.push(Inst { ty: i32t, op: Op::Phi(vec![(vals[0], 0)]) });
            insts.push(Inst { ty: i32t, op: Op::Store(vals[0], vals[1]) });
        }

        let mut set = InstSet::default();
        let mut ref_map: HashMap<RefKey, V> = HashMap::new();
        let mut active: Vec<(u64, u32, RefKey)> = Vec::new();
        let mut rng = 0x9e37_79b9_7f4a_7c15u64;
        let mut next = || {
            rng ^= rng << 13;
            rng ^= rng >> 7;
            rng ^= rng << 17;
            rng
        };

        for step in 0..2_000 {
            let action = next() % 10;
            if action == 0 && !active.is_empty() && step % 37 == 0 {
                set.clear();
                ref_map.clear();
                active.clear();
                assert_eq!(set.len, 0);
            } else if action < 4 && !active.is_empty() {
                // Remove from arbitrary position to exercise backward-shift across wrap boundaries.
                let pos = (next() as usize) % active.len();
                let (hash, idx, key) = active.swap_remove(pos);
                set.remove(hash, idx);
                let removed = ref_map.remove(&key);
                assert_eq!(removed, Some(V::Inst(idx)));
                assert_eq!(set.len, ref_map.len());
            } else {
                let idx = (next() as usize % insts.len()) as u32;
                let rk = ref_key(&insts, &types, idx);
                match (set.get_or_insert(&insts, &types, idx), rk) {
                    (Lookup::Unkeyable, None) => {}
                    (Lookup::Hit(got), Some(key)) => {
                        assert_eq!(ref_map.get(&key).copied(), Some(got));
                    }
                    (Lookup::Inserted(hash), Some(key)) => {
                        assert!(ref_map.insert(key.clone(), V::Inst(idx)).is_none());
                        active.push((hash, idx, key));
                    }
                    other => panic!("InstSet/HashMap divergence at step {step}: {other:?}"),
                }
                assert_eq!(set.len, ref_map.len());
            }
        }
        // Drain everything in reverse (LIFO dominator-tree pattern).
        while let Some((hash, idx, key)) = active.pop() {
            set.remove(hash, idx);
            assert_eq!(ref_map.remove(&key), Some(V::Inst(idx)));
        }
        assert_eq!(set.len, 0);
        assert!(ref_map.is_empty());
    }

    fn build_random_module(seed: u64) -> Module {
        let mut rng = seed ^ 0x517c_c1b7_2722_0a95;
        let mut next = || {
            rng ^= rng << 13;
            rng ^= rng >> 7;
            rng ^= rng << 17;
            rng
        };

        let mut m = Module::default();
        let void = m.void();
        let i1t = m.int(1);
        let i8t = m.int(8);
        let i32t = m.int(32);
        let f32t = m.float();
        let bind_ty = m.named_struct("dx.types.ResBind", vec![i32t, i32t, i32t, i8t]);
        let props_ty = m.named_struct("dx.types.ResourceProperties", vec![i32t, i32t]);
        let ptr_i8 = m.ptr(i8t);
        let handle_ty = m.named_struct("dx.types.Handle", vec![ptr_i8]);
        let res_ret = m.named_struct("dx.types.ResRet.i32", vec![i32t, i32t, i32t, i32t, i32t]);

        let main_ty = m.func_ty(void, vec![]);
        m.ptr(main_ty);
        let _main = m.function("main", main_ty, None, true);

        let f_bind_ty = m.func_ty(handle_ty, vec![i32t, bind_ty, i32t, i1t]);
        m.ptr(f_bind_ty);
        let f_bind = m.function("dx.op.createHandleFromBinding", f_bind_ty, Some(Attr::ReadNone), false);

        let f_ann_ty = m.func_ty(handle_ty, vec![i32t, handle_ty, props_ty]);
        m.ptr(f_ann_ty);
        let f_ann = m.function("dx.op.annotateHandle", f_ann_ty, Some(Attr::ReadNone), false);

        let f_load_ty = m.func_ty(res_ret, vec![i32t, handle_ty, i32t, i32t, i8t, i32t]);
        m.ptr(f_load_ty);
        let f_load = m.function("dx.op.rawBufferLoad.i32", f_load_ty, Some(Attr::ReadOnly), false);

        let f_store_ty = m.func_ty(void, vec![i32t, handle_ty, i32t, i32t, i32t, i32t, i32t, i32t, i8t, i32t]);
        m.ptr(f_store_ty);
        let f_store = m.function("dx.op.rawBufferStore.i32", f_store_ty, Some(Attr::NoUnwind), false);

        let f_bin_ty = m.func_ty(i32t, vec![i32t, i32t, i32t]);
        m.ptr(f_bin_ty);
        let f_bin = m.function("dx.op.binary.i32", f_bin_ty, Some(Attr::ReadNone), false);

        let f_wave_ty = m.func_ty(i32t, vec![i32t, i32t]);
        m.ptr(f_wave_ty);
        let f_wave = m.function("dx.op.waveReadLaneFirst.i32", f_wave_ty, Some(Attr::ReadOnly), false);

        // Unused function + unused constant table to exercise DEAD cleanup.
        let f_dead_ty = m.func_ty(i32t, vec![i32t]);
        m.ptr(f_dead_ty);
        let _f_dead = m.function("dx.op.unusedHelper", f_dead_ty, Some(Attr::ReadNone), false);
        let arr_ty = m.array(4, i32t);
        let c0 = m.i32(0);
        let c1 = m.i32(1);
        let c2 = m.i32(2);
        let c3 = m.i32(3);
        let tbl_init = m.aggregate(arr_ty, &[c0, c1, c2, c3]);
        let live_tbl = m.constant_global("live_tbl", tbl_init);
        let _dead_tbl = m.constant_global("dead_tbl", tbl_init);
        let lds = m.global("lds", arr_ty, 3);

        let b_entry = m.new_block();
        let b_then = m.new_block();
        let b_else = m.new_block();
        let b_join = m.new_block();
        let b_loop = m.new_block();
        let b_exit = m.new_block();

        let slot = m.i32(u32::from(SLOT_TABLES));
        let space = m.i32(ROOT_CBV_SPACE);
        let srv_cls = m.i8(0);
        let uav_cls = m.i8(1);
        let bind_srv = m.aggregate(bind_ty, &[slot, slot, space, srv_cls]);
        let bind_uav = m.aggregate(bind_ty, &[c1, c1, space, uav_cls]);
        let c11 = m.i32(11);
        let c16 = m.i32(16);
        let op_bind = m.i32(217);
        let op_ann = m.i32(216);
        let op_load = m.i32(139);
        let op_store = m.i32(140);
        let op_bin = m.i32(40);
        let op_wave = m.i32(118);
        let b_false = m.bool(false);
        let props = m.aggregate(props_ty, &[c11, c0]);
        let h_raw = m.call(b_entry, f_bind, vec![op_bind, bind_srv, slot, b_false]);
        let h_srv = m.call(b_entry, f_ann, vec![op_ann, h_raw, props]);
        let h_uav_raw = m.call(b_entry, f_bind, vec![op_bind, bind_uav, c1, b_false]);
        let h_uav = m.call(b_entry, f_ann, vec![op_ann, h_uav_raw, props]);

        let undef = m.undef(i32t);
        let mask15 = m.i8(15);
        let four = m.i32(4);
        let mut pool: Vec<V> = vec![c0, c1, c2, c3];

        // Entry: fixed loads, ALU, branch facts (And / Cmp).
        for k in 0..8 {
            let off = m.i32(((next() % 4) as u32) * 4);
            let r = m.call(b_entry, f_load, vec![op_load, h_srv, off, undef, mask15, four]);
            let v = m.extract(b_entry, r, (k % 4) as u32);
            pool.push(v);
        }
        let cmp_a = m.cmp(b_entry, pred::IULT, pool[4], pool[5]);
        let cmp_b = m.cmp(b_entry, pred::NE, pool[6], c0);
        let cond = m.bin(b_entry, Bin::And, cmp_a, cmp_b);
        m.terminate(b_entry, Term::CondBr(cond, b_then, b_else));

        // Both branches emit redundant ALU, opposite compares, selects, casts, GEPs, loads, waves.
        let mut branch_out = [c0; 2];
        for (bi, &blk) in [b_then, b_else].iter().enumerate() {
            let mut local = pool.clone();
            for _ in 0..24 {
                let a = local[next() as usize % local.len()];
                let b = local[next() as usize % local.len()];
                let v = match next() % 8 {
                    0 => m.bin(blk, Bin::Add, a, b),
                    1 => m.bin(blk, Bin::Xor, a, b),
                    2 => m.bin(blk, Bin::And, a, b),
                    3 => {
                        let f = m.cast(blk, Cast::Bitcast, a, f32t);
                        m.cast(blk, Cast::Bitcast, f, i32t)
                    }
                    4 => {
                        let c = m.cmp(blk, pred::IUGE, pool[4], pool[5]);
                        m.select(blk, c, a, b)
                    }
                    5 => {
                        let off = m.i32(((next() % 4) as u32) * 4);
                        let r = m.call(blk, f_load, vec![op_load, h_srv, off, undef, mask15, four]);
                        m.extract(blk, r, 0)
                    }
                    6 => m.call(blk, f_bin, vec![op_bin, a, b]),
                    _ => {
                        let p = m.element(blk, live_tbl, c1);
                        m.load(blk, p)
                    }
                };
                local.push(v);
            }
            let last_v = *local.last().unwrap();
            let w1 = m.call(blk, f_wave, vec![op_wave, last_v]);
            let w2 = m.call(blk, f_wave, vec![op_wave, last_v]);
            let sum = m.bin(blk, Bin::Add, w1, w2);
            if bi == 0 && seed.is_multiple_of(2) {
                let p = m.element(blk, lds, c0);
                m.store(blk, p, sum);
            }
            branch_out[bi] = sum;
            m.terminate(blk, Term::Br(b_join));
        }

        // Duplicate phis in join block -> REUSE deduplicates them.
        let p1 = m.phi(b_join, i32t);
        let p2 = m.phi(b_join, i32t);
        m.set_phi(p1, vec![(branch_out[0], b_then), (branch_out[1], b_else)]);
        m.set_phi(p2, vec![(branch_out[1], b_else), (branch_out[0], b_then)]);
        let joined = m.bin(b_join, Bin::Add, p1, p2);
        // Constant branch on some seeds to exercise prune().
        if seed.is_multiple_of(3) {
            let always = m.bool(true);
            m.terminate(b_join, Term::CondBr(always, b_loop, b_exit));
        } else {
            m.terminate(b_join, Term::Br(b_loop));
        }

        // Loop with induction phi + invariant table read.
        let l_phi = m.phi(b_loop, i32t);
        let inv_r = m.call(b_loop, f_load, vec![op_load, h_srv, c0, undef, mask15, four]);
        let inv_v = m.extract(b_loop, inv_r, 0);
        let l_next = m.bin(b_loop, Bin::Add, l_phi, inv_v);
        let l_cmp = m.cmp(b_loop, pred::IULT, l_next, c16);
        m.set_phi(l_phi, vec![(joined, b_join), (l_next, b_loop)]);
        m.terminate(b_loop, Term::CondBr(l_cmp, b_loop, b_exit));

        let exit_phi = m.phi(b_exit, i32t);
        if seed.is_multiple_of(3) {
            m.set_phi(exit_phi, vec![(joined, b_join), (l_next, b_loop)]);
        } else {
            m.set_phi(exit_phi, vec![(l_next, b_loop)]);
        }
        m.call(
            b_exit,
            f_store,
            vec![op_store, h_uav, c0, undef, exit_phi, exit_phi, exit_phi, exit_phi, mask15, four],
        );
        m.terminate(b_exit, Term::Ret);
        m
    }

    #[test]
    fn optimise_usage_and_write_are_deterministic_across_random_modules() {
        for seed in 0..50u64 {
            let mut m1 = build_random_module(seed);
            let mut m2 = build_random_module(seed);
            m1.optimise(ALL);
            m2.optimise(ALL);
            assert_eq!(m1.usage(), m2.usage());
            m1.single_latches();
            m2.single_latches();
            let b1 = m1.write();
            let b2 = m2.write();
            assert_eq!(b1, b2, "non-deterministic output on seed {seed}");
            assert!(b1.starts_with(b"BC\xC0\xDE"));
            // Unused helper function & unused constant table must be dropped.
            assert!(!m1.funcs.iter().any(|f| f.name == "dx.op.unusedHelper"));
            assert!(!m1.globals.iter().any(|g| g.name == "dead_tbl"));
        }
    }

    #[test]
    #[ignore = "release microbenchmark"]
    fn benchmark_bitcode_opt_and_write() {
        use std::hint::black_box;
        use std::time::Instant;

        // 1) Print combined digest of 50 seeded modules (for cross-branch bit-exact checks).
        let mut digest = blake3::Hasher::new();
        for seed in 0..50u64 {
            let mut m = build_random_module(seed);
            m.optimise(ALL);
            let u = m.usage();
            m.single_latches();
            let bytes = m.write();
            digest.update(&[
                u8::from(u.wave_ops),
                u8::from(u.int64),
                u8::from(u.typed_uav_loads),
                u8::from(u.heap_views),
                u8::from(u.heap_samplers),
                u8::from(u.atomic64),
            ]);
            digest.update(&(bytes.len() as u64).to_le_bytes());
            digest.update(&bytes);
        }
        println!("50-module blake3={}", digest.finalize().to_hex());

        // 2) Benchmark building + optimising + writing 2,000 complex modules.
        let t0 = Instant::now();
        let mut total_bytes = 0usize;
        for seed in 0..2_000u64 {
            let mut m = build_random_module(seed);
            m.optimise(ALL);
            let _ = black_box(m.usage());
            m.single_latches();
            total_bytes += black_box(m.write()).len();
        }
        let elapsed_mod = t0.elapsed();

        // 3) Benchmark large single-shader lowering + opt + write (200 shaders × 400 loop steps).
        let mut big_digest = blake3::Hasher::new();
        let t1 = Instant::now();
        let mut big_bytes = 0usize;
        for k in 0..200u32 {
            let mut s = crate::emit::shader::Shader::new(false);
            s.threads = Some([64, 1, 1]);
            let b = s.entry;
            let h_srv = s.root_srv_handle(0);
            let h_uav = s.root_uav_handle(1);
            let undef = s.m.undef(s.t.i32);
            let mask = s.m.i8(15);
            let four = s.m.i32(4);
            let mut acc = s.m.i32(k);
            for step in 0..400u32 {
                let off = s.m.i32((step % 32) * 4);
                let r = s.op(b, "rawBufferLoad.i32", Attr::ReadOnly, s.t.res_ret, 139, &[h_srv, off, undef, mask, four]);
                let v0 = s.m.extract(b, r, 0);
                let v1 = s.m.extract(b, r, 1);
                let m0 = s.op(b, "binary.i32", Attr::ReadNone, s.t.i32, 40, &[v0, v1]);
                let m1 = s.op(b, "binary.i32", Attr::ReadNone, s.t.i32, 40, &[v0, v1]);
                let sum = s.m.bin(b, Bin::Add, m0, m1);
                acc = s.m.bin(b, Bin::Xor, acc, sum);
            }
            let out_off = s.m.i32(0);
            s.op(b, "rawBufferStore.i32", Attr::NoUnwind, s.t.void, 140, &[h_uav, out_off, undef, acc, acc, acc, acc, mask, four]);
            s.m.terminate(b, Term::Ret);
            let dxil = black_box(s.finish());
            if k < 4 {
                big_digest.update(&dxil);
            }
            big_bytes += dxil.len();
        }
        let elapsed_big = t1.elapsed();
        println!("large-shader blake3={}", big_digest.finalize().to_hex());

        println!(
            "2000 complex modules (build+opt+usage+write): {:.2}ms ({total_bytes} bytes)",
            elapsed_mod.as_secs_f64() * 1e3
        );
        println!(
            "200 large shaders (Shader::op+opt+write+md5): {:.2}ms ({big_bytes} bytes)",
            elapsed_big.as_secs_f64() * 1e3
        );
    }

    struct Kit {
        m: Module,
        b: usize,
        reads: V,
        writes: V,
    }

    fn kit() -> Kit {
        let mut m = Module::default();
        let i32t = m.int(32);
        let void = m.void();
        let fty = m.func_ty(i32t, vec![i32t, i32t]);
        m.ptr(fty);
        let reads = m.function("dx.op.bufferLoad.i32", fty, Some(Attr::ReadOnly), false);
        let writes = m.function("dx.op.bufferStore.i32", fty, Some(Attr::NoUnwind), false);
        let main_ty = m.func_ty(void, vec![]);
        m.ptr(main_ty);
        m.function("main", main_ty, None, true);
        let b = m.new_block();
        Kit {
            m,
            b,
            reads,
            writes,
        }
    }

    fn stores(m: &Module, b: usize) -> Vec<Vec<V>> {
        m.blocks[b]
            .body
            .iter()
            .filter_map(|&i| match &m.insts[i as usize].op {
                Op::Call(g, args) if m.funcs[*g as usize].name.contains("Store") => {
                    Some(args.clone())
                }
                _ => None,
            })
            .collect()
    }

    #[test]
    fn simplify_cfg_coalesces_chains_dead_diamonds_and_unlocks_cross_block_loads() {
        // 1. Chain `entry -> b1 -> b2` with chained single-pred phis and duplicate
        //    shared loads after an LDS store: coalescing into `entry` unlocks
        //    within-block `LOADS` reuse across the former block boundary.
        let mut k = kit();
        let i32t = k.m.int(32);
        let arr = k.m.array(4, i32t);
        let lds = k.m.global("lds", arr, 3);
        let (k0, k1) = (k.m.i32(0), k.m.i32(1));
        let (b1, b2) = (k.m.new_block(), k.m.new_block());

        let ptr0 = k.m.element(k.b, lds, k0);
        let ld0 = k.m.load(k.b, ptr0);
        k.m.store(k.b, ptr0, ld0);
        k.m.terminate(k.b, Term::Br(b1));

        let p1 = k.m.phi(b1, i32t);
        k.m.set_phi(p1, vec![(ld0, k.b)]);
        let ld1 = k.m.load(b1, ptr0);
        k.m.terminate(b1, Term::Br(b2));

        let p2 = k.m.phi(b2, i32t);
        k.m.set_phi(p2, vec![(p1, b1)]);
        let ld2 = k.m.load(b2, ptr0);
        let sum = k.m.bin(b2, Bin::Add, p2, ld1);
        let sum2 = k.m.bin(b2, Bin::Add, sum, ld2);
        k.m.call(b2, k.writes, vec![sum2, k1]);
        k.m.terminate(b2, Term::Ret);

        k.m.optimise(FOLD | REUSE | LOADS | DEAD);
        let reached = k.m.reached();
        assert_eq!(reached.iter().filter(|&&r| r).count(), 1);
        assert!(matches!(k.m.blocks[k.b].term, Some(Term::Ret)));
        let load_count = k.m.blocks[k.b]
            .body
            .iter()
            .filter(|&&id| matches!(k.m.insts[id as usize].op, Op::Load(_)))
            .count();
        assert_eq!(load_count, 2, "cross-block duplicate LDS load after store must reuse");
        k.m.write();

        // 2. Empty dead diamond collapses completely into a single straight-line block.
        let mut m = Module::default();
        let i32t = m.int(32);
        let void = m.void();
        let fty = m.func_ty(i32t, vec![i32t, i32t]);
        m.ptr(fty);
        let reads = m.function("dx.op.bufferLoad.i32", fty, Some(Attr::ReadOnly), false);
        let writes = m.function("dx.op.bufferStore.i32", fty, Some(Attr::NoUnwind), false);
        let main_ty = m.func_ty(void, vec![]);
        m.ptr(main_ty);
        m.function("main", main_ty, None, true);
        let b = m.new_block();
        let (one, two) = (m.i32(1), m.i32(2));
        let x = m.call(b, reads, vec![one, one]);
        let y = m.call(b, reads, vec![two, two]);
        let c = m.cmp(b, pred::IULT, x, y);
        let (then, other, join) = (m.new_block(), m.new_block(), m.new_block());
        m.terminate(b, Term::CondBr(c, then, other));
        let _dead_then = m.bin(then, Bin::Add, x, y);
        let _dead_other = m.bin(other, Bin::Xor, x, y);
        m.terminate(then, Term::Br(join));
        m.terminate(other, Term::Br(join));
        let p = m.phi(join, i32t);
        m.set_phi(p, vec![(x, then), (x, other)]);
        m.call(join, writes, vec![p, y]);
        m.terminate(join, Term::Ret);
        m.optimise(ALL);
        assert_eq!(m.reached().iter().filter(|&&r| r).count(), 1);
        assert!(matches!(m.blocks[b].term, Some(Term::Ret)));
        assert_eq!(stores(&m, b), [[x, y]]);
        m.write();

        // 3. Negative controls: live loop header and degenerate dead phi cycle.
        let mut k = kit();
        let i32t = k.m.int(32);
        let (k0, k1, k4) = (k.m.i32(0), k.m.i32(1), k.m.i32(4));
        let (head, pre, dead_cyc, exit) =
            (k.m.new_block(), k.m.new_block(), k.m.new_block(), k.m.new_block());
        k.m.terminate(k.b, Term::Br(head));
        let iv = k.m.phi(head, i32t);
        let next = k.m.bin(head, Bin::Add, iv, k1);
        let more = k.m.cmp(head, pred::IULT, next, k4);
        k.m.terminate(head, Term::CondBr(more, head, pre));
        k.m.set_phi(iv, vec![(k0, k.b), (next, head)]);
        k.m.call(pre, k.writes, vec![next, k0]);
        k.m.terminate(pre, Term::Br(dead_cyc));
        let ca = k.m.phi(dead_cyc, i32t);
        let cb = k.m.phi(dead_cyc, i32t);
        k.m.set_phi(ca, vec![(cb, pre)]);
        k.m.set_phi(cb, vec![(ca, pre)]);
        k.m.call(dead_cyc, k.writes, vec![next, k1]);
        k.m.terminate(dead_cyc, Term::Br(exit));
        k.m.terminate(exit, Term::Ret);
        // Without DEAD first, dead phi cycle prevents merging `dead_cyc` into `pre`.
        k.m.optimise(FOLD);
        assert!(matches!(k.m.blocks[pre].term, Some(Term::Br(t)) if t == dead_cyc));
        assert!(!k.m.blocks[dead_cyc].phis.is_empty());
        k.m.write();
        // With FULL passes, `drop_dead_insts` clears the dead cycle and coalesces cleanly.
        k.m.optimise(ALL);
        assert!(matches!(k.m.blocks[pre].term, Some(Term::Ret)));
        assert_eq!(stores(&k.m, pre), [[next, k0], [next, k1]]);
        k.m.write();
    }

    #[test]
    fn simplify_cfg_resolves_descending_block_phi_chain() {
        let mut k = kit();
        let i32t = k.m.int(32);
        let (one, two) = (k.m.i32(1), k.m.i32(2));
        let x_val = k.m.call(k.b, k.reads, vec![one, one]);
        let y_val = k.m.call(k.b, k.reads, vec![two, two]);
        let cond = k.m.cmp(k.b, pred::IULT, x_val, y_val);
        // Blocks in non-topological index order: chain `x(3) -> a(1) -> b(2)`.
        let a = k.m.new_block(); // 1
        let b = k.m.new_block(); // 2
        let x = k.m.new_block(); // 3
        let alt = k.m.new_block(); // 4
        k.m.terminate(k.b, Term::CondBr(cond, x, alt));
        k.m.call(alt, k.writes, vec![y_val, one]);
        k.m.terminate(alt, Term::Ret);

        // Allocate `p_b` before `p_a` so `p_b < p_a` in `insts`.
        let p_b = k.m.phi(b, i32t);
        let p_a = k.m.phi(a, i32t);
        k.m.set_phi(p_a, vec![(x_val, x)]);
        k.m.set_phi(p_b, vec![(p_a, a)]);

        k.m.terminate(x, Term::Br(a));
        k.m.terminate(a, Term::Br(b));
        k.m.call(b, k.writes, vec![p_b, two]);
        k.m.terminate(b, Term::Ret);

        k.m.optimise(FOLD | DEAD);
        let reached = k.m.reached();
        assert!(!reached[a] && !reached[b], "a and b must coalesce into x");
        assert!(reached[x]);
        assert!(matches!(k.m.blocks[x].term, Some(Term::Ret)));
        assert_eq!(stores(&k.m, x), [[x_val, two]]);
        k.m.write();
    }

    #[test]
    fn simplify_cfg_prune_then_coalesce_resolves_phi_via_repl() {
        // Exercises `prune()` -> `simplify_cfg` coalesce `repl` rewriting in one round.
        let mut k = kit();
        let i32t = k.m.int(32);
        let (k0, k1, k2) = (k.m.i32(0), k.m.i32(1), k.m.i32(2));
        let v1 = k.m.call(k.b, k.reads, vec![k0, k0]);
        let v2 = k.m.call(k.b, k.reads, vec![k1, k1]);
        let true_k = k.m.bool(true);
        // Descending block indices: exit(3) -> alt(2) -> join `j`(1), dead `o`(4).
        let j = k.m.new_block(); // 1
        let alt = k.m.new_block(); // 2
        let exit = k.m.new_block(); // 3
        let o = k.m.new_block(); // 4
        k.m.terminate(k.b, Term::CondBr(true_k, j, o));
        k.m.terminate(o, Term::Br(j));

        let phi = k.m.phi(j, i32t);
        k.m.set_phi(phi, vec![(v1, k.b), (v2, o)]);
        let cond_in = k.m.call(k.b, k.reads, vec![k2, k2]);
        let c = k.m.cmp(j, pred::IULT, phi, cond_in);
        k.m.terminate(j, Term::CondBr(c, exit, alt));

        k.m.call(alt, k.writes, vec![phi, k2]);
        k.m.terminate(alt, Term::Br(exit));
        let succ_phi = k.m.phi(exit, i32t);
        k.m.set_phi(succ_phi, vec![(phi, j), (k0, alt)]);
        k.m.call(exit, k.writes, vec![succ_phi, k1]);
        k.m.terminate(exit, Term::Ret);

        // Run `prune` + `simplify_cfg` directly (no `merge` beforehand) so `repl` fires.
        assert!(k.m.prune());
        assert!(k.m.simplify_cfg(None));
        let reached = k.m.reached();
        assert!(!reached[j] && !reached[o], "j must coalesce into entry after prune");
        let Some(Term::CondBr(term_c, _, _)) = k.m.blocks[k.b].term else {
            panic!("expected CondBr in entry");
        };
        let &Op::Cmp(_, ca, _) = &k.m.insts[match term_c {
            V::Inst(id) => id as usize,
            _ => panic!("expected cmp inst as condition"),
        }]
        .op
        else {
            panic!("expected cmp op");
        };
        assert_eq!(ca, v1, "cmp operand must resolve through repl to v1");
        assert_eq!(stores(&k.m, alt), [[v1, k2]], "store operand must resolve to v1");
        let Op::Phi(inc) = &k.m.insts[match succ_phi {
            V::Inst(id) => id as usize,
            _ => panic!("expected phi inst"),
        }]
        .op
        else {
            panic!("expected phi");
        };
        assert_eq!(inc, &[(v1, k.b), (k0, alt)], "successor phi must rewrite operand and block");
        k.m.write();
    }

    #[test]
    fn simplify_cfg_condbr_same_target_agreeing_phis_folds() {
        let mut k = kit();
        let i32t = k.m.int(32);
        let (k0, k1, k2) = (k.m.i32(0), k.m.i32(1), k.m.i32(2));
        let x = k.m.call(k.b, k.reads, vec![k0, k0]);
        let y = k.m.call(k.b, k.reads, vec![k1, k1]);
        let cond = k.m.cmp(k.b, pred::IULT, x, y);
        let b = k.m.new_block();
        let z = k.m.new_block();
        let t = k.m.new_block();
        let br_c = k.m.cmp(b, pred::IULT, y, k2);
        k.m.terminate(k.b, Term::CondBr(cond, b, z));
        k.m.terminate(b, Term::CondBr(br_c, t, t));
        k.m.terminate(z, Term::Br(t));
        let p = k.m.phi(t, i32t);
        k.m.set_phi(p, vec![(x, b), (x, b), (y, z)]);
        k.m.call(t, k.writes, vec![p, k0]);
        k.m.terminate(t, Term::Ret);

        assert!(k.m.simplify_cfg(None));
        assert!(matches!(k.m.blocks[b].term, Some(Term::Br(dst)) if dst == t));
        let Op::Phi(inc) = &k.m.insts[match p {
            V::Inst(id) => id as usize,
            _ => panic!("expected phi"),
        }]
        .op
        else {
            panic!("expected phi op");
        };
        // `z` is a single-predecessor empty trampoline to `t` and threads to `k.b -> t`.
        assert_eq!(inc, &[(x, b), (y, k.b)]);
        k.m.write();
    }

    #[test]
    fn simplify_cfg_condbr_same_target_disagreeing_phis_kept() {
        let mut k = kit();
        let i32t = k.m.int(32);
        let (k0, k1) = (k.m.i32(0), k.m.i32(1));
        let x = k.m.call(k.b, k.reads, vec![k0, k0]);
        let y = k.m.call(k.b, k.reads, vec![k1, k1]);
        let cond = k.m.cmp(k.b, pred::IULT, x, y);
        let b = k.m.new_block();
        let t = k.m.new_block();
        k.m.terminate(k.b, Term::Br(b));
        k.m.terminate(b, Term::CondBr(cond, t, t));
        let p = k.m.phi(t, i32t);
        k.m.set_phi(p, vec![(x, b), (y, b)]);
        k.m.call(t, k.writes, vec![p, k0]);
        k.m.terminate(t, Term::Ret);

        k.m.optimise(ALL);
        assert!(matches!(k.m.blocks[k.b].term, Some(Term::CondBr(_, a, c)) if a == t && c == t));
        let Op::Phi(inc) = &k.m.insts[match p {
            V::Inst(id) => id as usize,
            _ => panic!("expected phi"),
        }]
        .op
        else {
            panic!("expected phi op");
        };
        assert_eq!(inc.len(), 2);
        k.m.write();
    }

    #[test]
    fn simplify_cfg_condbr_self_loop_same_target() {
        let mut k = kit();
        let (k0, k1) = (k.m.i32(0), k.m.i32(1));
        let x = k.m.call(k.b, k.reads, vec![k0, k0]);
        let cond = k.m.cmp(k.b, pred::IULT, x, k1);
        let b = k.m.new_block();
        k.m.terminate(k.b, Term::Br(b));
        k.m.call(b, k.writes, vec![x, k0]);
        k.m.terminate(b, Term::CondBr(cond, b, b));

        k.m.optimise(ALL);
        let reached = k.m.reached();
        assert!(reached[k.b] && reached[b], "loop entry k.b and self-loop b remain distinct");
        assert!(matches!(k.m.blocks[b].term, Some(Term::Br(dst)) if dst == b));
        k.m.write();
    }

    #[test]
    fn simplify_cfg_thread_into_existing_pred_target_phi_free() {
        let mut k = kit();
        let (k0, k1) = (k.m.i32(0), k.m.i32(1));
        let x = k.m.call(k.b, k.reads, vec![k0, k0]);
        let y = k.m.call(k.b, k.reads, vec![k1, k1]);
        let cond = k.m.cmp(k.b, pred::IULT, x, y);
        let e = k.m.new_block();
        let t = k.m.new_block();
        k.m.terminate(k.b, Term::CondBr(cond, e, t));
        k.m.terminate(e, Term::Br(t));
        k.m.call(t, k.writes, vec![x, k1]);
        k.m.terminate(t, Term::Ret);

        k.m.optimise(ALL);
        let reached = k.m.reached();
        assert!(!reached[e] && !reached[t]);
        assert!(matches!(k.m.blocks[k.b].term, Some(Term::Ret)));
        assert_eq!(stores(&k.m, k.b), [[x, k1]]);
        k.m.write();
    }

    #[test]
    fn simplify_cfg_no_thread_into_phi_target() {
        let mut k = kit();
        let i32t = k.m.int(32);
        let (k0, k1) = (k.m.i32(0), k.m.i32(1));
        let v1 = k.m.call(k.b, k.reads, vec![k0, k0]);
        let v2 = k.m.call(k.b, k.reads, vec![k1, k1]);
        let cond = k.m.cmp(k.b, pred::IULT, v1, v2);
        let e = k.m.new_block();
        let t = k.m.new_block();
        k.m.terminate(k.b, Term::CondBr(cond, e, t));
        k.m.terminate(e, Term::Br(t));
        let p = k.m.phi(t, i32t);
        k.m.set_phi(p, vec![(v1, e), (v2, k.b)]);
        k.m.call(t, k.writes, vec![p, k0]);
        k.m.terminate(t, Term::Ret);

        k.m.optimise(ALL);
        let reached = k.m.reached();
        assert!(reached[e] && reached[t], "empty edge block e must stay for t's phi");
        assert!(matches!(k.m.blocks[k.b].term, Some(Term::CondBr(_, a, b)) if a == e && b == t));
        let Op::Phi(inc) = &k.m.insts[match p {
            V::Inst(id) => id as usize,
            _ => panic!("expected phi"),
        }]
        .op
        else {
            panic!("expected phi op");
        };
        assert_eq!(inc, &[(v1, e), (v2, k.b)]);
        k.m.write();
    }

    #[test]
    fn simplify_cfg_trampoline_cycle_terminates() {
        let mut k = kit();
        let (k0, k1) = (k.m.i32(0), k.m.i32(1));
        let x = k.m.call(k.b, k.reads, vec![k0, k0]);
        let cond = k.m.cmp(k.b, pred::IULT, x, k1);
        let e1 = k.m.new_block();
        let e2 = k.m.new_block();
        let exit = k.m.new_block();
        k.m.terminate(k.b, Term::CondBr(cond, e1, exit));
        k.m.terminate(e1, Term::Br(e2));
        k.m.terminate(e2, Term::Br(e1));
        k.m.call(exit, k.writes, vec![x, k0]);
        k.m.terminate(exit, Term::Ret);

        k.m.optimise(ALL);
        let reached = k.m.reached();
        let live_empty: Vec<usize> = [e1, e2].into_iter().filter(|&b| reached[b]).collect();
        assert_eq!(live_empty.len(), 1, "cycle collapses to a single self-loop block");
        let rep = live_empty[0];
        assert!(matches!(k.m.blocks[rep].term, Some(Term::Br(dst)) if dst == rep));
        k.m.write();
    }

    #[test]
    fn simplify_cfg_trampoline_chain_descending_indices() {
        let mut k = kit();
        let (k0, k1, k2, k3, k4, k5) = (
            k.m.i32(0),
            k.m.i32(1),
            k.m.i32(2),
            k.m.i32(3),
            k.m.i32(4),
            k.m.i32(5),
        );
        let x = k.m.call(k.b, k.reads, vec![k0, k0]);
        let c0 = k.m.cmp(k.b, pred::IULT, x, k1);
        let c1 = k.m.cmp(k.b, pred::IULT, x, k2);
        let c2 = k.m.cmp(k.b, pred::IULT, x, k3);
        let c3 = k.m.cmp(k.b, pred::IULT, x, k4);
        let c4 = k.m.cmp(k.b, pred::IULT, x, k5);
        let e1 = k.m.new_block();
        let e2 = k.m.new_block();
        let e3 = k.m.new_block();
        let t = k.m.new_block();
        let p0 = k.m.new_block();
        let p1 = k.m.new_block();
        let p2 = k.m.new_block();
        let p3 = k.m.new_block();
        let p4 = k.m.new_block();
        // Every node in `e3 -> e2 -> e1 -> t` has `pred_count >= 2` (e3: 3, e2: 2, e1: 2, t: 2),
        // blocking Step 2 coalescing so Step 3 threads `p4`, folds `p0`/`p2`, and reaps `e3 -> e2 -> e1`.
        k.m.terminate(k.b, Term::CondBr(c0, p0, p1));
        k.m.call(p0, k.writes, vec![x, k0]);
        k.m.terminate(p0, Term::CondBr(c1, e3, e2));
        k.m.call(p1, k.writes, vec![x, k1]);
        k.m.terminate(p1, Term::CondBr(c2, p2, p3));
        k.m.call(p2, k.writes, vec![x, k2]);
        k.m.terminate(p2, Term::CondBr(c3, e3, e1));
        k.m.call(p3, k.writes, vec![x, k3]);
        k.m.terminate(p3, Term::CondBr(c4, p4, t));
        k.m.call(p4, k.writes, vec![x, k4]);
        k.m.terminate(p4, Term::Br(e3));
        k.m.terminate(e3, Term::Br(e2));
        k.m.terminate(e2, Term::Br(e1));
        k.m.terminate(e1, Term::Br(t));
        k.m.call(t, k.writes, vec![x, k0]);
        k.m.terminate(t, Term::Ret);

        assert!(k.m.simplify_cfg(None));
        let reached = k.m.reached();
        assert!(!reached[e3] && !reached[e2] && !reached[e1] && reached[t]);
        assert!(matches!(k.m.blocks[p0].term, Some(Term::Br(dst)) if dst == t));
        assert!(matches!(k.m.blocks[p2].term, Some(Term::Br(dst)) if dst == t));
        assert!(matches!(k.m.blocks[p4].term, Some(Term::Br(dst)) if dst == t));
        k.m.write();
    }

    #[test]
    fn simplify_cfg_coalesces_latch_into_header_self_loop() {
        let mut k = kit();
        let i32t = k.m.int(32);
        let (k0, k1, k4) = (k.m.i32(0), k.m.i32(1), k.m.i32(4));
        let h = k.m.new_block();
        let l = k.m.new_block();
        let exit = k.m.new_block();
        k.m.terminate(k.b, Term::Br(h));
        let iv = k.m.phi(h, i32t);
        k.m.terminate(h, Term::Br(l));
        let next = k.m.bin(l, Bin::Add, iv, k1);
        let c = k.m.cmp(l, pred::IULT, next, k4);
        k.m.terminate(l, Term::CondBr(c, h, exit));
        k.m.set_phi(iv, vec![(k0, k.b), (next, l)]);
        k.m.call(exit, k.writes, vec![next, k0]);
        k.m.terminate(exit, Term::Ret);

        k.m.optimise(ALL);
        let reached = k.m.reached();
        assert!(reached[h] && !reached[l], "latch l must coalesce into h");
        let Op::Phi(inc) = &k.m.insts[match iv {
            V::Inst(id) => id as usize,
            _ => panic!("expected phi"),
        }]
        .op
        else {
            panic!("expected phi op");
        };
        assert_eq!(inc, &[(k0, k.b), (next, h)]);
        k.m.single_latches();
        k.m.write();
    }

    #[test]
    fn simplify_cfg_ignores_unreachable_preds_fold_only_and_dead() {
        for passes in [FOLD, ALL] {
            let mut k = kit();
            let i32t = k.m.int(32);
            let (k0, k1) = (k.m.i32(0), k.m.i32(1));
            let x = k.m.call(k.b, k.reads, vec![k0, k0]);
            let c = k.m.cmp(k.b, pred::IULT, x, k1);
            let b = k.m.new_block();
            let u1 = k.m.new_block();
            let u2 = k.m.new_block();
            k.m.terminate(k.b, Term::Br(b));
            let p = k.m.phi(b, i32t);
            k.m.set_phi(p, vec![(x, k.b)]);
            k.m.call(b, k.writes, vec![p, k0]);
            k.m.terminate(b, Term::Ret);
            // Unreachable cycle referencing `p` and branching into `b`.
            let bt = k.m.bool(true);
            let uc = k.m.bin(u1, Bin::Xor, c, bt);
            let _ = k.m.bin(u1, Bin::Add, p, k1);
            k.m.terminate(u1, Term::CondBr(uc, u2, b));
            k.m.terminate(u2, Term::Br(u1));

            k.m.optimise(passes);
            k.m.write();
        }
    }

    #[test]
    fn simplify_cfg_preserves_dedicated_loop_exit() {
        let mut k = kit();
        let i32t = k.m.int(32);
        let (k0, k1, k4) = (k.m.i32(0), k.m.i32(1), k.m.i32(4));
        let init_v = k.m.call(k.b, k.reads, vec![k0, k0]);
        let init_c = k.m.cmp(k.b, pred::IULT, init_v, k4);
        let h = k.m.new_block();
        let exit_edge = k.m.new_block();
        let other_arm = k.m.new_block();
        let multi_exit = k.m.new_block();
        k.m.terminate(k.b, Term::CondBr(init_c, h, other_arm));
        let iv = k.m.phi(h, i32t);
        let next = k.m.bin(h, Bin::Add, iv, k1);
        let cont = k.m.cmp(h, pred::IULT, next, k4);
        k.m.terminate(h, Term::CondBr(cont, h, exit_edge));
        k.m.set_phi(iv, vec![(k0, k.b), (next, h)]);
        k.m.terminate(exit_edge, Term::Br(multi_exit));
        k.m.call(other_arm, k.writes, vec![init_v, k1]);
        k.m.terminate(other_arm, Term::Br(multi_exit));
        k.m.call(multi_exit, k.writes, vec![init_v, k0]);
        k.m.terminate(multi_exit, Term::Ret);

        k.m.optimise(ALL);
        let reached = k.m.reached();
        assert!(reached[exit_edge], "dedicated loop exit edge must be preserved");
        assert!(matches!(k.m.blocks[h].term, Some(Term::CondBr(_, back, ex)) if back == h && ex == exit_edge));
        k.m.write();
    }

    #[test]
    fn simplify_cfg_no_shared_latch_created() {
        let mut k = kit();
        let i32t = k.m.int(32);
        let (k0, k1, k4) = (k.m.i32(0), k.m.i32(1), k.m.i32(4));
        let h_out = k.m.new_block();
        let h_in = k.m.new_block();
        let l_out = k.m.new_block();
        let exit = k.m.new_block();
        k.m.terminate(k.b, Term::Br(h_out));

        let iv_out = k.m.phi(h_out, i32t);
        let next_out = k.m.bin(h_out, Bin::Add, iv_out, k1);
        let cond_out = k.m.cmp(h_out, pred::IULT, next_out, k4);
        k.m.terminate(h_out, Term::CondBr(cond_out, h_in, exit));
        k.m.set_phi(iv_out, vec![(k0, k.b), (next_out, l_out)]);

        let iv_in = k.m.phi(h_in, i32t);
        let next_in = k.m.bin(h_in, Bin::Add, iv_in, k1);
        let cond_in = k.m.cmp(h_in, pred::IULT, next_in, k4);
        k.m.call(h_in, k.writes, vec![iv_in, iv_out]);
        k.m.terminate(h_in, Term::CondBr(cond_in, h_in, l_out));
        k.m.set_phi(iv_in, vec![(k0, h_out), (next_in, h_in)]);

        k.m.terminate(l_out, Term::Br(h_out));
        k.m.call(exit, k.writes, vec![next_out, k0]);
        k.m.terminate(exit, Term::Ret);

        k.m.optimise(ALL);
        k.m.single_latches();
        let reached = k.m.reached();
        // Ensure no single block branches back to both h_out and h_in.
        for (b, blk) in k.m.blocks.iter().enumerate() {
            if !reached[b] {
                continue;
            }
            if let Some(Term::CondBr(_, t, f)) = blk.term {
                assert!(
                    !((t == h_in && f == h_out) || (t == h_out && f == h_in)),
                    "block {b} must not share a latch for both loops"
                );
            }
        }
        k.m.write();
    }

    #[test]
    fn optimise_final_dce_runs_after_last_cfg_change() {
        let mut k = kit();
        let (k0, k1) = (k.m.i32(0), k.m.i32(1));
        let dead_arg = k.m.call(k.b, k.reads, vec![k0, k0]);
        let cmp = k.m.cmp(k.b, pred::IULT, dead_arg, k1);
        let e1 = k.m.new_block();
        let e2 = k.m.new_block();
        let exit = k.m.new_block();
        k.m.terminate(k.b, Term::CondBr(cmp, e1, e2));
        k.m.terminate(e1, Term::Br(exit));
        k.m.terminate(e2, Term::Br(exit));
        k.m.call(exit, k.writes, vec![k0, k1]);
        k.m.terminate(exit, Term::Ret);

        k.m.optimise(ALL);
        assert!(matches!(k.m.blocks[k.b].term, Some(Term::Ret)));
        assert_eq!(stores(&k.m, k.b), [[k0, k1]]);
        assert!(
            !k.m.funcs.iter().any(|f| f.name == "dx.op.bufferLoad.i32"),
            "now-unused ReadOnly declaration must be dropped after final DCE"
        );
        k.m.write();
    }

    #[test]
    fn optimise_single_pass_flags_do_not_panic() {
        for flag in [DEAD, FOLD, INT_RANGE, GUARDS, IDIOMS, LICM, FIRST, 0] {
            let mut m = build_random_module(7);
            m.optimise(flag);
            m.write();
        }
    }

    #[test]
    fn optimise_is_idempotent_with_cfg_simplification() {
        for seed in 0..30u64 {
            let mut m = build_random_module(seed);
            m.optimise(ALL);
            let b1 = m.write();
            m.optimise(ALL);
            let b2 = m.write();
            assert_eq!(b1, b2, "optimise(ALL) not idempotent on seed {seed}");
        }
    }

    #[test]
    fn loads_lanes_reuse_after_coalesce_but_not_across_join() {
        let build_wave_kit = || {
            let mut k = kit();
            let i1 = k.m.int(1);
            let i32t = k.m.int(32);
            let wty = k.m.func_ty(i1, vec![i32t, i1]);
            k.m.ptr(wty);
            let wave = k.m.function("waveAnyTrue.i1", wty, Some(Attr::ReadOnly), false);
            (k, wave)
        };
        let wave_calls = |m: &Module| -> usize {
            let reached = m.reached();
            m.blocks
                .iter()
                .enumerate()
                .filter(|&(b, _)| reached[b])
                .flat_map(|(_, blk)| blk.body.iter())
                .filter(|&&i| matches!(&m.insts[i as usize].op, Op::Call(f, _) if m.funcs[*f as usize].name == "waveAnyTrue.i1"))
                .count()
        };

        // 1. Coalesced `b -> b1` allows identical wave ops to merge within the combined block.
        let (mut k, wave) = build_wave_kit();
        let (k0, k1, op101) = (k.m.i32(0), k.m.i32(1), k.m.i32(101));
        let cond_src = k.m.call(k.b, k.reads, vec![k0, k0]);
        let bcond = k.m.cmp(k.b, pred::IULT, cond_src, k1);
        let w1 = k.m.call(k.b, wave, vec![op101, bcond]);
        let b1 = k.m.new_block();
        k.m.terminate(k.b, Term::Br(b1));
        let w2 = k.m.call(b1, wave, vec![op101, bcond]);
        let s1 = k.m.select(b1, w1, k1, k0);
        let s2 = k.m.select(b1, w2, k1, k0);
        let sum = k.m.bin(b1, Bin::Add, s1, s2);
        k.m.call(b1, k.writes, vec![sum, k0]);
        k.m.terminate(b1, Term::Ret);
        k.m.optimise(ALL);
        assert_eq!(wave_calls(&k.m), 1, "wave ops must reuse once b -> b1 coalesces");
        k.m.write();

        // 2. Across a non-empty diamond join, `join` cannot reuse `b`'s wave op.
        let (mut k, wave) = build_wave_kit();
        let (k0, k1, k2, op101) = (k.m.i32(0), k.m.i32(1), k.m.i32(2), k.m.i32(101));
        let cond_src = k.m.call(k.b, k.reads, vec![k0, k0]);
        let bcond = k.m.cmp(k.b, pred::IULT, cond_src, k1);
        let w_pre = k.m.call(k.b, wave, vec![op101, bcond]);
        let (bt, bf, join) = (k.m.new_block(), k.m.new_block(), k.m.new_block());
        k.m.terminate(k.b, Term::CondBr(bcond, bt, bf));
        k.m.call(bt, k.writes, vec![k1, k0]);
        k.m.terminate(bt, Term::Br(join));
        k.m.call(bf, k.writes, vec![k2, k0]);
        k.m.terminate(bf, Term::Br(join));
        let w_join = k.m.call(join, wave, vec![op101, bcond]);
        let s_pre = k.m.select(join, w_pre, k1, k0);
        let s_join = k.m.select(join, w_join, k1, k0);
        let sum = k.m.bin(join, Bin::Add, s_pre, s_join);
        k.m.call(join, k.writes, vec![sum, k1]);
        k.m.terminate(join, Term::Ret);
        k.m.optimise(ALL);
        assert_eq!(wave_calls(&k.m), 2, "wave op in join must not reuse pre-branch wave op");
        k.m.write();
    }

    #[test]
    fn retype_float_phis_eliminates_loop_bitcasts_preserves_bits_and_validates() {
        // 1. Unit IR: i32 PHI carrying Bitcast(f32 -> i32), -0.0, denormal, and qNaN retypes to f32.
        let mut k = kit();
        let (i32t, f32t) = (k.m.int(32), k.m.float());
        let (k0, k1, k_nzero, k_denorm, k_nan) = (
            k.m.i32(0),
            k.m.i32(1),
            k.m.i32(0x8000_0000),
            k.m.i32(0x0000_0001),
            k.m.i32(0x7fc0_0001),
        );
        let init_bits = k.m.call(k.b, k.reads, vec![k0, k0]);
        let pick_nan = k.m.cmp(k.b, pred::EQ, init_bits, k0);
        let pick_denorm = k.m.cmp(k.b, pred::EQ, init_bits, k1);
        let br_nan = k.m.new_block();
        let br_other = k.m.new_block();
        let br_denorm = k.m.new_block();
        let br_nzero = k.m.new_block();
        let head = k.m.new_block();
        let exit = k.m.new_block();
        k.m.terminate(k.b, Term::CondBr(pick_nan, br_nan, br_other));
        k.m.terminate(br_other, Term::CondBr(pick_denorm, br_denorm, br_nzero));
        k.m.terminate(br_nan, Term::Br(head));
        k.m.terminate(br_denorm, Term::Br(head));
        k.m.terminate(br_nzero, Term::Br(head));

        let idx = k.m.phi(head, i32t);
        let f_phi = k.m.phi(head, i32t);
        let f_val = k.m.cast(head, Cast::Bitcast, f_phi, f32t);
        let one_f = k.m.f32(1.0f32.to_bits());
        let f_next = k.m.bin(head, Bin::Add, f_val, one_f);
        let f_next_i = k.m.cast(head, Cast::Bitcast, f_next, i32t);
        let next_idx = k.m.bin(head, Bin::Add, idx, k1);
        let more = k.m.cmp(head, pred::IULT, next_idx, k1);
        k.m.terminate(head, Term::CondBr(more, head, exit));
        k.m.set_phi(
            idx,
            vec![(k0, br_nan), (k0, br_denorm), (k0, br_nzero), (next_idx, head)],
        );
        k.m.set_phi(
            f_phi,
            vec![
                (k_nan, br_nan),
                (k_denorm, br_denorm),
                (k_nzero, br_nzero),
                (f_next_i, head),
            ],
        );

        let f_exit = k.m.cast(exit, Cast::Bitcast, f_phi, f32t);
        let f_exit_scaled = k.m.bin(exit, Bin::Add, f_exit, one_f);
        let f_exit_int = k.m.cast(exit, Cast::FpToSi, f_exit_scaled, i32t);
        let out_mix = k.m.bin(exit, Bin::Add, f_exit_int, idx);
        k.m.call(exit, k.writes, vec![k0, out_mix]);
        k.m.terminate(exit, Term::Ret);

        k.m.optimise(FOLD | DEAD);
        let V::Inst(idx_id) = idx else { unreachable!() };
        let V::Inst(f_phi_id) = f_phi else { unreachable!() };
        assert_eq!(k.m.insts[idx_id as usize].ty, i32t, "integer induction phi stays i32");
        assert_eq!(k.m.insts[f_phi_id as usize].ty, f32t, "float loop phi must retype to f32");
        let Op::Phi(inc) = &k.m.insts[f_phi_id as usize].op else {
            panic!()
        };
        let has_bits = |bits: u32| {
            inc.iter().any(|&(v, _)| match v {
                V::Const(c) => matches!(k.m.consts[c as usize].1, Const::Float(b) if b == bits),
                _ => false,
            })
        };
        assert!(has_bits(0x7fc0_0001), "qNaN payload bit pattern must be preserved");
        assert!(has_bits(0x0000_0001), "denormal bit pattern must be preserved");
        assert!(has_bits(0x8000_0000), "-0.0 bit pattern must be preserved");
        assert!(inc.iter().any(|&(v, _)| v == f_next), "backedge must take f_next directly");

        // 2. Real Shader container validated by dxil.dll.
        let mut s = crate::emit::shader::Shader::new(false);
        s.threads = Some([1, 1, 1]);
        s.user_data = 1;
        let ud = s.user_data_handle();
        let (e, si32, sf32) = (s.entry, s.t.i32, s.t.f32);
        let cbuf_ret = s.m.named_struct("dx.types.CBufRet.f32", vec![sf32; 4]);
        let (sk0, sk1, sk4) = (s.m.i32(0), s.m.i32(1), s.m.i32(4));
        let seed_cb = s.op(e, "cbufferLoadLegacy.f32", Attr::ReadOnly, cbuf_ret, 59, &[ud, sk0]);
        let seed_f = s.m.extract(e, seed_cb, 0);
        let seed_f_i = s.m.cast(e, Cast::Bitcast, seed_f, si32);
        let head_b = s.m.new_block();
        let exit_b = s.m.new_block();
        s.m.terminate(e, Term::Br(head_b));
        let i_phi = s.m.phi(head_b, si32);
        let acc_i_phi = s.m.phi(head_b, si32);
        let acc_f = s.m.cast(head_b, Cast::Bitcast, acc_i_phi, sf32);
        let half_f = s.m.f32(0.5f32.to_bits());
        let acc_next_f = s.m.bin(head_b, Bin::Add, acc_f, half_f);
        let acc_next_i = s.m.cast(head_b, Cast::Bitcast, acc_next_f, si32);
        let i_next = s.m.bin(head_b, Bin::Add, i_phi, sk1);
        let cont = s.m.cmp(head_b, pred::IULT, i_next, sk4);
        s.m.terminate(head_b, Term::CondBr(cont, head_b, exit_b));
        s.m.set_phi(i_phi, vec![(sk0, e), (i_next, head_b)]);
        s.m.set_phi(acc_i_phi, vec![(seed_f_i, e), (acc_next_i, head_b)]);
        let final_f = s.m.cast(exit_b, Cast::Bitcast, acc_i_phi, sf32);
        let uav = s.heap_handle(exit_b, sk0, false, false, (11 | 0x1000, 0));
        let undef_f = s.m.undef(sf32);
        let undef = s.m.undef(si32);
        let mask1 = k_mask(&mut s.m);
        s.op(
            exit_b,
            "rawBufferStore.f32",
            Attr::NoUnwind,
            s.t.void,
            140,
            &[uav, sk0, undef, final_f, undef_f, undef_f, undef_f, mask1, sk4],
        );
        s.m.terminate(exit_b, Term::Ret);

        let V::Inst(acc_phi_id) = acc_i_phi else { unreachable!() };
        s.m.optimise(ALL);
        assert_eq!(s.m.insts[acc_phi_id as usize].ty, sf32);
        let mut dxil = s.finish();
        #[cfg(windows)]
        if let Some(path) = crate::emit::validator::Validator::default_path() {
            let mut v = crate::emit::validator::Validator::load(Some(&path))
                .expect("Windows SDK dxil.dll validator should load");
            v.validate(&mut dxil).unwrap();
        }
    }

    fn k_mask(m: &mut Module) -> V {
        m.i8(1)
    }

    #[test]
    fn retype_float_phis_rejects_signaling_nan_bits() {
        let mut k = kit();
        let (i32t, f32t) = (k.m.int(32), k.m.float());
        let (k0, k1, k_snan, k_inf) = (
            k.m.i32(0),
            k.m.i32(1),
            k.m.i32(0x7f80_0001),
            k.m.i32(0x7f80_0000),
        );
        let sel_in = k.m.call(k.b, k.reads, vec![k0, k0]);
        let cond = k.m.cmp(k.b, pred::EQ, sel_in, k0);
        let (br_a, br_b, head, exit) = (
            k.m.new_block(),
            k.m.new_block(),
            k.m.new_block(),
            k.m.new_block(),
        );
        k.m.terminate(k.b, Term::CondBr(cond, br_a, br_b));
        k.m.terminate(br_a, Term::Br(head));
        k.m.terminate(br_b, Term::Br(head));

        let idx = k.m.phi(head, i32t);
        let snan_phi = k.m.phi(head, i32t);
        let inf_phi = k.m.phi(head, i32t);
        let one_f = k.m.f32(1.0f32.to_bits());
        let snan_f = k.m.cast(head, Cast::Bitcast, snan_phi, f32t);
        let snan_next = k.m.bin(head, Bin::Add, snan_f, one_f);
        let snan_next_i = k.m.cast(head, Cast::Bitcast, snan_next, i32t);
        let inf_f = k.m.cast(head, Cast::Bitcast, inf_phi, f32t);
        let inf_next = k.m.bin(head, Bin::Add, inf_f, one_f);
        let inf_next_i = k.m.cast(head, Cast::Bitcast, inf_next, i32t);
        let next_idx = k.m.bin(head, Bin::Add, idx, k1);
        let more = k.m.cmp(head, pred::IULT, next_idx, k1);
        k.m.terminate(head, Term::CondBr(more, head, exit));
        k.m.set_phi(idx, vec![(k0, br_a), (k0, br_b), (next_idx, head)]);
        k.m.set_phi(
            snan_phi,
            vec![(k_snan, br_a), (k_inf, br_b), (snan_next_i, head)],
        );
        k.m.set_phi(
            inf_phi,
            vec![(k_inf, br_a), (k_inf, br_b), (inf_next_i, head)],
        );

        let snan_out = k.m.cast(exit, Cast::Bitcast, snan_phi, f32t);
        let inf_out = k.m.cast(exit, Cast::Bitcast, inf_phi, f32t);
        let sum_f = k.m.bin(exit, Bin::Add, snan_out, inf_out);
        let sum_i = k.m.cast(exit, Cast::FpToUi, sum_f, i32t);
        k.m.call(exit, k.writes, vec![k0, sum_i]);
        k.m.terminate(exit, Term::Ret);

        k.m.optimise(FOLD | DEAD);
        let V::Inst(snan_id) = snan_phi else { unreachable!() };
        let V::Inst(inf_id) = inf_phi else { unreachable!() };
        assert_eq!(k.m.insts[snan_id as usize].ty, i32t, "sNaN incoming phi must remain i32");
        assert_eq!(k.m.insts[inf_id as usize].ty, f32t, "Inf incoming phi may retype to f32");
        k.m.write();
    }

    #[test]
    fn retype_float_phis_prunes_candidates_feeding_unretyped_cyclic_i32_phi() {
        let mut k = kit();
        let (i32t, f32t) = (k.m.int(32), k.m.float());
        let (k0, k1) = (k.m.i32(0), k.m.i32(1));
        let init_bits = k.m.call(k.b, k.reads, vec![k0, k0]);
        let init_f = k.m.cast(k.b, Cast::Bitcast, init_bits, f32t);
        let init_i = k.m.cast(k.b, Cast::Bitcast, init_f, i32t);

        let loop1 = k.m.new_block();
        let loop2 = k.m.new_block();
        let exit = k.m.new_block();
        k.m.terminate(k.b, Term::Br(loop1));

        let idx = k.m.phi(loop1, i32t);
        let p = k.m.phi(loop1, i32t);
        let s = k.m.phi(loop1, i32t);
        let p_f = k.m.cast(loop1, Cast::Bitcast, p, f32t);
        let one_f = k.m.f32(1.0f32.to_bits());
        let p_next_f = k.m.bin(loop1, Bin::Add, p_f, one_f);
        let p_next_i = k.m.cast(loop1, Cast::Bitcast, p_next_f, i32t);
        let next_idx = k.m.bin(loop1, Bin::Add, idx, k1);
        let more1 = k.m.cmp(loop1, pred::IULT, next_idx, k1);
        k.m.terminate(loop1, Term::CondBr(more1, loop1, loop2));
        k.m.set_phi(idx, vec![(k0, k.b), (next_idx, loop1)]);
        k.m.set_phi(p, vec![(init_i, k.b), (p_next_i, loop1)]);
        k.m.set_phi(s, vec![(init_i, k.b), (p, loop1)]);

        // Cyclic `i32` consumer PHI `q` never reaches a bitcast user, so it stays `i32`.
        // `p` feeds `q`, and `s` consumes `p`; both must be pruned so no dangling `f32`
        // edge enters `q` and no unresolved `s` input remains.
        let q = k.m.phi(loop2, i32t);
        let more2 = k.m.cmp(loop2, pred::IULT, init_bits, k1);
        k.m.set_phi(q, vec![(p, loop1), (q, loop2)]);
        k.m.terminate(loop2, Term::CondBr(more2, loop2, exit));

        let p_out = k.m.cast(exit, Cast::Bitcast, p, f32t);
        let s_out = k.m.cast(exit, Cast::Bitcast, s, f32t);
        let sum_f = k.m.bin(exit, Bin::Add, p_out, s_out);
        let sum_i = k.m.cast(exit, Cast::FpToSi, sum_f, i32t);
        k.m.call(exit, k.writes, vec![k0, sum_i]);
        k.m.terminate(exit, Term::Ret);

        assert!(!k.m.retype_float_phis());
        for phi_v in [p, s, q] {
            let V::Inst(id) = phi_v else { unreachable!() };
            let phi_ty = k.m.insts[id as usize].ty;
            assert_eq!(phi_ty, i32t, "PHI {id} must stay i32");
            let Op::Phi(inc) = &k.m.insts[id as usize].op else {
                panic!()
            };
            for &(v, _) in inc {
                assert_eq!(
                    k.m.type_of(v),
                    phi_ty,
                    "PHI {id} incoming {v:?} must match PHI type"
                );
            }
        }
        k.m.write();
    }

    #[test]
    fn retype_float_phis_rejects_negative_and_max_payload_snan() {
        let mut k = kit();
        let (i32t, f32t) = (k.m.int(32), k.m.float());
        let (k0, k1, one_f) = (k.m.i32(0), k.m.i32(1), k.m.f32(1.0f32.to_bits()));
        let (k_nsnan, k_msnan, k_qnan, k_ninf, k_ndenorm) = (
            k.m.i32(0xff80_0001),
            k.m.i32(0x7fbf_ffff),
            k.m.i32(0xffc0_0001),
            k.m.i32(0xff80_0000),
            k.m.i32(0x8000_0001),
        );
        let sel = k.m.call(k.b, k.reads, vec![k0, k0]);
        let c1 = k.m.cmp(k.b, pred::EQ, sel, k0);
        let b1 = k.m.new_block();
        let b2 = k.m.new_block();
        let head = k.m.new_block();
        let exit = k.m.new_block();
        k.m.terminate(k.b, Term::CondBr(c1, b1, b2));
        k.m.terminate(b1, Term::Br(head));
        k.m.terminate(b2, Term::Br(head));

        let idx = k.m.phi(head, i32t);
        let next_idx = k.m.bin(head, Bin::Add, idx, k1);
        let more = k.m.cmp(head, pred::IULT, next_idx, k1);
        k.m.set_phi(idx, vec![(k0, b1), (k0, b2), (next_idx, head)]);

        let make_loop_phi = |m: &mut Module, init_a: V, init_b: V| {
            let p = m.phi(head, i32t);
            let pf = m.cast(head, Cast::Bitcast, p, f32t);
            let next_f = m.bin(head, Bin::Add, pf, one_f);
            let next_i = m.cast(head, Cast::Bitcast, next_f, i32t);
            m.set_phi(p, vec![(init_a, b1), (init_b, b2), (next_i, head)]);
            (p, m.cast(exit, Cast::Bitcast, p, f32t))
        };

        let (p_nsnan, u_nsnan) = make_loop_phi(&mut k.m, k_nsnan, k_ninf);
        let (p_msnan, u_msnan) = make_loop_phi(&mut k.m, k_msnan, k_ninf);
        let (p_ok, u_ok) = make_loop_phi(&mut k.m, k_qnan, k_ninf);
        let (p_nd, u_nd) = make_loop_phi(&mut k.m, k_ndenorm, k_qnan);
        k.m.terminate(head, Term::CondBr(more, head, exit));

        let s1 = k.m.bin(exit, Bin::Add, u_nsnan, u_msnan);
        let s2 = k.m.bin(exit, Bin::Add, u_ok, u_nd);
        let sum = k.m.bin(exit, Bin::Add, s1, s2);
        let out_i = k.m.cast(exit, Cast::Bitcast, sum, i32t);
        k.m.call(exit, k.writes, vec![k0, out_i]);
        k.m.terminate(exit, Term::Ret);

        assert!(k.m.retype_float_phis());
        let ty_of = |v: V| -> Ty { k.m.type_of(v) };
        assert_eq!(ty_of(p_nsnan), i32t, "negative sNaN 0xff80_0001 must stay i32");
        assert_eq!(ty_of(p_msnan), i32t, "max-payload sNaN 0x7fbf_ffff must stay i32");
        assert_eq!(ty_of(p_ok), f32t, "0xffc0_0001 / 0xff80_0000 must retype to f32");
        assert_eq!(ty_of(p_nd), f32t, "0x8000_0001 / 0xffc0_0001 must retype to f32");

        let float_bits_in_phi = |phi: V| -> Vec<u32> {
            let V::Inst(id) = phi else { unreachable!() };
            let Op::Phi(inc) = &k.m.insts[id as usize].op else {
                panic!()
            };
            inc.iter()
                .filter_map(|&(v, _)| match v {
                    V::Const(c) => match k.m.consts[c as usize].1 {
                        Const::Float(b) => Some(b),
                        _ => None,
                    },
                    _ => None,
                })
                .collect()
        };
        assert_eq!(float_bits_in_phi(p_ok), vec![0xffc0_0001, 0xff80_0000]);
        assert_eq!(float_bits_in_phi(p_nd), vec![0x8000_0001, 0xffc0_0001]);
        k.m.write();
    }

    #[test]
    fn retype_float_phis_swapped_header_phis() {
        let mut results: Vec<[bool; 2]> = Vec::new();
        for p_first in [true, false] {
            let mut k = kit();
            let (i32t, f32t) = (k.m.int(32), k.m.float());
            let (k0, k1) = (k.m.i32(0), k.m.i32(1));
            let ra = k.m.call(k.b, k.reads, vec![k0, k0]);
            let rb = k.m.call(k.b, k.reads, vec![k0, k1]);
            let fa = k.m.cast(k.b, Cast::SiToFp, ra, f32t);
            let fb = k.m.cast(k.b, Cast::SiToFp, rb, f32t);
            let ba = k.m.cast(k.b, Cast::Bitcast, fa, i32t);
            let bb = k.m.cast(k.b, Cast::Bitcast, fb, i32t);
            let l = k.m.new_block();
            let exit = k.m.new_block();
            k.m.terminate(k.b, Term::Br(l));

            let (p, q) = if p_first {
                (k.m.phi(l, i32t), k.m.phi(l, i32t))
            } else {
                let q = k.m.phi(l, i32t);
                let p = k.m.phi(l, i32t);
                (p, q)
            };
            k.m.set_phi(p, vec![(ba, k.b), (q, l)]);
            k.m.set_phi(q, vec![(bb, k.b), (p, l)]);
            let pf = k.m.cast(l, Cast::Bitcast, p, f32t);
            let qf = k.m.cast(l, Cast::Bitcast, q, f32t);
            let cnt = k.m.call(l, k.reads, vec![k1, k0]);
            let cont = k.m.cmp(l, pred::NE, cnt, k0);
            k.m.terminate(l, Term::CondBr(cont, l, exit));
            let sum = k.m.bin(exit, Bin::Add, pf, qf);
            let sum_i = k.m.cast(exit, Cast::Bitcast, sum, i32t);
            k.m.call(exit, k.writes, vec![k0, sum_i]);
            k.m.terminate(exit, Term::Ret);

            assert!(k.m.retype_float_phis());
            for phi in [p, q] {
                let V::Inst(id) = phi else { unreachable!() };
                assert_eq!(k.m.insts[id as usize].ty, f32t);
                let Op::Phi(inc) = &k.m.insts[id as usize].op else {
                    panic!()
                };
                for &(v, _) in inc {
                    assert_eq!(k.m.type_of(v), f32t);
                }
            }
            k.m.write();
            results.push([k.m.type_of(p) == f32t, k.m.type_of(q) == f32t]);
        }
        assert_eq!(results[0], [true, true]);
        assert_eq!(results[0], results[1]);
    }

    #[test]
    fn retype_float_phis_duplicate_pred_entries_stay_identical() {
        let mut k = kit();
        let (i32t, f32t) = (k.m.int(32), k.m.float());
        let (k0, k_const, k_undef) = (k.m.i32(0), k.m.i32(0x3f80_0000), k.m.undef(i32t));
        let r = k.m.call(k.b, k.reads, vec![k0, k0]);
        let cond = k.m.cmp(k.b, pred::NE, r, k0);
        let h = k.m.new_block();
        k.m.terminate(k.b, Term::CondBr(cond, h, h));

        let p_const = k.m.phi(h, i32t);
        let p_undef = k.m.phi(h, i32t);
        k.m.set_phi(p_const, vec![(k_const, k.b), (k_const, k.b)]);
        k.m.set_phi(p_undef, vec![(k_undef, k.b), (k_undef, k.b)]);
        let f1 = k.m.cast(h, Cast::Bitcast, p_const, f32t);
        let f2 = k.m.cast(h, Cast::Bitcast, p_undef, f32t);
        let sum = k.m.bin(h, Bin::Add, f1, f2);
        let sum_i = k.m.cast(h, Cast::Bitcast, sum, i32t);
        k.m.call(h, k.writes, vec![k0, sum_i]);
        k.m.terminate(h, Term::Ret);

        assert!(k.m.retype_float_phis());
        for phi in [p_const, p_undef] {
            let V::Inst(id) = phi else { unreachable!() };
            assert_eq!(k.m.insts[id as usize].ty, f32t);
            let Op::Phi(inc) = &k.m.insts[id as usize].op else {
                panic!()
            };
            assert_eq!(inc.len(), 2);
            assert_eq!(inc[0], inc[1], "duplicate pred entries must stay identical V");
        }
        k.m.write();
    }

    #[test]
    fn retype_float_phis_idempotent_and_no_f32_type() {
        // 1. i32-only module (no float type registered) returns false cleanly.
        let mut k = kit();
        let i32t = k.m.int(32);
        let k0 = k.m.i32(0);
        let r = k.m.call(k.b, k.reads, vec![k0, k0]);
        let h = k.m.new_block();
        k.m.terminate(k.b, Term::Br(h));
        let p = k.m.phi(h, i32t);
        k.m.set_phi(p, vec![(r, k.b)]);
        k.m.call(h, k.writes, vec![k0, p]);
        k.m.terminate(h, Term::Ret);
        assert!(!k.m.retype_float_phis());
        k.m.write();

        // 2. Second call after retype returns false.
        let mut k2 = kit();
        let (i32t, f32t) = (k2.m.int(32), k2.m.float());
        let (k0, kf) = (k2.m.i32(0), k2.m.f32(1.0f32.to_bits()));
        let r = k2.m.call(k2.b, k2.reads, vec![k0, k0]);
        let rf = k2.m.cast(k2.b, Cast::SiToFp, r, f32t);
        let rbi = k2.m.cast(k2.b, Cast::Bitcast, rf, i32t);
        let br_f = k2.m.cmp(k2.b, pred::NE, r, k0);
        let (b1, b2, j) = (k2.m.new_block(), k2.m.new_block(), k2.m.new_block());
        k2.m.terminate(k2.b, Term::CondBr(br_f, b1, b2));
        k2.m.terminate(b1, Term::Br(j));
        k2.m.terminate(b2, Term::Br(j));
        let phi = k2.m.phi(j, i32t);
        let one_bits = k2.m.i32(0x3f80_0000);
        k2.m.set_phi(phi, vec![(rbi, b1), (one_bits, b2)]);
        let used = k2.m.cast(j, Cast::Bitcast, phi, f32t);
        let sum = k2.m.bin(j, Bin::Add, used, kf);
        let sum_i = k2.m.cast(j, Cast::Bitcast, sum, i32t);
        k2.m.call(j, k2.writes, vec![k0, sum_i]);
        k2.m.terminate(j, Term::Ret);
        assert!(k2.m.retype_float_phis());
        assert!(!k2.m.retype_float_phis(), "second retype call must return false");
        k2.m.write();
    }

    #[test]
    fn bitcast_select_fold() {
        // 1. Fold `bitcast(select(c, bc(fa), undef_i)) -> select(c, fa, undef_f)`.
        let mut k = kit();
        let (i32t, f32t) = (k.m.int(32), k.m.float());
        let k0 = k.m.i32(0);
        let r = k.m.call(k.b, k.reads, vec![k0, k0]);
        let cond = k.m.cmp(k.b, pred::NE, r, k0);
        let fa = k.m.cast(k.b, Cast::SiToFp, r, f32t);
        let bc_fa = k.m.cast(k.b, Cast::Bitcast, fa, i32t);
        let undef_i = k.m.undef(i32t);
        let sel = k.m.select(k.b, cond, bc_fa, undef_i);
        let bc_sel = k.m.cast(k.b, Cast::Bitcast, sel, f32t);
        let out_i = k.m.cast(k.b, Cast::FpToSi, bc_sel, i32t);
        k.m.call(k.b, k.writes, vec![k0, out_i]);
        k.m.terminate(k.b, Term::Ret);

        let V::Inst(sel_id) = bc_sel else { unreachable!() };
        k.m.optimise(FOLD | DEAD);
        assert!(matches!(
            k.m.insts[sel_id as usize].op,
            Op::Select(c, a, b) if c == cond && a == fa && matches!(b, V::Const(ci) if k.m.consts[ci as usize] == (f32t, Const::Undef))
        ));
        k.m.write();

        // 2. sNaN on second arm must refuse the fold WITHOUT leaking constants into `m.consts` from the first arm.
        let mut k2 = kit();
        let (i32t, f32t) = (k2.m.int(32), k2.m.float());
        let (k0, k_one_bits, k_snan) = (k2.m.i32(0), k2.m.i32(0x3f80_0000), k2.m.i32(0x7f80_0001));
        let r = k2.m.call(k2.b, k2.reads, vec![k0, k0]);
        let cond = k2.m.cmp(k2.b, pred::NE, r, k0);
        let sel = k2.m.select(k2.b, cond, k_one_bits, k_snan);
        let bc_sel = k2.m.cast(k2.b, Cast::Bitcast, sel, f32t);
        let out_i = k2.m.cast(k2.b, Cast::FpToSi, bc_sel, i32t);
        k2.m.call(k2.b, k2.writes, vec![k0, out_i]);
        k2.m.terminate(k2.b, Term::Ret);

        let consts_before = k2.m.consts.len();
        let mut changed = false;
        let V::Inst(bc_id) = bc_sel else { unreachable!() };
        assert_eq!(k2.m.simplify(bc_id, &mut changed), None);
        assert!(!changed, "sNaN second arm must not fold");
        assert_eq!(
            k2.m.consts.len(),
            consts_before,
            "failed select-bitcast fold must not leak first-arm f32 constant"
        );
    }

    #[test]
    fn umin_folding_and_blackwell_hang_guard_safety() {
        let mut k = kit();
        let i32t = k.m.int(32);
        let umin_ty = k.m.func_ty(i32t, vec![i32t, i32t, i32t]);
        k.m.ptr(umin_ty);
        let umin_fn = k.m.function("dx.op.binary.i32", umin_ty, Some(Attr::ReadNone), false);
        let op40 = k.m.i32(40);
        let k0 = k.m.i32(0);
        let k1 = k.m.i32(1);
        let x = k.m.call(k.b, k.reads, vec![k0, k0]);
        let y = k.m.call(k.b, k.reads, vec![k0, k1]);

        let umin = |m: &mut Module, a: V, b: V| m.call(k.b, umin_fn, vec![op40, a, b]);

        // 1. UMin(const_a, const_b) -> min(a, b)
        let k500 = k.m.i32(500);
        let k100 = k.m.i32(100);
        let c_fold = umin(&mut k.m, k500, k100);

        // 2. UMin(UMin(x, 606782), 999999) -> UMin(x, 606782)
        let k606 = k.m.i32(606_782);
        let k999 = k.m.i32(999_999);
        let u1 = umin(&mut k.m, x, k606);
        let u1_outer = umin(&mut k.m, u1, k999);

        // 3. UMin(UMin(y, 999999), 606782) -> UMin(y, 606782) (inner dropped)
        let u2 = umin(&mut k.m, y, k999);
        let u2_outer = umin(&mut k.m, u2, k606);

        // 4. Provably in-range t252 offset: UMin((x >> 5) << 2, 0x7fffffc0) -> (x >> 5) << 2
        let guard = k.m.i32(0x7fff_ffc0);
        let k5 = k.m.i32(5);
        let k2 = k.m.i32(2);
        let sh5 = k.m.bin(k.b, Bin::LShr, x, k5);
        let t252_byte = k.m.bin(k.b, Bin::Shl, sh5, k2);
        let t252_clamped = umin(&mut k.m, t252_byte, guard);

        // 5. Provably in-range t253 offset: UMin(UMin(x, 2097151) << 2, 0x7fffffc0) -> UMin(x, 2097151) << 2
        let k2m = k.m.i32(2_097_151);
        let slot = umin(&mut k.m, x, k2m);
        let t253_byte = k.m.bin(k.b, Bin::Shl, slot, k2);
        let t253_clamped = umin(&mut k.m, t253_byte, guard);

        // 6. ZExt(i1) and Select of masked values <= guard
        let cmp = k.m.cmp(k.b, pred::NE, x, k0);
        let zx = k.m.cast(k.b, Cast::ZExt, cmp, i32t);
        let k32 = k.m.i32(32);
        let zx_clamped = umin(&mut k.m, zx, k32);

        // 7. NEGATIVE / BLACKWELL HANG-GUARD TESTS: MUST NOT BE REMOVED!
        let k4 = k.m.i32(4);
        // 7a. Unproven dynamic x
        let keep_dyn = umin(&mut k.m, x, guard);
        // 7b. `in_heap` `entry << 4` (unbounded shift)
        let sh4 = k.m.bin(k.b, Bin::Shl, x, k4);
        let keep_sh4 = umin(&mut k.m, sh4, guard);
        // 7c. `(x & 0x07FF_FFFF) << 4`: max is 0x7FFF_FFF0 > 0x7FFF_FFC0!
        let m27 = k.m.i32(0x07ff_ffff);
        let masked27 = k.m.bin(k.b, Bin::And, x, m27);
        let sh4_27 = k.m.bin(k.b, Bin::Shl, masked27, k4);
        let keep_27 = umin(&mut k.m, sh4_27, guard);
        // 7d. `x + 4` (can wrap past 2^32!)
        let add4 = k.m.bin(k.b, Bin::Add, x, k4);
        let keep_add4 = umin(&mut k.m, add4, guard);

        // Keep all results live via writes.
        let mut sink = c_fold;
        for v in [
            u1_outer,
            u2_outer,
            t252_clamped,
            t253_clamped,
            zx_clamped,
            keep_dyn,
            keep_sh4,
            keep_27,
            keep_add4,
        ] {
            sink = k.m.bin(k.b, Bin::Add, sink, v);
        }
        k.m.call(k.b, k.writes, vec![k0, sink]);
        k.m.terminate(k.b, Term::Ret);

        k.m.optimise(FOLD | REUSE | DEAD);

        // Count remaining UMin calls:
        // Kept: u1 (x, 606782), u2_outer (y, 606782), slot (x, 2097151),
        //       keep_dyn, keep_sh4, keep_27, keep_add4 = 7 UMin calls total!
        // Folded away: c_fold, u1_outer, u2 (inner), t252_clamped, t253_clamped, zx_clamped = 6 removed!
        let umin_calls: Vec<(V, V)> = k.m.blocks[k.b]
            .body
            .iter()
            .filter_map(|&id| match &k.m.insts[id as usize].op {
                Op::Call(f, args) => k.m.umin_args(*f, args),
                _ => None,
            })
            .collect();
        assert_eq!(
            umin_calls.len(),
            7,
            "expected exactly 7 remaining UMin calls (3 inner clamps + 4 hang guards), got {umin_calls:?}"
        );
        // Confirm all 4 Blackwell 0x7fffffc0 hang guards on unproven offsets survived!
        let guard_calls = umin_calls
            .iter()
            .filter(|&&(_, b)| k.m.int_k(b) == Some((32, 0x7fff_ffc0)))
            .count();
        assert_eq!(
            guard_calls, 4,
            "all 4 unproven 0x7fffffc0 hang guards must be preserved, got {umin_calls:?}"
        );
        // Confirm no 999_999 clamp survived.
        assert!(
            !umin_calls
                .iter()
                .any(|&(_, b)| k.m.int_k(b) == Some((32, 999_999))),
            "outer redundant 999999 clamp must be folded away"
        );
        k.m.write();
    }

    #[test]
    fn s1b_slot_memory_fixed_cse_across_store() {
        let mut m = Module::default();
        let void = m.void();
        let i1t = m.int(1);
        let i8t = m.int(8);
        let i32t = m.int(32);
        let bind_ty = m.named_struct("dx.types.ResBind", vec![i32t, i32t, i32t, i8t]);
        let props_ty = m.named_struct("dx.types.ResourceProperties", vec![i32t, i32t]);
        let ptr_i8 = m.ptr(i8t);
        let handle_ty = m.named_struct("dx.types.Handle", vec![ptr_i8]);
        let res_ret = m.named_struct("dx.types.ResRet.i32", vec![i32t, i32t, i32t, i32t, i32t]);

        let main_ty = m.func_ty(void, vec![]);
        m.ptr(main_ty);
        m.function("main", main_ty, None, true);

        let f_bind_ty = m.func_ty(handle_ty, vec![i32t, bind_ty, i32t, i1t]);
        m.ptr(f_bind_ty);
        let f_bind =
            m.function("dx.op.createHandleFromBinding", f_bind_ty, Some(Attr::ReadNone), false);
        let f_ann_ty = m.func_ty(handle_ty, vec![i32t, handle_ty, props_ty]);
        m.ptr(f_ann_ty);
        let f_ann = m.function("dx.op.annotateHandle", f_ann_ty, Some(Attr::ReadNone), false);
        let f_load_ty = m.func_ty(res_ret, vec![i32t, handle_ty, i32t, i32t, i8t, i32t]);
        m.ptr(f_load_ty);
        let f_load = m.function("dx.op.rawBufferLoad.i32", f_load_ty, Some(Attr::ReadOnly), false);
        let f_store_ty =
            m.func_ty(void, vec![i32t, handle_ty, i32t, i32t, i32t, i32t, i32t, i32t, i8t, i32t]);
        m.ptr(f_store_ty);
        let f_store =
            m.function("dx.op.rawBufferStore.i32", f_store_ty, Some(Attr::NoUnwind), false);

        let b = m.new_block();
        let slot_mem = m.i32(u32::from(SLOT_MEMORY));
        let space = m.i32(ROOT_CBV_SPACE);
        let srv_cls = m.i8(0);
        let uav_cls = m.i8(1);
        let c0 = m.i32(0);
        let c1 = m.i32(1);
        let c4 = m.i32(4);
        let c11 = m.i32(11);
        let bind_mem = m.aggregate(bind_ty, &[slot_mem, slot_mem, space, srv_cls]);
        let bind_uav = m.aggregate(bind_ty, &[c1, c1, space, uav_cls]);
        let props = m.aggregate(props_ty, &[c11, c0]);
        let b_false = m.bool(false);
        let op_bind = m.i32(217);
        let op_ann = m.i32(216);
        let op_load = m.i32(139);
        let op_store = m.i32(140);
        let undef = m.undef(i32t);
        let mask15 = m.i8(15);

        let h_mem_raw = m.call(b, f_bind, vec![op_bind, bind_mem, slot_mem, b_false]);
        let h_mem = m.call(b, f_ann, vec![op_ann, h_mem_raw, props]);
        let h_uav_raw = m.call(b, f_bind, vec![op_bind, bind_uav, c1, b_false]);
        let h_uav = m.call(b, f_ann, vec![op_ann, h_uav_raw, props]);

        let r1 = m.call(b, f_load, vec![op_load, h_mem, c0, undef, mask15, c4]);
        let v1 = m.extract(b, r1, 0);
        m.call(b, f_store, vec![op_store, h_uav, c0, undef, v1, v1, v1, v1, mask15, c4]);
        let r2 = m.call(b, f_load, vec![op_load, h_mem, c0, undef, mask15, c4]);
        let v2 = m.extract(b, r2, 0);
        let sum = m.bin(b, Bin::Add, v1, v2);
        m.call(b, f_store, vec![op_store, h_uav, c4, undef, sum, sum, sum, sum, mask15, c4]);
        m.terminate(b, Term::Ret);

        m.optimise(FIXED | REUSE | DEAD);
        let mem_loads = m.blocks[b]
            .body
            .iter()
            .filter(|&&id| matches!(m.insts[id as usize].op, Op::Call(f, _) if m.funcs[f as usize].name == "dx.op.rawBufferLoad.i32"))
            .count();
        assert_eq!(mem_loads, 1, "SLOT_MEMORY (t254) loads must CSE across buffer stores under FIXED");
        m.write();
    }

    #[test]
    fn s2_select_i1_collapse_algebra_and_learn_select() {
        // 1. select i1 collapse, CondBr inversion, xor/and/or identities, pow2 udiv/urem.
        let mut k = kit();
        let i1t = k.m.int(1);
        let (k0, k1, k2, k8, k16) = (k.m.i32(0), k.m.i32(1), k.m.i32(2), k.m.i32(8), k.m.i32(16));
        let (bt, bf, bu) = (k.m.bool(true), k.m.bool(false), k.m.undef(i1t));
        let x = k.m.call(k.b, k.reads, vec![k0, k0]);
        let y = k.m.call(k.b, k.reads, vec![k0, k1]);
        let z = k.m.call(k.b, k.reads, vec![k1, k0]);
        let c = k.m.cmp(k.b, pred::NE, x, k0);
        let t = k.m.cmp(k.b, pred::NE, y, k0);
        let f = k.m.cmp(k.b, pred::NE, z, k0);

        let s_not = k.m.select(k.b, c, bf, bt);
        let s_and = k.m.select(k.b, c, t, bf);
        let s_or = k.m.select(k.b, c, bt, f);
        let s_undef = k.m.select(k.b, c, bu, bf);
        let s_inv = k.m.select(k.b, s_not, x, y);
        let x_dbl = k.m.bin(k.b, Bin::Xor, s_not, bt);
        let a_abs = k.m.bin(k.b, Bin::And, c, s_and);
        let a_comp = k.m.bin(k.b, Bin::And, c, s_not);
        let udiv8 = k.m.bin(k.b, Bin::UDiv, x, k8);
        let urem16 = k.m.bin(k.b, Bin::URem, x, k16);

        let pick_dbl = k.m.select(k.b, x_dbl, k1, k0);
        let pick_abs = k.m.select(k.b, a_abs, k1, k0);
        let pick_comp = k.m.select(k.b, a_comp, k1, k2);
        let pick_or = k.m.select(k.b, s_or, k1, k0);
        let pick_undef = k.m.select(k.b, s_undef, k1, k0);
        k.m.call(k.b, k.writes, vec![s_inv, udiv8]);
        k.m.call(k.b, k.writes, vec![urem16, pick_dbl]);
        k.m.call(k.b, k.writes, vec![pick_abs, pick_comp]);
        k.m.call(k.b, k.writes, vec![pick_or, pick_undef]);

        let b_then = k.m.new_block();
        let b_else = k.m.new_block();
        k.m.terminate(k.b, Term::CondBr(s_not, b_then, b_else));
        k.m.call(b_then, k.writes, vec![k1, k0]);
        k.m.terminate(b_then, Term::Ret);
        k.m.call(b_else, k.writes, vec![k2, k0]);
        k.m.terminate(b_else, Term::Ret);

        k.m.optimise(FOLD | REUSE | FACTS | DEAD);

        let inst_op = |v: V| -> &Op {
            let V::Inst(id) = v else { panic!("expected inst") };
            &k.m.insts[id as usize].op
        };
        assert!(matches!(inst_op(s_and), Op::Bin(Bin::And, a, b) if *a == c && *b == t));
        assert!(matches!(inst_op(s_or), Op::Bin(Bin::Or, a, b) if *a == c && *b == f));
        assert!(
            matches!(inst_op(s_undef), Op::Select(cond, a, b) if *cond == c && *a == bu && *b == bf),
            "select(c, undef, false) must NOT be rewritten to and"
        );
        assert!(
            matches!(inst_op(s_inv), Op::Select(cond, a, b) if *cond == c && *a == y && *b == x),
            "select(xor(c, true), x, y) must invert to select(c, y, x)"
        );
        assert!(
            matches!(inst_op(udiv8), Op::Bin(Bin::LShr, a, s) if *a == x && k.m.int_k(*s) == Some((32, 3))),
            "udiv by 8 must fold to lshr by 3"
        );
        assert!(
            matches!(inst_op(urem16), Op::Bin(Bin::And, a, m) if *a == x && k.m.int_k(*m) == Some((32, 15))),
            "urem by 16 must fold to and with 15"
        );
        assert!(
            matches!(inst_op(pick_dbl), Op::Select(cond, ..) if *cond == c),
            "xor(xor(c, true), true) must collapse to c"
        );
        assert!(
            matches!(inst_op(pick_abs), Op::Select(cond, ..) if *cond == s_and),
            "and(c, and(c, t)) must collapse to inner and"
        );
        assert_eq!(stores(&k.m, k.b)[2][1], k2, "and(c, xor(c, true)) must fold to false -> k2");
        assert!(
            matches!(k.m.blocks[k.b].term, Some(Term::CondBr(cond, a, b)) if cond == c && a == b_else && b == b_then),
            "CondBr(xor(c, true), t, f) must invert to CondBr(c, f, t)"
        );
        k.m.write();

        // 2. learn(Op::Select) with FACTS only (no FOLD rewriting Select -> And/Or).
        let mut k2_kit = kit();
        let (z0, z1, z2) = (k2_kit.m.i32(0), k2_kit.m.i32(1), k2_kit.m.i32(2));
        let (y_true, y_false) = (k2_kit.m.bool(true), k2_kit.m.bool(false));
        let a = k2_kit.m.call(k2_kit.b, k2_kit.reads, vec![z0, z0]);
        let b_val = k2_kit.m.call(k2_kit.b, k2_kit.reads, vec![z0, z1]);
        let c1 = k2_kit.m.cmp(k2_kit.b, pred::NE, a, z0);
        let t1 = k2_kit.m.cmp(k2_kit.b, pred::NE, b_val, z0);
        // select(c1, t1, false): holds == true forces c1 = true and t1 = true;
        // holds == false forces NEITHER.
        let sel_and = k2_kit.m.select(k2_kit.b, c1, t1, y_false);
        let b_true = k2_kit.m.new_block();
        let b_false = k2_kit.m.new_block();
        k2_kit.m.terminate(k2_kit.b, Term::CondBr(sel_and, b_true, b_false));

        let use_c_in_true = k2_kit.m.select(b_true, c1, z1, z0);
        let use_t_in_true = k2_kit.m.select(b_true, t1, z2, z0);
        k2_kit.m.call(b_true, k2_kit.writes, vec![use_c_in_true, use_t_in_true]);
        k2_kit.m.terminate(b_true, Term::Ret);

        let use_c_in_false = k2_kit.m.select(b_false, c1, z1, z0);
        // Also test holds == false on select(c1, true, t1) -> forces c1 = false and t1 = false.
        let sel_or = k2_kit.m.select(b_false, c1, y_true, t1);
        let b_or_t = k2_kit.m.new_block();
        let b_or_f = k2_kit.m.new_block();
        k2_kit.m.call(b_false, k2_kit.writes, vec![use_c_in_false, z0]);
        k2_kit.m.terminate(b_false, Term::CondBr(sel_or, b_or_t, b_or_f));

        let use_c_or_t = k2_kit.m.select(b_or_t, c1, z1, z0);
        k2_kit.m.call(b_or_t, k2_kit.writes, vec![use_c_or_t, z1]);
        k2_kit.m.terminate(b_or_t, Term::Ret);

        let use_c_or_f = k2_kit.m.select(b_or_f, c1, z1, z0);
        let use_t_or_f = k2_kit.m.select(b_or_f, t1, z2, z0);
        k2_kit.m.call(b_or_f, k2_kit.writes, vec![use_c_or_f, use_t_or_f]);
        k2_kit.m.terminate(b_or_f, Term::Ret);

        k2_kit.m.optimise(FACTS | DEAD);
        let sel_cond = |v: V| -> V {
            let V::Inst(id) = v else { unreachable!() };
            match k2_kit.m.insts[id as usize].op {
                Op::Select(cond, ..) => cond,
                _ => panic!("expected select"),
            }
        };
        assert_eq!(sel_cond(use_c_in_true), y_true, "select(c, t, false)==true learns c=true");
        assert_eq!(sel_cond(use_t_in_true), y_true, "select(c, t, false)==true learns t=true");
        assert_eq!(sel_cond(use_c_in_false), c1, "select(c, t, false)==false must not learn c");
        assert_eq!(sel_cond(use_c_or_t), c1, "select(c, true, t)==true must not learn c");
        assert_eq!(sel_cond(use_c_or_f), y_false, "select(c, true, t)==false learns c=false");
        assert_eq!(sel_cond(use_t_or_f), y_false, "select(c, true, t)==false learns t=false");
        k2_kit.m.write();
    }

    #[test]
    fn s4_threads_single_pred_phi_trampoline_and_preserves_invariants() {
        // 1. Safe 1-pred empty trampoline into PHI join threads and rewrites PHI incoming block.
        let mut k = kit();
        let i32t = k.m.int(32);
        let (k0, k1) = (k.m.i32(0), k.m.i32(1));
        let x = k.m.call(k.b, k.reads, vec![k0, k0]);
        let y = k.m.call(k.b, k.reads, vec![k0, k1]);
        let cond = k.m.cmp(k.b, pred::IULT, x, y);
        let e = k.m.new_block();
        let other = k.m.new_block();
        let join = k.m.new_block();
        k.m.terminate(k.b, Term::CondBr(cond, e, other));
        k.m.terminate(e, Term::Br(join));
        k.m.call(other, k.writes, vec![y, k1]);
        k.m.terminate(other, Term::Br(join));
        let phi = k.m.phi(join, i32t);
        k.m.set_phi(phi, vec![(x, e), (y, other)]);
        k.m.call(join, k.writes, vec![phi, k0]);
        k.m.terminate(join, Term::Ret);

        k.m.optimise(ALL);
        let reached = k.m.reached();
        assert!(!reached[e], "safe 1-pred empty trampoline e into PHI block must thread");
        assert!(reached[k.b] && reached[other] && reached[join]);
        assert!(matches!(k.m.blocks[k.b].term, Some(Term::CondBr(_, a, b)) if a == join && b == other));
        let Op::Phi(inc) = &k.m.insts[match phi {
            V::Inst(id) => id as usize,
            _ => unreachable!(),
        }]
        .op
        else {
            panic!("expected phi");
        };
        assert_eq!(inc, &[(x, k.b), (y, other)]);
        k.m.write();

        // 2. Double trampoline `p -> (e1, e2) -> join` threads at most ONE arm so `p` is not duplicated.
        let mut k2 = kit();
        let i32t = k2.m.int(32);
        let (k0, k1) = (k2.m.i32(0), k2.m.i32(1));
        let x = k2.m.call(k2.b, k2.reads, vec![k0, k0]);
        let y = k2.m.call(k2.b, k2.reads, vec![k0, k1]);
        let cond = k2.m.cmp(k2.b, pred::IULT, x, y);
        let (e1, e2, join) = (k2.m.new_block(), k2.m.new_block(), k2.m.new_block());
        k2.m.terminate(k2.b, Term::CondBr(cond, e1, e2));
        k2.m.terminate(e1, Term::Br(join));
        k2.m.terminate(e2, Term::Br(join));
        let phi = k2.m.phi(join, i32t);
        k2.m.set_phi(phi, vec![(x, e1), (y, e2)]);
        k2.m.call(join, k2.writes, vec![phi, k0]);
        k2.m.terminate(join, Term::Ret);

        k2.m.optimise(ALL);
        let r2 = k2.m.reached();
        assert_eq!(
            usize::from(r2[e1]) + usize::from(r2[e2]),
            1,
            "exactly one of the two trampolines must survive to avoid duplicate pred in PHI"
        );
        k2.m.write();

        // 3. Dedicated loop exit into a multi-pred PHI target MUST NOT be threaded.
        let mut k3 = kit();
        let i32t = k3.m.int(32);
        let (k0, k1, k4) = (k3.m.i32(0), k3.m.i32(1), k3.m.i32(4));
        let init_v = k3.m.call(k3.b, k3.reads, vec![k0, k0]);
        let init_c = k3.m.cmp(k3.b, pred::IULT, init_v, k4);
        let h = k3.m.new_block();
        let exit_edge = k3.m.new_block();
        let other_arm = k3.m.new_block();
        let multi_exit = k3.m.new_block();
        k3.m.terminate(k3.b, Term::CondBr(init_c, h, other_arm));
        let iv = k3.m.phi(h, i32t);
        let next = k3.m.bin(h, Bin::Add, iv, k1);
        let cont = k3.m.cmp(h, pred::IULT, next, k4);
        k3.m.terminate(h, Term::CondBr(cont, h, exit_edge));
        k3.m.set_phi(iv, vec![(k0, k3.b), (next, h)]);
        k3.m.terminate(exit_edge, Term::Br(multi_exit));
        k3.m.call(other_arm, k3.writes, vec![init_v, k1]);
        k3.m.terminate(other_arm, Term::Br(multi_exit));
        let exit_phi = k3.m.phi(multi_exit, i32t);
        k3.m.set_phi(exit_phi, vec![(next, exit_edge), (init_v, other_arm)]);
        k3.m.call(multi_exit, k3.writes, vec![exit_phi, k0]);
        k3.m.terminate(multi_exit, Term::Ret);

        k3.m.optimise(ALL);
        let r3 = k3.m.reached();
        assert!(r3[exit_edge], "dedicated loop exit into multi-pred PHI block must be preserved");
        assert!(matches!(k3.m.blocks[h].term, Some(Term::CondBr(_, back, ex)) if back == h && ex == exit_edge));
        k3.m.write();
    }

    #[test]
    fn known_u32_max_and_f32_finiteness_bounds() {
        let mut k = kit();
        let (i1t, i8t, i32t, f32t) = (k.m.int(1), k.m.int(8), k.m.int(32), k.m.float());
        let (k0, k1, k2, k4, k5) = (k.m.i32(0), k.m.i32(1), k.m.i32(2), k.m.i32(4), k.m.i32(5));
        let x = k.m.call(k.b, k.reads, vec![k0, k0]);
        let y = k.m.call(k.b, k.reads, vec![k0, k1]);
        let cond = k.m.cmp(k.b, pred::NE, x, k0);

        // DXIL intrinsic helpers for known_u32_max.
        let bin_i32_ty = k.m.func_ty(i32t, vec![i32t, i32t, i32t]);
        k.m.ptr(bin_i32_ty);
        let bin_i32 = k.m.function("dx.op.binary.i32", bin_i32_ty, Some(Attr::ReadNone), false);
        let unary_bits_ty = k.m.func_ty(i32t, vec![i32t, i32t]);
        k.m.ptr(unary_bits_ty);
        let unary_bits =
            k.m.function("dx.op.unaryBits.i32", unary_bits_ty, Some(Attr::ReadNone), false);
        let id0_ty = k.m.func_ty(i32t, vec![i32t]);
        k.m.ptr(id0_ty);
        let flat_tid = k.m.function(
            "dx.op.flattenedThreadIdInGroup.i32",
            id0_ty,
            Some(Attr::ReadNone),
            false,
        );
        let lane_fn = k.m.function("dx.op.waveGetLaneIndex", id0_ty, Some(Attr::ReadOnly), false);
        let tid_ty = k.m.func_ty(i32t, vec![i32t, i32t]);
        k.m.ptr(tid_ty);
        let tid_fn = k.m.function("dx.op.threadIdInGroup.i32", tid_ty, Some(Attr::ReadNone), false);

        let op96 = k.m.i32(96);
        let op95 = k.m.i32(95);
        let op111 = k.m.i32(111);
        let op31 = k.m.i32(31);
        let op32 = k.m.i32(32);
        let op39 = k.m.i32(39);
        let op40 = k.m.i32(40);
        let bt = k.m.bool(true);

        let v_flat = k.m.call(k.b, flat_tid, vec![op96]);
        let v_tid = k.m.call(k.b, tid_fn, vec![op95, k0]);
        let v_lane = k.m.call(k.b, lane_fn, vec![op111]);
        let v_cnt = k.m.call(k.b, unary_bits, vec![op31, x]);
        let v_fblo = k.m.call(k.b, unary_bits, vec![op32, x]);
        let v_umax = k.m.call(k.b, bin_i32, vec![op39, v_lane, v_cnt]);
        let v_umin = k.m.call(k.b, bin_i32, vec![op40, x, k4]);
        let v_or44 = k.m.bin(k.b, Bin::Or, v_umin, v_umin);
        let v_lshr_dyn = k.m.bin(k.b, Bin::LShr, v_lane, x);
        let v_mul_ok = k.m.bin(k.b, Bin::Mul, v_flat, k4);
        let v_mul_ovf = k.m.bin(k.b, Bin::Mul, x, k4);
        let v_zext_i1 = k.m.cast(k.b, Cast::ZExt, cond, i32t);
        let v_i8_k = k.m.i8(255);
        let v_zext_i8 = k.m.cast(k.b, Cast::ZExt, v_i8_k, i32t);
        let v_urem = k.m.bin(k.b, Bin::URem, x, k5);
        let v_udiv = k.m.bin(k.b, Bin::UDiv, v_flat, k2);
        let v_add_ok = k.m.bin(k.b, Bin::Add, v_lane, v_cnt);

        assert_eq!(k.m.known_u32_max(bt, 8), 1);
        assert_eq!(k.m.known_u32_max(v_i8_k, 8), 255);
        assert_eq!(k.m.known_u32_max(v_zext_i1, 8), 1);
        assert_eq!(k.m.known_u32_max(v_zext_i8, 8), 255);
        assert_eq!(k.m.known_u32_max(v_flat, 8), 1023);
        assert_eq!(k.m.known_u32_max(v_tid, 8), 1023);
        assert_eq!(k.m.known_u32_max(v_lane, 8), 127);
        assert_eq!(k.m.known_u32_max(v_cnt, 8), 32);
        assert_eq!(k.m.known_u32_max(v_fblo, 8), u32::MAX);
        assert_eq!(k.m.known_u32_max(v_umax, 8), 127);
        assert_eq!(k.m.known_u32_max(v_umin, 8), 4);
        // Critical soundness check: max(a)=4, max(b)=4 -> a|b can be 3|4 = 7, NOT 4!
        assert_eq!(k.m.known_u32_max(v_or44, 8), 7);
        assert_eq!(k.m.known_u32_max(v_lshr_dyn, 8), 127);
        assert_eq!(k.m.known_u32_max(v_mul_ok, 8), 1023 * 4);
        assert_eq!(k.m.known_u32_max(v_mul_ovf, 8), u32::MAX);
        assert_eq!(k.m.known_u32_max(v_urem, 8), 4);
        assert_eq!(k.m.known_u32_max(v_udiv, 8), 1023 / 2);
        assert_eq!(k.m.known_u32_max(v_add_ok, 8), 159);
        assert_eq!(k.m.known_u32_max(v_flat, 0), u32::MAX);

        // S5: f32 nonzero-finite & max_abs_f32 / is_provably_finite_f32 checks.
        let unary_f32_ty = k.m.func_ty(f32t, vec![i32t, f32t]);
        k.m.ptr(unary_f32_ty);
        let unary_f32 = k.m.function("dx.op.unary.f32", unary_f32_ty, Some(Attr::ReadNone), false);
        let bin_f32_ty = k.m.func_ty(f32t, vec![i32t, f32t, f32t]);
        k.m.ptr(bin_f32_ty);
        let bin_f32 = k.m.function("dx.op.binary.f32", bin_f32_ty, Some(Attr::ReadNone), false);
        let ter_f32_ty = k.m.func_ty(f32t, vec![i32t, f32t, f32t, f32t]);
        k.m.ptr(ter_f32_ty);
        let ter_f32 = k.m.function("dx.op.tertiary.f32", ter_f32_ty, Some(Attr::ReadNone), false);

        let f0 = k.m.f32(0.0f32.to_bits());
        let f1 = k.m.f32(1.0f32.to_bits());
        let f1_5 = k.m.f32(1.5f32.to_bits());
        let fn2 = k.m.f32((-2.0f32).to_bits());
        let f_sub = k.m.f32(1);
        let f_huge = k.m.f32(1.0e20f32.to_bits());
        let f_unk = k.m.cast(k.b, Cast::Bitcast, y, f32t);
        let op6 = k.m.i32(6);
        let op7 = k.m.i32(7);
        let op13 = k.m.i32(13);
        let op35 = k.m.i32(35);
        let op36 = k.m.i32(36);
        let op46 = k.m.i32(46);

        let nz_sel_ok = k.m.select(k.b, cond, f1_5, fn2);
        let nz_sel_bad = k.m.select(k.b, cond, f1_5, f0);
        let nz_neg = k.m.bin(k.b, Bin::Sub, f0, f1_5);
        let nz_fabs = k.m.call(k.b, unary_f32, vec![op6, fn2]);
        let nz_fabs_zero = k.m.call(k.b, unary_f32, vec![op6, f0]);

        assert!(k.m.is_provably_nonzero_finite_f32(f1_5));
        assert!(!k.m.is_provably_nonzero_finite_f32(f0));
        assert!(!k.m.is_provably_nonzero_finite_f32(f_sub));
        assert!(k.m.is_provably_nonzero_finite_f32(nz_sel_ok));
        assert!(!k.m.is_provably_nonzero_finite_f32(nz_sel_bad));
        assert!(k.m.is_provably_nonzero_finite_f32(nz_neg));
        assert!(k.m.is_provably_nonzero_finite_f32(nz_fabs));
        assert!(!k.m.is_provably_nonzero_finite_f32(nz_fabs_zero));

        let f_ui = k.m.cast(k.b, Cast::UiToFp, x, f32t);
        let f_sat = k.m.call(k.b, unary_f32, vec![op7, f_unk]);
        let f_sin_ok = k.m.call(k.b, unary_f32, vec![op13, f_sat]);
        let f_sin_bad = k.m.call(k.b, unary_f32, vec![op13, f_unk]);
        let f_add = k.m.bin(k.b, Bin::Add, f_sat, f1_5);
        let f_mul_ok = k.m.bin(k.b, Bin::Mul, f_sat, fn2);
        let f_mul_ovf = k.m.bin(k.b, Bin::Mul, f_huge, f_huge);
        let f_mad_ok = k.m.call(k.b, ter_f32, vec![op46, f_sat, fn2, f1_5]);
        let f_clamp = {
            let lo = k.m.call(k.b, bin_f32, vec![op35, f_unk, f0]);
            k.m.call(k.b, bin_f32, vec![op36, lo, f1])
        };

        // Acyclic diamond PHI vs cyclic loop PHI.
        let b_l = k.m.new_block();
        let b_r = k.m.new_block();
        let b_j = k.m.new_block();
        let b_loop = k.m.new_block();
        k.m.terminate(k.b, Term::CondBr(cond, b_l, b_r));
        k.m.terminate(b_l, Term::Br(b_j));
        k.m.terminate(b_r, Term::Br(b_j));
        let phi_acyc = k.m.phi(b_j, f32t);
        k.m.set_phi(phi_acyc, vec![(f_sat, b_l), (f1_5, b_r)]);
        k.m.terminate(b_j, Term::Br(b_loop));
        let phi_cyc = k.m.phi(b_loop, f32t);
        let cyc_next = k.m.bin(b_loop, Bin::Add, phi_cyc, f1);
        k.m.set_phi(phi_cyc, vec![(f0, b_j), (cyc_next, b_loop)]);
        k.m.terminate(b_loop, Term::Ret);

        let _ = (i1t, i8t);
        assert!(k.m.is_provably_finite_f32(f_ui, 6));
        assert!(k.m.is_provably_finite_f32(f_sat, 6));
        assert!(k.m.is_provably_finite_f32(f_sin_ok, 6));
        assert!(!k.m.is_provably_finite_f32(f_sin_bad, 6));
        assert!(k.m.is_provably_finite_f32(f_add, 6));
        assert!(k.m.is_provably_finite_f32(f_mul_ok, 6));
        assert!(!k.m.is_provably_finite_f32(f_mul_ovf, 6), "1e20 * 1e20 exceeds finite bound");
        assert!(k.m.is_provably_finite_f32(f_mad_ok, 6));
        assert!(k.m.is_provably_finite_f32(f_clamp, 6));
        assert!(k.m.is_provably_finite_f32(phi_acyc, 6), "acyclic finite PHI must be finite");
        assert!(!k.m.is_provably_finite_f32(phi_cyc, 6), "cyclic loop PHI must be rejected");
    }

    #[test]
    fn p3c2_wider_mask_narrowing_cse_and_post_clamp_s3c_coalescing() {
        let mut m = Module::default();
        let void = m.void();
        let i1t = m.int(1);
        let i8t = m.int(8);
        let i32t = m.int(32);
        let bind_ty = m.named_struct("dx.types.ResBind", vec![i32t, i32t, i32t, i8t]);
        let props_ty = m.named_struct("dx.types.ResourceProperties", vec![i32t, i32t]);
        let ptr_i8 = m.ptr(i8t);
        let handle_ty = m.named_struct("dx.types.Handle", vec![ptr_i8]);
        let res_ret = m.named_struct("dx.types.ResRet.i32", vec![i32t, i32t, i32t, i32t, i32t]);

        let main_ty = m.func_ty(void, vec![]);
        m.ptr(main_ty);
        m.function("main", main_ty, None, true);

        let f_bind_ty = m.func_ty(handle_ty, vec![i32t, bind_ty, i32t, i1t]);
        m.ptr(f_bind_ty);
        let f_bind =
            m.function("dx.op.createHandleFromBinding", f_bind_ty, Some(Attr::ReadNone), false);
        let f_heap_ty = m.func_ty(handle_ty, vec![i32t, i32t, i1t, i1t]);
        m.ptr(f_heap_ty);
        let f_heap =
            m.function("dx.op.createHandleFromHeap", f_heap_ty, Some(Attr::ReadNone), false);
        let f_ann_ty = m.func_ty(handle_ty, vec![i32t, handle_ty, props_ty]);
        m.ptr(f_ann_ty);
        let f_ann = m.function("dx.op.annotateHandle", f_ann_ty, Some(Attr::ReadNone), false);
        let f_load_ty = m.func_ty(res_ret, vec![i32t, handle_ty, i32t, i32t, i8t, i32t]);
        m.ptr(f_load_ty);
        let f_load = m.function("dx.op.rawBufferLoad.i32", f_load_ty, Some(Attr::ReadOnly), false);
        let f_store_ty =
            m.func_ty(void, vec![i32t, handle_ty, i32t, i32t, i32t, i32t, i32t, i32t, i8t, i32t]);
        m.ptr(f_store_ty);
        let f_store =
            m.function("dx.op.rawBufferStore.i32", f_store_ty, Some(Attr::NoUnwind), false);
        let f_bin_ty = m.func_ty(i32t, vec![i32t, i32t, i32t]);
        m.ptr(f_bin_ty);
        let f_bin = m.function("dx.op.binary.i32", f_bin_ty, Some(Attr::ReadNone), false);

        let b = m.new_block();
        let slot_tbl = m.i32(u32::from(SLOT_TABLES));
        let space = m.i32(ROOT_CBV_SPACE);
        let srv_cls = m.i8(0);
        let uav_cls = m.i8(1);
        let c0 = m.i32(0);
        let c1 = m.i32(1);
        let c4 = m.i32(4);
        let c8 = m.i32(8);
        let c11 = m.i32(11);
        let c12 = m.i32(12);
        let c16 = m.i32(16);
        let c255 = m.i32(255);
        let guard = m.i32(0x7fff_ffc0);
        let bind_tbl = m.aggregate(bind_ty, &[slot_tbl, slot_tbl, space, srv_cls]);
        let bind_uav = m.aggregate(bind_ty, &[c1, c1, space, uav_cls]);
        let props_srv = m.aggregate(props_ty, &[c11, c0]);
        let b_false = m.bool(false);
        let op_bind = m.i32(217);
        let op_heap = m.i32(218);
        let op_ann = m.i32(216);
        let op_load = m.i32(139);
        let op_store = m.i32(140);
        let op_umin = m.i32(40);
        let undef = m.undef(i32t);
        let mask1 = m.i8(1);
        let mask3 = m.i8(3);
        let mask15 = m.i8(15);

        let h_tbl_raw = m.call(b, f_bind, vec![op_bind, bind_tbl, slot_tbl, b_false]);
        let h_tbl = m.call(b, f_ann, vec![op_ann, h_tbl_raw, props_srv]);
        let h_uav_raw = m.call(b, f_bind, vec![op_bind, bind_uav, c1, b_false]);
        let h_uav = m.call(b, f_ann, vec![op_ann, h_uav_raw, props_srv]);

        // 1. Wider-mask narrowing CSE: mask=15 followed by mask=1 and mask=3 (no status extract).
        let r_wide = m.call(b, f_load, vec![op_load, h_tbl, c0, undef, mask15, c4]);
        let v_w0 = m.extract(b, r_wide, 0);
        let r_n1 = m.call(b, f_load, vec![op_load, h_tbl, c0, undef, mask1, c4]);
        let v_n1 = m.extract(b, r_n1, 0);
        let r_n3 = m.call(b, f_load, vec![op_load, h_tbl, c0, undef, mask3, c4]);
        let v_n3 = m.extract(b, r_n3, 1);
        // Negative: mask=1 WITH status extract (lane 4) must NOT narrow to mask=15!
        let r_status = m.call(b, f_load, vec![op_load, h_tbl, c0, undef, mask1, c4]);
        let v_st0 = m.extract(b, r_status, 0);
        let v_st4 = m.extract(b, r_status, 4);

        // 2. Post-clamp S3c coalescing on SLOT_TABLES (16B-aligned base -> mask=15, align=16).
        let dyn_idx = m.bin(b, Bin::And, v_w0, c255);
        let base16 = m.bin(b, Bin::Shl, dyn_idx, c4);
        let off_4 = m.bin(b, Bin::Add, base16, c4);
        let off_8 = m.bin(b, Bin::Or, base16, c8);
        let off_12 = m.bin(b, Bin::Add, base16, c12);
        let c_l0 = m.call(b, f_load, vec![op_load, h_tbl, base16, undef, mask1, c4]);
        let c_l1 = m.call(b, f_load, vec![op_load, h_tbl, off_4, undef, mask1, c4]);
        let c_l2 = m.call(b, f_load, vec![op_load, h_tbl, off_8, undef, mask1, c4]);
        let c_l3 = m.call(b, f_load, vec![op_load, h_tbl, off_12, undef, mask1, c4]);
        let cv0 = m.extract(b, c_l0, 0);
        let cv1 = m.extract(b, c_l1, 0);
        let cv2 = m.extract(b, c_l2, 0);
        let cv3 = m.extract(b, c_l3, 0);

        // 3a. POSITIVE: Post-clamp S3c coalescing on direct `heap_view_slot()` handle (2 dwords -> mask=3, align=16).
        let heap_slot = m.i32(heap_view_slot());
        let h_heap_raw = m.call(b, f_heap, vec![op_heap, heap_slot, b_false, b_false]);
        let h_heap = m.call(b, f_ann, vec![op_ann, h_heap_raw, props_srv]);
        let hd0 = m.call(b, f_load, vec![op_load, h_heap, base16, undef, mask1, c4]);
        let hd1 = m.call(b, f_load, vec![op_load, h_heap, off_4, undef, mask1, c4]);
        let hdv0 = m.extract(b, hd0, 0);
        let hdv1 = m.extract(b, hd1, 0);

        // 3b. NEGATIVE: `Op::Select(in_heap, heap_slot, dyn_idx)` MUST NOT coalesce
        //     (when `in_heap == false`, `dyn_idx` is an arbitrary title raw SRV whose
        //     byte length is not guaranteed 16B-aligned).
        let in_heap = m.cmp(b, pred::SLT, v_w0, c0);
        let slot_sel = m.select(b, in_heap, heap_slot, dyn_idx);
        let at_sel = m.select(b, in_heap, base16, c0);
        let h_const_raw = m.call(b, f_heap, vec![op_heap, slot_sel, b_false, b_false]);
        let h_const = m.call(b, f_ann, vec![op_ann, h_const_raw, props_srv]);
        let at_p4 = m.bin(b, Bin::Add, at_sel, c4);
        let tc0 = m.call(b, f_load, vec![op_load, h_const, at_sel, undef, mask1, c4]);
        let tc1 = m.call(b, f_load, vec![op_load, h_const, at_p4, undef, mask1, c4]);
        let tcv0 = m.extract(b, tc0, 0);
        let tcv1 = m.extract(b, tc1, 0);

        // 4. NEGATIVE: separately clamped UMin(x, 0x7fff_ffc0) and UMin(x + 4, 0x7fff_ffc0) MUST NOT coalesce!
        let x_plus4 = m.bin(b, Bin::Add, v_st0, c4);
        let cl0 = m.call(b, f_bin, vec![op_umin, v_st0, guard]);
        let cl1 = m.call(b, f_bin, vec![op_umin, x_plus4, guard]);
        let u_l0 = m.call(b, f_load, vec![op_load, h_tbl, cl0, undef, mask1, c4]);
        let u_l1 = m.call(b, f_load, vec![op_load, h_tbl, cl1, undef, mask1, c4]);
        let uv0 = m.extract(b, u_l0, 0);
        let uv1 = m.extract(b, u_l1, 0);

        // 5. NEGATIVE: reverse order in BB (off+4 before off+0) MUST NOT coalesce (dominance safety).
        let c32 = m.i32(32);
        let c36 = m.i32(36);
        let rev1 = m.call(b, f_load, vec![op_load, h_tbl, c36, undef, mask1, c4]);
        let rev0 = m.call(b, f_load, vec![op_load, h_tbl, c32, undef, mask1, c4]);
        let rv1 = m.extract(b, rev1, 0);
        let rv0 = m.extract(b, rev0, 0);

        // 6. NEGATIVE: adjacent SLOT_TABLES loads separated by > 24 body instructions MUST NOT coalesce!
        let c64 = m.i32(64);
        let c68 = m.i32(68);
        let far0 = m.call(b, f_load, vec![op_load, h_tbl, c64, undef, mask1, c4]);
        let fv0 = m.extract(b, far0, 0);
        let mut pad = fv0;
        for step in 0..26u32 {
            let (op, rhs) = if step.is_multiple_of(2) {
                (Bin::Add, v_w0)
            } else {
                (Bin::Xor, v_st0)
            };
            pad = m.bin(b, op, pad, rhs);
        }
        let far1 = m.call(b, f_load, vec![op_load, h_tbl, c68, undef, mask1, c4]);
        let fv1 = m.extract(b, far1, 0);

        // 7. NEGATIVE: UAV narrowing works before store, NOT across store.
        let uav_w = m.call(b, f_load, vec![op_load, h_uav, c0, undef, mask15, c4]);
        let uav_n_before = m.call(b, f_load, vec![op_load, h_uav, c0, undef, mask1, c4]);
        let uav_v0 = m.extract(b, uav_w, 0);
        let uav_v1 = m.extract(b, uav_n_before, 0);
        let mut acc = v_w0;
        for v in [
            v_n1, v_n3, v_st0, v_st4, cv0, cv1, cv2, cv3, hdv0, hdv1, tcv0, tcv1, uv0, uv1, rv0,
            rv1, pad, fv1, uav_v0, uav_v1,
        ] {
            acc = m.bin(b, Bin::Add, acc, v);
        }
        m.call(b, f_store, vec![op_store, h_uav, c16, undef, acc, acc, acc, acc, mask15, c4]);
        let uav_n_after = m.call(b, f_load, vec![op_load, h_uav, c0, undef, mask1, c4]);
        let uav_v2 = m.extract(b, uav_n_after, 0);
        m.call(
            b,
            f_store,
            vec![op_store, h_uav, c0, undef, uav_v2, uav_v2, uav_v2, uav_v2, mask15, c4],
        );
        m.terminate(b, Term::Ret);

        m.optimise(ALL);

        let raw_loads: Vec<(V, V, u8, u32)> = m.blocks[b]
            .body
            .iter()
            .filter_map(|&id| match &m.insts[id as usize].op {
                Op::Call(f, args) if m.funcs[*f as usize].name == "dx.op.rawBufferLoad.i32" => {
                    Some((
                        args[1],
                        args[2],
                        m.int_k(args[4]).unwrap().1 as u8,
                        m.int_k(args[5]).unwrap().1 as u32,
                    ))
                }
                _ => None,
            })
            .collect();

        // Expected surviving rawBufferLoad.i32 calls (14 total):
        //  1) h_tbl @ c0 mask=15 (r_wide; r_n1 & r_n3 narrowed into it!)
        //  2) h_tbl @ c0 mask=1  (r_status; kept because lane 4 status is extracted!)
        //  3) h_tbl @ base16 mask=15 align=16 (4 scalar loads coalesced into 1!)
        //  4) h_heap @ base16 mask=3 align=16 (2 direct heap_view_slot scalar loads coalesced!)
        //  5-6) h_const @ at_sel mask=1 AND h_const @ at_p4 mask=1 (Select handle NOT coalesced!)
        //  7-8) h_tbl @ cl0 mask=1 AND h_tbl @ cl1 mask=1 (separately clamped UMin NOT coalesced!)
        //  9-10) h_tbl @ c36 mask=1 AND h_tbl @ c32 mask=1 (reverse order NOT coalesced!)
        // 11-12) h_tbl @ c64 mask=1 AND h_tbl @ c68 mask=1 (distance > 24 NOT coalesced!)
        // 13) h_uav @ c0 mask=15 (uav_n_before narrowed into it!)
        // 14) h_uav @ c0 mask=1  (after store, NOT narrowed across store!)
        assert_eq!(
            raw_loads.len(),
            14,
            "unexpected rawBufferLoad.i32 count: {raw_loads:?}"
        );
        assert!(
            raw_loads.iter().any(|&(h, off, mk, al)| h == h_tbl && off == base16 && mk == 15 && al == 16),
            "4 adjacent SLOT_TABLES scalar loads must coalesce to mask=15, align=16: {raw_loads:?}"
        );
        assert!(
            raw_loads.iter().any(|&(h, off, mk, al)| h == h_heap && off == base16 && mk == 3 && al == 16),
            "2 adjacent direct heap_view_slot scalar loads must coalesce to mask=3, align=16: {raw_loads:?}"
        );
        assert_eq!(
            raw_loads.iter().filter(|&&(h, _, mk, _)| h == h_const && mk == 1).count(),
            2,
            "Select-wrapped heap handle must NOT coalesce: {raw_loads:?}"
        );
        assert_eq!(
            raw_loads.iter().filter(|&&(h, off, _, _)| h == h_tbl && (off == cl0 || off == cl1)).count(),
            2,
            "separately clamped UMin offsets must NOT coalesce: {raw_loads:?}"
        );
        assert_eq!(
            raw_loads.iter().filter(|&&(h, off, mk, _)| h == h_tbl && (off == c64 || off == c68) && mk == 1).count(),
            2,
            "loads separated by > 24 body instructions must NOT coalesce: {raw_loads:?}"
        );
        assert_eq!(
            raw_loads.iter().filter(|&&(h, ..)| h == h_uav).count(),
            2,
            "UAV load before store narrows, load after store stays separate: {raw_loads:?}"
        );
        m.write();
    }

    #[test]
    fn p4_3_select_i1_absorption_and_learn_common_conjunct() {
        // 1. learn(Op::Select) common-conjunct & common-disjunct (FACTS | DEAD only, no FOLD).
        let mut k1 = kit();
        let (z0, z1, z2, z3) = (k1.m.i32(0), k1.m.i32(1), k1.m.i32(2), k1.m.i32(3));
        let (bt, bf) = (k1.m.bool(true), k1.m.bool(false));
        let r0 = k1.m.call(k1.b, k1.reads, vec![z0, z0]);
        let r1 = k1.m.call(k1.b, k1.reads, vec![z0, z1]);
        let r2 = k1.m.call(k1.b, k1.reads, vec![z0, z2]);
        let r3 = k1.m.call(k1.b, k1.reads, vec![z0, z3]);
        let a = k1.m.cmp(k1.b, pred::NE, r0, z0);
        let b = k1.m.cmp(k1.b, pred::NE, r1, z0);
        let c = k1.m.cmp(k1.b, pred::NE, r2, z0);
        let d = k1.m.cmp(k1.b, pred::NE, r3, z0);

        // 1a: select(c, a, and(a, b)) -> holds=true learns a=true (not b/c); holds=false learns nothing.
        let ab_and = k1.m.bin(k1.b, Bin::And, a, b);
        let sel_cc1 = k1.m.select(k1.b, c, a, ab_and);
        let b1_t = k1.m.new_block();
        let b1_f = k1.m.new_block();
        k1.m.terminate(k1.b, Term::CondBr(sel_cc1, b1_t, b1_f));

        let t1_a = k1.m.select(b1_t, a, z1, z0);
        let t1_b = k1.m.select(b1_t, b, z1, z0);
        let t1_c = k1.m.select(b1_t, c, z1, z0);
        k1.m.call(b1_t, k1.writes, vec![t1_a, t1_b]);
        k1.m.call(b1_t, k1.writes, vec![t1_c, z0]);
        k1.m.terminate(b1_t, Term::Ret);

        // 1b: inside b1_f (where a is NOT learned), test select(c, and(a, d), and(b, a)).
        let f1_a = k1.m.select(b1_f, a, z1, z0);
        k1.m.call(b1_f, k1.writes, vec![f1_a, z0]);
        let ad_and = k1.m.bin(b1_f, Bin::And, a, d);
        let ba_and = k1.m.bin(b1_f, Bin::And, b, a);
        let sel_cc2 = k1.m.select(b1_f, c, ad_and, ba_and);
        let b2_t = k1.m.new_block();
        let b2_f = k1.m.new_block();
        k1.m.terminate(b1_f, Term::CondBr(sel_cc2, b2_t, b2_f));

        let t2_a = k1.m.select(b2_t, a, z1, z0);
        let t2_d = k1.m.select(b2_t, d, z1, z0);
        k1.m.call(b2_t, k1.writes, vec![t2_a, t2_d]);
        k1.m.terminate(b2_t, Term::Ret);

        // 1c: inside b2_f, test common disjunct select(c, a, or(a, b)) -> holds=false learns a=false.
        let ab_or = k1.m.bin(b2_f, Bin::Or, a, b);
        let sel_cd1 = k1.m.select(b2_f, c, a, ab_or);
        let b3_t = k1.m.new_block();
        let b3_f = k1.m.new_block();
        k1.m.terminate(b2_f, Term::CondBr(sel_cd1, b3_t, b3_f));

        let t3_a = k1.m.select(b3_t, a, z1, z0);
        k1.m.call(b3_t, k1.writes, vec![t3_a, z0]);
        // 1d: inside b3_t (where a is NOT learned), test select(c, or(d, a), or(a, b)).
        let da_or = k1.m.bin(b3_t, Bin::Or, d, a);
        let sel_cd2 = k1.m.select(b3_t, c, da_or, ab_or);
        let b4_t = k1.m.new_block();
        let b4_f = k1.m.new_block();
        k1.m.terminate(b3_t, Term::CondBr(sel_cd2, b4_t, b4_f));

        k1.m.call(b4_t, k1.writes, vec![z1, z0]);
        k1.m.terminate(b4_t, Term::Ret);

        let f4_a = k1.m.select(b4_f, a, z1, z0);
        let f4_d = k1.m.select(b4_f, d, z1, z0);
        k1.m.call(b4_f, k1.writes, vec![f4_a, f4_d]);
        k1.m.terminate(b4_f, Term::Ret);

        let f3_a = k1.m.select(b3_f, a, z1, z0);
        let f3_b = k1.m.select(b3_f, b, z1, z0);
        k1.m.call(b3_f, k1.writes, vec![f3_a, f3_b]);
        k1.m.terminate(b3_f, Term::Ret);

        k1.m.optimise(FACTS | DEAD);
        let sel_cond = |m: &Module, v: V| -> V {
            let V::Inst(id) = v else { unreachable!() };
            match m.insts[id as usize].op {
                Op::Select(cond, ..) => cond,
                _ => panic!("expected select"),
            }
        };
        assert_eq!(sel_cond(&k1.m, t1_a), bt, "select(c, a, a&b)==true must learn a=true");
        assert_eq!(sel_cond(&k1.m, t1_b), b, "select(c, a, a&b)==true must not learn b");
        assert_eq!(sel_cond(&k1.m, t1_c), c, "select(c, a, a&b)==true must not learn c");
        assert_eq!(sel_cond(&k1.m, f1_a), a, "select(c, a, a&b)==false must not learn a");
        assert_eq!(sel_cond(&k1.m, t2_a), bt, "select(c, a&d, b&a)==true must learn a=true");
        assert_eq!(sel_cond(&k1.m, t2_d), d, "select(c, a&d, b&a)==true must not learn d");
        assert_eq!(sel_cond(&k1.m, t3_a), a, "select(c, a, a|b)==true must not learn a");
        assert_eq!(sel_cond(&k1.m, f3_a), bf, "select(c, a, a|b)==false must learn a=false");
        assert_eq!(sel_cond(&k1.m, f3_b), b, "select(c, a, a|b)==false must not learn b");
        assert_eq!(sel_cond(&k1.m, f4_a), bf, "select(c, d|a, a|b)==false must learn a=false");
        assert_eq!(sel_cond(&k1.m, f4_d), d, "select(c, d|a, a|b)==false must not learn d");
        k1.m.write();

        // 2. Zero-alloc simplify() select i1 rules (FOLD | DEAD, zero new inst allocations).
        let mut k2 = kit();
        let i1t = k2.m.int(1);
        let (q0, q1, q2, q3) = (k2.m.i32(0), k2.m.i32(1), k2.m.i32(2), k2.m.i32(3));
        let (qt, qu) = (k2.m.bool(true), k2.m.undef(i1t));
        let v0 = k2.m.call(k2.b, k2.reads, vec![q0, q0]);
        let v1 = k2.m.call(k2.b, k2.reads, vec![q0, q1]);
        let v2 = k2.m.call(k2.b, k2.reads, vec![q0, q2]);
        let v3 = k2.m.call(k2.b, k2.reads, vec![q0, q3]);
        let sc = k2.m.cmp(k2.b, pred::NE, v0, q0);
        let sa = k2.m.cmp(k2.b, pred::NE, v1, q0);
        let sb = k2.m.cmp(k2.b, pred::NE, v2, q0);
        let sx = k2.m.cmp(k2.b, pred::NE, v3, q0);
        let not_sc = k2.m.bin(k2.b, Bin::Xor, sc, qt);

        let and_cx = k2.m.bin(k2.b, Bin::And, sc, sx);
        let or_cx = k2.m.bin(k2.b, Bin::Or, sc, sx);
        let and_a_notc = k2.m.bin(k2.b, Bin::And, sa, not_sc);
        let or_a_c = k2.m.bin(k2.b, Bin::Or, sa, sc);
        let and_a_c = k2.m.bin(k2.b, Bin::And, sa, sc);

        let s_ccf = k2.m.select(k2.b, sc, sc, sb);
        let s_ctc = k2.m.select(k2.b, sc, sa, sc);
        let s_and_f = k2.m.select(k2.b, sc, sa, and_cx);
        let s_or_t = k2.m.select(k2.b, sc, or_cx, sb);
        let s_peel_t = k2.m.select(k2.b, sc, and_cx, sb);
        let s_peel_f = k2.m.select(k2.b, sc, sa, or_cx);
        let s_id_notc = k2.m.select(k2.b, sc, sa, and_a_notc);
        let s_id_orc = k2.m.select(k2.b, sc, sa, or_a_c);
        let s_id_andc = k2.m.select(k2.b, sc, and_a_c, sa);
        let s_undef_f = k2.m.select(k2.b, sc, sc, qu);
        let s_undef_t = k2.m.select(k2.b, sc, qu, and_cx);

        // Keep `and_a_notc` multi-use so `simplify()` (not `factor_select_i1`) collapses `s_id_notc`.
        let p_multi_notc = k2.m.select(k2.b, and_a_notc, q1, q0);
        let p_id_notc = k2.m.select(k2.b, s_id_notc, q1, q0);
        let p_id_orc = k2.m.select(k2.b, s_id_orc, q1, q0);
        let p_id_andc = k2.m.select(k2.b, s_id_andc, q1, q0);
        for v in [
            s_ccf,
            s_ctc,
            s_and_f,
            s_or_t,
            s_peel_t,
            s_peel_f,
            s_undef_f,
            s_undef_t,
        ] {
            let w = k2.m.select(k2.b, v, q1, q0);
            k2.m.call(k2.b, k2.writes, vec![w, q0]);
        }
        k2.m.call(k2.b, k2.writes, vec![p_multi_notc, p_id_notc]);
        k2.m.call(k2.b, k2.writes, vec![p_id_orc, p_id_andc]);
        k2.m.terminate(k2.b, Term::Ret);

        let insts_before = k2.m.insts.len();
        k2.m.optimise(FOLD | DEAD);
        assert_eq!(k2.m.insts.len(), insts_before, "simplify() must allocate zero instructions");

        fn op_of<'a>(m: &'a Module, v: V) -> &'a Op {
            let V::Inst(id) = v else { panic!("expected inst") };
            &m.insts[id as usize].op
        }
        assert!(matches!(op_of(&k2.m, s_ccf), Op::Bin(Bin::Or, x, y) if *x == sc && *y == sb));
        assert!(matches!(op_of(&k2.m, s_ctc), Op::Bin(Bin::And, x, y) if *x == sc && *y == sa));
        assert!(matches!(op_of(&k2.m, s_and_f), Op::Bin(Bin::And, x, y) if *x == sc && *y == sa));
        assert!(matches!(op_of(&k2.m, s_or_t), Op::Bin(Bin::Or, x, y) if *x == sc && *y == sb));
        assert!(matches!(
            op_of(&k2.m, s_peel_t),
            Op::Select(cc, tt, ff) if *cc == sc && *tt == sx && *ff == sb
        ));
        assert!(matches!(
            op_of(&k2.m, s_peel_f),
            Op::Select(cc, tt, ff) if *cc == sc && *tt == sa && *ff == sx
        ));
        assert_eq!(sel_cond(&k2.m, p_id_notc), sa, "select(c, a, a & !c) must collapse to a");
        assert_eq!(sel_cond(&k2.m, p_id_orc), sa, "select(c, a, a | c) must collapse to a");
        assert_eq!(sel_cond(&k2.m, p_id_andc), sa, "select(c, a & c, a) must collapse to a");
        assert!(
            matches!(op_of(&k2.m, s_undef_f), Op::Select(_, _, ff) if *ff == qu),
            "select(c, c, undef) must not rewrite to or"
        );
        assert!(
            matches!(op_of(&k2.m, s_undef_t), Op::Select(_, tt, _) if *tt == qu),
            "select(c, undef, and(c, x)) must not rewrite to and"
        );
        k2.m.write();

        // 3. factor_select_i1() single-use in-place rewrite + multi-use & dominance guards.
        let mut k3 = kit();
        let (p0, p1, p2, p3) = (k3.m.i32(0), k3.m.i32(1), k3.m.i32(2), k3.m.i32(3));
        let m0 = k3.m.call(k3.b, k3.reads, vec![p0, p0]);
        let m1 = k3.m.call(k3.b, k3.reads, vec![p0, p1]);
        let m2 = k3.m.call(k3.b, k3.reads, vec![p0, p2]);
        let m3 = k3.m.call(k3.b, k3.reads, vec![p0, p3]);
        let fa = k3.m.cmp(k3.b, pred::NE, m0, p0);
        let fb = k3.m.cmp(k3.b, pred::NE, m1, p0);
        let fc_early = k3.m.cmp(k3.b, pred::NE, m2, p0);

        // 3a. Single-use `and(a, b)` with dominating `c_early`: rewrites in place to `and(a, or(c, b))`.
        let u_and = k3.m.bin(k3.b, Bin::And, fa, fb);
        let sel_and = k3.m.select(k3.b, fc_early, fa, u_and);

        // 3b. Multi-use `and(a, b)`: MUST NOT rewrite!
        let u_multi = k3.m.bin(k3.b, Bin::And, fa, fb);
        let sel_multi = k3.m.select(k3.b, fc_early, fa, u_multi);

        // 3c. Single-use `and(a, b)` where `c_late` is defined AFTER `u_late`: MUST NOT rewrite!
        let u_late = k3.m.bin(k3.b, Bin::And, fa, fb);
        let fc_late = k3.m.cmp(k3.b, pred::NE, m3, p0);
        let sel_late = k3.m.select(k3.b, fc_late, fa, u_late);

        let w_u_multi = k3.m.select(k3.b, u_multi, p1, p0);
        let w_sel_multi = k3.m.select(k3.b, sel_multi, p1, p0);
        let w_sel_late = k3.m.select(k3.b, sel_late, p1, p0);
        k3.m.call(k3.b, k3.writes, vec![w_u_multi, w_sel_multi]);
        k3.m.call(k3.b, k3.writes, vec![w_sel_late, p0]);

        let bf_t = k3.m.new_block();
        let bf_f = k3.m.new_block();
        let bf2_t = k3.m.new_block();
        let bf2_f = k3.m.new_block();
        k3.m.terminate(k3.b, Term::CondBr(sel_and, bf_t, bf_f));

        let check_a_t = k3.m.select(bf_t, fa, p1, p0);
        k3.m.call(bf_t, k3.writes, vec![check_a_t, p0]);
        k3.m.terminate(bf_t, Term::Ret);

        // 3d. Dual single-use `or(a, b)` with cross-block dominating `c_early`: rewrites to `or(a, and(c, b))`.
        let u_or = k3.m.bin(bf_f, Bin::Or, fa, fb);
        let sel_or = k3.m.select(bf_f, fc_early, u_or, fa);
        k3.m.terminate(bf_f, Term::CondBr(sel_or, bf2_t, bf2_f));

        k3.m.call(bf2_t, k3.writes, vec![p1, p0]);
        k3.m.terminate(bf2_t, Term::Ret);

        let check_a_f = k3.m.select(bf2_f, fa, p1, p2);
        k3.m.call(bf2_f, k3.writes, vec![check_a_f, p0]);
        k3.m.terminate(bf2_f, Term::Ret);

        let k3_insts_before = k3.m.insts.len();
        k3.m.optimise(FOLD | FACTS | DEAD);
        assert_eq!(k3.m.insts.len(), k3_insts_before, "factor_select_i1 must allocate zero instructions");

        assert!(matches!(op_of(&k3.m, u_and), Op::Bin(Bin::Or, x, y) if *x == fc_early && *y == fb));
        assert!(matches!(op_of(&k3.m, sel_and), Op::Bin(Bin::And, x, y) if *x == fa && *y == u_and));
        assert_eq!(stores(&k3.m, bf_t), [[p1, p0]], "factored And unlocks learn(a=true)");

        assert!(matches!(op_of(&k3.m, u_or), Op::Bin(Bin::And, x, y) if *x == fc_early && *y == fb));
        assert!(matches!(op_of(&k3.m, sel_or), Op::Bin(Bin::Or, x, y) if *x == fa && *y == u_or));
        assert_eq!(stores(&k3.m, bf2_f), [[p2, p0]], "factored Or unlocks learn(a=false)");

        assert!(
            matches!(op_of(&k3.m, u_multi), Op::Bin(Bin::And, x, y) if *x == fa && *y == fb),
            "multi-use and(a, b) must NOT be mutated in place"
        );
        assert!(
            matches!(op_of(&k3.m, sel_multi), Op::Select(cc, tt, ff) if *cc == fc_early && *tt == fa && *ff == u_multi),
            "select of multi-use and(a, b) must remain Select"
        );
        assert!(
            matches!(op_of(&k3.m, u_late), Op::Bin(Bin::And, x, y) if *x == fa && *y == fb),
            "u_late must NOT be mutated when c_late does not dominate it"
        );
        assert!(
            matches!(op_of(&k3.m, sel_late), Op::Select(cc, tt, ff) if *cc == fc_late && *tt == fa && *ff == u_late),
            "select with non-dominating c_late must remain Select"
        );
        k3.m.write();
    }

    /// The legacy-multiply selects keep their compares for finite factors of unknown
    /// sign with every `LARP_HOST_FLOAT` bit: `select(b == 0, 0, a * b)` and
    /// `select(a == 0 || b == 0, 0, a * b)` give +0 for `a = -3, b = 0`, the plain
    /// product -0.
    #[test]
    fn legacy_mul_selects_of_signed_finite_factors_stay() {
        struct FloatBitsGuard(Option<u32>);
        impl Drop for FloatBitsGuard {
            fn drop(&mut self) {
                crate::emit::lower::set_test_host_float_bits(self.0);
            }
        }
        let _guard = FloatBitsGuard(crate::emit::lower::set_test_host_float_bits(Some(0)));
        for bits in [0, 2, 7] {
            crate::emit::lower::set_test_host_float_bits(Some(bits));
            let mut k = kit();
            let (i32t, f32t) = (k.m.int(32), k.m.float());
            let (z0, z1) = (k.m.i32(0), k.m.i32(1));
            let a_i = k.m.call(k.b, k.reads, vec![z0, z0]);
            let b_i = k.m.call(k.b, k.reads, vec![z0, z1]);
            // Finite (|x| <= 2^31) and of either sign.
            let a = k.m.cast(k.b, Cast::SiToFp, a_i, f32t);
            let b = k.m.cast(k.b, Cast::SiToFp, b_i, f32t);
            let f0 = k.m.f32(0.0f32.to_bits());
            let m_half = k.m.bin(k.b, Bin::Mul, a, b);
            let b_zero = k.m.cmp(k.b, pred::OEQ, b, f0);
            let half = k.m.select(k.b, b_zero, f0, m_half);
            let m_full = k.m.bin(k.b, Bin::Mul, a, b);
            let a_zero = k.m.cmp(k.b, pred::OEQ, a, f0);
            let b_zero2 = k.m.cmp(k.b, pred::OEQ, b, f0);
            let either = k.m.bin(k.b, Bin::Or, a_zero, b_zero2);
            let full = k.m.select(k.b, either, f0, m_full);
            let out0 = k.m.cast(k.b, Cast::Bitcast, half, i32t);
            let out1 = k.m.cast(k.b, Cast::Bitcast, full, i32t);
            k.m.call(k.b, k.writes, vec![out0, out1]);
            k.m.terminate(k.b, Term::Ret);
            k.m.optimise(ALL);
            let body = &k.m.blocks[k.b].body;
            let count = |f: fn(&Op) -> bool| body.iter().filter(|&&id| f(&k.m.insts[id as usize].op)).count();
            // (the two products and the zero compares of `b` may merge; each select stays)
            assert_eq!(count(|op| matches!(op, Op::Select(..))), 2, "bits={bits}: both selects must stay");
            assert!(count(|op| matches!(op, Op::Cmp(..))) >= 2, "bits={bits}: compares of a and b must stay");
            k.m.write();
        }
    }

    #[test]
    fn p3c3a_rsqrt_fmax_samplecmp_finiteness_and_post_fold_legacy_mul() {
        struct FloatBitsGuard(Option<u32>);
        impl Drop for FloatBitsGuard {
            fn drop(&mut self) {
                crate::emit::lower::set_test_host_float_bits(self.0);
            }
        }
        let _guard = FloatBitsGuard(crate::emit::lower::set_test_host_float_bits(Some(0)));

        // 1. Extended known_u32_max (Phi, Ubfe, Shl+LShr) & f32 finiteness/nonzero bounds.
        let mut k = kit();
        let (i32t, f32t) = (k.m.int(32), k.m.float());
        let (k0, k1, k4, k6, k10, k24, k25, k255) = (
            k.m.i32(0),
            k.m.i32(1),
            k.m.i32(4),
            k.m.i32(6),
            k.m.i32(10),
            k.m.i32(24),
            k.m.i32(25),
            k.m.i32(255),
        );
        let x = k.m.call(k.b, k.reads, vec![k0, k0]);
        let y = k.m.call(k.b, k.reads, vec![k0, k1]);
        let cond = k.m.cmp(k.b, pred::NE, x, k0);

        let ter_i32_ty = k.m.func_ty(i32t, vec![i32t, i32t, i32t, i32t]);
        k.m.ptr(ter_i32_ty);
        let ter_i32 = k.m.function("dx.op.tertiary.i32", ter_i32_ty, Some(Attr::ReadNone), false);
        let op51 = k.m.i32(51);
        let op52 = k.m.i32(52);
        let k32 = k.m.i32(32);
        let k38 = k.m.i32(38);
        let ubfe6 = k.m.call(k.b, ter_i32, vec![op52, k6, k4, x]);
        let ubfe0 = k.m.call(k.b, ter_i32, vec![op52, k0, k4, x]);
        let ubfe32 = k.m.call(k.b, ter_i32, vec![op52, k32, k4, x]);
        let ubfe38 = k.m.call(k.b, ter_i32, vec![op52, k38, k4, x]);
        let ibfe6 = k.m.call(k.b, ter_i32, vec![op51, k6, k4, x]);
        let shl24 = k.m.bin(k.b, Bin::Shl, x, k24);
        let shl_lshr = k.m.bin(k.b, Bin::LShr, shl24, k24);
        assert_eq!(k.m.known_u32_max(ubfe6, 12), 63);
        assert_eq!(k.m.known_u32_max(ubfe0, 12), 0);
        assert_eq!(k.m.known_u32_max(ubfe32, 12), 0);
        assert_eq!(k.m.known_u32_max(ubfe38, 12), 63);
        assert_eq!(k.m.known_u32_max(ibfe6, 12), u32::MAX);
        assert_eq!(k.m.known_u32_max(shl_lshr, 12), 255);

        // Acyclic vs cyclic integer PHI in known_u32_max.
        let b_a = k.m.new_block();
        let b_b = k.m.new_block();
        let b_j = k.m.new_block();
        let b_lp = k.m.new_block();
        k.m.terminate(k.b, Term::CondBr(cond, b_a, b_b));
        k.m.terminate(b_a, Term::Br(b_j));
        k.m.terminate(b_b, Term::Br(b_j));
        let iphi_acyc = k.m.phi(b_j, i32t);
        k.m.set_phi(iphi_acyc, vec![(k10, b_a), (k25, b_b)]);
        k.m.terminate(b_j, Term::Br(b_lp));
        let iphi_cyc = k.m.phi(b_lp, i32t);
        let iphi_next = k.m.bin(b_lp, Bin::Add, iphi_cyc, k1);
        k.m.set_phi(iphi_cyc, vec![(k0, b_j), (iphi_next, b_lp)]);
        k.m.terminate(b_lp, Term::Ret);
        assert_eq!(k.m.known_u32_max(iphi_acyc, 12), 25);
        assert_eq!(k.m.known_u32_max(iphi_cyc, 12), u32::MAX);

        // Float bounds: Rsqrt, FDiv, Sqrt, Exp, Log, Dot3, SampleCmp, UiToFp tightening.
        let unary_f32_ty = k.m.func_ty(f32t, vec![i32t, f32t]);
        k.m.ptr(unary_f32_ty);
        let unary_f32 = k.m.function("dx.op.unary.f32", unary_f32_ty, Some(Attr::ReadNone), false);
        let bin_f32_ty = k.m.func_ty(f32t, vec![i32t, f32t, f32t]);
        k.m.ptr(bin_f32_ty);
        let bin_f32 = k.m.function("dx.op.binary.f32", bin_f32_ty, Some(Attr::ReadNone), false);
        let dot3_ty = k.m.func_ty(f32t, vec![i32t, f32t, f32t, f32t, f32t, f32t, f32t]);
        k.m.ptr(dot3_ty);
        let dot3_fn = k.m.function("dx.op.dot3.f32", dot3_ty, Some(Attr::ReadNone), false);
        let res_ret_f32 = k.m.named_struct("dx.types.ResRet.f32", vec![f32t, f32t, f32t, f32t, i32t]);
        let scmp_ty = k.m.func_ty(res_ret_f32, vec![i32t, f32t]);
        k.m.ptr(scmp_ty);
        let scmp_fn =
            k.m.function("dx.op.sampleCmpLevelZero.f32", scmp_ty, Some(Attr::ReadOnly), false);

        let f0 = k.m.f32(0.0f32.to_bits());
        let feps = k.m.f32(1e-6f32.to_bits());
        let f1 = k.m.f32(1.0f32.to_bits());
        let f10 = k.m.f32(10.0f32.to_bits());
        let f_unk = k.m.cast(k.b, Cast::Bitcast, x, f32t);
        let f_unk2 = k.m.cast(k.b, Cast::Bitcast, y, f32t);
        let (op7, op21, op23, op24, op25, op35, op36, op55, op65) = (
            k.m.i32(7),
            k.m.i32(21),
            k.m.i32(23),
            k.m.i32(24),
            k.m.i32(25),
            k.m.i32(35),
            k.m.i32(36),
            k.m.i32(55),
            k.m.i32(65),
        );

        let f_sat = k.m.call(k.b, unary_f32, vec![op7, f_unk]);
        let f_fmax_eps = k.m.call(k.b, bin_f32, vec![op35, f_unk, feps]);
        let f_fmax_zero = k.m.call(k.b, bin_f32, vec![op35, f_unk, f0]);
        let f_clamp_pos = k.m.call(k.b, bin_f32, vec![op36, f_fmax_eps, f1]);
        let f_rsqrt_ok = k.m.call(k.b, unary_f32, vec![op25, f_fmax_eps]);
        let f_rsqrt_bad = k.m.call(k.b, unary_f32, vec![op25, f_fmax_zero]);
        let f_div_ok = k.m.bin(k.b, Bin::SDiv, f_sat, f_fmax_eps);
        let f_sqrt_ok = k.m.call(k.b, unary_f32, vec![op24, f_clamp_pos]);
        let f_sqrt_bad = k.m.call(k.b, unary_f32, vec![op24, f_unk]);
        let f_fmin10 = k.m.call(k.b, bin_f32, vec![op36, f_unk, f10]);
        let f_exp_ok = k.m.call(k.b, unary_f32, vec![op21, f_fmin10]);
        let f_exp_bad = k.m.call(k.b, unary_f32, vec![op21, f_unk]);
        let f_log_ok = k.m.call(k.b, unary_f32, vec![op23, f_clamp_pos]);
        let f_dot3 = k.m.call(k.b, dot3_fn, vec![op55, f_sat, f_sat, f_sat, f1, f1, f1]);
        let scmp_ret = k.m.call(k.b, scmp_fn, vec![op65, f_unk]);
        let f_scmp = k.m.extract(k.b, scmp_ret, 0);
        let f_one_plus_sat = k.m.bin(k.b, Bin::Add, f1, f_sat);
        let u8_v = k.m.bin(k.b, Bin::And, x, k255);
        let f_ui_tight = k.m.cast(k.b, Cast::UiToFp, u8_v, f32t);

        assert!(k.m.is_provably_finite_f32(f_rsqrt_ok, 6));
        assert!(!k.m.is_provably_finite_f32(f_rsqrt_bad, 6));
        assert!(k.m.is_provably_finite_f32(f_div_ok, 6));
        assert!(k.m.is_provably_finite_f32(f_sqrt_ok, 6));
        assert!(!k.m.is_provably_finite_f32(f_sqrt_bad, 6));
        assert!(k.m.is_provably_finite_f32(f_exp_ok, 6));
        assert!(!k.m.is_provably_finite_f32(f_exp_bad, 6));
        assert!(k.m.is_provably_finite_f32(f_log_ok, 6));
        assert!(k.m.is_provably_finite_f32(f_dot3, 6));
        assert!(k.m.is_provably_finite_f32(f_scmp, 6));
        assert_eq!(k.m.max_abs_f32(f_ui_tight, 4, &mut Vec::new()), Some(255.0));
        assert!(k.m.is_provably_nonzero_finite_f32(f_clamp_pos));
        assert!(k.m.is_provably_nonzero_finite_f32(f_one_plus_sat));
        assert!(
            !k.m.is_provably_nonzero_finite_f32(f_fmax_eps),
            "unbounded FMax(x, eps) can be +Inf and must not be nonzero-finite"
        );

        // 2. Post-fold legacy_mul cleanup in opt.rs simplify():
        let build_legacy_mul_case = |bits: u32| -> (Module, usize, usize) {
            crate::emit::lower::set_test_host_float_bits(Some(bits));
            let mut k2 = kit();
            let (i32t, f32t) = (k2.m.int(32), k2.m.float());
            let (z0, z1) = (k2.m.i32(0), k2.m.i32(1));
            let a_i = k2.m.call(k2.b, k2.reads, vec![z0, z0]);
            let b_i = k2.m.call(k2.b, k2.reads, vec![z0, z1]);
            let fa = k2.m.cast(k2.b, Cast::Bitcast, a_i, f32t);
            let fb = k2.m.cast(k2.b, Cast::Bitcast, b_i, f32t);

            let unary_f32_ty = k2.m.func_ty(f32t, vec![i32t, f32t]);
            k2.m.ptr(unary_f32_ty);
            let unary_f32 =
                k2.m.function("dx.op.unary.f32", unary_f32_ty, Some(Attr::ReadNone), false);
            let bin_f32_ty = k2.m.func_ty(f32t, vec![i32t, f32t, f32t]);
            k2.m.ptr(bin_f32_ty);
            let bin_f32 =
                k2.m.function("dx.op.binary.f32", bin_f32_ty, Some(Attr::ReadNone), false);
            let res_ret_f32 =
                k2.m.named_struct("dx.types.ResRet.f32", vec![f32t, f32t, f32t, f32t, i32t]);
            let scmp_ty = k2.m.func_ty(res_ret_f32, vec![i32t, f32t]);
            k2.m.ptr(scmp_ty);
            let scmp_fn = k2.m.function(
                "dx.op.sampleCmpLevelZero.f32",
                scmp_ty,
                Some(Attr::ReadOnly),
                false,
            );

            let f0 = k2.m.f32(0.0f32.to_bits());
            let feps = k2.m.f32(1e-6f32.to_bits());
            let f1 = k2.m.f32(1.0f32.to_bits());
            let (op25, op35, op36, op65) =
                (k2.m.i32(25), k2.m.i32(35), k2.m.i32(36), k2.m.i32(65));

            // Half-finite legacy_mul with provably nonzero-finite factor `clamp(fa, 1e-6, 1.0)`:
            let cl_lo = k2.m.call(k2.b, bin_f32, vec![op35, fa, feps]);
            let cl = k2.m.call(k2.b, bin_f32, vec![op36, cl_lo, f1]);
            let m_half = k2.m.bin(k2.b, Bin::Mul, cl, fb);
            let c_half = k2.m.cmp(k2.b, pred::OEQ, cl, f0);
            let sel_half = k2.m.select(k2.b, c_half, f0, m_half);

            // Full legacy_mul with `rsqrt(FMax(fa, 1e-6))` * `sampleCmp`: both finite!
            let rsq = k2.m.call(k2.b, unary_f32, vec![op25, cl_lo]);
            let scmp_r = k2.m.call(k2.b, scmp_fn, vec![op65, fb]);
            let scmp = k2.m.extract(k2.b, scmp_r, 0);
            let m_full = k2.m.bin(k2.b, Bin::Mul, rsq, scmp);
            let c_a = k2.m.cmp(k2.b, pred::OEQ, rsq, f0);
            let c_b = k2.m.cmp(k2.b, pred::OEQ, scmp, f0);
            let c_or = k2.m.bin(k2.b, Bin::Or, c_a, c_b);
            let sel_full = k2.m.select(k2.b, c_or, f0, m_full);

            let out0 = k2.m.cast(k2.b, Cast::Bitcast, sel_half, i32t);
            let out1 = k2.m.cast(k2.b, Cast::Bitcast, sel_full, i32t);
            k2.m.call(k2.b, k2.writes, vec![out0, out1]);
            k2.m.terminate(k2.b, Term::Ret);
            k2.m.optimise(ALL);
            let selects = k2.m.blocks[k2.b]
                .body
                .iter()
                .filter(|&&id| matches!(k2.m.insts[id as usize].op, Op::Select(..)))
                .count();
            let cmps = k2.m.blocks[k2.b]
                .body
                .iter()
                .filter(|&&id| matches!(k2.m.insts[id as usize].op, Op::Cmp(..)))
                .count();
            k2.m.write();
            (k2.m, selects, cmps)
        };

        // At bits=0: half-finite nonzero-finite folds unconditionally (0 selects for it),
        // while finite*finite (rsqrt * sampleCmp) keeps its 1 select + 2 cmps.
        let (_, sel0, cmp0) = build_legacy_mul_case(0);
        assert_eq!(sel0, 1, "at bits=0, nonzero-finite half-finite folds, finite*finite stays guarded");
        assert_eq!(cmp0, 2);

        // At bits=2 the same: finite factors of unknown sign keep both compares, as
        // `-3 * 0` would be -0 where the select gives +0.
        let (_, sel2, cmp2) = build_legacy_mul_case(2);
        assert_eq!(sel2, 1, "at bits=2, finite*finite of unknown sign must stay guarded");
        assert_eq!(cmp2, 2);
        let _ = f_unk2;
    }

    #[test]
    fn wave1_heap_index_kinds_keeps_uniform_and_nonuniform_indices_apart() {
        let mut k = kit();
        let i32t = k.m.int(32);
        let i1t = k.m.int(1);
        let i8t = k.m.int(8);
        let i8p = k.m.ptr(i8t);
        let void = k.m.void();
        let handle_ty = k.m.named_struct("dx.types.Handle", vec![i8p]);
        let heap_ty = k.m.func_ty(handle_ty, vec![i32t, i32t, i1t, i1t]);
        k.m.ptr(heap_ty);
        let heap_fn = k.m.function("dx.op.createHandleFromHeap", heap_ty, Some(Attr::ReadNone), false);
        let use_h_ty = k.m.func_ty(void, vec![handle_ty, handle_ty]);
        k.m.ptr(use_h_ty);
        let use_h = k.m.function("dx.op.storeOutput.h", use_h_ty, None, false);

        let z0 = k.m.i32(0);
        let z1 = k.m.i32(1);
        let op222 = k.m.i32(222);
        let f_false = k.m.bool(false);
        let f_true = k.m.bool(true);
        let base = k.m.call(k.b, k.reads, vec![z0, z1]);
        let k4 = k.m.i32(4);

        // Two identical pure computations of `base + 4`: one feeds a uniform heap handle,
        // the other feeds a non-uniform heap handle (e.g. `size_view_handle` / `getDimensions`).
        let idx_u = k.m.bin(k.b, Bin::Add, base, k4);
        let idx_nu = k.m.bin(k.b, Bin::Add, base, k4);
        let h_u = k.m.call(k.b, heap_fn, vec![op222, idx_u, f_false, f_false]);
        let h_nu = k.m.call(k.b, heap_fn, vec![op222, idx_nu, f_false, f_true]);
        k.m.call(k.b, use_h, vec![h_u, h_nu]);
        k.m.terminate(k.b, Term::Ret);

        k.m.optimise(ALL);

        let heap_indices: Vec<V> = k.m.blocks[k.b]
            .body
            .iter()
            .filter_map(|&id| match &k.m.insts[id as usize].op {
                Op::Call(f, args) if k.m.funcs[*f as usize].name == "dx.op.createHandleFromHeap" => {
                    Some(args[1])
                }
                _ => None,
            })
            .collect();
        assert_eq!(heap_indices.len(), 2);
        assert_ne!(
            heap_indices[0], heap_indices[1],
            "uniform and non-uniform createHandleFromHeap indices must not be merged by GVN"
        );
        k.m.write();
    }

    #[test]
    fn wave1_heap_index_kinds_keeps_uniform_and_nonuniform_phis_apart_but_merges_same_kind() {
        let mut k = kit();
        let i32t = k.m.int(32);
        let i1t = k.m.int(1);
        let i8t = k.m.int(8);
        let i8p = k.m.ptr(i8t);
        let void = k.m.void();
        let handle_ty = k.m.named_struct("dx.types.Handle", vec![i8p]);
        let heap_ty = k.m.func_ty(handle_ty, vec![i32t, i32t, i1t, i1t]);
        k.m.ptr(heap_ty);
        let heap_fn = k.m.function("dx.op.createHandleFromHeap", heap_ty, Some(Attr::ReadNone), false);
        let use_h_ty = k.m.func_ty(void, vec![handle_ty, handle_ty, handle_ty]);
        k.m.ptr(use_h_ty);
        let use_h = k.m.function("dx.op.storeOutput.h3", use_h_ty, None, false);

        let z0 = k.m.i32(0);
        let z1 = k.m.i32(1);
        let op222 = k.m.i32(222);
        let f_false = k.m.bool(false);
        let f_true = k.m.bool(true);
        let cond_v = k.m.call(k.b, k.reads, vec![z0, z1]);
        let cond = k.m.cmp(k.b, pred::NE, cond_v, z0);

        let left = k.m.new_block();
        let right = k.m.new_block();
        let join = k.m.new_block();
        k.m.terminate(k.b, Term::CondBr(cond, left, right));

        let lv = k.m.call(left, k.reads, vec![z1, z0]);
        k.m.terminate(left, Term::Br(join));
        let rv = k.m.call(right, k.reads, vec![z1, z1]);
        k.m.terminate(right, Term::Br(join));

        let phi_u1 = k.m.phi(join, i32t);
        let phi_u2 = k.m.phi(join, i32t);
        let phi_nu = k.m.phi(join, i32t);
        k.m.set_phi(phi_u1, vec![(lv, left), (rv, right)]);
        k.m.set_phi(phi_u2, vec![(lv, left), (rv, right)]);
        k.m.set_phi(phi_nu, vec![(lv, left), (rv, right)]);

        let h_u1 = k.m.call(join, heap_fn, vec![op222, phi_u1, f_false, f_false]);
        let h_u2 = k.m.call(join, heap_fn, vec![op222, phi_u2, f_false, f_false]);
        let h_nu = k.m.call(join, heap_fn, vec![op222, phi_nu, f_false, f_true]);
        k.m.call(join, use_h, vec![h_u1, h_u2, h_nu]);
        k.m.terminate(join, Term::Ret);

        k.m.optimise(ALL);

        let heap_indices: Vec<(V, bool)> = k.m.blocks[join]
            .body
            .iter()
            .filter_map(|&id| match &k.m.insts[id as usize].op {
                Op::Call(f, args) if k.m.funcs[*f as usize].name == "dx.op.createHandleFromHeap" => {
                    Some((args[1], k.m.int_k(args[3]) != Some((1, 0))))
                }
                _ => None,
            })
            .collect();
        // Both uniform handles share the merged uniform phi (and get CSE'd into 1 handle),
        // while the non-uniform handle keeps its own distinct phi!
        assert_eq!(heap_indices.len(), 2, "two identical uniform handles merge; non-uniform stays separate");
        assert_ne!(heap_indices[0].0, heap_indices[1].0, "uniform and non-uniform phis must stay apart");
        assert_ne!(heap_indices[0].1, heap_indices[1].1);
        k.m.write();
    }

    #[test]
    fn wave1_dedup_barriers_merges_subsumed_and_preserves_separated_or_incomparable() {
        let barrier_modes = |m: &Module, b: usize| -> Vec<u32> {
            m.blocks[b]
                .body
                .iter()
                .filter_map(|&id| m.barrier_mode(id))
                .collect()
        };

        // 1. Positive: equal masks, stronger-then-weaker, weaker-then-stronger (with pure ALU between).
        for (m1, m2, want) in [
            (9u32, 9u32, vec![9u32]),
            (11u32, 9u32, vec![11u32]),
            (9u32, 11u32, vec![11u32]),
        ] {
            let mut k = kit();
            let i32t = k.m.int(32);
            let void = k.m.void();
            let bar_ty = k.m.func_ty(void, vec![i32t, i32t]);
            k.m.ptr(bar_ty);
            let bar = k.m.function("dx.op.barrier", bar_ty, Some(Attr::NoDuplicate), false);
            let op80 = k.m.i32(80);
            let a = k.m.i32(m1);
            let b = k.m.i32(m2);
            k.m.call(k.b, bar, vec![op80, a]);
            let _pure = k.m.bin(k.b, Bin::Add, a, b);
            k.m.call(k.b, bar, vec![op80, b]);
            k.m.terminate(k.b, Term::Ret);
            k.m.optimise(DEAD);
            assert_eq!(barrier_modes(&k.m, k.b), want, "({m1}, {m2}) -> {want:?}");
            k.m.write();
        }

        // 2. Negative: incomparable fence masks (UAV 1|2 vs LDS 1|8) must BOTH survive.
        {
            let mut k = kit();
            let i32t = k.m.int(32);
            let void = k.m.void();
            let bar_ty = k.m.func_ty(void, vec![i32t, i32t]);
            k.m.ptr(bar_ty);
            let bar = k.m.function("dx.op.barrier", bar_ty, Some(Attr::NoDuplicate), false);
            let op80 = k.m.i32(80);
            let uav_fence = k.m.i32(1 | 2);
            let lds_fence = k.m.i32(1 | 8);
            k.m.call(k.b, bar, vec![op80, uav_fence]);
            k.m.call(k.b, bar, vec![op80, lds_fence]);
            k.m.terminate(k.b, Term::Ret);
            k.m.optimise(DEAD);
            assert_eq!(
                barrier_modes(&k.m, k.b),
                vec![1 | 2, 1 | 8],
                "incomparable fence masks must not deduplicate"
            );
            k.m.write();
        }

        // 3. Negative: intervening LDS Store, Load, AtomicRmw, or Effect::Reads/Writes call
        //    must break barrier adjacency and keep BOTH barriers.
        for kind in ["store", "load", "atomic", "buf_read", "buf_write"] {
            let mut k = kit();
            let i32t = k.m.int(32);
            let void = k.m.void();
            let bar_ty = k.m.func_ty(void, vec![i32t, i32t]);
            k.m.ptr(bar_ty);
            let bar = k.m.function("dx.op.barrier", bar_ty, Some(Attr::NoDuplicate), false);
            let lds = k.m.global("lds", i32t, 3);
            let op80 = k.m.i32(80);
            let m9 = k.m.i32(9);
            let z0 = k.m.i32(0);
            let z1 = k.m.i32(1);

            k.m.call(k.b, bar, vec![op80, m9]);
            match kind {
                "store" => {
                    k.m.store(k.b, lds, z1);
                }
                "load" => {
                    let v = k.m.load(k.b, lds);
                    k.m.call(k.b, bar, vec![op80, m9]);
                    k.m.call(k.b, k.writes, vec![v, z0]);
                    k.m.terminate(k.b, Term::Ret);
                    k.m.optimise(DEAD);
                    assert_eq!(
                        barrier_modes(&k.m, k.b),
                        vec![9, 9],
                        "intervening {kind} must preserve both barriers"
                    );
                    k.m.write();
                    continue;
                }
                "atomic" => {
                    let _ = k.m.atomic(k.b, super::super::Rmw::Add, lds, z1);
                }
                "buf_read" => {
                    let v = k.m.call(k.b, k.reads, vec![z0, z1]);
                    // Keep the read live after the second barrier so DCE does not drop it.
                    k.m.call(k.b, bar, vec![op80, m9]);
                    k.m.call(k.b, k.writes, vec![v, z0]);
                    k.m.terminate(k.b, Term::Ret);
                    k.m.optimise(DEAD);
                    assert_eq!(
                        barrier_modes(&k.m, k.b),
                        vec![9, 9],
                        "intervening {kind} must preserve both barriers"
                    );
                    k.m.write();
                    continue;
                }
                "buf_write" => {
                    k.m.call(k.b, k.writes, vec![z0, z1]);
                }
                _ => unreachable!(),
            }
            k.m.call(k.b, bar, vec![op80, m9]);
            k.m.terminate(k.b, Term::Ret);
            k.m.optimise(DEAD);
            assert_eq!(
                barrier_modes(&k.m, k.b),
                vec![9, 9],
                "intervening {kind} must preserve both barriers"
            );
            k.m.write();
        }
    }

    #[test]
    fn wave1_narrow_raw_loads_trailing_only_and_guards_status_and_non_extract_uses() {
        let make_raw_load_setup = |k: &mut Kit, float: bool| -> (V, V, Ty) {
            let i32t = k.m.int(32);
            let i8t = k.m.int(8);
            let i8p = k.m.ptr(i8t);
            let handle_ty = k.m.named_struct("dx.types.Handle", vec![i8p]);
            let elem_ty = if float { k.m.float() } else { i32t };
            let ret_name = if float {
                "dx.types.ResRet.f32"
            } else {
                "dx.types.ResRet.i32"
            };
            let ret_ty = k.m.named_struct(ret_name, vec![elem_ty, elem_ty, elem_ty, elem_ty, i32t]);
            let fn_name = if float {
                "dx.op.rawBufferLoad.f32"
            } else {
                "dx.op.rawBufferLoad.i32"
            };
            let load_ty = k.m.func_ty(ret_ty, vec![i32t, handle_ty, i32t, i32t, i8t, i32t]);
            k.m.ptr(load_ty);
            let load_fn = k.m.function(fn_name, load_ty, Some(Attr::ReadOnly), false);
            let h_ty = k.m.func_ty(handle_ty, vec![i32t]);
            k.m.ptr(h_ty);
            let make_h = k.m.function("dx.op.createHandleFromBinding", h_ty, Some(Attr::ReadNone), false);
            let op217 = k.m.i32(217);
            let h = k.m.call(k.b, make_h, vec![op217]);
            (load_fn, h, ret_ty)
        };
        let raw_load_mask_and_off = |m: &Module, b: usize| -> Vec<(u8, Option<u64>)> {
            m.blocks[b]
                .body
                .iter()
                .filter_map(|&id| match &m.insts[id as usize].op {
                    Op::Call(f, args)
                        if matches!(
                            m.funcs[*f as usize].name.as_str(),
                            "dx.op.rawBufferLoad.i32" | "dx.op.rawBufferLoad.f32"
                        ) =>
                    {
                        let mask = m.int_k(args[4])?.1 as u8;
                        let off = m.int_k(args[2]).map(|(_, v)| v);
                        Some((mask, off))
                    }
                    _ => None,
                })
                .collect()
        };

        // 1. Positive: mask=15 with only lane 0 extracted -> mask=1; lanes 0+1 -> mask=3.
        for (lanes, want_mask) in [(&[0u32][..], 1u8), (&[0u32, 1][..], 3u8)] {
            let mut k = kit();
            let (load_fn, h, _) = make_raw_load_setup(&mut k, false);
            let i32t = k.m.int(32);
            let (op139, off, iu, m15, align) = (
                k.m.i32(139),
                k.m.i32(16),
                k.m.undef(i32t),
                k.m.i8(15),
                k.m.i32(4),
            );
            let r = k.m.call(k.b, load_fn, vec![op139, h, off, iu, m15, align]);
            let mut acc = k.m.i32(0);
            for &l in lanes {
                let x = k.m.extract(k.b, r, l);
                acc = k.m.bin(k.b, Bin::Add, acc, x);
            }
            let z0 = k.m.i32(0);
            k.m.call(k.b, k.writes, vec![acc, z0]);
            k.m.terminate(k.b, Term::Ret);
            k.m.optimise(ALL);
            assert_eq!(raw_load_mask_and_off(&k.m, k.b), vec![(want_mask, Some(16))]);
            k.m.write();
        }

        // 2. Positive (RTX 50 610.x safety): mask=15 at offset +64 with ONLY lane 2 extracted
        //    must trim ONLY trailing lane 3 (-> mask=7), keeping offset +64 and extract lane 2!
        {
            let mut k = kit();
            let (load_fn, h, _) = make_raw_load_setup(&mut k, true);
            let i32t = k.m.int(32);
            let (op139, off, iu, m15, align) = (
                k.m.i32(139),
                k.m.i32(64),
                k.m.undef(i32t),
                k.m.i8(15),
                k.m.i32(4),
            );
            let r = k.m.call(k.b, load_fn, vec![op139, h, off, iu, m15, align]);
            let x2 = k.m.extract(k.b, r, 2);
            let x2i = k.m.cast(k.b, Cast::Bitcast, x2, i32t);
            let z0 = k.m.i32(0);
            k.m.call(k.b, k.writes, vec![x2i, z0]);
            k.m.terminate(k.b, Term::Ret);
            k.m.optimise(ALL);
            assert_eq!(
                raw_load_mask_and_off(&k.m, k.b),
                vec![(7, Some(64))],
                "must trim trailing lane 3 only and never shift offset forward"
            );
            let ext_lanes: Vec<u32> = k.m.blocks[k.b]
                .body
                .iter()
                .filter_map(|&id| match k.m.insts[id as usize].op {
                    Op::Extract(_, lane) => Some(lane),
                    _ => None,
                })
                .collect();
            assert_eq!(ext_lanes, vec![2], "extracted lane index must remain 2");
            k.m.write();
        }

        // 3. Negative: extractvalue(..., 4) (OOB/residency status) MUST block narrowing.
        {
            let mut k = kit();
            let (load_fn, h, _) = make_raw_load_setup(&mut k, false);
            let i32t = k.m.int(32);
            let (op139, off, iu, m15, align) = (
                k.m.i32(139),
                k.m.i32(0),
                k.m.undef(i32t),
                k.m.i8(15),
                k.m.i32(4),
            );
            let r = k.m.call(k.b, load_fn, vec![op139, h, off, iu, m15, align]);
            let x0 = k.m.extract(k.b, r, 0);
            let status = k.m.extract(k.b, r, 4);
            k.m.call(k.b, k.writes, vec![x0, status]);
            k.m.terminate(k.b, Term::Ret);
            k.m.optimise(ALL);
            assert_eq!(
                raw_load_mask_and_off(&k.m, k.b),
                vec![(15, Some(0))],
                "residency status extract (lane 4) must prevent narrowing"
            );
            k.m.write();
        }

        // 4. Negative: non-extract use (e.g. aggregate Phi) MUST block narrowing.
        {
            let mut k = kit();
            let (load_fn, h, ret_ty) = make_raw_load_setup(&mut k, false);
            let i32t = k.m.int(32);
            let (op139, off, iu, m15, align) = (
                k.m.i32(139),
                k.m.i32(0),
                k.m.undef(i32t),
                k.m.i8(15),
                k.m.i32(4),
            );
            let z0 = k.m.i32(0);
            let z1 = k.m.i32(1);
            let cond_v = k.m.call(k.b, k.reads, vec![z0, z1]);
            let cond = k.m.cmp(k.b, pred::NE, cond_v, z0);
            let left = k.m.new_block();
            let right = k.m.new_block();
            let join = k.m.new_block();
            k.m.terminate(k.b, Term::CondBr(cond, left, right));

            let r1 = k.m.call(left, load_fn, vec![op139, h, off, iu, m15, align]);
            k.m.terminate(left, Term::Br(join));
            let off2 = k.m.i32(16);
            let r2 = k.m.call(right, load_fn, vec![op139, h, off2, iu, m15, align]);
            k.m.terminate(right, Term::Br(join));

            let phi = k.m.phi(join, ret_ty);
            k.m.set_phi(phi, vec![(r1, left), (r2, right)]);
            let x0 = k.m.extract(join, phi, 0);
            k.m.call(join, k.writes, vec![x0, z0]);
            k.m.terminate(join, Term::Ret);
            k.m.optimise(ALL);
            assert_eq!(
                raw_load_mask_and_off(&k.m, left),
                vec![(15, Some(0))],
                "aggregate Phi user must prevent narrowing left load"
            );
            assert_eq!(
                raw_load_mask_and_off(&k.m, right),
                vec![(15, Some(16))],
                "aggregate Phi user must prevent narrowing right load"
            );
            k.m.write();
        }
    }

    #[test]
    fn wave1_dom_loads_reuses_srv_across_write_free_region_and_blocks_on_writes_atomics_barriers_uav() {
        let setup_annotated_handle = |k: &mut Kit, kind: u32| -> (V, V) {
            let i32t = k.m.int(32);
            let i8t = k.m.int(8);
            let i8p = k.m.ptr(i8t);
            let handle_ty = k.m.named_struct("dx.types.Handle", vec![i8p]);
            let props_ty = k.m.named_struct("dx.types.ResourceProperties", vec![i32t, i32t]);
            let ret_ty = k.m.named_struct("dx.types.ResRet.i32", vec![i32t, i32t, i32t, i32t, i32t]);
            let load_ty = k.m.func_ty(ret_ty, vec![i32t, handle_ty, i32t, i32t, i8t, i32t]);
            k.m.ptr(load_ty);
            let load_fn = k.m.function("dx.op.rawBufferLoad.i32", load_ty, Some(Attr::ReadOnly), false);
            let h_ty = k.m.func_ty(handle_ty, vec![i32t]);
            k.m.ptr(h_ty);
            let make_h = k.m.function("dx.op.createHandleFromBinding", h_ty, Some(Attr::ReadNone), false);
            let ann_ty = k.m.func_ty(handle_ty, vec![i32t, handle_ty, props_ty]);
            k.m.ptr(ann_ty);
            let ann_fn = k.m.function("dx.op.annotateHandle", ann_ty, Some(Attr::ReadNone), false);
            let op217 = k.m.i32(217);
            let op216 = k.m.i32(216);
            let raw_h = k.m.call(k.b, make_h, vec![op217]);
            let k_kind = k.m.i32(kind);
            let k_zero = k.m.i32(0);
            let props = k.m.aggregate(props_ty, &[k_kind, k_zero]);
            let ann_h = k.m.call(k.b, ann_fn, vec![op216, raw_h, props]);
            (load_fn, ann_h)
        };
        let count_raw_loads = |m: &Module| -> usize {
            m.blocks
                .iter()
                .flat_map(|blk| &blk.body)
                .filter(|&&id| match m.insts[id as usize].op {
                    Op::Call(f, _) => m.funcs[f as usize].name == "dx.op.rawBufferLoad.i32",
                    _ => false,
                })
                .count()
        };

        // 1. Positive: dominating SRV (kind=11) load reused inside dominated branch even when
        //    a UAV store happens AFTER the join (so FIXED cannot treat the buffer as immutable).
        {
            let mut k = kit();
            let (load_fn, srv_h) = setup_annotated_handle(&mut k, 11);
            let i32t = k.m.int(32);
            let (op139, off, iu, m1, align, z0, z1) = (
                k.m.i32(139),
                k.m.i32(0),
                k.m.undef(i32t),
                k.m.i8(1),
                k.m.i32(4),
                k.m.i32(0),
                k.m.i32(1),
            );
            let r0 = k.m.call(k.b, load_fn, vec![op139, srv_h, off, iu, m1, align]);
            let x0 = k.m.extract(k.b, r0, 0);
            let cond = k.m.cmp(k.b, pred::NE, x0, z0);
            let then_b = k.m.new_block();
            let join_b = k.m.new_block();
            k.m.terminate(k.b, Term::CondBr(cond, then_b, join_b));

            let r1 = k.m.call(then_b, load_fn, vec![op139, srv_h, off, iu, m1, align]);
            let x1 = k.m.extract(then_b, r1, 0);
            let sum = k.m.bin(then_b, Bin::Add, x1, z1);
            k.m.terminate(then_b, Term::Br(join_b));

            let phi = k.m.phi(join_b, i32t);
            k.m.set_phi(phi, vec![(sum, then_b), (x0, k.b)]);
            // Store after join makes `stores_to_buffers() == true` (disabling global FIXED).
            k.m.call(join_b, k.writes, vec![phi, z0]);
            k.m.terminate(join_b, Term::Ret);

            k.m.optimise(ALL);
            assert_eq!(count_raw_loads(&k.m), 1, "DOM_LOADS must reuse dominating SRV load across write-free branch");
            k.m.write();
        }

        // 2. Negative: intervening store (writable-view alias), atomic, or barrier MUST block reuse
        //    both in the same block and across a diamond join where one arm writes.
        for blocker in ["store", "atomic", "barrier", "diamond_store"] {
            let mut k = kit();
            let (load_fn, srv_h) = setup_annotated_handle(&mut k, 11);
            let i32t = k.m.int(32);
            let void = k.m.void();
            let bar_ty = k.m.func_ty(void, vec![i32t, i32t]);
            k.m.ptr(bar_ty);
            let bar_fn = k.m.function("dx.op.barrier", bar_ty, Some(Attr::NoDuplicate), false);
            let lds = k.m.global("lds", i32t, 3);
            let (op139, op80, m9, off, iu, m1, align, z0, z1) = (
                k.m.i32(139),
                k.m.i32(80),
                k.m.i32(9),
                k.m.i32(0),
                k.m.undef(i32t),
                k.m.i8(1),
                k.m.i32(4),
                k.m.i32(0),
                k.m.i32(1),
            );
            let r0 = k.m.call(k.b, load_fn, vec![op139, srv_h, off, iu, m1, align]);
            let x0 = k.m.extract(k.b, r0, 0);
            let cond = k.m.cmp(k.b, pred::NE, x0, z0);
            let left = k.m.new_block();
            let right = k.m.new_block();
            let join = k.m.new_block();
            match blocker {
                "store" => {
                    k.m.call(k.b, k.writes, vec![x0, z0]);
                    k.m.terminate(k.b, Term::CondBr(cond, left, join));
                    let r1 = k.m.call(left, load_fn, vec![op139, srv_h, off, iu, m1, align]);
                    let x1 = k.m.extract(left, r1, 0);
                    k.m.terminate(left, Term::Br(join));
                    k.m.terminate(right, Term::Ret);
                    let phi = k.m.phi(join, i32t);
                    k.m.set_phi(phi, vec![(x1, left), (x0, k.b)]);
                    k.m.call(join, k.writes, vec![phi, z1]);
                    k.m.terminate(join, Term::Ret);
                }
                "atomic" => {
                    let _ = k.m.atomic(k.b, super::super::Rmw::Add, lds, z1);
                    k.m.terminate(k.b, Term::CondBr(cond, left, join));
                    let r1 = k.m.call(left, load_fn, vec![op139, srv_h, off, iu, m1, align]);
                    let x1 = k.m.extract(left, r1, 0);
                    k.m.terminate(left, Term::Br(join));
                    k.m.terminate(right, Term::Ret);
                    let phi = k.m.phi(join, i32t);
                    k.m.set_phi(phi, vec![(x1, left), (x0, k.b)]);
                    k.m.call(join, k.writes, vec![phi, z1]);
                    k.m.terminate(join, Term::Ret);
                }
                "barrier" => {
                    k.m.call(k.b, bar_fn, vec![op80, m9]);
                    k.m.terminate(k.b, Term::CondBr(cond, left, join));
                    let r1 = k.m.call(left, load_fn, vec![op139, srv_h, off, iu, m1, align]);
                    let x1 = k.m.extract(left, r1, 0);
                    k.m.terminate(left, Term::Br(join));
                    k.m.terminate(right, Term::Ret);
                    let phi = k.m.phi(join, i32t);
                    k.m.set_phi(phi, vec![(x1, left), (x0, k.b)]);
                    k.m.call(join, k.writes, vec![phi, z1]);
                    k.m.terminate(join, Term::Ret);
                }
                "diamond_store" => {
                    // Only `left` stores to a writable view; `join` must start a fresh region!
                    k.m.terminate(k.b, Term::CondBr(cond, left, right));
                    k.m.call(left, k.writes, vec![x0, z0]);
                    k.m.terminate(left, Term::Br(join));
                    k.m.terminate(right, Term::Br(join));
                    let r1 = k.m.call(join, load_fn, vec![op139, srv_h, off, iu, m1, align]);
                    let x1 = k.m.extract(join, r1, 0);
                    k.m.call(join, k.writes, vec![x1, z1]);
                    k.m.terminate(join, Term::Ret);
                }
                _ => unreachable!(),
            }
            k.m.optimise(ALL);
            assert_eq!(
                count_raw_loads(&k.m),
                2,
                "intervening {blocker} must prevent DOM_LOADS reuse"
            );
            k.m.write();
        }

        // 3. Negative: writable RawBuffer UAV (kind = 11 | 0x1000) MUST NOT be CSE'd by DOM_LOADS.
        {
            let mut k = kit();
            let (load_fn, uav_h) = setup_annotated_handle(&mut k, 11 | 0x1000);
            let i32t = k.m.int(32);
            let (op139, off, iu, m1, align, z0, z1) = (
                k.m.i32(139),
                k.m.i32(0),
                k.m.undef(i32t),
                k.m.i8(1),
                k.m.i32(4),
                k.m.i32(0),
                k.m.i32(1),
            );
            let r0 = k.m.call(k.b, load_fn, vec![op139, uav_h, off, iu, m1, align]);
            let x0 = k.m.extract(k.b, r0, 0);
            let cond = k.m.cmp(k.b, pred::NE, x0, z0);
            let then_b = k.m.new_block();
            let join_b = k.m.new_block();
            k.m.terminate(k.b, Term::CondBr(cond, then_b, join_b));

            let r1 = k.m.call(then_b, load_fn, vec![op139, uav_h, off, iu, m1, align]);
            let x1 = k.m.extract(then_b, r1, 0);
            let sum = k.m.bin(then_b, Bin::Add, x1, z1);
            k.m.terminate(then_b, Term::Br(join_b));

            let phi = k.m.phi(join_b, i32t);
            k.m.set_phi(phi, vec![(sum, then_b), (x0, k.b)]);
            k.m.call(join_b, k.writes, vec![phi, z0]);
            k.m.terminate(join_b, Term::Ret);

            // Disable FIXED so only DOM_LOADS is tested on the writable UAV handle.
            k.m.optimise(ALL & !FIXED);
            assert_eq!(
                count_raw_loads(&k.m),
                2,
                "DOM_LOADS must never CSE loads through a writable UAV handle (kind=0x100b)"
            );
            k.m.write();
        }
    }

    #[test]
    fn wave1_dom_loads_preserves_dominator_entry_when_child_differs_in_heap_index_kind() {
        // Dominator D has SRV load L0 (used as uniform heap index); child C1
        // has identical SRV load L1 (used as non-uniform heap index -> kept
        // apart by `kinds_apart`) and has its own child C1_sub; sibling C2
        // (dominated by D) has identical SRV load L2 (uniform heap index).
        // C1 must NOT overwrite D's `known_dom_loads` entry (which `dom_loads_undo`
        // would delete on leave, causing sibling C2 to miss CSE with L0).
        let mut k = kit();
        let i32t = k.m.int(32);
        let i8t = k.m.int(8);
        let i1t = k.m.int(1);
        let i8p = k.m.ptr(i8t);
        let void = k.m.void();
        let handle_ty = k.m.named_struct("dx.types.Handle", vec![i8p]);
        let props_ty = k.m.named_struct("dx.types.ResourceProperties", vec![i32t, i32t]);
        let res_ret = k.m.named_struct("dx.types.ResRet.i32", vec![i32t, i32t, i32t, i32t, i32t]);
        let heap_ty = k.m.func_ty(handle_ty, vec![i32t, i32t, i1t, i1t]);
        let heap_fn = k.m.function("dx.op.createHandleFromHeap", heap_ty, Some(Attr::ReadOnly), false);
        let annotate_ty = k.m.func_ty(handle_ty, vec![i32t, handle_ty, props_ty]);
        let annotate_fn = k.m.function("dx.op.annotateHandle", annotate_ty, Some(Attr::ReadNone), false);
        let load_ty = k.m.func_ty(res_ret, vec![i32t, handle_ty, i32t, i32t, i8t, i32t]);
        let load_fn = k.m.function("dx.op.rawBufferLoad.i32", load_ty, Some(Attr::ReadOnly), false);
        let store_ty = k.m.func_ty(
            void,
            vec![i32t, handle_ty, i32t, i32t, i32t, i32t, i32t, i32t, i8t, i32t],
        );
        let store_fn = k.m.function("dx.op.rawBufferStore.i32", store_ty, None, false);

        let (op218, op216, op139, op140) = (k.m.i32(218), k.m.i32(216), k.m.i32(139), k.m.i32(140));
        let (b_false, b_true) = (k.m.bool(false), k.m.bool(true));
        let (z0, z1, z4, iu, m1) = (k.m.i32(0), k.m.i32(1), k.m.i32(4), k.m.undef(i32t), k.m.i8(1));
        let (k11, k_uav) = (k.m.i32(11), k.m.i32(11 | 0x1000));
        let srv_props = k.m.aggregate(props_ty, &[k11, z0]);
        let uav_props = k.m.aggregate(props_ty, &[k_uav, z0]);

        let raw_srv = k.m.call(k.b, heap_fn, vec![op218, z0, b_false, b_false]);
        let srv_h = k.m.call(k.b, annotate_fn, vec![op216, raw_srv, srv_props]);
        let raw_uav = k.m.call(k.b, heap_fn, vec![op218, z1, b_false, b_false]);
        let uav_h = k.m.call(k.b, annotate_fn, vec![op216, raw_uav, uav_props]);

        // Dominator D: L0 (uniform heap index).
        let l0 = k.m.call(k.b, load_fn, vec![op139, srv_h, z0, iu, m1, z4]);
        let h0 = k.m.call(k.b, heap_fn, vec![op218, l0, b_false, b_false]);
        let x0 = k.m.extract(k.b, l0, 0);
        let cond1 = k.m.cmp(k.b, pred::NE, x0, z0);
        let cond2 = k.m.cmp(k.b, pred::NE, x0, z1);

        let c1 = k.m.new_block();
        let c1_sub = k.m.new_block();
        let c2 = k.m.new_block();
        let exit = k.m.new_block();
        k.m.terminate(k.b, Term::CondBr(cond1, c1, c2));

        // Child C1: L1 (non-uniform heap index -> kept apart from L0) + child C1_sub.
        let l1 = k.m.call(c1, load_fn, vec![op139, srv_h, z0, iu, m1, z4]);
        let h1 = k.m.call(c1, heap_fn, vec![op218, l1, b_false, b_true]);
        let x1 = k.m.extract(c1, l1, 0);
        k.m.call(c1, k.writes, vec![x1, z0]);
        k.m.terminate(c1, Term::CondBr(cond2, c1_sub, exit));

        k.m.call(c1_sub, k.writes, vec![x1, z1]);
        k.m.terminate(c1_sub, Term::Br(exit));

        // Sibling C2: L2 (uniform heap index -> MUST reuse dominator L0!).
        let l2 = k.m.call(c2, load_fn, vec![op139, srv_h, z0, iu, m1, z4]);
        let h2 = k.m.call(c2, heap_fn, vec![op218, l2, b_false, b_false]);
        let x2 = k.m.extract(c2, l2, 0);
        k.m.call(c2, k.writes, vec![x2, z0]);
        k.m.terminate(c2, Term::Br(exit));

        // Keep handles live and include a buffer store in exit so `FIXED` does not preempt `DOM_LOADS`.
        let phi_h = k.m.phi(exit, handle_ty);
        k.m.set_phi(phi_h, vec![(h1, c1), (h1, c1_sub), (h2, c2)]);
        let phi_x = k.m.phi(exit, i32t);
        k.m.set_phi(phi_x, vec![(x1, c1), (x1, c1_sub), (x2, c2)]);
        k.m.call(exit, store_fn, vec![op140, uav_h, z0, iu, phi_x, z0, z0, z0, m1, z4]);
        k.m.call(exit, store_fn, vec![op140, h0, z1, iu, x0, z0, z0, z0, m1, z4]);
        k.m.call(exit, store_fn, vec![op140, phi_h, z4, iu, phi_x, z0, z0, z0, m1, z4]);
        k.m.terminate(exit, Term::Ret);

        let block_loads = |m: &Module, b: usize| -> usize {
            m.blocks[b]
                .body
                .iter()
                .filter(|&&id| {
                    matches!(m.insts[id as usize].op, Op::Call(f, _) if m.funcs[f as usize].name == "dx.op.rawBufferLoad.i32")
                })
                .count()
        };

        k.m.optimise(ALL);
        assert_eq!(block_loads(&k.m, k.b), 1, "dominator D must keep L0");
        assert_eq!(block_loads(&k.m, c1), 1, "child C1 must keep L1 due to kinds_apart");
        assert_eq!(
            block_loads(&k.m, c2),
            0,
            "sibling C2 must reuse dominator L0 (C1 must not overwrite/erase D's known_dom_loads entry)"
        );
        k.m.write();
    }

    #[test]
    fn wave2_int_range_wrap_boundaries_and_simplifications() {
        let mut k = kit();
        let (i8t, i16t, i32t, i64t) = (k.m.int(8), k.m.int(16), k.m.int(32), k.m.int(64));
        let bin_ty = k.m.func_ty(i32t, vec![i32t, i32t, i32t]);
        k.m.ptr(bin_ty);
        let bin_fn = k.m.function("dx.op.binary.i32", bin_ty, Some(Attr::ReadNone), false);
        let tert_ty = k.m.func_ty(i32t, vec![i32t, i32t, i32t, i32t]);
        k.m.ptr(tert_ty);
        let tert_fn = k.m.function("dx.op.tertiary.i32", tert_ty, Some(Attr::ReadNone), false);
        let (op39, op40, op49, op51, op52) = (
            k.m.i32(39),
            k.m.i32(40),
            k.m.i32(49),
            k.m.i32(51),
            k.m.i32(52),
        );
        let (z0, z1, z4, z5, z8, z15, z16, zff, zfff0) = (
            k.m.i32(0),
            k.m.i32(1),
            k.m.i32(4),
            k.m.i32(5),
            k.m.i32(8),
            k.m.i32(15),
            k.m.i32(16),
            k.m.i32(0xFF),
            k.m.i32(0xFFF0),
        );
        let k_max_m1 = k.m.i32(0xFFFF_FFFE);
        let k_max = k.m.i32(0xFFFF_FFFF);

        let unk = k.m.call(k.b, k.reads, vec![z0, z0]);
        // Exact 32-bit wrap boundary: max(a) = 0xFFFF_FFFE, b = 1 -> cannot wrap;
        // max(a) = 0xFFFF_FFFF, b = 1 -> CAN wrap!
        let bounded_no_wrap = k.m.call(k.b, bin_fn, vec![op40, unk, k_max_m1]);
        let sum_no_wrap = k.m.bin(k.b, Bin::Add, bounded_no_wrap, z1);
        let carry_no_wrap = k.m.cmp(k.b, pred::IULT, sum_no_wrap, bounded_no_wrap);
        let umax_no_wrap = k.m.call(k.b, bin_fn, vec![op39, sum_no_wrap, bounded_no_wrap]);

        let sum_can_wrap = k.m.bin(k.b, Bin::Add, unk, z1);
        let carry_can_wrap = k.m.cmp(k.b, pred::IULT, sum_can_wrap, unk);
        let umax_can_wrap = k.m.call(k.b, bin_fn, vec![op39, sum_can_wrap, unk]);

        // Exact 64-bit wrap boundary: zext(i32) + 1 cannot wrap in i64,
        // whereas unk64 + 1 CAN wrap in i64.
        let unk64_zext = k.m.cast(k.b, Cast::ZExt, unk, i64t);
        let one64 = k.m.int_const(i64t, 1);
        let sum64_ok = k.m.bin(k.b, Bin::Add, unk64_zext, one64);
        let carry64_ok = k.m.cmp(k.b, pred::IULT, sum64_ok, unk64_zext);
        let unk64_sext = k.m.cast(k.b, Cast::SExt, unk, i64t);
        let sum64_wrap = k.m.bin(k.b, Bin::Add, unk64_sext, one64);
        let carry64_wrap = k.m.cmp(k.b, pred::IULT, sum64_wrap, unk64_sext);

        // DXIL Ubfe (52, width=4 -> max 15) vs Ibfe (51, width=4 -> signed, max u32::MAX!).
        let ubfe4 = k.m.call(k.b, tert_fn, vec![op52, z4, z0, unk]);
        let ibfe4 = k.m.call(k.b, tert_fn, vec![op51, z4, z0, unk]);
        let cmp_ubfe_lt16 = k.m.cmp(k.b, pred::IULT, ubfe4, z16); // provably true!
        let cmp_ubfe_lt15 = k.m.cmp(k.b, pred::IULT, ubfe4, z15); // NOT provably true (can be 15)!
        let cmp_ibfe_lt16 = k.m.cmp(k.b, pred::IULT, ibfe4, z16); // NOT provably true (signed -1 = 0xFFFF_FFFF)!

        // UMad (49) bounded: (unk & 0xFF) * 4 + 5 <= 1025 -> UMin(..., 2000) simplifies to umad.
        let byte_v = k.m.bin(k.b, Bin::And, unk, zff);
        let umad_v = k.m.call(k.b, tert_fn, vec![op49, byte_v, z4, z5]);
        let k2000 = k.m.i32(2000);
        let umin_umad = k.m.call(k.b, bin_fn, vec![op40, umad_v, k2000]);

        // Redundant mask with low_bits_zero: ((unk & 0xFF) << 4) & 0xFFF0 == (unk & 0xFF) << 4,
        // while (unk << 4) & 0xFFF0 MUST stay (high bits can be set!).
        let shl_bounded = k.m.bin(k.b, Bin::Shl, byte_v, z4);
        let mask_redundant = k.m.bin(k.b, Bin::And, shl_bounded, zfff0);
        let shl_unbounded = k.m.bin(k.b, Bin::Shl, unk, z4);
        let mask_needed = k.m.bin(k.b, Bin::And, shl_unbounded, zfff0);

        // Cast composition: SExt(ZExt(i8 -> i16) -> i32) -> ZExt(i8 -> i32),
        // while ZExt(SExt(i8 -> i16) -> i32) MUST stay two casts!
        let x8 = k.m.cast(k.b, Cast::Trunc, unk, i8t);
        let z16_v = k.m.cast(k.b, Cast::ZExt, x8, i16t);
        let sext_zext = k.m.cast(k.b, Cast::SExt, z16_v, i32t);
        let s16_v = k.m.cast(k.b, Cast::SExt, x8, i16t);
        let zext_sext = k.m.cast(k.b, Cast::ZExt, s16_v, i32t);

        // Sink every result so DEAD keeps them observable.
        let sink_b = |k: &mut Kit, b_v: V, slot: V| {
            let z = k.m.cast(k.b, Cast::ZExt, b_v, i32t);
            k.m.call(k.b, k.writes, vec![z, slot]);
        };
        sink_b(&mut k, carry_no_wrap, z0);
        sink_b(&mut k, carry_can_wrap, z1);
        sink_b(&mut k, carry64_ok, z4);
        sink_b(&mut k, carry64_wrap, z5);
        sink_b(&mut k, cmp_ubfe_lt16, z8);
        sink_b(&mut k, cmp_ubfe_lt15, z15);
        sink_b(&mut k, cmp_ibfe_lt16, z16);
        k.m.call(k.b, k.writes, vec![umax_no_wrap, zff]);
        k.m.call(k.b, k.writes, vec![umax_can_wrap, zfff0]);
        k.m.call(k.b, k.writes, vec![umin_umad, k2000]);
        k.m.call(k.b, k.writes, vec![mask_redundant, k_max_m1]);
        k.m.call(k.b, k.writes, vec![mask_needed, k_max]);
        let (s100, s101) = (k.m.i32(100), k.m.i32(101));
        k.m.call(k.b, k.writes, vec![sext_zext, s100]);
        k.m.call(k.b, k.writes, vec![zext_sext, s101]);
        k.m.terminate(k.b, Term::Ret);

        // Check exact bounds directly before running optimise.
        assert_eq!(k.m.unsigned_max(ubfe4, 32, 6), 15);
        assert_eq!(k.m.unsigned_max(ibfe4, 32, 6), u32::MAX as u64);
        assert_eq!(k.m.unsigned_max(umad_v, 32, 6), 255 * 4 + 5);
        assert!(k.m.add_cannot_wrap(bounded_no_wrap, z1, 32, 8));
        assert!(!k.m.add_cannot_wrap(unk, z1, 32, 8));
        assert!(k.m.add_cannot_wrap(unk64_zext, one64, 64, 8));
        assert!(!k.m.add_cannot_wrap(unk64_sext, one64, 64, 8));

        k.m.optimise(ALL);

        let V::Func(writes_fn) = k.writes else { unreachable!() };
        let write_val_for = |m: &Module, slot: V| -> V {
            m.blocks[0]
                .body
                .iter()
                .find_map(|&id| match &m.insts[id as usize].op {
                    Op::Call(f, args) if *f == writes_fn && args.len() == 2 && args[1] == slot => {
                        Some(args[0])
                    }
                    _ => None,
                })
                .expect("write for slot")
        };
        // Non-wrapping 32-bit and 64-bit carry checks folded to 0 (false).
        assert_eq!(k.m.int_k(write_val_for(&k.m, z0)), Some((32, 0)));
        assert_eq!(k.m.int_k(write_val_for(&k.m, z4)), Some((32, 0)));
        // Potentially wrapping carry checks remain non-constant.
        assert!(k.m.int_k(write_val_for(&k.m, z1)).is_none());
        assert!(k.m.int_k(write_val_for(&k.m, z5)).is_none());
        // Ubfe(4) < 16 folded to 1; Ubfe(4) < 15 and Ibfe(4) < 16 remain non-constant.
        assert_eq!(k.m.int_k(write_val_for(&k.m, z8)), Some((32, 1)));
        assert!(k.m.int_k(write_val_for(&k.m, z15)).is_none());
        assert!(k.m.int_k(write_val_for(&k.m, z16)).is_none());
        // UMax(sum_no_wrap, base) folded to sum_no_wrap; UMax(sum_can_wrap, unk) kept as Call.
        assert_eq!(write_val_for(&k.m, zff), sum_no_wrap);
        assert!(matches!(
            write_val_for(&k.m, zfff0),
            V::Inst(id) if matches!(k.m.insts[id as usize].op, Op::Call(..))
        ));
        // UMin(umad, 2000) folded to umad_v.
        assert_eq!(write_val_for(&k.m, k2000), umad_v);
        // Redundant mask folded to shl_bounded; needed mask kept as Bin::And.
        assert_eq!(write_val_for(&k.m, k_max_m1), shl_bounded);
        assert!(matches!(
            write_val_for(&k.m, k_max),
            V::Inst(id) if matches!(k.m.insts[id as usize].op, Op::Bin(Bin::And, ..))
        ));
        // SExt(ZExt(x8 -> i16) -> i32) composed into ZExt(x8 -> i32); ZExt(SExt) kept two-step.
        let V::Inst(sz_id) = write_val_for(&k.m, s100) else { unreachable!() };
        assert!(matches!(k.m.insts[sz_id as usize].op, Op::Cast(Cast::ZExt, v) if v == x8));
        let V::Inst(zs_id) = write_val_for(&k.m, s101) else { unreachable!() };
        assert!(matches!(k.m.insts[zs_id as usize].op, Op::Cast(Cast::ZExt, v) if v == s16_v));
        k.m.write();
    }

    #[test]
    fn wave2_guards_removes_redundant_selects_and_guards_divergent_or_unsafe_uses() {
        // 1. Positive (select-guard through pure ALU) + Negative (integer UDiv guard).
        {
            let mut k = kit();
            let (z0, z1, z2, z3, z4) = (
                k.m.i32(0),
                k.m.i32(1),
                k.m.i32(2),
                k.m.i32(3),
                k.m.i32(4),
            );
            let x = k.m.call(k.b, k.reads, vec![z0, z0]);
            let t = k.m.call(k.b, k.reads, vec![z0, z1]);
            let f = k.m.call(k.b, k.reads, vec![z0, z2]);
            let g = k.m.call(k.b, k.reads, vec![z0, z3]);
            let c = k.m.cmp(k.b, pred::NE, x, z0);

            // Positive: `inner` only observed when `c == true` via pure `add`.
            let inner = k.m.select(k.b, c, t, f);
            let alu = k.m.bin(k.b, Bin::Add, inner, z1);
            let outer = k.m.select(k.b, c, alu, g);

            // Negative: integer `UDiv` guard (`select(c, x, 1)`) must NOT be stripped!
            let div_guard = k.m.select(k.b, c, x, z1);
            let quot = k.m.bin(k.b, Bin::UDiv, t, div_guard);
            let outer_div = k.m.select(k.b, c, quot, z0);

            k.m.call(k.b, k.writes, vec![outer, z0]);
            k.m.call(k.b, k.writes, vec![outer_div, z4]);
            k.m.terminate(k.b, Term::Ret);

            k.m.optimise(GUARDS | DEAD);

            // `inner` was removed; `alu` now reads `t` directly!
            let V::Inst(alu_id) = alu else { unreachable!() };
            assert!(
                matches!(k.m.insts[alu_id as usize].op, Op::Bin(Bin::Add, a, b) if a == t && b == z1),
                "guarded inner select through pure add must collapse to `t`"
            );
            // `div_guard` MUST remain intact as the divisor of `quot`!
            let V::Inst(q_id) = quot else { unreachable!() };
            assert!(
                matches!(k.m.insts[q_id as usize].op, Op::Bin(Bin::UDiv, a, b) if a == t && b == div_guard),
                "integer UDiv guard select must NOT be removed"
            );
            k.m.write();
        }

        // 2. Positive (dominating CondBr guard for earlier select) + Negatives
        //    (used on both sides, cross-lane wave op in guarded block).
        {
            let mut k = kit();
            let i32t = k.m.int(32);
            let wave_ty = k.m.func_ty(i32t, vec![i32t, i32t]);
            k.m.ptr(wave_ty);
            let wave_fn = k.m.function("dx.op.waveActiveOp.i32", wave_ty, Some(Attr::ReadOnly), false);
            let (z0, z1, z2, z3, z4) = (
                k.m.i32(0),
                k.m.i32(1),
                k.m.i32(2),
                k.m.i32(3),
                k.m.i32(4),
            );
            let x = k.m.call(k.b, k.reads, vec![z0, z0]);
            let t = k.m.call(k.b, k.reads, vec![z0, z1]);
            let f = k.m.call(k.b, k.reads, vec![z0, z2]);
            let c = k.m.cmp(k.b, pred::NE, x, z0);

            // Positive: only observed via lane-local store inside `then_b` (dominated by c == true).
            let dom_sel = k.m.select(k.b, c, t, f);
            let dom_alu = k.m.bin(k.b, Bin::Add, dom_sel, z2);
            // Negative A: observed in BOTH `then_b` and `else_b`.
            let both_sel = k.m.select(k.b, c, t, f);
            let both_alu = k.m.bin(k.b, Bin::Add, both_sel, z3);
            // Negative B: observed by cross-lane `waveActiveOp` in `then_b`.
            let wave_sel = k.m.select(k.b, c, t, f);

            let then_b = k.m.new_block();
            let else_b = k.m.new_block();
            k.m.terminate(k.b, Term::CondBr(c, then_b, else_b));

            k.m.call(then_b, k.writes, vec![dom_alu, z0]);
            k.m.call(then_b, k.writes, vec![both_alu, z1]);
            let wv = k.m.call(then_b, wave_fn, vec![z4, wave_sel]);
            k.m.call(then_b, k.writes, vec![wv, z2]);
            k.m.terminate(then_b, Term::Ret);

            k.m.call(else_b, k.writes, vec![both_alu, z3]);
            k.m.terminate(else_b, Term::Ret);

            k.m.optimise(GUARDS | DEAD);

            let V::Inst(dom_alu_id) = dom_alu else { unreachable!() };
            assert!(
                matches!(k.m.insts[dom_alu_id as usize].op, Op::Bin(Bin::Add, a, b) if a == t && b == z2),
                "select only observed under dominating true branch must collapse to `t`"
            );
            let V::Inst(both_alu_id) = both_alu else { unreachable!() };
            assert!(
                matches!(k.m.insts[both_alu_id as usize].op, Op::Bin(Bin::Add, a, _) if a == both_sel),
                "select observed on both sides of branch must NOT collapse"
            );
            let V::Inst(wv_id) = wv else { unreachable!() };
            assert!(
                matches!(&k.m.insts[wv_id as usize].op, Op::Call(_, args) if args[1] == wave_sel),
                "select consumed by cross-lane wave op must NOT collapse"
            );
            k.m.write();
        }

        // 3. Negative (non-dominating / divergent join block):
        //    `entry -> CondBr(c2, b1, b2)`; `b1 -> CondBr(c, join_t, other)`; `b2 -> Br(join_t)`.
        //    `join_t` is reached both when `c == true` (from b1) and regardless of `c` (from b2),
        //    so `c` does NOT dominate `join_t` and `div_sel` MUST stay!
        {
            let mut k = kit();
            let (z0, z1, z2, z3) = (k.m.i32(0), k.m.i32(1), k.m.i32(2), k.m.i32(3));
            let x = k.m.call(k.b, k.reads, vec![z0, z0]);
            let y = k.m.call(k.b, k.reads, vec![z0, z1]);
            let t = k.m.call(k.b, k.reads, vec![z0, z2]);
            let f = k.m.call(k.b, k.reads, vec![z0, z3]);
            let c = k.m.cmp(k.b, pred::NE, x, z0);
            let c2 = k.m.cmp(k.b, pred::NE, y, z0);
            let div_sel = k.m.select(k.b, c, t, f);

            let b1 = k.m.new_block();
            let b2 = k.m.new_block();
            let join_t = k.m.new_block();
            let other = k.m.new_block();
            k.m.terminate(k.b, Term::CondBr(c2, b1, b2));
            k.m.terminate(b1, Term::CondBr(c, join_t, other));
            k.m.terminate(b2, Term::Br(join_t));
            k.m.call(join_t, k.writes, vec![div_sel, z0]);
            k.m.terminate(join_t, Term::Ret);
            k.m.call(other, k.writes, vec![z1, z1]);
            k.m.terminate(other, Term::Ret);

            k.m.optimise(ALL);

            assert_eq!(
                stores(&k.m, join_t),
                vec![vec![div_sel, z0]],
                "select used in non-dominating join block must NOT be folded"
            );
            k.m.write();
        }
    }

    #[test]
    fn wave2_int_idioms_bfe_countbits_mbcnt_and_select_trees() {
        // 1. Bitfield extracts (Ubfe=52, Ibfe=51, zero-offset mask) + negatives + no FP loss.
        {
            let mut k = kit();
            let (i32t, f32t) = (k.m.int(32), k.m.float());
            let f16_to_f32_ty = k.m.func_ty(f32t, vec![i32t, i32t]);
            k.m.ptr(f16_to_f32_ty);
            let f16_to_f32 =
                k.m.function("dx.op.legacyF16ToF32", f16_to_f32_ty, Some(Attr::ReadNone), false);
            let f32_to_f16_ty = k.m.func_ty(i32t, vec![i32t, f32t]);
            k.m.ptr(f32_to_f16_ty);
            let f32_to_f16 =
                k.m.function("dx.op.legacyF32ToF16", f32_to_f16_ty, Some(Attr::ReadNone), false);

            let (z0, z1, z5, z8, z12, z16, z20, z31, z3f, zff) = (
                k.m.i32(0),
                k.m.i32(1),
                k.m.i32(5),
                k.m.i32(8),
                k.m.i32(12),
                k.m.i32(16),
                k.m.i32(20),
                k.m.i32(31),
                k.m.i32(0x3F),
                k.m.i32(0xFF),
            );
            let x = k.m.call(k.b, k.reads, vec![z0, z0]);
            let y = k.m.call(k.b, k.reads, vec![z0, z1]);
            let y31 = k.m.bin(k.b, Bin::And, y, z31);

            // (x >>u 5) & 0xFF -> Ubfe(52, 8, 5, x)
            let shr5 = k.m.bin(k.b, Bin::LShr, x, z5);
            let bfe_const = k.m.bin(k.b, Bin::And, shr5, zff);
            // (x >>u (y & 31)) & 0x3F -> Ubfe(52, 6, y31, x)
            let shr_dyn_ok = k.m.bin(k.b, Bin::LShr, x, y31);
            let bfe_dyn_ok = k.m.bin(k.b, Bin::And, shr_dyn_ok, z3f);
            // Negative: unbounded offset `y` must NOT become Ubfe!
            let shr_dyn_bad = k.m.bin(k.b, Bin::LShr, x, y);
            let bfe_dyn_bad = k.m.bin(k.b, Bin::And, shr_dyn_bad, z3f);
            // (x << 12) >>u 20 -> Ubfe(52, 12, 8, x)
            let shl12 = k.m.bin(k.b, Bin::Shl, x, z12);
            let bfe_shl_u = k.m.bin(k.b, Bin::LShr, shl12, z20);
            // (x << 12) >>a 20 -> Ibfe(51, 12, 8, x)
            let bfe_shl_s = k.m.bin(k.b, Bin::AShr, shl12, z20);
            // (x << 16) >>a 16 -> Ibfe(51, 16, 0, x)
            let shl16 = k.m.bin(k.b, Bin::Shl, x, z16);
            let ibfe_sext = k.m.bin(k.b, Bin::AShr, shl16, z16);
            // (x << 16) >>u 16 -> And(x, 0xFFFF)
            let ubfe_zero_off = k.m.bin(k.b, Bin::LShr, shl16, z16);
            // Negative: r < l ((x << 12) >>u 8) must stay LShr(Shl).
            let shl_not_bfe = k.m.bin(k.b, Bin::LShr, shl12, z8);
            // Negative: legacyF16ToF32(legacyF32ToF16(f)) must NOT be dropped even with fast_fp!
            let xf = k.m.cast(k.b, Cast::Bitcast, x, f32t);
            let op130 = k.m.i32(130);
            let op131 = k.m.i32(131);
            let h16 = k.m.call(k.b, f32_to_f16, vec![op130, xf]);
            let f_rt = k.m.call(k.b, f16_to_f32, vec![op131, h16]);
            let f_rt_i = k.m.cast(k.b, Cast::Bitcast, f_rt, i32t);

            for (slot_idx, val) in [
                bfe_const,
                bfe_dyn_ok,
                bfe_dyn_bad,
                bfe_shl_u,
                bfe_shl_s,
                ibfe_sext,
                ubfe_zero_off,
                shl_not_bfe,
                f_rt_i,
            ]
            .into_iter()
            .enumerate()
            {
                let slot = k.m.i32(100 + slot_idx as u32);
                k.m.call(k.b, k.writes, vec![val, slot]);
            }
            k.m.terminate(k.b, Term::Ret);

            k.m.optimise(ALL);

            let check_bfe = |m: &Module, v: V, want_op: u64, want_w: u64, want_off: Option<u64>, want_val: V| {
                let V::Inst(id) = v else { panic!("expected inst") };
                let Op::Call(f, args) = &m.insts[id as usize].op else {
                    panic!("expected Call for BFE");
                };
                assert_eq!(m.funcs[*f as usize].name, "dx.op.tertiary.i32");
                assert_eq!(m.int_k(args[0]), Some((32, want_op)));
                assert_eq!(m.int_k(args[1]), Some((32, want_w)));
                if let Some(off) = want_off {
                    assert_eq!(m.int_k(args[2]), Some((32, off)));
                }
                assert_eq!(args[3], want_val);
            };
            check_bfe(&k.m, bfe_const, 52, 8, Some(5), x);
            check_bfe(&k.m, bfe_dyn_ok, 52, 6, None, x);
            let V::Inst(bad_id) = bfe_dyn_bad else { unreachable!() };
            assert!(
                matches!(k.m.insts[bad_id as usize].op, Op::Bin(Bin::And, ..)),
                "unbounded LShr offset must NOT become Ubfe"
            );
            check_bfe(&k.m, bfe_shl_u, 52, 12, Some(8), x);
            check_bfe(&k.m, bfe_shl_s, 51, 12, Some(8), x);
            check_bfe(&k.m, ibfe_sext, 51, 16, Some(0), x);
            let V::Inst(zoff_id) = ubfe_zero_off else { unreachable!() };
            assert!(
                matches!(k.m.insts[zoff_id as usize].op, Op::Bin(Bin::And, v, m) if v == x && k.m.int_k(m) == Some((32, 0xFFFF))),
                "(x << 16) >>u 16 must simplify to x & 0xFFFF"
            );
            let V::Inst(nb_id) = shl_not_bfe else { unreachable!() };
            assert!(
                matches!(k.m.insts[nb_id as usize].op, Op::Bin(Bin::LShr, ..)),
                "(x << 12) >>u 8 (r < l) must NOT become BFE"
            );
            // FP16 roundtrip call MUST remain untouched.
            assert!(
                k.m.blocks[k.b].body.iter().any(|&id| matches!(
                    k.m.insts[id as usize].op,
                    Op::Call(f, _) if k.m.funcs[f as usize].name == "dx.op.legacyF16ToF32"
                )),
                "IDIOMS must NOT strip legacyF16ToF32(legacyF32ToF16(x))"
            );
            k.m.write();
        }

        // 2. Countbits / mbcnt clamps & Wave64 lane-count pair.
        {
            let mut k = kit();
            let i32t = k.m.int(32);
            let ub_ty = k.m.func_ty(i32t, vec![i32t, i32t]);
            k.m.ptr(ub_ty);
            let ub_fn = k.m.function("dx.op.unaryBits.i32", ub_ty, Some(Attr::ReadNone), false);
            let (op31, z0, z1, z31, z32, z63, zall, zpat) = (
                k.m.i32(31),
                k.m.i32(0),
                k.m.i32(1),
                k.m.i32(31),
                k.m.i32(32),
                k.m.i32(63),
                k.m.i32(u32::MAX),
                k.m.i32(0xA5A5_0F0F),
            );
            let x = k.m.call(k.b, k.reads, vec![z0, z0]);

            // Constant countbits(0xA5A5_0F0F) == 16.
            let cb_const = k.m.call(k.b, ub_fn, vec![op31, zpat]);
            // countbits((1 << (x & 31)) - 1) == x & 31.
            let x31 = k.m.bin(k.b, Bin::And, x, z31);
            let shl_ok = k.m.bin(k.b, Bin::Shl, z1, x31);
            let lo_mask_ok = k.m.bin(k.b, Bin::Sub, shl_ok, z1);
            let cb_low_ok = k.m.call(k.b, ub_fn, vec![op31, lo_mask_ok]);
            // Negative: unbounded countbits((1 << x) - 1) must stay!
            let shl_bad = k.m.bin(k.b, Bin::Shl, z1, x);
            let lo_mask_bad = k.m.bin(k.b, Bin::Sub, shl_bad, z1);
            let cb_low_bad = k.m.call(k.b, ub_fn, vec![op31, lo_mask_bad]);

            // Wave64 mbcnt pair on unbounded `x`: lo + hi -> UMin(x, 64).
            let ge32 = k.m.cmp(k.b, pred::IUGE, x, z32);
            let m_lo = k.m.select(k.b, ge32, zall, lo_mask_ok);
            let c_lo = k.m.call(k.b, ub_fn, vec![op31, m_lo]);
            let lt32 = k.m.cmp(k.b, pred::IULT, x, z32);
            let x_sub_32 = k.m.bin(k.b, Bin::Sub, x, z32);
            let y_hi = k.m.select(k.b, lt32, z0, x_sub_32);
            let y_ge32 = k.m.cmp(k.b, pred::IUGE, y_hi, z32);
            let y31 = k.m.bin(k.b, Bin::And, y_hi, z31);
            let y_shl = k.m.bin(k.b, Bin::Shl, z1, y31);
            let y_mask = k.m.bin(k.b, Bin::Sub, y_shl, z1);
            let m_hi = k.m.select(k.b, y_ge32, zall, y_mask);
            let c_hi = k.m.call(k.b, ub_fn, vec![op31, m_hi]);
            let pair_sum = k.m.bin(k.b, Bin::Add, c_lo, c_hi);

            // Wave64 mbcnt pair on `x63 = x & 63` (bounded <= 63 <= 64): folds directly to `x63`!
            let x63 = k.m.bin(k.b, Bin::And, x, z63);
            let ge32_b = k.m.cmp(k.b, pred::IUGE, x63, z32);
            let x63_31 = k.m.bin(k.b, Bin::And, x63, z31);
            let x63_shl = k.m.bin(k.b, Bin::Shl, z1, x63_31);
            let x63_mask = k.m.bin(k.b, Bin::Sub, x63_shl, z1);
            let m_lo_b = k.m.select(k.b, ge32_b, zall, x63_mask);
            let c_lo_b = k.m.call(k.b, ub_fn, vec![op31, m_lo_b]);
            let lt32_b = k.m.cmp(k.b, pred::IULT, x63, z32);
            let x63_sub = k.m.bin(k.b, Bin::Sub, x63, z32);
            let y_hi_b = k.m.select(k.b, lt32_b, z0, x63_sub);
            let y_ge32_b = k.m.cmp(k.b, pred::IUGE, y_hi_b, z32);
            let y31_b = k.m.bin(k.b, Bin::And, y_hi_b, z31);
            let y31_b_shl = k.m.bin(k.b, Bin::Shl, z1, y31_b);
            let y31_b_mask = k.m.bin(k.b, Bin::Sub, y31_b_shl, z1);
            let m_hi_b = k.m.select(k.b, y_ge32_b, zall, y31_b_mask);
            let c_hi_b = k.m.call(k.b, ub_fn, vec![op31, m_hi_b]);
            let pair_bounded = k.m.bin(k.b, Bin::Add, c_lo_b, c_hi_b);

            let (s0, s1, s2, s3, s4) = (
                k.m.i32(200),
                k.m.i32(201),
                k.m.i32(202),
                k.m.i32(203),
                k.m.i32(204),
            );
            k.m.call(k.b, k.writes, vec![cb_const, s0]);
            k.m.call(k.b, k.writes, vec![cb_low_ok, s1]);
            k.m.call(k.b, k.writes, vec![cb_low_bad, s2]);
            k.m.call(k.b, k.writes, vec![pair_sum, s3]);
            k.m.call(k.b, k.writes, vec![pair_bounded, s4]);
            k.m.terminate(k.b, Term::Ret);

            k.m.optimise(ALL);

            let V::Func(writes_fn) = k.writes else { unreachable!() };
            let wrote = |slot: V| -> V {
                k.m.blocks[0]
                    .body
                    .iter()
                    .find_map(|&id| match &k.m.insts[id as usize].op {
                        Op::Call(f, args) if *f == writes_fn && args[1] == slot => Some(args[0]),
                        _ => None,
                    })
                    .expect("write")
            };
            assert_eq!(k.m.int_k(wrote(s0)), Some((32, 16)));
            assert_eq!(wrote(s1), x31);
            let V::Inst(cb_bad_id) = wrote(s2) else { panic!("expected inst") };
            assert!(
                matches!(k.m.insts[cb_bad_id as usize].op, Op::Call(f, _) if k.m.funcs[f as usize].name == "dx.op.unaryBits.i32"),
                "unbounded countbits((1 << x) - 1) must stay"
            );
            let V::Inst(ps_id) = wrote(s3) else { panic!("expected inst") };
            assert!(
                matches!(&k.m.insts[ps_id as usize].op, Op::Call(f, args) if k.m.funcs[*f as usize].name == "dx.op.binary.i32" && k.m.int_k(args[0]) == Some((32, 40)) && args[1] == x && k.m.int_k(args[2]) == Some((32, 64))),
                "Wave64 mbcnt pair must fold to UMin(x, 64)"
            );
            assert_eq!(wrote(s4), x63, "bounded Wave64 mbcnt pair (x & 63) must fold directly to x & 63");
            k.m.write();
        }

        // 3. simplify_select_trees: nested select collapse, factoring, and undef guard.
        {
            let mut k = kit();
            let i32t = k.m.int(32);
            let (z0, z1, z2, z3, z4, z5) = (
                k.m.i32(0),
                k.m.i32(1),
                k.m.i32(2),
                k.m.i32(3),
                k.m.i32(4),
                k.m.i32(5),
            );
            let r0 = k.m.call(k.b, k.reads, vec![z0, z0]);
            let r1 = k.m.call(k.b, k.reads, vec![z0, z1]);
            let r2 = k.m.call(k.b, k.reads, vec![z0, z2]);
            let r3 = k.m.call(k.b, k.reads, vec![z0, z3]);
            let r4 = k.m.call(k.b, k.reads, vec![z0, z4]);
            let r5 = k.m.call(k.b, k.reads, vec![z0, z5]);
            let c1 = k.m.cmp(k.b, pred::NE, r0, z0);
            let c2 = k.m.cmp(k.b, pred::NE, r1, z0);
            let d = k.m.cmp(k.b, pred::NE, r2, z0);

            // Rule 1: select(c1, select(c2, r3, r4), r4) -> select(c1 & c2, r3, r4)
            let s1_in = k.m.select(k.b, c2, r3, r4);
            let s1 = k.m.select(k.b, c1, s1_in, r4);
            // Rule 2: select(c1, r3, select(c2, r3, r4)) -> select(c1 | c2, r3, r4)
            let s2_in = k.m.select(k.b, c2, r3, r4);
            let s2 = k.m.select(k.b, c1, r3, s2_in);
            // Rule 4a: select(c1, select(d, r3, r4), select(d, r3, r5)) -> select(d, r3, select(c1, r4, r5))
            let s4_t = k.m.select(k.b, d, r3, r4);
            let s4_f = k.m.select(k.b, d, r3, r5);
            let s4 = k.m.select(k.b, c1, s4_t, s4_f);
            // Rule 4b: select(c1, r3 & r4, r3 & r5) -> r3 & select(c1, r4, r5)
            let a_t = k.m.bin(k.b, Bin::And, r3, r4);
            let a_f = k.m.bin(k.b, Bin::And, r3, r5);
            let s_and = k.m.select(k.b, c1, a_t, a_f);
            // Negative (undef): select(c1, select(c2, r3, undef), undef) must stay!
            let u32_undef = k.m.undef(i32t);
            let su_in = k.m.select(k.b, c2, r3, u32_undef);
            let su = k.m.select(k.b, c1, su_in, u32_undef);

            let (t0, t1, t2, t3, t4) = (
                k.m.i32(300),
                k.m.i32(301),
                k.m.i32(302),
                k.m.i32(303),
                k.m.i32(304),
            );
            k.m.call(k.b, k.writes, vec![s1, t0]);
            k.m.call(k.b, k.writes, vec![s2, t1]);
            k.m.call(k.b, k.writes, vec![s4, t2]);
            k.m.call(k.b, k.writes, vec![s_and, t3]);
            k.m.call(k.b, k.writes, vec![su, t4]);
            k.m.terminate(k.b, Term::Ret);

            k.m.optimise(IDIOMS | DEAD);

            let V::Inst(s1_id) = s1 else { unreachable!() };
            assert!(
                matches!(k.m.insts[s1_id as usize].op, Op::Select(V::Inst(ci), a, b) if a == r3 && b == r4 && matches!(k.m.insts[ci as usize].op, Op::Bin(Bin::And, x, y) if x == c1 && y == c2)),
                "Rule 1 must collapse nested true-arm select to select(c1 & c2, a, b)"
            );
            let V::Inst(s2_id) = s2 else { unreachable!() };
            assert!(
                matches!(k.m.insts[s2_id as usize].op, Op::Select(V::Inst(ci), a, b) if a == r3 && b == r4 && matches!(k.m.insts[ci as usize].op, Op::Bin(Bin::Or, x, y) if x == c1 && y == c2)),
                "Rule 2 must collapse nested false-arm select to select(c1 | c2, a, b)"
            );
            let V::Inst(s4_id) = s4 else { unreachable!() };
            assert!(
                matches!(k.m.insts[s4_id as usize].op, Op::Select(cond, k_v, V::Inst(inner)) if cond == d && k_v == r3 && matches!(k.m.insts[inner as usize].op, Op::Select(ic, a, b) if ic == c1 && a == r4 && b == r5)),
                "Rule 4a must factor shared outer select(d, r3, ...)"
            );
            let V::Inst(sa_id) = s_and else { unreachable!() };
            assert!(
                matches!(k.m.insts[sa_id as usize].op, Op::Bin(Bin::And, k_v, V::Inst(inner)) if k_v == r3 && matches!(k.m.insts[inner as usize].op, Op::Select(ic, a, b) if ic == c1 && a == r4 && b == r5)),
                "Rule 4b must factor shared integer And out of select"
            );
            let V::Inst(su_id) = su else { unreachable!() };
            assert!(
                matches!(k.m.insts[su_id as usize].op, Op::Select(cond, tv, fv) if cond == c1 && tv == su_in && fv == u32_undef),
                "select with undef arm must NOT be rewritten"
            );
            k.m.write();
        }
    }

    #[test]
    fn wave2_licm_hoists_pure_invariants_and_blocks_unsafe_divergent_or_overbudget() {
        // 1. Positive (pure invariant chain in while-loop body + uniform heap handle in header)
        //    + Negatives (memory read, wave op, quad derivative 83, non-uniform heap handle,
        //      unknown-divisor UDiv, divergent loop-body branch).
        {
            let mut k = kit();
            let (i1t, i8t, i32t, f32t) = (k.m.int(1), k.m.int(8), k.m.int(32), k.m.float());
            let i8p = k.m.ptr(i8t);
            let void = k.m.void();
            let handle_ty = k.m.named_struct("dx.types.Handle", vec![i8p]);
            let heap_ty = k.m.func_ty(handle_ty, vec![i32t, i32t, i1t, i1t]);
            k.m.ptr(heap_ty);
            let heap_fn =
                k.m.function("dx.op.createHandleFromHeap", heap_ty, Some(Attr::ReadNone), false);
            let use_h_ty = k.m.func_ty(void, vec![handle_ty, handle_ty]);
            k.m.ptr(use_h_ty);
            let use_h = k.m.function("dx.op.storeOutput.h", use_h_ty, None, false);
            let wave_ty = k.m.func_ty(i32t, vec![i32t, i32t]);
            k.m.ptr(wave_ty);
            let wave_fn =
                k.m.function("dx.op.waveActiveOp.i32", wave_ty, Some(Attr::ReadOnly), false);
            let unary_f_ty = k.m.func_ty(f32t, vec![i32t, f32t]);
            k.m.ptr(unary_f_ty);
            let unary_f = k.m.function("dx.op.unary.f32", unary_f_ty, Some(Attr::ReadNone), false);

            let (z0, z1, z2, z3, z16, z77, op83, op222) = (
                k.m.i32(0),
                k.m.i32(1),
                k.m.i32(2),
                k.m.i32(3),
                k.m.i32(16),
                k.m.i32(77),
                k.m.i32(83),
                k.m.i32(222),
            );
            let f_false = k.m.bool(false);
            let f_true = k.m.bool(true);

            // Entry = preheader (unconditional Br to header).
            let base = k.m.call(k.b, k.reads, vec![z0, z0]);
            let n_lim = k.m.call(k.b, k.reads, vec![z0, z1]);
            let unk_div = k.m.call(k.b, k.reads, vec![z0, z2]);
            let base_f = k.m.cast(k.b, Cast::Bitcast, base, f32t);

            let header = k.m.new_block();
            let body = k.m.new_block();
            let div_then = k.m.new_block();
            let div_else = k.m.new_block();
            let latch = k.m.new_block();
            let exit = k.m.new_block();
            k.m.terminate(k.b, Term::Br(header));

            let phi_i = k.m.phi(header, i32t);
            let phi_acc = k.m.phi(header, i32t);
            // Positive in header: uniform heap handle.
            let h_uniform = k.m.call(header, heap_fn, vec![op222, base, f_false, f_false]);
            // Negative in header: non-uniform heap handle.
            let h_nonuniform = k.m.call(header, heap_fn, vec![op222, base, f_false, f_true]);
            k.m.call(header, use_h, vec![h_uniform, h_nonuniform]);
            let keep_going = k.m.cmp(header, pred::IULT, phi_i, n_lim);
            k.m.terminate(header, Term::CondBr(keep_going, body, exit));

            // Inside `body` (dominates `latch`):
            // Positive: pure invariant chain `inv1 -> inv2`.
            let inv1 = k.m.bin(body, Bin::Add, base, z16);
            let inv2 = k.m.bin(body, Bin::Mul, inv1, z3);
            // Negative: memory read (`Effect::Reads`).
            let mem_read = k.m.call(body, k.reads, vec![z1, base]);
            // Negative: wave op (`Effect::Lanes`).
            let wave_op = k.m.call(body, wave_fn, vec![z3, base]);
            // Negative: quad derivative `dx.op.unary.f32(83)` (`Effect::Pure` Attr::ReadNone!).
            let deriv_f = k.m.call(body, unary_f, vec![op83, base_f]);
            let deriv_i = k.m.cast(body, Cast::Bitcast, deriv_f, i32t);
            // Negative: integer UDiv with unknown divisor.
            let bad_div = k.m.bin(body, Bin::UDiv, base, unk_div);
            let sum_b0 = k.m.bin(body, Bin::Add, inv2, mem_read);
            let sum_b1 = k.m.bin(body, Bin::Add, sum_b0, wave_op);
            let sum_b2 = k.m.bin(body, Bin::Add, sum_b1, deriv_i);
            let sum_b3 = k.m.bin(body, Bin::Add, sum_b2, bad_div);
            let lane_cond = k.m.cmp(body, pred::NE, phi_i, z0);
            k.m.terminate(body, Term::CondBr(lane_cond, div_then, div_else));

            // Divergent branch inside the loop body: `div_inv` is pure & invariant,
            // but `div_then` does NOT dominate `latch` -> MUST STAY inside `div_then`!
            let div_inv = k.m.bin(div_then, Bin::Add, base, z77);
            let then_acc = k.m.bin(div_then, Bin::Add, sum_b3, div_inv);
            k.m.terminate(div_then, Term::Br(latch));
            k.m.terminate(div_else, Term::Br(latch));

            let phi_step = k.m.phi(latch, i32t);
            k.m.set_phi(phi_step, vec![(then_acc, div_then), (sum_b3, div_else)]);
            let next_i = k.m.bin(latch, Bin::Add, phi_i, z1);
            let next_acc = k.m.bin(latch, Bin::Add, phi_acc, phi_step);
            k.m.terminate(latch, Term::Br(header));
            k.m.set_phi(phi_i, vec![(z0, k.b), (next_i, latch)]);
            k.m.set_phi(phi_acc, vec![(z0, k.b), (next_acc, latch)]);

            k.m.call(exit, k.writes, vec![phi_acc, z0]);
            k.m.terminate(exit, Term::Ret);

            k.m.optimise(LICM);

            let in_block = |m: &Module, b: usize, v: V| -> bool {
                let V::Inst(id) = v else { return false };
                m.blocks[b].body.contains(&id)
            };
            // Positives hoisted to preheader (`k.b`):
            assert!(in_block(&k.m, k.b, inv1), "pure loop-body invariant inv1 must hoist to preheader");
            assert!(in_block(&k.m, k.b, inv2), "pure invariant chain inv2 must hoist to preheader");
            assert!(in_block(&k.m, k.b, h_uniform), "uniform heap handle in header must hoist to preheader");
            // Negatives kept inside loop:
            assert!(in_block(&k.m, header, h_nonuniform), "non-uniform heap handle must stay in loop");
            assert!(in_block(&k.m, body, mem_read), "memory read must stay in loop");
            assert!(in_block(&k.m, body, wave_op), "wave op must stay in loop");
            assert!(in_block(&k.m, body, deriv_f), "quad derivative (unary 83) must stay in loop");
            assert!(in_block(&k.m, body, bad_div), "unknown-divisor UDiv must stay in loop");
            assert!(in_block(&k.m, div_then, div_inv), "divergent loop-body invariant must stay in div_then");
            k.m.write();
        }

        // 2. Conservative VGPR live-in budget cap + idempotence across repeated optimise(ALL).
        {
            let mut k = kit();
            let i32t = k.m.int(32);
            let z0 = k.m.i32(0);
            let z1 = k.m.i32(1);
            let base = k.m.call(k.b, k.reads, vec![z0, z0]);
            let n_lim = k.m.call(k.b, k.reads, vec![z0, z1]);
            let header = k.m.new_block();
            let exit = k.m.new_block();
            k.m.terminate(k.b, Term::Br(header));

            let phi_i = k.m.phi(header, i32t);
            let phi_acc = k.m.phi(header, i32t);
            let mut acc = phi_acc;
            let mut invs = Vec::new();
            // 32 independent loop-invariant values all consumed inside the loop:
            // budget (`MAX_LOOP_LIVE_INS = 24`) must cap how many hoist!
            for c in 1..=32u32 {
                let kc = k.m.i32(c * 7 + 3);
                let inv = k.m.bin(header, Bin::Xor, base, kc);
                invs.push(inv);
                acc = k.m.bin(header, Bin::Add, acc, inv);
            }
            let next_i = k.m.bin(header, Bin::Add, phi_i, z1);
            let cond = k.m.cmp(header, pred::IULT, next_i, n_lim);
            k.m.terminate(header, Term::CondBr(cond, header, exit));
            k.m.set_phi(phi_i, vec![(z0, k.b), (next_i, header)]);
            k.m.set_phi(phi_acc, vec![(z0, k.b), (acc, header)]);
            k.m.call(exit, k.writes, vec![acc, z0]);
            k.m.terminate(exit, Term::Ret);

            k.m.optimise(ALL);
            let hoisted_count = invs
                .iter()
                .filter(|&&v| matches!(v, V::Inst(id) if k.m.blocks[k.b].body.contains(&id)))
                .count();
            assert!(
                hoisted_count > 0 && hoisted_count <= MAX_LOOP_LIVE_INS,
                "LICM live-in budget must hoist some invariants while capping at <= {MAX_LOOP_LIVE_INS} (got {hoisted_count})"
            );
            assert!(
                hoisted_count < invs.len(),
                "32 independent invariants must hit the VGPR live-in budget cap"
            );

            // Must be strictly idempotent on a second optimise(ALL) call!
            let bc1 = k.m.write();
            k.m.optimise(ALL);
            let bc2 = k.m.write();
            assert_eq!(bc1, bc2, "LICM with live-in budget must be idempotent");
        }
    }

    #[test]
    fn track_b_licm_preheader_synthesis_host_tables_const_loads_and_dxil_validate() {
        use crate::emit::shader::Shader;

        // 1. Real Shader: `if (n > 0) do..while` (CondBr entry, no prior preheader)
        //    with UAV store INSIDE the loop (`fixed_every == false`), verifying:
        //    - Dedicated entry-edge preheader P is synthesized on the true arm of `entry`.
        //    - All 4 host-table loads (`t252`..`t255`) + uniform heap handle +
        //      `constant_global` `Op::Load` + pure ALU hoist out of `header` into `P`.
        //    - Mutable `lds` `Op::Load` (written outside the loop) and title `rawBufferLoad`
        //      (since the shader writes to a UAV) STAY inside `header`.
        //    - `header` PHIs rewrite cleanly from `entry` to `P`, 0-trip exit edge stays
        //      intact, result validates with `dxil.dll`, and `optimise(ALL)` is idempotent.
        {
            let mut s = Shader::new(false);
            s.threads = Some([64, 1, 1]);
            s.user_data = 4;
            let e = s.entry;
            let i32t = s.t.i32;
            let (z0, z1, z2, z4, z8, z16) = (
                s.m.i32(0),
                s.m.i32(1),
                s.m.i32(2),
                s.m.i32(4),
                s.m.i32(8),
                s.m.i32(16),
            );
            let undef = s.m.undef(i32t);
            let mask1 = s.m.i8(1);
            let res_ret = s.m.named_struct("dx.types.ResRet.i32", vec![i32t; 5]);
            let cbuf_ret = s.m.named_struct("dx.types.CBufRet.i32", vec![i32t; 4]);

            // Constant lookup table (addrspace 0, init.is_some()) and mutable LDS (addrspace 3).
            let arr4 = s.m.array(4, i32t);
            let lut_init = s.m.aggregate(arr4, &[z1, z4, z8, z16]);
            let lut = s.m.constant_global("lut", lut_init);
            let lds = s.m.global("lds", arr4, 3);

            // Entry block: read parameters from user_data, write LDS once, then `if (n > 0)`.
            let ud = s.user_data_handle();
            let cb = s.op(e, "cbufferLoadLegacy.i32", Attr::ReadOnly, cbuf_ret, 59, &[ud, z0]);
            let n_lim = s.m.extract(e, cb, 0);
            let tbl_off = s.m.extract(e, cb, 1);
            let lut_idx_raw = s.m.extract(e, cb, 2);
            let three = s.m.i32(3);
            let lut_idx = s.m.bin(e, Bin::And, lut_idx_raw, three);

            // Write LDS in entry so `written_globals[lds] == true` (simulating another thread /
            // earlier write to mutable groupshared memory).
            let lds_ptr_e = s.m.element(e, lds, z0);
            s.m.store(e, lds_ptr_e, n_lim);

            // Host-table handles (declared in entry as lowering does).
            let h_tables = s.root_srv_handle(SLOT_TABLES);
            let h_shifts = s.root_srv_handle(SLOT_SHIFTS);
            let h_memory = s.root_srv_handle(SLOT_MEMORY);
            let h_strides = s.root_srv_handle(SLOT_STRIDES);

            let header = s.m.new_block();
            let exit = s.m.new_block();
            let enter_cond = s.m.cmp(e, pred::IUGT, n_lim, z0);
            s.m.terminate(e, Term::CondBr(enter_cond, header, exit));

            let phi_i = s.m.phi(header, i32t);
            let phi_acc = s.m.phi(header, i32t);

            // All 4 immutable host tables (`t252`..`t255`) read in `header`.
            let ld_tables = s.op(
                header,
                "rawBufferLoad.i32",
                Attr::ReadOnly,
                res_ret,
                139,
                &[h_tables, tbl_off, undef, mask1, z4],
            );
            let slot_val = s.m.extract(header, ld_tables, 0);
            let slot_off = s.m.bin(header, Bin::Shl, slot_val, z2);
            let ld_shifts = s.op(
                header,
                "rawBufferLoad.i32",
                Attr::ReadOnly,
                res_ret,
                139,
                &[h_shifts, slot_off, undef, mask1, z4],
            );
            let ld_memory = s.op(
                header,
                "rawBufferLoad.i32",
                Attr::ReadOnly,
                res_ret,
                139,
                &[h_memory, slot_off, undef, mask1, z4],
            );
            let ld_strides = s.op(
                header,
                "rawBufferLoad.i32",
                Attr::ReadOnly,
                res_ret,
                139,
                &[h_strides, slot_off, undef, mask1, z4],
            );
            let shift_v = s.m.extract(header, ld_shifts, 0);
            let mem_v = s.m.extract(header, ld_memory, 0);
            let stride_v = s.m.extract(header, ld_strides, 0);

            // Uniform heap handle derived from the hoisted `SLOT_TABLES` lookup.
            let h_srv = s.heap_handle(header, slot_val, false, false, (11, 0));
            let h_uav = s.heap_handle(header, z0, false, false, (11 | 0x1000, 0));

            // Constant-global `Op::Load` in `header` (immutable -> MUST hoist).
            let lut_ptr = s.m.element(header, lut, lut_idx);
            let lut_val = s.m.load(header, lut_ptr);

            // Mutable LDS `Op::Load` in `header` (`written_globals[lds] == true` -> MUST stay).
            let lds_ptr_h = s.m.element(header, lds, z0);
            let lds_val = s.m.load(header, lds_ptr_h);

            // Title buffer `rawBufferLoad` in `header` (`fixed_every == false` due to UAV store -> MUST stay).
            let title_ld = s.op(
                header,
                "rawBufferLoad.i32",
                Attr::ReadOnly,
                res_ret,
                139,
                &[h_srv, z0, undef, mask1, z4],
            );
            let title_v = s.m.extract(header, title_ld, 0);

            let s0 = s.m.bin(header, Bin::Add, shift_v, mem_v);
            let s1 = s.m.bin(header, Bin::Add, s0, stride_v);
            let s2 = s.m.bin(header, Bin::Add, s1, lut_val);
            let s3 = s.m.bin(header, Bin::Add, s2, lds_val);
            let s4 = s.m.bin(header, Bin::Add, s3, title_v);
            let next_acc = s.m.bin(header, Bin::Add, phi_acc, s4);

            // UAV store inside the loop makes `fixed_every == false`.
            let store_off = s.m.bin(header, Bin::Shl, phi_i, z2);
            s.op(
                header,
                "rawBufferStore.i32",
                Attr::NoUnwind,
                s.t.void,
                140,
                &[h_uav, store_off, undef, next_acc, undef, undef, undef, mask1, z4],
            );

            let next_i = s.m.bin(header, Bin::Add, phi_i, z1);
            let cont = s.m.cmp(header, pred::IULT, next_i, n_lim);
            s.m.terminate(header, Term::CondBr(cont, header, exit));
            s.m.set_phi(phi_i, vec![(z0, e), (next_i, header)]);
            s.m.set_phi(phi_acc, vec![(z0, e), (next_acc, header)]);

            let final_acc = s.m.phi(exit, i32t);
            s.m.set_phi(final_acc, vec![(z0, e), (next_acc, header)]);
            let h_uav_exit = s.heap_handle(exit, z0, false, false, (11 | 0x1000, 0));
            s.op(
                exit,
                "rawBufferStore.i32",
                Attr::NoUnwind,
                s.t.void,
                140,
                &[h_uav_exit, z0, undef, final_acc, undef, undef, undef, mask1, z4],
            );
            s.m.terminate(exit, Term::Ret);

            let header_insts_before = s.m.blocks[header].body.len();
            s.m.optimise(LICM);

            // Entry must now branch conditionally to a newly synthesized preheader `P`,
            // while keeping its 0-trip false edge directly to `exit`!
            let Some(Term::CondBr(_, preheader, false_arm)) = s.m.blocks[e].term else {
                panic!("entry must keep CondBr");
            };
            assert_ne!(preheader, header, "LICM must synthesize a dedicated preheader");
            assert_eq!(false_arm, exit, "0-trip false arm must stay wired directly to exit");
            assert!(
                matches!(s.m.blocks[preheader].term, Some(Term::Br(t)) if t == header),
                "synthesized preheader must branch unconditionally to header"
            );

            // Header PHIs must now have `preheader` instead of `entry`.
            for phi_v in [phi_i, phi_acc] {
                let V::Inst(pid) = phi_v else { unreachable!() };
                let Op::Phi(inc) = &s.m.insts[pid as usize].op else {
                    unreachable!()
                };
                assert!(
                    inc.iter().any(|&(_, from)| from == preheader)
                        && !inc.iter().any(|&(_, from)| from == e),
                    "header PHI must point to synthesized preheader, got {inc:?}"
                );
            }

            let in_blk = |m: &Module, b: usize, v: V| -> bool {
                let V::Inst(id) = v else { return false };
                m.blocks[b].body.contains(&id)
            };
            // All 4 host-table loads, their derived uniform heap handle, and const-global load
            // must hoist into `preheader`.
            assert!(in_blk(&s.m, preheader, ld_tables), "SLOT_TABLES load must hoist to preheader");
            assert!(in_blk(&s.m, preheader, ld_shifts), "SLOT_SHIFTS load must hoist to preheader");
            assert!(in_blk(&s.m, preheader, ld_memory), "SLOT_MEMORY load must hoist to preheader");
            assert!(in_blk(&s.m, preheader, ld_strides), "SLOT_STRIDES load must hoist to preheader");
            assert!(in_blk(&s.m, preheader, h_srv), "uniform heap handle from host table must hoist");
            assert!(in_blk(&s.m, preheader, lut_val), "constant_global Op::Load must hoist");
            assert!(
                s.m.blocks[header].body.len() < header_insts_before,
                "header instruction count must strictly shrink"
            );

            // Mutable LDS load and title buffer load (when shader writes buffers) must STAY in header!
            assert!(in_blk(&s.m, header, lds_val), "mutable LDS Op::Load must stay in header");
            assert!(in_blk(&s.m, header, title_ld), "title buffer load must stay in header when UAV store exists");

            // Full optimise(ALL) + strict idempotence + dxil.dll validation.
            s.m.optimise(ALL);
            let bc1 = s.m.write();
            s.m.optimise(ALL);
            let bc2 = s.m.write();
            assert_eq!(bc1, bc2, "synthesized preheader + host-table LICM must be idempotent");
            let mut dxil = s.finish();
            #[cfg(windows)]
            if let Some(path) = crate::emit::validator::Validator::default_path() {
                let mut v = crate::emit::validator::Validator::load(Some(&path))
                    .expect("Windows SDK dxil.dll validator should load");
                v.validate(&mut dxil).unwrap();
            }
        }
    }

    #[test]
    fn track_b_licm_zero_trip_while_no_speculation_and_no_empty_preheader() {
        use crate::emit::shader::Shader;

        // 0-trip `while (i < n) { body }` where ALL loads/handles/cbuffers live in `body`
        // (NOT `header`) and `entry` reaches `header` via `CondBr`:
        // - NONE of `cbufferLoadLegacy`, dynamic `createHandleFromHeap`, `SLOT_TABLES` load,
        //   store-free title `rawBufferLoad`, or `constant_global` `Op::Load` may hoist out of `body`!
        // - Because ZERO instructions hoist, NO empty preheader block may be synthesized!
        let mut s = Shader::new(false);
        s.threads = Some([64, 1, 1]);
        s.user_data = 2;
        let e = s.entry;
        let i32t = s.t.i32;
        let (z0, z1, z4) = (s.m.i32(0), s.m.i32(1), s.m.i32(4));
        let cbuf_ret = s.m.named_struct("dx.types.CBufRet.i32", vec![i32t; 4]);
        let arr2 = s.m.array(2, i32t);
        let lut_init = s.m.aggregate(arr2, &[z1, z4]);
        let lut = s.m.constant_global("lut0", lut_init);

        let ud = s.user_data_handle();
        let cb0 = s.op(e, "cbufferLoadLegacy.i32", Attr::ReadOnly, cbuf_ret, 59, &[ud, z0]);
        let n_lim = s.m.extract(e, cb0, 0);
        let dyn_slot = s.m.extract(e, cb0, 1);
        let h_tables_e = s.root_srv_handle(SLOT_TABLES);
        let h_srv_e = s.heap_handle(e, dyn_slot, false, false, (11, 0));
        let lut_ptr_e = s.m.element(e, lut, dyn_slot);

        let header = s.m.new_block();
        let body = s.m.new_block();
        let exit = s.m.new_block();
        let outer_cond = s.m.cmp(e, pred::NE, dyn_slot, z0);
        s.m.terminate(e, Term::CondBr(outer_cond, header, exit));

        let phi_i = s.m.phi(header, i32t);
        let phi_acc = s.m.phi(header, i32t);
        let keep = s.m.cmp(header, pred::IULT, phi_i, n_lim);
        s.m.terminate(header, Term::CondBr(keep, body, exit));

        // Every one of these is invariant AND `body` dominates the single latch (`body`),
        // but `body != header` (`in_header == false`) -> MUST NOT speculate above `keep`!
        let body_cb = s.op(body, "cbufferLoadLegacy.i32", Attr::ReadOnly, cbuf_ret, 59, &[ud, z1]);
        let body_cb_v = s.m.extract(body, body_cb, 0);
        // Emit `createHandleFromHeap` + `annotateHandle` directly (no extra `UMin` in `body`)
        // so `body` has ZERO pure ALU invariants, testing both no-speculation and no-empty-preheader.
        let f_false = s.m.bool(false);
        let body_dyn_raw = s.op(
            body,
            "createHandleFromHeap",
            Attr::ReadNone,
            s.t.handle,
            218,
            &[dyn_slot, f_false, f_false],
        );
        let props = [s.m.i32(11), z0];
        let props_agg = s.m.aggregate(s.t.props, &props);
        let body_dyn_h = s.op(
            body,
            "annotateHandle",
            Attr::ReadNone,
            s.t.handle,
            216,
            &[body_dyn_raw, props_agg],
        );
        let body_tbl_ld = s.raw_buffer_load_i32(body, h_tables_e, z0, 1, 4, true);
        let body_tbl_v = s.m.extract(body, body_tbl_ld, 0);
        let body_srv_ld = s.raw_buffer_load_i32(body, h_srv_e, z0, 1, 4, true);
        let body_srv_v = s.m.extract(body, body_srv_ld, 0);
        let body_srv2_ld = s.raw_buffer_load_i32(body, body_dyn_h, z0, 1, 4, true);
        let body_srv2_v = s.m.extract(body, body_srv2_ld, 0);
        let body_lut_ld = s.m.load(body, lut_ptr_e);

        let a0 = s.m.bin(body, Bin::Add, phi_acc, body_cb_v);
        let a1 = s.m.bin(body, Bin::Add, a0, body_tbl_v);
        let a2 = s.m.bin(body, Bin::Add, a1, body_srv_v);
        let a3 = s.m.bin(body, Bin::Add, a2, body_srv2_v);
        let next_acc = s.m.bin(body, Bin::Add, a3, body_lut_ld);
        let next_i = s.m.bin(body, Bin::Add, phi_i, z1);
        s.m.terminate(body, Term::Br(header));
        s.m.set_phi(phi_i, vec![(z0, e), (next_i, body)]);
        s.m.set_phi(phi_acc, vec![(z0, e), (next_acc, body)]);

        // Exit uses `phi_acc` in a side-effectful store (LDS store keeps `fixed_every == true`).
        let lds_out = s.m.global("lds_out", i32t, 3);
        let out_phi = s.m.phi(exit, i32t);
        s.m.set_phi(out_phi, vec![(z0, e), (phi_acc, header)]);
        s.m.store(exit, lds_out, out_phi);
        s.m.terminate(exit, Term::Ret);

        let blocks_before = s.m.blocks.len();
        s.m.optimise(LICM);

        assert_eq!(
            s.m.blocks.len(),
            blocks_before,
            "LICM must NOT synthesize an empty preheader when nothing hoists; extra block={:?}",
            s.m.blocks.get(blocks_before).map(|b| b.body.iter().map(|&i| &s.m.insts[i as usize].op).collect::<Vec<_>>())
        );
        assert!(
            matches!(s.m.blocks[e].term, Some(Term::CondBr(_, t, f)) if t == header && f == exit),
            "entry terminator must remain untouched when nothing hoists"
        );
        let in_body = |v: V| matches!(v, V::Inst(id) if s.m.blocks[body].body.contains(&id));
        assert!(in_body(body_cb), "cbufferLoadLegacy in non-header body must NOT speculate");
        assert!(in_body(body_dyn_raw), "dynamic createHandleFromHeap in non-header body must NOT speculate");
        assert!(in_body(body_dyn_h), "annotateHandle in non-header body must NOT speculate");
        assert!(in_body(body_tbl_ld), "host-table load in non-header body must NOT speculate");
        assert!(in_body(body_srv_ld), "store-free buffer load in non-header body must NOT speculate");
        assert!(in_body(body_lut_ld), "constant_global Op::Load in non-header body must NOT speculate");
        s.m.write();

        // Store-free (`fixed_every == true`) header load vs post-discard header load:
        // - Title `rawBufferLoad` BEFORE `dx.op.discard` in `header` hoists to synthesized preheader.
        // - `SLOT_TABLES` load AFTER `dx.op.discard` in `header` MUST stay in `header`.
        {
            let mut ps = Shader::new(true);
            ps.user_data = 2;
            let pe = ps.entry;
            let pi32 = ps.t.i32;
            let (p0, p1, p4) = (ps.m.i32(0), ps.m.i32(1), ps.m.i32(4));
            let p_undef = ps.m.undef(pi32);
            let p_mask1 = ps.m.i8(1);
            let p_res = ps.m.named_struct("dx.types.ResRet.i32", vec![pi32; 5]);
            let p_cb = ps.m.named_struct("dx.types.CBufRet.i32", vec![pi32; 4]);
            let pud = ps.user_data_handle();
            let cb = ps.op(pe, "cbufferLoadLegacy.i32", Attr::ReadOnly, p_cb, 59, &[pud, p0]);
            let n = ps.m.extract(pe, cb, 0);
            let slot = ps.m.extract(pe, cb, 1);
            let h_tbl = ps.root_srv_handle(SLOT_TABLES);
            let h_srv = ps.heap_handle(pe, slot, false, false, (11, 0));

            let h = ps.m.new_block();
            let ex = ps.m.new_block();
            let c_enter = ps.m.cmp(pe, pred::IUGT, n, p0);
            ps.m.terminate(pe, Term::CondBr(c_enter, h, ex));

            let phi_i = ps.m.phi(h, pi32);
            let phi_acc = ps.m.phi(h, pi32);
            // Before discard: store-free title buffer load -> hoists!
            let pre_disc_ld = ps.op(
                h,
                "rawBufferLoad.i32",
                Attr::ReadOnly,
                p_res,
                139,
                &[h_srv, p0, p_undef, p_mask1, p4],
            );
            let pre_disc_v = ps.m.extract(h, pre_disc_ld, 0);
            let disc_cond = ps.m.cmp(h, pred::EQ, pre_disc_v, p0);
            ps.op(h, "discard", Attr::NoUnwind, ps.t.void, 82, &[disc_cond]);
            // After discard: even a host-table load MUST NOT hoist above discard!
            let post_disc_ld = ps.op(
                h,
                "rawBufferLoad.i32",
                Attr::ReadOnly,
                p_res,
                139,
                &[h_tbl, p0, p_undef, p_mask1, p4],
            );
            let post_disc_v = ps.m.extract(h, post_disc_ld, 0);
            let s0 = ps.m.bin(h, Bin::Add, phi_acc, pre_disc_v);
            let next_acc = ps.m.bin(h, Bin::Add, s0, post_disc_v);
            let next_i = ps.m.bin(h, Bin::Add, phi_i, p1);
            let cont = ps.m.cmp(h, pred::IULT, next_i, n);
            ps.m.terminate(h, Term::CondBr(cont, h, ex));
            ps.m.set_phi(phi_i, vec![(p0, pe), (next_i, h)]);
            ps.m.set_phi(phi_acc, vec![(p0, pe), (next_acc, h)]);

            let out = ps.m.phi(ex, pi32);
            ps.m.set_phi(out, vec![(p0, pe), (next_acc, h)]);
            let out_f = ps.m.cast(ex, Cast::Bitcast, out, ps.t.f32);
            let p_col0 = ps.m.i8(0);
            ps.op(ex, "storeOutput.f32", Attr::NoUnwind, ps.t.void, 5, &[p0, p0, p0, p_col0, out_f]);
            ps.m.terminate(ex, Term::Ret);

            ps.m.optimise(LICM);
            let Some(Term::CondBr(_, pre, _)) = ps.m.blocks[pe].term else {
                panic!("entry must branch to synthesized preheader");
            };
            assert_ne!(pre, h);
            let in_b = |b: usize, v: V| matches!(v, V::Inst(id) if ps.m.blocks[b].body.contains(&id));
            assert!(in_b(pre, pre_disc_ld), "store-free header load before discard must hoist");
            assert!(in_b(h, post_disc_ld), "header load after dx.op.discard must stay in header");
            ps.m.write();
        }
    }

    #[test]
    fn track_b_licm_multi_entry_phis_nested_loops_and_live_in_cap() {
        // 1. Multi-entry header with distinct incoming PHI values + pure invariant ->
        //    preheader gets split PHI, header PHI points only to preheader + latch.
        {
            let mut k = kit();
            let i32t = k.m.int(32);
            let (z0, z1, z7, z16) = (k.m.i32(0), k.m.i32(1), k.m.i32(7), k.m.i32(16));
            let base = k.m.call(k.b, k.reads, vec![z0, z0]);
            let n_lim = k.m.call(k.b, k.reads, vec![z0, z1]);
            let flag = k.m.cmp(k.b, pred::NE, base, z0);

            let arm_a = k.m.new_block();
            let arm_b = k.m.new_block();
            let header = k.m.new_block();
            let exit = k.m.new_block();
            k.m.terminate(k.b, Term::CondBr(flag, arm_a, arm_b));

            let seed_a = k.m.bin(arm_a, Bin::Add, base, z1);
            k.m.terminate(arm_a, Term::Br(header));
            let seed_b = k.m.bin(arm_b, Bin::Add, base, z7);
            k.m.terminate(arm_b, Term::Br(header));

            let phi_i = k.m.phi(header, i32t);
            let phi_acc = k.m.phi(header, i32t);
            let inv = k.m.bin(header, Bin::Mul, base, z16);
            let next_acc = k.m.bin(header, Bin::Add, phi_acc, inv);
            let next_i = k.m.bin(header, Bin::Add, phi_i, z1);
            let cont = k.m.cmp(header, pred::IULT, next_i, n_lim);
            k.m.terminate(header, Term::CondBr(cont, header, exit));
            k.m.set_phi(phi_i, vec![(z0, arm_a), (z0, arm_b), (next_i, header)]);
            k.m.set_phi(phi_acc, vec![(seed_a, arm_a), (seed_b, arm_b), (next_acc, header)]);

            k.m.call(exit, k.writes, vec![next_acc, z0]);
            k.m.terminate(exit, Term::Ret);

            k.m.optimise(LICM);

            let Some(Term::Br(pre_a)) = k.m.blocks[arm_a].term else {
                panic!("arm_a must branch to preheader");
            };
            let Some(Term::Br(pre_b)) = k.m.blocks[arm_b].term else {
                panic!("arm_b must branch to preheader");
            };
            assert_eq!(pre_a, pre_b, "both outside predecessors must redirect to the same preheader");
            assert_ne!(pre_a, header);
            let V::Inst(inv_id) = inv else { unreachable!() };
            assert!(k.m.blocks[pre_a].body.contains(&inv_id), "invariant must hoist into multi-entry preheader");
            // `phi_i` had identical entry values (`z0`, `z0`) -> no split PHI needed in `pre_a`.
            // `phi_acc` had distinct entry values (`seed_a`, `seed_b`) -> 1 split PHI in `pre_a`.
            assert_eq!(k.m.blocks[pre_a].phis.len(), 1, "only disagreeing multi-entry PHI should split into preheader");
            let V::Inst(acc_pid) = phi_acc else { unreachable!() };
            let Op::Phi(acc_inc) = &k.m.insts[acc_pid as usize].op else { unreachable!() };
            assert_eq!(acc_inc.len(), 2, "header PHI must collapse multi-entries to (split_phi, preheader) + latch");
            assert!(acc_inc.contains(&(V::Inst(k.m.blocks[pre_a].phis[0]), pre_a)));
            k.m.write();
        }

        // 2. Nested `if (n > 0) do { if (m > 0) do { ... } while (...); } while (...)`:
        //    both loops lack preheaders; inner pure invariant hoists to inner preheader,
        //    outer pure invariant hoists to outer preheader, and an inner-header
        //    `constant_global` `Op::Load` guarded by `if (m > 0)` hoists ONLY to the inner
        //    preheader (NEVER speculates past `if (m > 0)` into the outer preheader!).
        {
            let mut k = kit();
            let i32t = k.m.int(32);
            let (z0, z1, z3, z5, z11) = (
                k.m.i32(0),
                k.m.i32(1),
                k.m.i32(3),
                k.m.i32(5),
                k.m.i32(11),
            );
            let arr2 = k.m.array(2, i32t);
            let lut_init = k.m.aggregate(arr2, &[z3, z11]);
            let lut = k.m.constant_global("nested_lut", lut_init);

            let base = k.m.call(k.b, k.reads, vec![z0, z0]);
            let n_lim = k.m.call(k.b, k.reads, vec![z0, z1]);
            let m_lim = k.m.call(k.b, k.reads, vec![z1, z0]);
            let idx = k.m.bin(k.b, Bin::And, base, z1);
            let lut_ptr = k.m.element(k.b, lut, idx);

            let h_out = k.m.new_block();
            let h_in = k.m.new_block();
            let out_latch = k.m.new_block();
            let exit = k.m.new_block();
            let outer_guard = k.m.cmp(k.b, pred::IUGT, n_lim, z0);
            k.m.terminate(k.b, Term::CondBr(outer_guard, h_out, exit));

            let phi_i = k.m.phi(h_out, i32t);
            let phi_acc = k.m.phi(h_out, i32t);
            let out_inv = k.m.bin(h_out, Bin::Mul, base, z5);
            let out_step = k.m.bin(h_out, Bin::Add, phi_acc, out_inv);
            let inner_guard = k.m.cmp(h_out, pred::IUGT, m_lim, z0);
            k.m.terminate(h_out, Term::CondBr(inner_guard, h_in, out_latch));

            let phi_j = k.m.phi(h_in, i32t);
            let phi_in = k.m.phi(h_in, i32t);
            // Constant-global load in `h_in`, guarded by `inner_guard`: MUST hoist to `P_in`,
            // MUST NOT hoist to `P_out`!
            let inner_lut = k.m.load(h_in, lut_ptr);
            // Pure invariant depending on `phi_i` (outer-varying, inner-invariant): hoists to `P_in`.
            let inner_inv = k.m.bin(h_in, Bin::Add, phi_i, z11);
            let in_s0 = k.m.bin(h_in, Bin::Add, phi_in, inner_lut);
            let next_in = k.m.bin(h_in, Bin::Add, in_s0, inner_inv);
            let next_j = k.m.bin(h_in, Bin::Add, phi_j, z1);
            let in_cont = k.m.cmp(h_in, pred::IULT, next_j, m_lim);
            k.m.terminate(h_in, Term::CondBr(in_cont, h_in, out_latch));
            k.m.set_phi(phi_j, vec![(z0, h_out), (next_j, h_in)]);
            k.m.set_phi(phi_in, vec![(out_step, h_out), (next_in, h_in)]);

            let merged = k.m.phi(out_latch, i32t);
            k.m.set_phi(merged, vec![(out_step, h_out), (next_in, h_in)]);
            let next_i = k.m.bin(out_latch, Bin::Add, phi_i, z1);
            let out_cont = k.m.cmp(out_latch, pred::IULT, next_i, n_lim);
            k.m.terminate(out_latch, Term::CondBr(out_cont, h_out, exit));
            k.m.set_phi(phi_i, vec![(z0, k.b), (next_i, out_latch)]);
            k.m.set_phi(phi_acc, vec![(z0, k.b), (merged, out_latch)]);

            let exit_val = k.m.phi(exit, i32t);
            k.m.set_phi(exit_val, vec![(z0, k.b), (merged, out_latch)]);
            k.m.call(exit, k.writes, vec![exit_val, z0]);
            k.m.terminate(exit, Term::Ret);

            k.m.optimise(LICM);

            let Some(Term::CondBr(_, p_out, ex_arm)) = k.m.blocks[k.b].term else {
                panic!("entry must branch to outer preheader");
            };
            assert_ne!(p_out, h_out);
            assert_eq!(ex_arm, exit);
            let Some(Term::CondBr(_, p_in, ol_arm)) = k.m.blocks[h_out].term else {
                panic!("h_out must branch to inner preheader");
            };
            assert_ne!(p_in, h_in);
            assert_eq!(ol_arm, out_latch);

            let in_blk = |b: usize, v: V| matches!(v, V::Inst(id) if k.m.blocks[b].body.contains(&id));
            assert!(in_blk(p_out, out_inv), "outer invariant must hoist into outer preheader");
            assert!(in_blk(p_in, inner_inv), "inner invariant must hoist into inner preheader");
            assert!(in_blk(p_in, inner_lut), "inner-header const load must hoist into inner preheader");
            assert!(!in_blk(p_out, inner_lut), "inner-header const load MUST NOT speculate past inner_guard into outer preheader");

            let bc1 = k.m.write();
            k.m.optimise(ALL);
            let bc2 = k.m.write();
            k.m.optimise(ALL);
            let bc3 = k.m.write();
            assert_eq!(bc2, bc3, "nested preheader LICM must be idempotent");
            assert!(!bc1.is_empty());
        }

        // 3. `MAX_LOOP_LIVE_INS` cap holds identically on a synthesized `CondBr` preheader.
        {
            let mut k = kit();
            let i32t = k.m.int(32);
            let (z0, z1) = (k.m.i32(0), k.m.i32(1));
            let base = k.m.call(k.b, k.reads, vec![z0, z0]);
            let n_lim = k.m.call(k.b, k.reads, vec![z0, z1]);
            let header = k.m.new_block();
            let exit = k.m.new_block();
            let enter = k.m.cmp(k.b, pred::IUGT, n_lim, z0);
            k.m.terminate(k.b, Term::CondBr(enter, header, exit));

            let phi_i = k.m.phi(header, i32t);
            let phi_acc = k.m.phi(header, i32t);
            let mut acc = phi_acc;
            let mut invs = Vec::new();
            for c in 1..=32u32 {
                let kc = k.m.i32(c * 7 + 3);
                let inv = k.m.bin(header, Bin::Xor, base, kc);
                invs.push(inv);
                acc = k.m.bin(header, Bin::Add, acc, inv);
            }
            let next_i = k.m.bin(header, Bin::Add, phi_i, z1);
            let cond = k.m.cmp(header, pred::IULT, next_i, n_lim);
            k.m.terminate(header, Term::CondBr(cond, header, exit));
            k.m.set_phi(phi_i, vec![(z0, k.b), (next_i, header)]);
            k.m.set_phi(phi_acc, vec![(z0, k.b), (acc, header)]);
            let out = k.m.phi(exit, i32t);
            k.m.set_phi(out, vec![(z0, k.b), (acc, header)]);
            k.m.call(exit, k.writes, vec![out, z0]);
            k.m.terminate(exit, Term::Ret);

            k.m.optimise(ALL);
            let Some(Term::CondBr(_, pre, _)) = k.m.blocks[k.b].term else {
                panic!("entry must branch to synthesized preheader");
            };
            assert_ne!(pre, header);
            let hoisted_count = invs
                .iter()
                .filter(|&&v| matches!(v, V::Inst(id) if k.m.blocks[pre].body.contains(&id)))
                .count();
            assert!(
                hoisted_count > 0 && hoisted_count <= MAX_LOOP_LIVE_INS,
                "synthesized-preheader LICM must respect MAX_LOOP_LIVE_INS={MAX_LOOP_LIVE_INS} (got {hoisted_count})"
            );
            assert!(hoisted_count < invs.len());
            let bc1 = k.m.write();
            k.m.optimise(ALL);
            let bc2 = k.m.write();
            assert_eq!(bc1, bc2);
        }
    }

    #[test]
    fn track_b_int_minmax_and_bfe_folding_and_edge_cases() {
        let mut k = kit();
        let i32t = k.m.int(32);
        let bin_ty = k.m.func_ty(i32t, vec![i32t, i32t, i32t]);
        k.m.ptr(bin_ty);
        let bin_fn = k.m.function("dx.op.binary.i32", bin_ty, Some(Attr::ReadNone), false);
        let ter_ty = k.m.func_ty(i32t, vec![i32t, i32t, i32t, i32t]);
        k.m.ptr(ter_ty);
        let ter_fn = k.m.function("dx.op.tertiary.i32", ter_ty, Some(Attr::ReadNone), false);
        let (op37, op38, op39, op40) = (k.m.i32(37), k.m.i32(38), k.m.i32(39), k.m.i32(40));
        let (op51, op52) = (k.m.i32(51), k.m.i32(52));
        let (z0, z1, z5, z6, z8, z10) = (
            k.m.i32(0),
            k.m.i32(1),
            k.m.i32(5),
            k.m.i32(6),
            k.m.i32(8),
            k.m.i32(10),
        );
        let (z28, z32, z100) = (k.m.i32(28), k.m.i32(32), k.m.i32(100));
        let (k_imin, k_imax, k_umax, k_neg5, k_guard) = (
            k.m.i32(i32::MIN as u32),
            k.m.i32(i32::MAX as u32),
            k.m.i32(u32::MAX),
            k.m.i32((-5i32) as u32),
            k.m.i32(0x7FFF_FFC0),
        );
        let x = k.m.call(k.b, k.reads, vec![z0, z0]);
        let y = k.m.call(k.b, k.reads, vec![z0, z1]);
        let undef_i32 = k.m.undef(i32t);

        // 1. Constant folding of IMax/IMin/UMax/UMin across signed/unsigned boundaries.
        let imax_c = k.m.call(k.b, bin_fn, vec![op37, k_neg5, z5]);
        let imin_c = k.m.call(k.b, bin_fn, vec![op38, k_neg5, z5]);
        let umax_c = k.m.call(k.b, bin_fn, vec![op39, k_neg5, z5]);
        let umin_c = k.m.call(k.b, bin_fn, vec![op40, k_neg5, z5]);

        // 2. Identity & absorbing bounds for all four ops.
        let imax_id = k.m.call(k.b, bin_fn, vec![op37, x, k_imin]);
        let imax_abs = k.m.call(k.b, bin_fn, vec![op37, x, k_imax]);
        let imin_id = k.m.call(k.b, bin_fn, vec![op38, x, k_imax]);
        let imin_abs = k.m.call(k.b, bin_fn, vec![op38, x, k_imin]);
        let umax_id = k.m.call(k.b, bin_fn, vec![op39, x, z0]);
        let umax_abs = k.m.call(k.b, bin_fn, vec![op39, x, k_umax]);
        let umin_id = k.m.call(k.b, bin_fn, vec![op40, x, k_umax]);
        let same_im = k.m.call(k.b, bin_fn, vec![op38, x, x]);

        // 3. Nested same-op collapse (both tighter-outer and tighter-inner).
        let imin_10 = k.m.call(k.b, bin_fn, vec![op38, x, z10]);
        let imin_tight_out = k.m.call(k.b, bin_fn, vec![op38, imin_10, k_neg5]); // -> IMin(x, -5)
        let imin_neg5 = k.m.call(k.b, bin_fn, vec![op38, y, k_neg5]);
        let imin_tight_in = k.m.call(k.b, bin_fn, vec![op38, imin_neg5, z10]); // -> imin_neg5
        let imax_neg5 = k.m.call(k.b, bin_fn, vec![op37, x, k_neg5]);
        let imax_tight_out = k.m.call(k.b, bin_fn, vec![op37, imax_neg5, z10]); // -> IMax(x, 10)
        let umax_10 = k.m.call(k.b, bin_fn, vec![op39, y, z10]);
        let umax_tight_in = k.m.call(k.b, bin_fn, vec![op39, umax_10, z5]); // -> umax_10

        // 4. `v_med3_u32(x, 0, 100)` pattern + downstream Blackwell UMin clamp elimination.
        let med_lo = k.m.call(k.b, bin_fn, vec![op40, z0, z100]);
        let med_hi = k.m.call(k.b, bin_fn, vec![op39, z0, z100]);
        let med_t = k.m.call(k.b, bin_fn, vec![op40, x, med_hi]);
        let med_r = k.m.call(k.b, bin_fn, vec![op39, med_t, med_lo]);
        let med_clamped = k.m.call(k.b, bin_fn, vec![op40, med_r, k_guard]);

        // 5. Ubfe / Ibfe folding: width=0, width=32 (32&31==0), off+w>=32 -> shift,
        //    Ubfe(w, 0, x) -> And, Ibfe(w, 0, x) -> kept as Ibfe, val==0 -> 0 (not with undef).
        let ubfe_w0 = k.m.call(k.b, ter_fn, vec![op52, z0, y, x]);
        let ibfe_w32 = k.m.call(k.b, ter_fn, vec![op51, z32, y, x]);
        let ubfe_hi = k.m.call(k.b, ter_fn, vec![op52, z8, z28, x]); // -> LShr(x, 28)
        let ibfe_hi = k.m.call(k.b, ter_fn, vec![op51, z8, z28, x]); // -> AShr(x, 28)
        let ubfe_zoff = k.m.call(k.b, ter_fn, vec![op52, z6, z0, x]); // -> And(x, 63)
        let ibfe_zoff = k.m.call(k.b, ter_fn, vec![op51, z6, z0, x]); // stays Ibfe!
        let ubfe_v0 = k.m.call(k.b, ter_fn, vec![op52, x, y, z0]); // -> 0
        let ubfe_v0_undef = k.m.call(k.b, ter_fn, vec![op52, undef_i32, y, z0]); // stays Call

        // 6. Exhaustive constant Ubfe / Ibfe evaluation against independent reference model.
        let ref_bfe = |signed: bool, w: u32, off: u32, val: u32| -> u32 {
            let w5 = w & 31;
            let off5 = off & 31;
            if w5 == 0 {
                0
            } else if w5 + off5 < 32 {
                let shl = val << (32 - w5 - off5);
                if signed {
                    ((shl as i32) >> (32 - w5)) as u32
                } else {
                    shl >> (32 - w5)
                }
            } else if signed {
                ((val as i32) >> off5) as u32
            } else {
                val >> off5
            }
        };
        let mut const_bfe_checks = Vec::new();
        let mut slot = 100u32;
        for &signed in &[false, true] {
            for &w in &[0u32, 1, 4, 8, 16, 31, 32, 37] {
                for &off in &[0u32, 4, 24, 28, 31, 35] {
                    for &val in &[0u32, 1, 0x8000_0000, 0xDEAD_BEEF, 0xFFFF_FFFF] {
                        let (opv, wv, ov, vv) = (
                            if signed { op51 } else { op52 },
                            k.m.i32(w),
                            k.m.i32(off),
                            k.m.i32(val),
                        );
                        let res = k.m.call(k.b, ter_fn, vec![opv, wv, ov, vv]);
                        let sl = k.m.i32(slot);
                        slot += 1;
                        k.m.call(k.b, k.writes, vec![res, sl]);
                        const_bfe_checks.push((sl, ref_bfe(signed, w, off, val), signed, w, off, val));
                    }
                }
            }
        }

        let probes = [
            (0u32, imax_c),
            (1, imin_c),
            (2, umax_c),
            (3, umin_c),
            (4, imax_id),
            (5, imax_abs),
            (6, imin_id),
            (7, imin_abs),
            (8, umax_id),
            (9, umax_abs),
            (10, umin_id),
            (11, same_im),
            (12, imin_tight_out),
            (13, imin_tight_in),
            (14, imax_tight_out),
            (15, umax_tight_in),
            (16, med_clamped),
            (17, ubfe_w0),
            (18, ibfe_w32),
            (19, ubfe_hi),
            (20, ibfe_hi),
            (21, ubfe_zoff),
            (22, ibfe_zoff),
            (23, ubfe_v0),
            (24, ubfe_v0_undef),
        ];
        let mut slot_vs = Vec::new();
        for (idx, v) in probes {
            let sl = k.m.i32(idx);
            k.m.call(k.b, k.writes, vec![v, sl]);
            slot_vs.push(sl);
        }
        k.m.terminate(k.b, Term::Ret);

        k.m.optimise(ALL);

        let V::Func(writes_fn) = k.writes else { unreachable!() };
        let val_at = |m: &Module, sl: V| -> V {
            m.blocks[0]
                .body
                .iter()
                .find_map(|&id| match &m.insts[id as usize].op {
                    Op::Call(f, args) if *f == writes_fn && args.len() == 2 && args[1] == sl => {
                        Some(args[0])
                    }
                    _ => None,
                })
                .expect("write for slot")
        };

        assert_eq!(k.m.int_k(val_at(&k.m, slot_vs[0])), Some((32, 5)));
        assert_eq!(k.m.int_k(val_at(&k.m, slot_vs[1])), Some((32, u64::from((-5i32) as u32))));
        assert_eq!(k.m.int_k(val_at(&k.m, slot_vs[2])), Some((32, u64::from((-5i32) as u32))));
        assert_eq!(k.m.int_k(val_at(&k.m, slot_vs[3])), Some((32, 5)));
        assert_eq!(val_at(&k.m, slot_vs[4]), x);
        assert_eq!(k.m.int_k(val_at(&k.m, slot_vs[5])), Some((32, u64::from(i32::MAX as u32))));
        assert_eq!(val_at(&k.m, slot_vs[6]), x);
        assert_eq!(k.m.int_k(val_at(&k.m, slot_vs[7])), Some((32, u64::from(i32::MIN as u32))));
        assert_eq!(val_at(&k.m, slot_vs[8]), x);
        assert_eq!(k.m.int_k(val_at(&k.m, slot_vs[9])), Some((32, u64::from(u32::MAX))));
        assert_eq!(val_at(&k.m, slot_vs[10]), x);
        assert_eq!(val_at(&k.m, slot_vs[11]), x);

        // Nested min/max collapses:
        assert!(matches!(
            val_at(&k.m, slot_vs[12]),
            V::Inst(id) if matches!(&k.m.insts[id as usize].op, Op::Call(_, args) if args[1] == x && k.m.int_k(args[2]) == Some((32, u64::from((-5i32) as u32))))
        ));
        assert_eq!(val_at(&k.m, slot_vs[13]), imin_neg5);
        assert!(matches!(
            val_at(&k.m, slot_vs[14]),
            V::Inst(id) if matches!(&k.m.insts[id as usize].op, Op::Call(_, args) if args[1] == x && k.m.int_k(args[2]) == Some((32, 10)))
        ));
        assert_eq!(val_at(&k.m, slot_vs[15]), umax_10);

        // med3_u32(x, 0, 100) + Blackwell UMin clamp collapses to single `UMin(x, 100)` (`med_t`)!
        assert_eq!(val_at(&k.m, slot_vs[16]), med_t);

        // BFE folds & negative guards:
        assert_eq!(k.m.int_k(val_at(&k.m, slot_vs[17])), Some((32, 0)));
        assert_eq!(k.m.int_k(val_at(&k.m, slot_vs[18])), Some((32, 0)));
        assert!(matches!(
            val_at(&k.m, slot_vs[19]),
            V::Inst(id) if matches!(k.m.insts[id as usize].op, Op::Bin(Bin::LShr, a, b) if a == x && k.m.int_k(b) == Some((32, 28)))
        ));
        assert!(matches!(
            val_at(&k.m, slot_vs[20]),
            V::Inst(id) if matches!(k.m.insts[id as usize].op, Op::Bin(Bin::AShr, a, b) if a == x && k.m.int_k(b) == Some((32, 28)))
        ));
        assert!(matches!(
            val_at(&k.m, slot_vs[21]),
            V::Inst(id) if matches!(k.m.insts[id as usize].op, Op::Bin(Bin::And, a, b) if a == x && k.m.int_k(b) == Some((32, 63)))
        ));
        assert!(matches!(
            val_at(&k.m, slot_vs[22]),
            V::Inst(id) if matches!(&k.m.insts[id as usize].op, Op::Call(_, args) if k.m.int_k(args[0]) == Some((32, 51)))
        ));
        assert_eq!(k.m.int_k(val_at(&k.m, slot_vs[23])), Some((32, 0)));
        assert!(matches!(
            val_at(&k.m, slot_vs[24]),
            V::Inst(id) if matches!(k.m.insts[id as usize].op, Op::Call(..))
        ));

        for (sl, expected, signed, w, off, val) in const_bfe_checks {
            assert_eq!(
                k.m.int_k(val_at(&k.m, sl)),
                Some((32, u64::from(expected))),
                "bfe mismatch: signed={signed} w={w} off={off} val={val:#x}"
            );
        }

        let bc1 = k.m.write();
        k.m.optimise(ALL);
        let bc2 = k.m.write();
        assert_eq!(bc1, bc2, "int minmax + bfe folding must be idempotent");
    }

    #[test]
    fn track_b_fold_int_associative_and_shift_mask_identities() {
        let mut k = kit();
        let (i32t, i64t, f32t) = (k.m.int(32), k.m.int(64), k.m.float());
        let (z0, z1, z2, z3, z4, z5, z6, z8, z10, z12, z16, z20, z24, z31, z32) = (
            k.m.i32(0),
            k.m.i32(1),
            k.m.i32(2),
            k.m.i32(3),
            k.m.i32(4),
            k.m.i32(5),
            k.m.i32(6),
            k.m.i32(8),
            k.m.i32(10),
            k.m.i32(12),
            k.m.i32(16),
            k.m.i32(20),
            k.m.i32(24),
            k.m.i32(31),
            k.m.i32(32),
        );
        let (k_max32, k_inv3, k_hi16) = (
            k.m.i32(u32::MAX),
            k.m.i32(0xAAAA_AAAB),
            k.m.i32(0x0001_0000),
        );
        let (k_0f, k_f0, k_ff, k_1ff, k_fff0, k_ff00, k_hi, k_lo) = (
            k.m.i32(0x0F),
            k.m.i32(0xF0),
            k.m.i32(0xFF),
            k.m.i32(0x1FF),
            k.m.i32(0xFFFF_FFF0),
            k.m.i32(0xFFFF_FF00),
            k.m.i32(0xFFFF_0000),
            k.m.i32(0x0000_FFFF),
        );
        let x = k.m.call(k.b, k.reads, vec![z0, z0]);
        let y = k.m.call(k.b, k.reads, vec![z0, z1]);
        let undef = k.m.undef(i32t);

        // 1. Add / Sub cancellation, associative constant folding, and wrapping boundaries.
        let sub_self = k.m.bin(k.b, Bin::Sub, x, x); // -> 0
        let sub_undef = k.m.bin(k.b, Bin::Sub, undef, undef); // stays Sub
        let add_xy = k.m.bin(k.b, Bin::Add, x, y);
        let add_sub_y = k.m.bin(k.b, Bin::Sub, add_xy, y); // -> x
        let add_sub_x = k.m.bin(k.b, Bin::Sub, add_xy, x); // -> y
        let add_xu = k.m.bin(k.b, Bin::Add, x, undef);
        let add_sub_u = k.m.bin(k.b, Bin::Sub, add_xu, undef); // stays Sub
        let sub_xy = k.m.bin(k.b, Bin::Sub, x, y);
        let sub_add_y = k.m.bin(k.b, Bin::Add, sub_xy, y); // -> x
        let y_add_sub = k.m.bin(k.b, Bin::Add, y, sub_xy); // -> x

        let add_4 = k.m.bin(k.b, Bin::Add, x, z4);
        let add_8 = k.m.bin(k.b, Bin::Add, add_4, z4);
        let add_12 = k.m.bin(k.b, Bin::Add, add_8, z4); // -> Add(x, 12)
        let add_wrap_m1 = k.m.bin(k.b, Bin::Add, x, k_max32);
        let add_wrap_0 = k.m.bin(k.b, Bin::Add, add_wrap_m1, z1); // -> x
        let sub_5 = k.m.bin(k.b, Bin::Sub, x, z5);
        let sub5_add8 = k.m.bin(k.b, Bin::Add, sub_5, z8); // -> Add(x, 3)
        let sub5_add5 = k.m.bin(k.b, Bin::Add, sub_5, z5); // -> x
        let ten_sub_x = k.m.bin(k.b, Bin::Sub, z10, x);
        let ten_sub_add5 = k.m.bin(k.b, Bin::Add, ten_sub_x, z5); // -> Sub(15, x)
        let add10 = k.m.bin(k.b, Bin::Add, x, z10);
        let add10_sub4 = k.m.bin(k.b, Bin::Sub, add10, z4); // -> Add(x, 6)
        let sub4_sub6 = k.m.bin(k.b, Bin::Sub, sub_5, z6); // -> Sub(x, 11)
        let ten_sub_sub3 = k.m.bin(k.b, Bin::Sub, ten_sub_x, z3); // -> Sub(7, x)
        let add_x_5 = k.m.bin(k.b, Bin::Add, x, z5);
        let k20_sub_add5 = k.m.bin(k.b, Bin::Sub, z20, add_x_5); // -> Sub(15, x)
        let k20_sub_x = k.m.bin(k.b, Bin::Sub, z20, x);
        let k20_sub_20subx = k.m.bin(k.b, Bin::Sub, z20, k20_sub_x); // -> x
        let k5_sub_x = k.m.bin(k.b, Bin::Sub, z5, x);
        let k20_sub_5subx = k.m.bin(k.b, Bin::Sub, z20, k5_sub_x); // -> Add(x, 15)
        let k20_sub_xsub5 = k.m.bin(k.b, Bin::Sub, z20, sub_5); // -> Sub(25, x)

        // 64-bit wrapping boundary: `(x64 + u64::MAX) + 1 -> x64`.
        let x64 = k.m.cast(k.b, Cast::ZExt, x, i64t);
        let max64 = k.m.int_const(i64t, -1);
        let one64 = k.m.int_const(i64t, 1);
        let add64_m1 = k.m.bin(k.b, Bin::Add, x64, max64);
        let add64_wrap = k.m.bin(k.b, Bin::Add, add64_m1, one64);
        let add64_lo = k.m.cast(k.b, Cast::Trunc, add64_wrap, i32t); // -> x (Trunc(ZExt(x)))

        // 2. Mul associative folding & power-of-two strength reduction + float negative guard.
        let mul3 = k.m.bin(k.b, Bin::Mul, x, z3);
        let mul15 = k.m.bin(k.b, Bin::Mul, mul3, z5); // -> Mul(x, 15)
        let mul_inv = k.m.bin(k.b, Bin::Mul, mul3, k_inv3); // -> x
        let mul_hi16 = k.m.bin(k.b, Bin::Mul, x, k_hi16);
        let mul_zero_mod = k.m.bin(k.b, Bin::Mul, mul_hi16, k_hi16); // -> 0
        let mul_pow2 = k.m.bin(k.b, Bin::Mul, x, z4); // -> Shl(x, 2)
        let mul2 = k.m.bin(k.b, Bin::Mul, x, z2);
        let mul_chain_pow2 = k.m.bin(k.b, Bin::Mul, mul2, z8); // -> Shl(x, 4)

        // Float negative guard: IEEE-754 `f - f` and `f * 1.0` must NEVER fold (NaN / -0.0).
        let fx = k.m.cast(k.b, Cast::Bitcast, x, f32t);
        let f_sub_self = k.m.bin(k.b, Bin::Sub, fx, fx);
        let f_sub_bits = k.m.cast(k.b, Cast::Bitcast, f_sub_self, i32t);

        // 3. And / Or constant mask combining & shift-zero-bit folding.
        let and_ff = k.m.bin(k.b, Bin::And, x, k_ff);
        let and_narrow = k.m.bin(k.b, Bin::And, and_ff, k_0f); // -> And(x, 0xF)
        let and_0f = k.m.bin(k.b, Bin::And, y, k_0f);
        let and_redundant = k.m.bin(k.b, Bin::And, and_0f, k_ff); // -> and_0f
        let and_f0 = k.m.bin(k.b, Bin::And, x, k_f0);
        let and_disjoint = k.m.bin(k.b, Bin::And, and_f0, k_0f); // -> 0
        let shl4 = k.m.bin(k.b, Bin::Shl, x, z4);
        let shl4_and_lo = k.m.bin(k.b, Bin::And, shl4, k_0f); // -> 0
        let shl4_and_hi = k.m.bin(k.b, Bin::And, shl4, k_fff0); // -> shl4
        let lshr24 = k.m.bin(k.b, Bin::LShr, x, z24);
        let lshr24_and_hi = k.m.bin(k.b, Bin::And, lshr24, k_ff00); // -> 0
        let lshr24_and_lo = k.m.bin(k.b, Bin::And, lshr24, k_ff); // -> lshr24
        let or_0f = k.m.bin(k.b, Bin::Or, x, k_0f);
        let or_ff = k.m.bin(k.b, Bin::Or, or_0f, k_f0); // -> Or(x, 0xFF)
        let or_redundant = k.m.bin(k.b, Bin::Or, or_ff, k_0f); // -> or_ff
        let or_hi = k.m.bin(k.b, Bin::Or, x, k_hi);
        let or_all = k.m.bin(k.b, Bin::Or, or_hi, k_lo); // -> u32::MAX

        // 4. Shl / LShr / AShr combining, alignment mask, and negative guards.
        let shl2 = k.m.bin(k.b, Bin::Shl, x, z2);
        let shl_2_3 = k.m.bin(k.b, Bin::Shl, shl2, z3); // -> Shl(x, 5)
        let shl20 = k.m.bin(k.b, Bin::Shl, x, z20);
        let shl_ovf = k.m.bin(k.b, Bin::Shl, shl20, z16); // -> 0
        let shl20_u = k.m.bin(k.b, Bin::Shl, undef, z20);
        let shl_ovf_u = k.m.bin(k.b, Bin::Shl, shl20_u, z16); // stays Shl
        let lshr2 = k.m.bin(k.b, Bin::LShr, x, z2);
        let lshr2_shl2 = k.m.bin(k.b, Bin::Shl, lshr2, z2); // -> And(x, !3)
        let ashr3 = k.m.bin(k.b, Bin::AShr, x, z3);
        let ashr3_shl3 = k.m.bin(k.b, Bin::Shl, ashr3, z3); // -> And(x, !7)
        let lshr5 = k.m.bin(k.b, Bin::LShr, x, z5);
        let lshr5_shl2 = k.m.bin(k.b, Bin::Shl, lshr5, z2); // stays Shl
        let lshr4 = k.m.bin(k.b, Bin::LShr, x, z4);
        let lshr_4_8 = k.m.bin(k.b, Bin::LShr, lshr4, z8); // -> LShr(x, 12)
        let lshr20 = k.m.bin(k.b, Bin::LShr, x, z20);
        let lshr_ovf = k.m.bin(k.b, Bin::LShr, lshr20, z16); // -> 0
        let and_ff_lshr8 = k.m.bin(k.b, Bin::LShr, and_ff, z8); // -> 0
        let and_1ff = k.m.bin(k.b, Bin::And, x, k_1ff);
        let and_1ff_lshr8 = k.m.bin(k.b, Bin::LShr, and_1ff, z8); // stays LShr
        let ashr10 = k.m.bin(k.b, Bin::AShr, x, z10);
        let ashr_10_12 = k.m.bin(k.b, Bin::AShr, ashr10, z12); // -> AShr(x, 22)
        let ashr20 = k.m.bin(k.b, Bin::AShr, x, z20);
        let ashr_20_20 = k.m.bin(k.b, Bin::AShr, ashr20, z20); // -> AShr(x, 31)
        let ashr31 = k.m.bin(k.b, Bin::AShr, y, z31);
        let ashr31_4 = k.m.bin(k.b, Bin::AShr, ashr31, z4); // -> ashr31
        let shl_poison = k.m.bin(k.b, Bin::Shl, x, z32); // stays Shl (poison untouched)

        let probes = [
            sub_self,
            sub_undef,
            add_sub_y,
            add_sub_x,
            add_sub_u,
            sub_add_y,
            y_add_sub,
            add_12,
            add_wrap_0,
            sub5_add8,
            sub5_add5,
            ten_sub_add5,
            add10_sub4,
            sub4_sub6,
            ten_sub_sub3,
            k20_sub_add5,
            k20_sub_20subx,
            k20_sub_5subx,
            k20_sub_xsub5,
            add64_lo,
            mul15,
            mul_inv,
            mul_zero_mod,
            mul_pow2,
            mul_chain_pow2,
            f_sub_bits,
            and_narrow,
            and_redundant,
            and_disjoint,
            shl4_and_lo,
            shl4_and_hi,
            lshr24_and_hi,
            lshr24_and_lo,
            or_ff,
            or_redundant,
            or_all,
            shl_2_3,
            shl_ovf,
            shl_ovf_u,
            lshr2_shl2,
            ashr3_shl3,
            lshr5_shl2,
            lshr_4_8,
            lshr_ovf,
            and_ff_lshr8,
            and_1ff_lshr8,
            ashr_10_12,
            ashr_20_20,
            ashr31_4,
            shl_poison,
        ];
        let mut slots = Vec::with_capacity(probes.len());
        for (idx, v) in probes.into_iter().enumerate() {
            let sl = k.m.i32(idx as u32);
            k.m.call(k.b, k.writes, vec![v, sl]);
            slots.push(sl);
        }
        k.m.terminate(k.b, Term::Ret);

        k.m.optimise(ALL);

        let V::Func(writes_fn) = k.writes else { unreachable!() };
        let at = |m: &Module, idx: usize| -> V {
            let sl = slots[idx];
            m.blocks[0]
                .body
                .iter()
                .find_map(|&id| match &m.insts[id as usize].op {
                    Op::Call(f, args) if *f == writes_fn && args.len() == 2 && args[1] == sl => {
                        Some(args[0])
                    }
                    _ => None,
                })
                .expect("write for slot")
        };
        let is_bin = |m: &Module, v: V, op: Bin, lhs: V, rhs_k: u64| -> bool {
            matches!(
                v,
                V::Inst(id) if matches!(m.insts[id as usize].op, Op::Bin(o, a, b) if o == op && a == lhs && m.int_k(b) == Some((32, rhs_k)))
            )
        };
        let is_k_bin = |m: &Module, v: V, op: Bin, lhs_k: u64, rhs: V| -> bool {
            matches!(
                v,
                V::Inst(id) if matches!(m.insts[id as usize].op, Op::Bin(o, a, b) if o == op && m.int_k(a) == Some((32, lhs_k)) && b == rhs)
            )
        };

        assert_eq!(k.m.int_k(at(&k.m, 0)), Some((32, 0)));
        assert!(matches!(at(&k.m, 1), V::Inst(id) if matches!(k.m.insts[id as usize].op, Op::Bin(Bin::Sub, ..))));
        assert_eq!(at(&k.m, 2), x);
        assert_eq!(at(&k.m, 3), y);
        assert!(matches!(at(&k.m, 4), V::Inst(id) if matches!(k.m.insts[id as usize].op, Op::Bin(Bin::Sub, ..))));
        assert_eq!(at(&k.m, 5), x);
        assert_eq!(at(&k.m, 6), x);
        assert!(is_bin(&k.m, at(&k.m, 7), Bin::Add, x, 12));
        assert_eq!(at(&k.m, 8), x);
        assert!(is_bin(&k.m, at(&k.m, 9), Bin::Add, x, 3));
        assert_eq!(at(&k.m, 10), x);
        assert!(is_k_bin(&k.m, at(&k.m, 11), Bin::Sub, 15, x));
        assert!(is_bin(&k.m, at(&k.m, 12), Bin::Add, x, 6));
        assert!(is_bin(&k.m, at(&k.m, 13), Bin::Sub, x, 11));
        assert!(is_k_bin(&k.m, at(&k.m, 14), Bin::Sub, 7, x));
        assert!(is_k_bin(&k.m, at(&k.m, 15), Bin::Sub, 15, x));
        assert_eq!(at(&k.m, 16), x);
        assert!(is_bin(&k.m, at(&k.m, 17), Bin::Add, x, 15));
        assert!(is_k_bin(&k.m, at(&k.m, 18), Bin::Sub, 25, x));
        assert_eq!(at(&k.m, 19), x);

        assert!(is_bin(&k.m, at(&k.m, 20), Bin::Mul, x, 15));
        assert_eq!(at(&k.m, 21), x);
        assert_eq!(k.m.int_k(at(&k.m, 22)), Some((32, 0)));
        assert!(is_bin(&k.m, at(&k.m, 23), Bin::Shl, x, 2));
        assert!(is_bin(&k.m, at(&k.m, 24), Bin::Shl, x, 4));
        assert_eq!(k.m.known_align(at(&k.m, 24), 4), 16);
        assert!(matches!(at(&k.m, 25), V::Inst(id) if matches!(k.m.insts[id as usize].op, Op::Cast(Cast::Bitcast, _))));

        assert!(is_bin(&k.m, at(&k.m, 26), Bin::And, x, 0x0F));
        assert_eq!(at(&k.m, 27), and_0f);
        assert_eq!(k.m.int_k(at(&k.m, 28)), Some((32, 0)));
        assert_eq!(k.m.int_k(at(&k.m, 29)), Some((32, 0)));
        // `(x << 4) & 0xFFFF_FFF0 -> x << 4`, and GVN unifies it with `(x * 2) * 8 -> x << 4`!
        assert_eq!(at(&k.m, 30), at(&k.m, 24));
        assert_eq!(k.m.int_k(at(&k.m, 31)), Some((32, 0)));
        assert_eq!(at(&k.m, 32), lshr24);
        assert!(is_bin(&k.m, at(&k.m, 33), Bin::Or, x, 0xFF));
        assert_eq!(at(&k.m, 34), or_ff);
        assert_eq!(k.m.int_k(at(&k.m, 35)), Some((32, u64::from(u32::MAX))));

        assert!(is_bin(&k.m, at(&k.m, 36), Bin::Shl, x, 5));
        assert_eq!(k.m.int_k(at(&k.m, 37)), Some((32, 0)));
        assert!(matches!(at(&k.m, 38), V::Inst(id) if matches!(k.m.insts[id as usize].op, Op::Bin(Bin::Shl, ..))));
        assert!(is_bin(&k.m, at(&k.m, 39), Bin::And, x, 0xFFFF_FFFC));
        assert_eq!(k.m.known_align(at(&k.m, 39), 4), 4);
        assert!(is_bin(&k.m, at(&k.m, 40), Bin::And, x, 0xFFFF_FFF8));
        assert!(matches!(at(&k.m, 41), V::Inst(id) if matches!(k.m.insts[id as usize].op, Op::Bin(Bin::Shl, ..))));
        assert!(is_bin(&k.m, at(&k.m, 42), Bin::LShr, x, 12));
        assert_eq!(k.m.int_k(at(&k.m, 43)), Some((32, 0)));
        assert_eq!(k.m.int_k(at(&k.m, 44)), Some((32, 0)));
        assert!(matches!(at(&k.m, 45), V::Inst(id) if matches!(k.m.insts[id as usize].op, Op::Bin(Bin::LShr, ..))));
        assert!(is_bin(&k.m, at(&k.m, 46), Bin::AShr, x, 22));
        assert!(is_bin(&k.m, at(&k.m, 47), Bin::AShr, x, 31));
        assert_eq!(at(&k.m, 48), ashr31);
        assert!(matches!(at(&k.m, 49), V::Inst(id) if matches!(k.m.insts[id as usize].op, Op::Bin(Bin::Shl, ..))));

        let bc1 = k.m.write();
        k.m.optimise(ALL);
        let bc2 = k.m.write();
        assert_eq!(bc1, bc2, "associative int & shift/mask folds must be idempotent");
    }
}
