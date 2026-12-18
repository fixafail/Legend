// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Legend's own clean-up steps of a finished module, called from the passes in
//! the parent module: single-use word arithmetic sunk into its only branch
//! (`LICM`), immutable host table words lifted from loop headers (`LICM` with
//! `FIXED`), and loop caps dropped where the program's own bound is proven
//! (`FOLD` with `INT_RANGE`). Their tests are with the parent's.

use super::{
    Bin, CoalesceHandle, Const, FixedFuncs, Module, Op, Term, Tree, TypeDef, V, for_each_operand,
    opposite, pred, successors,
};

impl Module {
    /// Place single-use integer address arithmetic on just the edge that needs it.
    /// A unique incoming edge keeps execution a subset of the original lanes and
    /// iterations. Nothing reads memory or other lanes here. One dynamic dword
    /// at most replaces one live result, even when moving a whole chain.
    pub(super) fn sink_branch_words(&mut self) {
        if !self
            .blocks
            .iter()
            .any(|b| matches!(b.term, Some(Term::CondBr(..))))
        {
            return;
        }
        let mut incoming = vec![0u8; self.blocks.len()];
        let mut site = vec![None; self.insts.len()];
        for (b, blk) in self.blocks.iter().enumerate() {
            for &to in successors(blk.term).iter() {
                incoming[to] = incoming[to].saturating_add(1);
            }
            // Phi uses are on incoming edges. Neither they nor branch
            // conditions are body uses, so never try to move their definitions.
            let mut record = |v, block| {
                if let V::Inst(i) = v {
                    let s = &mut site[i as usize];
                    *s = Some(if s.is_none() { block } else { usize::MAX });
                }
            };
            for &id in &blk.phis {
                for_each_operand(&self.insts[id as usize].op, |v| record(v, usize::MAX));
            }
            if let Some(Term::CondBr(v, ..)) = blk.term {
                record(v, usize::MAX);
            }
            for &id in &blk.body {
                for_each_operand(&self.insts[id as usize].op, |v| record(v, b));
            }
        }

        // Defer insertions so block numbering cannot change the result.
        let mut moves = Vec::new();
        for (b, blk) in self.blocks.iter().enumerate() {
            let Some(Term::CondBr(_, yes, no)) = blk.term else {
                continue;
            };
            let mut arms = [Vec::new(), Vec::new()];
            for &id in blk.body.iter().rev() {
                let Some(to) = site[id as usize] else {
                    continue;
                };
                if (to != yes && to != no) || to == 0 || to == b || incoming[to] != 1 {
                    continue;
                }
                let inst = &self.insts[id as usize];
                let Op::Bin(op, lhs, rhs) = inst.op else {
                    continue;
                };
                if !matches!(self.types[inst.ty.0 as usize], TypeDef::Int(32)) {
                    continue;
                }
                let src = match (op, lhs, rhs) {
                    (
                        Bin::And | Bin::Or | Bin::Xor | Bin::Add | Bin::Sub | Bin::Mul,
                        V::Inst(src),
                        V::Const(_),
                    ) => src,
                    (Bin::Shl | Bin::LShr | Bin::AShr, V::Inst(src), _)
                        if matches!(self.int_k(rhs), Some((32, 0..=31))) =>
                    {
                        src
                    }
                    _ => continue,
                };
                arms[usize::from(to == no)].push(id);
                if site[src as usize] == Some(b) {
                    site[src as usize] = Some(to);
                }
            }
            for (to, mut words) in [yes, no].into_iter().zip(arms) {
                if !words.is_empty() {
                    words.reverse();
                    moves.push((b, to, words));
                }
            }
        }
        for (from, to, mut words) in moves {
            let mut next = words.iter().copied().peekable();
            self.blocks[from]
                .body
                .retain(|id| next.next_if_eq(id).is_none());
            words.append(&mut self.blocks[to].body);
            self.blocks[to].body = words;
        }
    }

    /// A single immutable host word can replace its byte offset as a loop
    /// live-in. Demand a dedicated i32 offset, a single payload use (never
    /// residency status), and a singleton root SRV. An arbitrary read-only
    /// view can alias memory written via a different descriptor.
    pub(super) fn invariant_table_word(&self, id: u32, next: Option<u32>, uses: &[u32], ff: &FixedFuncs) -> bool {
        let Op::Call(f, args) = &self.insts[id as usize].op else { return false };
        let [op, handle, V::Inst(addr), V::Const(off), lanes, align] = args[..] else {
            return false;
        };
        if self.funcs[*f as usize].name != "dx.op.rawBufferLoad.i32"
            || self.int_k(op) != Some((32, 139))
            || self.int_k(lanes) != Some((8, 1))
            || self.int_k(align) != Some((32, 4))
            || !matches!(self.consts[off as usize].1, Const::Undef)
            || uses[addr as usize] != 1
            || uses[id as usize] != 1
            || !next.is_some_and(|i| matches!(self.insts[i as usize].op, Op::Extract(V::Inst(r), 0) if r == id))
            || !matches!(self.insts[addr as usize].op, Op::Bin(Bin::Shl, _, k) if self.int_k(k) == Some((32, 2)))
            || self.coalesce_handle_kind(handle, ff, None) != Some(CoalesceHandle::HostTable)
        {
            return false;
        }
        let V::Inst(h) = handle else { return false };
        let Op::Call(_, annotation) = &self.insts[h as usize].op else { return false };
        let Some(V::Inst(source)) = annotation.get(1) else { return false };
        let Op::Call(_, made) = &self.insts[*source as usize].op else { return false };
        let [_, V::Const(binding), V::Const(index), non_uniform] = made[..] else {
            return false;
        };
        matches!(&self.consts[binding as usize].1, Const::Aggregate(fields)
            if matches!(fields.as_slice(), [lo, hi, _, _] if *lo == index && *hi == index))
            && self.int_k(non_uniform) == Some((1, 0))
    }

    /// Match a per-lane unit induction *after* EXEC predication. The value
    /// compared must be the same SSA add that feeds the header on the only
    /// back edge. A masked step, select, alternate latch or wrapping start
    /// must never serve as a trip-count proof.
    fn unit_counter_start(&self, header: usize, latch: usize, next: V) -> Option<u64> {
        let &Op::Bin(Bin::Add, a, b) = self.op_of(next)? else { return None };
        let one = |v| self.int_k(v) == Some((32, 1));
        let V::Inst(i) = (if one(a) { b } else if one(b) { a } else { return None }) else {
            return None;
        };
        if !self.blocks[header].phis.contains(&i) {
            return None;
        }
        let Op::Phi(inc) = &self.insts[i as usize].op else { return None };
        let &[(x, left), (y, right)] = inc.as_slice() else { return None };
        let init = if left == latch && right != latch && x == next {
            y
        } else if right == latch && left != latch && y == next {
            x
        } else {
            return None;
        };
        let (32, start) = self.int_k(init)? else { return None };
        Some(start)
    }

    /// Continuing along this edge implies a strictly smaller bound than
    /// the safety counter. On pass n the other counter is start + n. It
    /// cannot wrap through pass limit, and at that pass the edge is false.
    fn bounds_edge(&self, edge: (usize, usize), v: V, holds: bool, limit: u64, depth: u8) -> bool {
        if depth == 0 {
            return false;
        }
        let implies = |x, side| self.bounds_edge(edge, x, side, limit, depth - 1);
        match self.op_of(v) {
            Some(&Op::Bin(Bin::And, a, b)) if holds => implies(a, true) || implies(b, true),
            Some(&Op::Bin(Bin::Or, a, b)) if !holds => implies(a, false) || implies(b, false),
            Some(&Op::Bin(Bin::Xor, a, b)) if self.int_k(b) == Some((1, 1)) => implies(a, !holds),
            Some(&Op::Cmp(p, next, bound)) => {
                let p = if holds { p } else { opposite(p) };
                if !matches!(p, pred::IULT | pred::IULE) {
                    return false;
                }
                let Some(start) = self.unit_counter_start(edge.0, edge.1, next) else { return false };
                if start + limit > u64::from(u32::MAX) {
                    return false;
                }
                // Do not infer liveness of a watchdog from generic value
                // ranges. Accept a literal or an explicit unsigned shift.
                let max = if let Some((32, k)) = self.int_k(bound) {
                    k
                } else if let Some(&Op::Bin(Bin::LShr, _, bits)) = self.op_of(bound)
                    && let Some((32, n @ 1..=31)) = self.int_k(bits)
                {
                    u64::from(u32::MAX >> n)
                } else {
                    return false;
                };
                max < start + limit || (max == start + limit && p == pred::IULT)
            }
            _ => false,
        }
    }

    /// Discharge only the redundant arm of a back-edge test. Keep the
    /// program's own exit and the watchdog on every unproved loop.
    pub(super) fn fold_bounded_latches(&mut self, tree: &Tree) -> bool {
        let mut edits = Vec::new();
        for &latch in &tree.order {
            let Some(Term::CondBr(test, yes, no)) = self.blocks[latch].term else { continue };
            if yes == no {
                continue;
            }
            for (header, side) in [(yes, true), (no, false)] {
                if header == 0 || tree.preds[header].len() != 2 || tree.depth[header] > tree.depth[latch]
                    || !Self::dominates(&tree.idom, header, latch)
                {
                    continue;
                }
                let edge = (header, latch);
                let is_cap = |v| {
                    let Some(&Op::Cmp(p, next, limit)) = self.op_of(v) else { return None };
                    let (32, limit @ (128 | 256 | 4096)) = self.int_k(limit)? else { return None };
                    let want = if side { pred::IULT } else { pred::IUGE };
                    (p == want && self.unit_counter_start(header, latch, next) == Some(0)).then_some(limit)
                };
                let replacement = match self.op_of(test) {
                    Some(&Op::Bin(op, a, b)) if matches!((op, side), (Bin::And, true) | (Bin::Or, false)) => {
                        [(a, b), (b, a)].into_iter().find_map(|(cap, other)| {
                            let limit = is_cap(cap)?;
                            self.bounds_edge(edge, other, side, limit, 4)
                                .then_some(Term::CondBr(other, yes, no))
                        })
                    }
                    _ => {
                        // The lowering also emits a dedicated block for
                        // the cap. Require the unique incoming edge to
                        // carry the original loop test.
                        let Some(limit) = is_cap(test) else { continue };
                        let &[pred] = tree.preds[latch].as_slice() else { continue };
                        let Some(Term::CondBr(cond, t, f)) = self.blocks[pred].term else { continue };
                        if t == f || (t != latch && f != latch) {
                            continue;
                        }
                        self.bounds_edge(edge, cond, t == latch, limit, 4).then_some(Term::Br(header))
                    }
                };
                if let Some(term) = replacement {
                    edits.push((latch, term));
                    break;
                }
            }
        }
        for &(b, term) in &edits {
            // Let prune update the paths and the exit phis together.
            self.blocks[b].term = Some(match (term, self.blocks[b].term) {
                (Term::Br(h), Some(Term::CondBr(_, t, f))) => Term::CondBr(self.bool(h == t), t, f),
                _ => term,
            });
        }
        !edits.is_empty()
    }
}
