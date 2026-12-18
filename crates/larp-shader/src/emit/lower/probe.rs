// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Screen-probe ray-list format, shared with shaders/replace/screen_probe.hlsli.
//! At 3840x2160 an 8x8 grid has 129,600 probes. The original OR aliases
//! probe bit 16 and ray bit 0. Keep bits 0..15 and 16..22 in place and move
//! the one extra probe bit to bit 30. Old in-range list entries stay identical.

use super::super::by_hash::ProbeList;
use super::{Bin, Inst, Lower, Reg, V, Why, pred};

impl Lower<'_> {
    pub(super) fn probe_word(&mut self, inst: &Inst, list: ProbeList) -> Result<Option<V>, Why> {
        use ProbeList::*;
        let pc = inst.machine.offset;
        let words = inst.machine.words.as_slice();
        let c = self.cur;
        // Match both the container-specific PC and the original operands.
        let (ray, expected): (bool, &[u32]) = match list {
            Pack(site) if pc == site => {
                if words != [0xd76f_0000, 0x0405_2102] {
                    return Err("unexpected screen probe pack instruction");
                }
                let r = self.src(inst, 0)?;
                let p = self.src(inst, 2)?;
                let mask = self.s.m.i32(0xffff);
                let extra = self.s.m.i32(1 << 16);
                let shift = self.s.m.i32(14);
                let half = self.s.m.i32(16);
                let low = self.s.m.bin(c, Bin::And, p, mask);
                let high = self.s.m.bin(c, Bin::And, p, extra);
                let flag = self.s.m.bin(c, Bin::Shl, high, shift);
                let ray_bits = self.s.m.bin(c, Bin::Shl, r, half);
                let base = self.s.m.bin(c, Bin::Or, low, ray_bits);
                return Ok(Some(self.s.m.bin(c, Bin::Or, base, flag)));
            }
            Trace if pc == 0x84 => (false, &[0x360c_00ff, 65535]),
            Trace if pc == 0x8c => (true, &[0x2c0a_0090]),
            Miss if pc == 0xd8 => (true, &[0x2c06_0090]),
            Miss if pc == 0xdc => (false, &[0x3608_00ff, 65535]),
            Resolve(site) if pc == site => (true, &[0x2c06_0090]),
            Resolve(site) if pc == site + 4 => (false, &[0x3600_00ff, 65535]),
            _ => return Ok(None),
        };
        if words != expected {
            return Err("unexpected screen probe unpack instruction");
        }
        let word = self.src(inst, 1)?;
        // A sentinel or any other high-bit pattern retains the old split.
        let shift = self.s.m.i32(23);
        let tag = self.s.m.i32(128);
        let upper = self.s.m.bin(c, Bin::LShr, word, shift);
        let mut wide = self.s.m.cmp(c, pred::EQ, upper, tag);
        if matches!(list, Resolve(_)) {
            // These containers also consume reflection records. Only root
            // constant s7 == 0 identifies a screen-probe list here.
            let &(_, mode) = self
                .x
                .p
                .inputs
                .iter()
                .find(|i| i.0 == Reg::S(7))
                .ok_or("missing screen probe resolve mode")?;
            let mode = self.i32_of(mode)?;
            let zero = self.s.m.i32(0);
            let probes = self.s.m.cmp(c, pred::EQ, mode, zero);
            wide = self.s.m.bin(c, Bin::And, wide, probes);
        }
        let half = self.s.m.i32(16);
        let mask = self.s.m.i32(0xffff);
        let (old, extended) = if ray {
            let old = self.s.m.bin(c, Bin::LShr, word, half);
            let rays = self.s.m.i32(127);
            (old, self.s.m.bin(c, Bin::And, old, rays))
        } else {
            let old = self.s.m.bin(c, Bin::And, word, mask);
            let extra = self.s.m.i32(65536);
            (old, self.s.m.bin(c, Bin::Or, old, extra))
        };
        Ok(Some(self.s.m.select(c, wide, extended, old)))
    }
}
