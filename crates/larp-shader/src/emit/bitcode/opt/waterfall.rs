//! Invariant explicit-LOD waterfalls. Based on the pattern identified by
//! fixafail/Razor ee1fce8 and skuza-oss/vodka (GPL-3.0-or-later).
//! This version never infers uniform descriptors or changes resource flags.

use super::{Bin, Cast, Module, Op, Term, V, for_each_operand, pred};

struct Loop<'a> {
    m: &'a Module,
    header: usize,
    owner: &'a [usize],
}

impl Loop<'_> {
    fn local(&self, v: V) -> bool {
        matches!(v, V::Inst(i) if self.owner[i as usize] == self.header)
    }

    fn operands(&self, v: V, op: Bin) -> Option<(V, V)> {
        match *self.m.op_of(v)? {
            Op::Bin(kind, x, y) if kind == op => Some((x, y)),
            _ => None,
        }
    }

    // Only structural equality of packed integer keys after substituting
    // this iteration's first active lane. No inference through a phi.
    fn key(&self, first: V, original: V, depth: u8) -> bool {
        if depth == 0 || !self.local(first) || self.local(original) {
            return false;
        }
        let m = self.m;
        match (m.op_of(first), m.op_of(original)) {
            (Some(Op::Call(f, args)), _) => {
                m.funcs[*f as usize].name == "dx.op.waveReadLaneFirst.i32"
                    && args.len() == 2
                    && m.int_k(args[0]) == Some((32, 118))
                    && args[1] == original
                    && !m.is_undef(original)
            }
            (Some(&Op::Cast(Cast::ZExt, a)), Some(&Op::Cast(Cast::ZExt, b))) => {
                self.key(a, b, depth - 1)
            }
            (Some(&Op::Bin(Bin::Shl, a, n)), Some(&Op::Bin(Bin::Shl, b, k))) => {
                n == k && m.int_k(n) == Some((64, 32)) && self.key(a, b, depth - 1)
            }
            (Some(&Op::Bin(Bin::Or, a, b)), Some(&Op::Bin(Bin::Or, c, d))) => {
                self.key(a, c, depth - 1) && self.key(b, d, depth - 1)
            }
            _ => false,
        }
    }

    fn matched(&self, yes: V, retry: V, depth: u8) -> bool {
        if depth == 0 {
            return false;
        }
        if let Some((a, b)) = self.operands(yes, Bin::And) {
            let Some((x, y)) = self.operands(retry, Bin::Or) else {
                return false;
            };
            return self.matched(a, x, depth - 1) && self.matched(b, y, depth - 1)
                || self.matched(a, y, depth - 1) && self.matched(b, x, depth - 1);
        }
        let Some((x, y)) = self.operands(retry, Bin::Xor) else {
            return false;
        };
        let Some(&Op::Cmp(pred::EQ, a, b)) = self.m.op_of(yes) else {
            return false;
        };
        let negates = (x == yes && self.m.int_k(y) == Some((1, 1)))
            || (y == yes && self.m.int_k(x) == Some((1, 1)));
        negates && (self.key(a, b, 6) || self.key(b, a, 6))
    }

    // Here the shader already sampled for each lane, independently of the
    // elected key. Keep that sample in the very same block, with the original
    // handles. No implicit derivatives, writable views or varying coordinates.
    fn payload(&self, v: V) -> bool {
        if !self.local(v) {
            return true;
        }
        let m = self.m;
        let v = match m.op_of(v) {
            Some(&Op::Cast(Cast::Bitcast, x)) => x,
            _ => v,
        };
        let Some(&Op::Extract(tuple, 0..=3)) = m.op_of(v) else {
            return false;
        };
        let Some(Op::Call(f, args)) = m.op_of(tuple) else {
            return false;
        };
        m.funcs[*f as usize].name == "dx.op.sampleLevel.f32"
            && args.first().and_then(|&v| m.int_k(v)) == Some((32, 62))
            && args.iter().all(|&a| !self.local(a))
    }

    fn results(&self, escapes: &[bool]) -> Option<Vec<u32>> {
        let m = self.m;
        let h = self.header;
        let block = &m.blocks[h];
        let Term::CondBr(test, t, f) = block.term? else {
            return None;
        };
        if t != h || f == h || !(2..=5).contains(&block.phis.len()) {
            return None;
        }
        let (x, y) = self.operands(test, Bin::And)?;
        for (limit, retry) in [(x, y), (y, x)] {
            let Some(&Op::Cmp(pred::IULT, next, bound)) = m.op_of(limit) else {
                continue;
            };
            if !matches!(m.int_k(bound), Some((32, 128..))) {
                continue;
            }
            let (a, b) = self.operands(next, Bin::Add)?;
            let ctr = if m.int_k(a) == Some((32, 1)) {
                b
            } else if m.int_k(b) == Some((32, 1)) {
                a
            } else {
                return None;
            };
            let mut selected = Vec::with_capacity(block.phis.len() - 1);
            let mut counter = false;
            for &id in &block.phis {
                let v = V::Inst(id);
                let Op::Phi(inc) = &m.insts[id as usize].op else {
                    return None;
                };
                if inc.len() != 2 || escapes[id as usize] {
                    return None;
                }
                let init = inc.iter().find(|e| e.1 != h)?.0;
                let update = inc.iter().find(|e| e.1 == h)?.0;
                if v == ctr {
                    if m.int_k(init) != Some((32, 0)) || update != next {
                        return None;
                    }
                    counter = true;
                } else {
                    let V::Inst(out) = update else { return None };
                    let &Op::Select(cond, value, old) = m.op_of(update)? else {
                        return None;
                    };
                    if !self.local(update)
                        || old != v
                        || !self.payload(value)
                        || !self.matched(cond, retry, 6)
                    {
                        return None;
                    }
                    selected.push(out);
                }
            }
            if !counter || selected.is_empty() {
                return None;
            }
            for &id in &block.body {
                if escapes[id as usize] && !selected.contains(&id) {
                    return None;
                }
                match &m.insts[id as usize].op {
                    Op::Bin(..) | Op::Cast(..) | Op::Cmp(..) | Op::Extract(..) | Op::Select(..) => {}
                    Op::Call(f, _)
                        if matches!(
                            m.funcs[*f as usize].name.as_str(),
                            "dx.op.waveReadLaneFirst.i32" | "dx.op.sampleLevel.f32"
                        ) =>
                    {}
                    _ => return None,
                }
            }
            return Some(selected);
        }
        None
    }
}

impl Module {
    /// Compute/mesh only. Every iteration retires at least the first active
    /// lane, so all lanes match within 128 iterations. The only escaping
    /// values are the lane's invariant components at the match. Preserve the edge
    /// into the header and let normal CFG cleanup remove the dead backedge.
    pub(in crate::emit) fn collapse_sample_waterfalls(&mut self) -> bool {
        let headers: Vec<_> = self
            .blocks
            .iter()
            .enumerate()
            .filter_map(|(h, b)| {
                (h != 0
                    && (2..=5).contains(&b.phis.len())
                    && matches!(b.term, Some(Term::CondBr(_, t, f)) if t == h && f != h))
                .then_some(h)
            })
            .collect();
        if headers.is_empty()
            || !self
                .funcs
                .iter()
                .any(|f| f.name == "dx.op.waveReadLaneFirst.i32")
        {
            return false;
        }
        let mut owner = vec![usize::MAX; self.insts.len()];
        for (b, blk) in self.blocks.iter().enumerate() {
            for &i in blk.phis.iter().chain(&blk.body) {
                owner[i as usize] = b;
            }
        }
        let mut escapes = vec![false; self.insts.len()];
        for (b, blk) in self.blocks.iter().enumerate() {
            let mut observe = |v| {
                if let V::Inst(i) = v
                    && owner[i as usize] != b
                {
                    escapes[i as usize] = true;
                }
            };
            for &i in blk.phis.iter().chain(&blk.body) {
                for_each_operand(&self.insts[i as usize].op, &mut observe);
            }
            if let Some(Term::CondBr(c, ..)) = blk.term {
                observe(c);
            }
        }
        let mut changed = false;
        for header in headers {
            let flow = Loop {
                m: self,
                header,
                owner: &owner,
            };
            if let Some(outputs) = flow.results(&escapes) {
                let yes = self.bool(true);
                let no = self.bool(false);
                for out in outputs {
                    let Op::Select(test, ..) = &mut self.insts[out as usize].op else {
                        unreachable!()
                    };
                    *test = yes;
                }
                let Some(Term::CondBr(cond, ..)) = &mut self.blocks[header].term else {
                    unreachable!()
                };
                *cond = no;
                changed = true;
            }
        }
        if changed {
            self.prune();
        }
        changed
    }
}
