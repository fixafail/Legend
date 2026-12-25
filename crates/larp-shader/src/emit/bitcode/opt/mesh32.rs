// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Legend[FAC] (FiXaFAiL): one hardware wave visits consecutive mesh work.
//! See https://microsoft.github.io/DirectX-Specs/d3d/MeshShader.html
//! The original count call remains outside all loops. Output arrays are
//! write-only. Each write must use its own unmodified thread index.
//! Before touching the graph prove a uniform, acyclic prefix ending at
//! SetMeshOutputCounts, followed by independent, indexed output writes.
//! No shared state, implicit derivatives, side effects, unknown calls or cross-run reads.
//! Reference: DirectX MeshShader spec, SetMeshOutputCounts and shared outputs.
use super::{Bin, Module, Op, Term, V, for_each_operand, map_operands, pred, successors};

struct Plan {
    b: usize,
    at: usize,
    exits: Vec<usize>,
    vertices: V,
    prims: V,
    tid: V,
    move_to_head: Vec<(usize, u32)>,
    body_blocks: Vec<usize>,
}
fn uses(flags: &[bool], x: V) -> bool {
    matches!(x,V::Inst(i) if flags[i as usize])
}

impl Module {
    fn mesh_plan(&self) -> Result<Plan, &'static str> {
        if self.blocks.len() > 512 || !self.globals.is_empty() {
            return Err("global");
        }
        let (rpo, pred_blocks, idom) = self.analyze();
        // The CFG pass keeps tombstones. Like the writer, inspect only
        // reachable blocks. analyze builds predecessor edges from RPO.
        let mut count = None;
        let mut exits = Vec::new();
        let mut tid = None;
        let mut seen = vec![false; self.blocks.len()];
        for &b in &rpo {
            if pred_blocks[b].iter().any(|&p| !seen[p]) {
                return Err("cycle");
            }
            seen[b] = true;
            if matches!(self.term(b), Some(Term::Ret)) {
                exits.push(b);
            }
            for (at, &i) in self.blocks[b].body.iter().enumerate() {
                let op = &self.insts[i as usize].op;
                match op {
                    Op::Call(f, a) if self.funcs[*f as usize].name.starts_with("dx.op.") => {
                        match a.first().and_then(|v| self.int_value(*v)) {
                            Some(96) if a.len() == 1 && tid.is_none() => tid = Some(V::Inst(i)),
                            Some(168) if a.len() == 3 && count.is_none() => {
                                count = Some((b, at, a[1], a[2]))
                            }
                            // Pure math, uniform group ID, handles and readonly loads.
                            Some(
                                6..=56
                                | 59
                                | 62
                                | 66
                                | 68
                                | 72
                                | 94
                                | 118
                                | 131
                                | 139
                                | 169
                                | 171
                                | 172
                                | 216..=218,
                            ) => {}
                            _ => return Err("call"),
                        }
                    }
                    Op::Bin(..) | Op::Cast(..) | Op::Cmp(..) | Op::Select(..) | Op::Extract(..) => {
                    }
                    _ => return Err("memory"),
                }
            }
        }
        let (gate, at, vertices, prims) = count.ok_or("no_count")?;
        let tid = tid.ok_or("no_tid")?;
        let owns = |b| Self::dominates(&idom, gate, b);
        if exits.is_empty() || !exits.iter().copied().all(owns) {
            return Err("bypass");
        }
        let mut plan = Plan {
            b: gate,
            at,
            exits,
            prims,
            vertices,
            tid,
            move_to_head: vec![],
            body_blocks: vec![],
        };
        let mut uniform = vec![false; self.insts.len()];
        let mut vary = vec![false; self.insts.len()];
        let mut proven = false;
        for &b in &rpo {
            let below = owns(b) && b != gate;
            if below {
                plan.body_blocks.push(b);
            }
            let block = &self.blocks[b];
            for &i in &block.phis {
                // All upstream control must be group uniform. Do not
                // duplicate phis across the boundary.
                if !below {
                    let mut bad = false;
                    for_each_operand(&self.insts[i as usize].op, |v| bad |= uses(&vary, v));
                    if bad {
                        return Err("prefix_phi");
                    }
                    uniform[i as usize] = true;
                }
            }
            for (pos, &i) in block.body.iter().enumerate() {
                let inside = below || (b == gate && pos > at);
                let op = &self.insts[i as usize].op;
                let mut lane = false;
                for_each_operand(op, |v| lane |= uses(&vary, v));
                if let Op::Call(_, a) = op {
                    match self.int_value(a[0]).ok_or("opcode")? {
                        96 => {
                            if inside || !Self::dominates(&idom, b, gate) {
                                return Err("tid");
                            }
                            vary[i as usize] = true;
                            continue;
                        }
                        168 if lane => return Err("varying_count"),
                        169 | 171 | 172 => {
                            let idx = if self.int_value(a[0]) == Some(169) {
                                a.get(1)
                            } else {
                                a.last()
                            };
                            if !inside || idx != Some(&tid) {
                                return Err("index");
                            }
                            proven = true;
                        }
                        // A wave read of a group-uniform value gives that
                        // value even with inactive lanes. No lane selection
                        // has to agree across the cuts.
                        118 if a.len() != 2 || !uses(&uniform, a[1]) => return Err("read_first"),
                        _ if !inside && lane => return Err("varying_call"),
                        _ => {}
                    }
                }
                if !inside {
                    if lane {
                        if !Self::dominates(&idom, b, gate) {
                            return Err("varying_arm");
                        }
                        plan.move_to_head.push((b, i));
                        vary[i as usize] = true;
                    } else {
                        uniform[i as usize] = true;
                    }
                }
            }
            if !below && b != gate && matches!(block.term,Some(Term::CondBr(v,..)) if uses(&vary,v))
            {
                return Err("varying_branch");
            }
        }
        if !proven {
            return Err("no_write");
        }
        Ok(plan)
    }

    pub(crate) fn mesh32(&mut self, n: u32) -> Result<(), &'static str> {
        if !matches!(n, 64 | 96 | 128) {
            return Err("group");
        }
        let Plan {
            b,
            at,
            exits,
            prims,
            vertices,
            tid,
            move_to_head,
            mut body_blocks,
        } = self.mesh_plan()?;
        // Everything before this point only read the graph. The prefix
        // ends with exactly one count declaration and its original values.
        let head = self.new_block();
        let body = self.new_block();
        let latch = self.new_block();
        let end = self.new_block();
        self.blocks[body].body = self.blocks[b].body.split_off(at + 1);
        self.blocks[body].term = self.blocks[b].term.take();
        for &next in successors(self.term(body)).iter() {
            for &id in &self.blocks[next].phis {
                if let Op::Phi(inc) = &mut self.insts[id as usize].op {
                    for (_, edge) in inc {
                        if *edge == b {
                            *edge = body;
                        }
                    }
                }
            }
        }
        let cmp = self.cmp(b, pred::IUGT, vertices, prims);
        let last = self.select(b, cmp, vertices, prims);
        self.terminate(b, Term::Br(head));
        let ty = self.type_of(tid);
        let base = self.phi(head, ty);
        let logical = self.bin(head, Bin::Add, base, tid);
        // The list is in RPO, grouped by source block. Retain the uniform
        // prefix once per affected block, even with many varying operands.
        for group in move_to_head.chunk_by(|x, y| x.0 == y.0) {
            let mut ids = group.iter().map(|x| x.1).peekable();
            self.blocks[group[0].0]
                .body
                .retain(|v| ids.next_if_eq(v).is_none());
            debug_assert!(ids.next().is_none());
        }
        for (_, i) in move_to_head {
            self.blocks[head].body.push(i);
            map_operands(&mut self.insts[i as usize].op, |v| {
                if v == tid { logical } else { v }
            });
        }
        self.terminate(head, Term::Br(body));
        body_blocks.push(body);
        for ib in body_blocks {
            let block = &mut self.blocks[ib];
            for &i in block.phis.iter().chain(&block.body) {
                map_operands(&mut self.insts[i as usize].op, |v| {
                    if v == tid { logical } else { v }
                });
            }
            if let Some(Term::CondBr(v, ..)) = &mut block.term
                && *v == tid
            {
                *v = logical;
            }
        }
        for exit in exits {
            self.terminate(if exit == b { body } else { exit }, Term::Br(latch));
        }
        let step = self.i32(32);
        let bound = self.i32(n);
        let zero = self.i32(0);
        let next = self.bin(latch, Bin::Add, base, step);
        self.set_phi(base, vec![(zero, b), (next, latch)]);
        // No export index in a later run can be below either count.
        // Fixed bound still covers malformed source counts conservatively.
        let active = self.cmp(latch, pred::IULT, next, last);
        let possible = self.cmp(latch, pred::IULT, next, bound);
        let more = self.bin(latch, Bin::And, active, possible);
        self.terminate(latch, Term::CondBr(more, head, end));
        self.terminate(end, Term::Ret);
        Ok(())
    }
}
#[cfg(test)]
mod tests {
    use super::*;
    use crate::emit::{bitcode::Attr, shader::Shader};

    fn fixture(case: &str) -> Module {
        let mut s = Shader::new(false);
        let b = s.entry;
        let zero = s.m.i32(0);
        let n = s.m.i32(53);
        let t = s.op(
            b,
            "flattenedThreadIdInGroup.i32",
            Attr::ReadNone,
            s.t.i32,
            96,
            &[],
        );
        let active = s.m.cmp(b, pred::IULT, t, n);
        let gate = s.m.new_block();
        let write = s.m.new_block();
        let end = s.m.new_block();
        if case == "bypass" {
            s.m.terminate(b, Term::CondBr(active, gate, end));
        } else {
            s.m.terminate(b, Term::Br(gate));
        }
        let count = if case == "count" { t } else { n };
        s.op(
            gate,
            "setMeshOutputCounts",
            Attr::NoUnwind,
            s.t.void,
            168,
            &[count, n],
        );
        if case == "double" {
            s.op(
                gate,
                "setMeshOutputCounts",
                Attr::NoUnwind,
                s.t.void,
                168,
                &[n, n],
            );
        }
        if case == "fence" {
            s.op(gate, "barrier", Attr::NoDuplicate, s.t.void, 80, &[n]);
        }
        if case == "varying" {
            s.op(
                gate,
                "waveReadLaneFirst.i32",
                Attr::ReadNone,
                s.t.i32,
                118,
                &[t],
            );
        }
        s.m.terminate(gate, Term::CondBr(active, write, end));
        let index = if case == "remap" { zero } else { t };
        s.op(
            write,
            "emitIndices",
            Attr::NoUnwind,
            s.t.void,
            169,
            &[index, t, t, t],
        );
        s.m.terminate(
            write,
            if case == "cycle" {
                Term::Br(gate)
            } else {
                Term::Ret
            },
        );
        s.m.terminate(end, Term::Ret);
        s.m
    }

    #[test]
    fn mesh32_only_folds_independent_items_and_updates_the_lane() {
        for n in [64, 96, 128] {
            let mut m = fixture("independent");
            let plan = m.mesh_plan().unwrap();
            let at = m.blocks.len();
            m.mesh32(n).unwrap();
            let (rpo, _, _) = m.analyze();
            assert_eq!(rpo.len(), at + 4);
            let mut indices = 0;
            let mut set = 0;
            let mut ends = 0;
            for b in rpo {
                ends += usize::from(matches!(m.term(b), Some(Term::Ret)));
                for &op in &m.blocks[b].body {
                    if let Op::Call(_, a) = &m.insts[op as usize].op {
                        match m.int_value(a[0]) {
                            Some(168) => {
                                set += 1;
                                assert_eq!(b, plan.b);
                            }
                            Some(169) => {
                                let V::Inst(k) = a[1] else { panic!() };
                                assert!(
                                    matches!(m.insts[k as usize].op,Op::Bin(Bin::Add,_,tid) if tid==plan.tid)
                                );
                                assert!(a[1..].iter().all(|v| *v == a[1]));
                                indices += 1;
                            }
                            _ => {}
                        }
                    }
                }
            }
            assert_eq!((indices, set, ends), (1, 1, 1));
            for max in 0..=n {
                let visited: Vec<_> = (0..n)
                    .step_by(32)
                    .take_while(|&i| i == 0 || i < max)
                    .flat_map(|i| (i..i + 32).filter(move |&j| j < max))
                    .collect();
                assert_eq!(visited, (0..max).collect::<Vec<_>>());
            }
        }
    }

    #[test]
    fn mesh32_rejects_cross_lane_effects_without_changing_the_graph() {
        for (case, n) in [
            ("count", 128),
            ("fence", 96),
            ("double", 128),
            ("cycle", 128),
            ("varying", 64),
            ("bypass", 128),
            ("remap", 128),
            ("independent", 32),
        ] {
            let mut m = fixture(case);
            let before = format!("{:?} {:?}", m.blocks, m.insts);
            assert!(m.mesh32(n).is_err(), "{case}");
            assert_eq!(before, format!("{:?} {:?}", m.blocks, m.insts));
        }
    }
}
