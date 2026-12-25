//! GFX10 machine code: instruction boundaries, encodings and opcodes.
//!
//! Instructions are found by following control flow from offset 0, not by a
//! linear sweep: compilers place data (constant tables) in the code region
//! after the end of the program. [`Instruction::fields`] decodes the operand
//! fields and [`Instruction::text`] prints them in AMD's SP3 syntax.
//!
//! Encodings by the top bits of the first dword:
//!
//! ```text
//! 0xxxxxxx  VOP2; 0111111 VOP1; 0111110 VOPC
//! 10        SOP2; 1011 SOPK; 101111101 SOP1; 101111110 SOPC; 101111111 SOPP
//! 110010 VINTRP  110011 VOP3P  110101 VOP3  110110 DS  110111 FLAT/GLOBAL/SCRATCH
//! 111000 MUBUF   111010 MTBUF  111100 MIMG  111101 SMEM  111110 EXP
//! ```

mod fields;
mod opcodes;
mod sp3;

pub use fields::{Cache, Dpp, Fields, NULL, Operand, Sdwa, Valu};

use crate::ShaderError;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum Encoding {
    Sop2,
    Sopk,
    Sop1,
    Sopc,
    Sopp,
    Smem,
    Vop2,
    Vop1,
    Vopc,
    Vop3,
    Vop3p,
    Vintrp,
    Ds,
    Mubuf,
    Mtbuf,
    Mimg,
    Exp,
    Flat,
    Global,
    Scratch,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Instruction {
    /// Byte offset in the program.
    pub offset: usize,
    pub encoding: Encoding,
    pub opcode: u16,
    /// Every dword of the instruction, including literals and extra dwords.
    pub words: Vec<u32>,
}

impl Instruction {
    /// AMD's name for the opcode, if it is in our table.
    pub fn name(&self) -> Option<&'static str> {
        name(self.encoding, self.opcode)
    }
}

/// Decodes every instruction reachable from offset 0, sorted by offset.
pub fn decode(code: &[u8]) -> Result<Vec<Instruction>, ShaderError> {
    walk_code(code, |_, _| false)
}

/// Optional translation subsystems triggered by a program's GFX10 machine code.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct CodeFeatures {
    pub bvh: bool,
    pub perm_or_indexed_vgpr: bool,
    pub backward_branch: bool,
    pub readfirstlane: bool,
}

impl CodeFeatures {
    pub const ALL: Self = Self {
        bvh: true,
        perm_or_indexed_vgpr: true,
        backward_branch: true,
        readfirstlane: true,
    };

    fn is_all(self) -> bool {
        self.bvh && self.perm_or_indexed_vgpr && self.backward_branch && self.readfirstlane
    }
}

/// Conservative, fail-closed feature scan of GFX10 machine code for
/// `emit::rules_for` cache-key scoping: on any decode or bounds error, returns
/// [`CodeFeatures::ALL`].
pub fn scan_features(code: &[u8]) -> CodeFeatures {
    let mut features = CodeFeatures::default();
    let res = walk_code(code, |inst, flow| {
        let name = inst.name();
        if inst.encoding == Encoding::Mimg && name.is_some_and(|n| n.starts_with("image_bvh")) {
            features.bvh = true;
        }
        if name.is_some_and(|n| n == "v_perm_b32" || n.starts_with("v_movrel")) {
            features.perm_or_indexed_vgpr = true;
        }
        // Treat `s_setpc_b64` conservatively: worklist walk order can visit `s_setpc_b64`
        // before its preceding `s_getpc_b64`+add run, whereas `ir::build` resolves `far_jump`
        // over the full sorted decode list and can turn it into a backward loop edge.
        if name == Some("s_setpc_b64")
            || matches!(flow, Flow::Jump(target) | Flow::Branch(target) if target <= inst.offset)
        {
            features.backward_branch = true;
        }
        if name == Some("v_readfirstlane_b32") {
            features.readfirstlane = true;
        }
        features.is_all()
    });
    if res.is_err() {
        CodeFeatures::ALL
    } else {
        features
    }
}

fn walk_code(
    code: &[u8],
    mut stop: impl FnMut(&Instruction, Flow) -> bool,
) -> Result<Vec<Instruction>, ShaderError> {
    if !code.len().is_multiple_of(4) {
        return Err(isa(code.len(), "code size is not a multiple of 4"));
    }
    let words = code.len() / 4;
    let mut slot = vec![u32::MAX; words];
    let mut list: Vec<Instruction> = Vec::with_capacity((words / 2).min(4096));
    let mut pending = vec![0usize];
    while let Some(mut offset) = pending.pop() {
        while offset >= code.len() || slot[offset / 4] == u32::MAX {
            let inst = instruction(code, offset)?;
            let next = offset + 4 * inst.words.len();
            let flow = control(&inst, code.len(), |at| {
                let end = at.div_ceil(4).min(slot.len());
                (0..end)
                    .rev()
                    .find_map(|idx| (slot[idx] != u32::MAX).then(|| &list[slot[idx] as usize]))
            })?;
            if stop(&inst, flow) {
                return Ok(list);
            }
            slot[offset / 4] = list.len() as u32;
            list.push(inst);
            match flow {
                Flow::Next => offset = next,
                Flow::Stop => break,
                Flow::Jump(target) => offset = target,
                Flow::Branch(target) => {
                    pending.push(target);
                    offset = next;
                }
            }
        }
    }
    list.sort_unstable_by_key(|i| i.offset);
    if let Some(w) = list
        .windows(2)
        .find(|w| w[0].offset + 4 * w[0].words.len() > w[1].offset)
    {
        return Err(isa(w[1].offset, "a branch lands inside an instruction"));
    }
    Ok(list)
}

/// Where execution goes after an instruction.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum Flow {
    Next,
    /// End of the program, or an indirect jump that is not a far jump.
    Stop,
    Jump(usize),
    /// Conditional: to the target or the next instruction.
    Branch(usize),
}

/// Control flow after `inst`, resolving far jumps. `before(at)` returns the
/// decoded instruction with the highest offset below `at`, if any.
pub(crate) fn control<'a>(
    inst: &Instruction,
    len: usize,
    before: impl Fn(usize) -> Option<&'a Instruction>,
) -> Result<Flow, ShaderError> {
    Ok(match flow(inst, inst.offset + 4 * inst.words.len(), len)? {
        Flow::Stop if inst.name() == Some("s_setpc_b64") => {
            far_jump(before, inst, len)?.map_or(Flow::Stop, Flow::Jump)
        }
        flow => flow,
    })
}

fn flow(inst: &Instruction, next: usize, len: usize) -> Result<Flow, ShaderError> {
    let target = || {
        let delta = 4 * i64::from(inst.words[0] as u16 as i16);
        usize::try_from(next as i64 + delta)
            .ok()
            .filter(|&t| t < len)
            .ok_or(isa(inst.offset, "branch target outside the code"))
    };
    Ok(match (inst.encoding, inst.name().unwrap_or("")) {
        (
            Encoding::Sopp,
            "s_endpgm" | "s_endpgm_saved" | "s_endpgm_ordered_ps_done" | "s_code_end",
        ) => Flow::Stop,
        (Encoding::Sopp, "s_branch") => Flow::Jump(target()?),
        (Encoding::Sopp, name) if name.starts_with("s_cbranch_") => Flow::Branch(target()?),
        (Encoding::Sopk, "s_call_b64") => Flow::Branch(target()?),
        // Indirect jump; `decode` resolves the compiler's far-jump form.
        (Encoding::Sop1, "s_setpc_b64") => Flow::Stop,
        _ => Flow::Next,
    })
}

/// Resolves the far jump compilers emit beyond the reach of a branch offset:
/// `s_getpc_b64 s[n:n+1]`, `s_add_u32|s_sub_u32 sn, sn, literal`, a carry
/// into s(n+1), `s_setpc_b64 s[n:n+1]`, looking back over the straight-line
/// run just decoded. Any other `s_setpc_b64` (e.g. a handover to the next
/// merged stage through registers) gives `None`.
fn far_jump<'a>(
    before: impl Fn(usize) -> Option<&'a Instruction>,
    setpc: &Instruction,
    len: usize,
) -> Result<Option<usize>, ShaderError> {
    // Match only the contiguous compiler sequence. Skipping even one
    // unknown instruction can lose a write to either SGPR or to SCC.
    let prev = |at| before(at).filter(|p| p.offset + 4 * p.words.len() == at);
    let Some(hi) = prev(setpc.offset) else { return Ok(None) };
    let Some(lo) = prev(hi.offset) else { return Ok(None) };
    let Some(pc) = prev(lo.offset) else { return Ok(None) };
    let sub = match (lo.name(), hi.name()) {
        (Some("s_add_u32"), Some("s_addc_u32")) => false,
        (Some("s_sub_u32"), Some("s_subb_u32")) => true,
        _ => return Ok(None),
    };
    let dst = |i: &Instruction| (i.words[0] >> 16) & 0x7f;
    let src0 = |i: &Instruction| i.words[0] & 0xff;
    let src1 = |i: &Instruction| (i.words[0] >> 8) & 0xff;
    let n = src0(setpc);
    if pc.name() != Some("s_getpc_b64") || dst(pc) != n
        || dst(lo) != n || src0(lo) != n || src1(lo) != 0xff
        || dst(hi) != n + 1 || src0(hi) != n + 1
    {
        return Ok(None);
    }
    let literal = i64::from(lo.words[1] as i32);
    // Sign extension into the high word: inline -1 or zero.
    if src1(hi) != if literal < 0 { 193 } else { 128 } {
        return Ok(None);
    }
    let delta = if sub { -literal } else { literal };
    usize::try_from(pc.offset as i64 + 4 + delta)
        .ok()
        .filter(|&t| t < len)
        .map(Some)
        .ok_or(isa(setpc.offset, "far jump target outside the code"))
}

fn instruction(code: &[u8], offset: usize) -> Result<Instruction, ShaderError> {
    let word = |i: usize| {
        code.get(offset + 4 * i..offset + 4 * i + 4)
            .map(|b| u32::from_le_bytes(b.try_into().expect("4 bytes")))
            .ok_or(isa(offset, "instruction runs past the end of the code"))
    };
    let w = word(0)?;
    let (encoding, opcode, len) = if w >> 31 == 0 {
        let src0 = w & 0x1FF;
        // Literal constant, SDWA, DPP16, DPP8, DPP8 with fetch-inactive.
        let extra = usize::from(matches!(src0, 0xFF | 0xF9 | 0xFA | 0xE9 | 0xEA));
        match w >> 25 {
            0x3F => {
                let op = (w >> 9) & 0xFF;
                // Legend[FAC] (FiXaFAiL): on operandless VOP1s low bits
                // do not encode a source, even when they spell a source extension.
                let operands = !matches!(
                    name(Encoding::Vop1, op as u16),
                    Some("v_nop" | "v_pipeflush" | "v_clrexcp")
                );
                (Encoding::Vop1, op, if operands { 1 + extra } else { 1 })
            }
            0x3E => (Encoding::Vopc, (w >> 17) & 0xFF, 1 + extra),
            op => {
                let mk_ak = name(Encoding::Vop2, op as u16).is_some_and(|n| {
                    matches!(
                        n,
                        "v_madmk_f32"
                            | "v_madak_f32"
                            | "v_fmamk_f32"
                            | "v_fmaak_f32"
                            | "v_madmk_f16"
                            | "v_madak_f16"
                            | "v_fmamk_f16"
                            | "v_fmaak_f16"
                    )
                });
                (Encoding::Vop2, op, 1 + extra.max(usize::from(mk_ak)))
            }
        }
    } else if w >> 30 == 0b10 {
        let literal = |srcs: &[u32]| 1 + usize::from(srcs.contains(&0xFF));
        match w >> 23 {
            0x17D => (Encoding::Sop1, (w >> 8) & 0xFF, literal(&[w & 0xFF])),
            0x17E => (
                Encoding::Sopc,
                (w >> 16) & 0x7F,
                literal(&[w & 0xFF, (w >> 8) & 0xFF]),
            ),
            0x17F => (Encoding::Sopp, (w >> 16) & 0x7F, 1),
            _ if w >> 28 == 0b1011 => {
                let op = (w >> 23) & 0x1F;
                let imm32 = name(Encoding::Sopk, op as u16) == Some("s_setreg_imm32_b32");
                (Encoding::Sopk, op, 1 + usize::from(imm32))
            }
            _ => (
                Encoding::Sop2,
                (w >> 23) & 0x7F,
                literal(&[w & 0xFF, (w >> 8) & 0xFF]),
            ),
        }
    } else {
        let vop3 =
            |w1: u32| 2 + usize::from([w1, w1 >> 9, w1 >> 18].iter().any(|s| s & 0x1FF == 0xFF));
        match w >> 26 {
            0x32 => (Encoding::Vintrp, (w >> 16) & 0x3, 1),
            0x33 => (Encoding::Vop3p, (w >> 16) & 0x7F, vop3(word(1)?)),
            0x35 => (Encoding::Vop3, (w >> 16) & 0x3FF, vop3(word(1)?)),
            0x36 => (Encoding::Ds, (w >> 18) & 0xFF, 2),
            0x37 => {
                let encoding = match (w >> 14) & 3 {
                    0 => Encoding::Flat,
                    1 => Encoding::Scratch,
                    2 => Encoding::Global,
                    _ => return Err(isa(offset, "reserved FLAT segment")),
                };
                (encoding, (w >> 18) & 0x7F, 2)
            }
            0x38 => (Encoding::Mubuf, (w >> 18) & 0x7F | (w >> 25 & 1) << 7, 2),
            0x3A => (
                Encoding::Mtbuf,
                (w >> 16) & 0x7 | (word(1)? >> 21 & 1) << 3,
                2,
            ),
            // Bits 2:1 count extra dwords of non-sequential address registers.
            0x3C => (
                Encoding::Mimg,
                (w >> 18) & 0x7F | (w & 1) << 7,
                2 + (w as usize >> 1 & 3),
            ),
            0x3D => (Encoding::Smem, (w >> 18) & 0xFF, 2),
            0x3E => (Encoding::Exp, 0, 2),
            _ => return Err(isa(offset, "unknown encoding")),
        }
    };
    Ok(Instruction {
        offset,
        encoding,
        opcode: opcode as u16,
        words: (0..len).map(word).collect::<Result<_, _>>()?,
    })
}

/// Builds a direct O(1) opcode lookup table at compile time from a sorted
/// `(opcode, name)` slice.
const fn lut<const N: usize>(entries: &[(u16, &'static str)]) -> [Option<&'static str>; N] {
    let mut out = [None; N];
    let mut i = 0;
    while i < entries.len() {
        let (op, label) = entries[i];
        assert!((op as usize) < N, "opcode exceeds LUT capacity");
        out[op as usize] = Some(label);
        i += 1;
    }
    out
}

const SOP2_LUT: [Option<&'static str>; 64] = lut(opcodes::SOP2);
const SOPK_LUT: [Option<&'static str>; 32] = lut(opcodes::SOPK);
const SOP1_LUT: [Option<&'static str>; 80] = lut(opcodes::SOP1);
const SOPC_LUT: [Option<&'static str>; 24] = lut(opcodes::SOPC);
const SOPP_LUT: [Option<&'static str>; 48] = lut(opcodes::SOPP);
const SMEM_LUT: [Option<&'static str>; 176] = lut(opcodes::SMEM);
const VOP2_LUT: [Option<&'static str>; 64] = lut(opcodes::VOP2);
const VOP1_LUT: [Option<&'static str>; 112] = lut(opcodes::VOP1);
const VOPC_LUT: [Option<&'static str>; 256] = lut(opcodes::VOPC);
const VOP3_LUT: [Option<&'static str>; 900] = lut(opcodes::VOP3);
const VOP3P_LUT: [Option<&'static str>; 40] = lut(opcodes::VOP3P);
const VINTRP_LUT: [Option<&'static str>; 4] = lut(opcodes::VINTRP);
const DS_LUT: [Option<&'static str>; 256] = lut(opcodes::DS);
const MUBUF_LUT: [Option<&'static str>; 144] = lut(opcodes::MUBUF);
const MTBUF_LUT: [Option<&'static str>; 16] = lut(opcodes::MTBUF);
const MIMG_LUT: [Option<&'static str>; 240] = lut(opcodes::MIMG);
const FLAT_LUT: [Option<&'static str>; 104] = lut(opcodes::FLAT);
const GLOBAL_LUT: [Option<&'static str>; 104] = lut(opcodes::GLOBAL);
const SCRATCH_LUT: [Option<&'static str>; 40] = lut(opcodes::SCRATCH);

#[inline]
fn name(encoding: Encoding, opcode: u16) -> Option<&'static str> {
    let (table, op): (&[Option<&'static str>], u16) = match encoding {
        Encoding::Sop2 => (&SOP2_LUT, opcode),
        Encoding::Sopk => (&SOPK_LUT, opcode),
        Encoding::Sop1 => (&SOP1_LUT, opcode),
        Encoding::Sopc => (&SOPC_LUT, opcode),
        Encoding::Sopp => (&SOPP_LUT, opcode),
        Encoding::Smem => (&SMEM_LUT, opcode),
        Encoding::Vop2 => (&VOP2_LUT, opcode),
        Encoding::Vop1 => (&VOP1_LUT, opcode),
        Encoding::Vopc => (&VOPC_LUT, opcode),
        // VOP3 also encodes the VOPC, VOP2 and VOP1 opcodes at fixed bases.
        Encoding::Vop3 => match opcode {
            0x000..0x100 => (&VOPC_LUT, opcode),
            0x100..0x140 => (&VOP2_LUT, opcode - 0x100),
            0x180..0x200 => (&VOP1_LUT, opcode - 0x180),
            _ => (&VOP3_LUT, opcode),
        },
        Encoding::Vop3p => (&VOP3P_LUT, opcode),
        Encoding::Vintrp => (&VINTRP_LUT, opcode),
        Encoding::Ds => (&DS_LUT, opcode),
        Encoding::Mubuf => (&MUBUF_LUT, opcode),
        Encoding::Mtbuf => (&MTBUF_LUT, opcode),
        Encoding::Mimg => (&MIMG_LUT, opcode),
        Encoding::Exp => return Some("exp"),
        Encoding::Flat => (&FLAT_LUT, opcode),
        Encoding::Global => (&GLOBAL_LUT, opcode),
        Encoding::Scratch => (&SCRATCH_LUT, opcode),
    };
    table.get(usize::from(op)).copied().flatten()
}

fn isa(offset: usize, reason: &'static str) -> ShaderError {
    ShaderError::Isa { offset, reason }
}

#[cfg(test)]
mod tests {
    use super::*;

    // Legend[FAC] (FiXaFAiL): keep the next opcode aligned for every low-bit pattern.
    #[test]
    fn operandless_vop1_does_not_consume_the_following_instruction() {
        for op in [0x00, 0x1b, 0x41] {
            for raw in 0..=0x1ff {
                let w: u32 = 0x7e00_0000 | (op << 9) | raw;
                let one = instruction(&w.to_le_bytes(), 0).unwrap();
                assert_eq!(one.words, [w]);
                let Fields::Valu(v) = one.fields(true) else {
                    panic!()
                };
                assert!(v.src.is_empty() && v.dst.is_none());
                let code = [w, 0xbf81_0000].map(u32::to_le_bytes).concat();
                assert_eq!(instruction(&code, 0).unwrap().words, [w]);
                assert_eq!(instruction(&code, 4).unwrap().name(), Some("s_endpgm"));
            }
        }
        let mov = [0x7e00_02ffu32, 0xdead_beef].map(u32::to_le_bytes).concat();
        assert_eq!(instruction(&mov, 0).unwrap().words.len(), 2);
        assert!(instruction(&mov[..4], 0).is_err());
    }

    #[test]
    fn vop3_cmpx_reports_exec_even_with_noncanonical_vdst() {
        for (opcode, code) in [(0x12u32, 126), (0x02, 4)] {
            let bytes = [0xd400_0004 | (opcode << 16), 0x0002_0300]
                .map(u32::to_le_bytes)
                .concat();
            let op = instruction(&bytes, 0).unwrap();
            let expected = if code == 126 {
                "v_cmpx_eq_f32"
            } else {
                "v_cmp_eq_f32"
            };
            assert_eq!(op.name(), Some(expected));
            for wave64 in [false, true] {
                let Fields::Valu(v) = op.fields(wave64) else {
                    panic!()
                };
                let dwords = if wave64 { 2 } else { 1 };
                assert_eq!(v.dst, Some(Operand::Scalar { code, dwords }));
            }
        }
    }

    #[test]
    fn opcode_lut_matches_binary_search_for_all_encodings() {
        use opcodes as t;
        let check = |enc: Encoding, table: &[(u16, &'static str)], max_op: u16| {
            for op in 0..=max_op {
                let expected = table
                    .binary_search_by_key(&op, |&(o, _)| o)
                    .ok()
                    .map(|i| table[i].1);
                assert_eq!(name(enc, op), expected, "mismatch for {enc:?} op={op:#x}");
            }
        };
        check(Encoding::Sop2, t::SOP2, 0x40);
        check(Encoding::Sopk, t::SOPK, 0x20);
        check(Encoding::Sop1, t::SOP1, 0x50);
        check(Encoding::Sopc, t::SOPC, 0x18);
        check(Encoding::Sopp, t::SOPP, 0x30);
        check(Encoding::Smem, t::SMEM, 0xb0);
        check(Encoding::Vop2, t::VOP2, 0x40);
        check(Encoding::Vop1, t::VOP1, 0x70);
        check(Encoding::Vopc, t::VOPC, 0x100);
        check(Encoding::Vop3p, t::VOP3P, 0x28);
        check(Encoding::Vintrp, t::VINTRP, 0x04);
        check(Encoding::Ds, t::DS, 0x100);
        check(Encoding::Mubuf, t::MUBUF, 0x90);
        check(Encoding::Mtbuf, t::MTBUF, 0x10);
        check(Encoding::Mimg, t::MIMG, 0xf0);
        check(Encoding::Flat, t::FLAT, 0x68);
        check(Encoding::Global, t::GLOBAL, 0x68);
        check(Encoding::Scratch, t::SCRATCH, 0x28);
        // VOP3 aliases VOPC/VOP2/VOP1 at fixed bases plus its own range up to 0x380.
        for op in 0..=0x390u16 {
            let (tbl, adj) = match op {
                0x000..0x100 => (t::VOPC, op),
                0x100..0x140 => (t::VOP2, op - 0x100),
                0x180..0x200 => (t::VOP1, op - 0x180),
                _ => (t::VOP3, op),
            };
            let expected = tbl.binary_search_by_key(&adj, |&(o, _)| o).ok().map(|i| tbl[i].1);
            assert_eq!(name(Encoding::Vop3, op), expected, "Vop3 mismatch at {op:#x}");
        }
        assert_eq!(name(Encoding::Exp, 0), Some("exp"));
    }

    #[test]
    fn valu_dwords_matches_split_for_all_valu_opcodes() {
        for &(op, label) in opcodes::VOP1
            .iter()
            .chain(opcodes::VOP2)
            .chain(opcodes::VOPC)
            .chain(opcodes::VOP3)
            .chain(opcodes::VOP3P)
        {
            let _ = op;
            let got = fields::valu_dwords(label);
            let parts: Vec<&str> = label.split('_').collect();
            let expected = match label {
                "v_lshlrev_b64" | "v_lshrrev_b64" | "v_ashrrev_i64" => (2, [1, 2, 2]),
                "v_ldexp_f64" | "v_trig_preop_f64" | "v_cmp_class_f64" | "v_cmpx_class_f64" => {
                    (2, [2, 1, 2])
                }
                "v_mad_u64_u32" | "v_mad_i64_i32" => (2, [1, 1, 2]),
                "v_qsad_pk_u16_u8" | "v_mqsad_pk_u16_u8" => (2, [2, 1, 2]),
                "v_mqsad_u32_u8" => (4, [2, 1, 4]),
                "v_frexp_exp_i32_f64" => (1, [2; 3]),
                _ if parts.len() == 4 && parts[1] == "cvt" => {
                    (fields::type_dwords(parts[2]), [fields::type_dwords(parts[3]); 3])
                }
                _ => {
                    let n = fields::type_dwords(parts.last().copied().unwrap_or(""));
                    (n, [n; 3])
                }
            };
            assert_eq!(got, expected, "valu_dwords mismatch for {label}");
        }
    }

    #[test]
    fn gfx103_legacy_multiply_adds_are_fused() {
        let words = [
            0x0c10_0501u32, // VOP2 6
            0xd506_0008, 0x0002_0501, // VOP3 form of VOP2 6
            0xd540_0008, 0x040e_0501, // VOP3 320
            0xbf81_0000,
        ];
        let bytes: Vec<_> = words.into_iter().flat_map(u32::to_le_bytes).collect();
        let ops = decode(&bytes).unwrap();
        assert_eq!(ops[0].name(), Some("v_fmac_legacy_f32"));
        assert_eq!(ops[1].name(), Some("v_fmac_legacy_f32"));
        assert_eq!(ops[2].name(), Some("v_fma_legacy_f32"));
    }

    #[test]
    fn far_jump_requires_an_intact_pc_pair() {
        let resolve = |words: &[u32]| {
            let code: Vec<_> = words.iter().flat_map(|w| w.to_le_bytes()).collect();
            let mut at = 0;
            let mut ops = Vec::new();
            while at < code.len() {
                let op = instruction(&code, at).unwrap();
                at += 4 * op.words.len();
                ops.push(op);
            }
            let end = ops.pop().unwrap();
            far_jump(|pc| ops.iter().rev().find(|i| i.offset < pc), &end, 1024).unwrap()
        };
        let get = 0xbe84_1f00;
        let add = 0x8004_ff04;
        let carry = 0x8205_8005;
        let set = 0xbe80_2004;
        assert_eq!(resolve(&[get, add, 256, carry, set]), Some(260));
        assert_eq!(resolve(&[get, 0x8084_ff04, 4, 0x8285_8005, set]), Some(0));
        assert_eq!(resolve(&[get, add, (-4i32) as u32, 0x8205_c105, set]), Some(0));
        for change in [
            0x8004_8404, // s_add_u32 s4, s4, 4
            0xbe85_0380, // s_mov_b32 s5, 0
            0xbe84_0480, // s_mov_b64 s[4:5], 0
            0x7e08_0500, // v_readfirstlane_b32 s4, v0
            0x8205_8005, // a second carry
        ] {
            for at in [1, 3, 4] {
                let mut words = vec![get, add, 256, carry, set];
                words.insert(at, change);
                assert_eq!(resolve(&words), None, "{change:#x} at {at}");
            }
        }
        assert_eq!(resolve(&[get, add, 256, 0x8285_8005, set]), None);
        assert_eq!(resolve(&[get, add, 256, 0x8205_8105, set]), None);
    }

    #[test]
    fn decode_handles_branches_and_sorts_by_offset() {
        // Synthetic GFX10 program: s_cbranch_scc1 +2 -> v_add_f32 -> s_endpgm | v_mul_f32 -> s_endpgm
        let words: [u32; 5] = [
            0xBF85_0002, // offset 0:  s_cbranch_scc1 +2 (target offset 12)
            0x0600_0200, // offset 4:  v_add_f32 v0, v0, v1 (VOP2 op 3)
            0xBF81_0000, // offset 8:  s_endpgm
            0x0E00_0200, // offset 12: v_mul_f32 v0, v0, v1 (VOP2 op 7)
            0xBF81_0000, // offset 16: s_endpgm
        ];
        let code: Vec<u8> = words.iter().flat_map(|w| w.to_le_bytes()).collect();
        let list = decode(&code).expect("decode synthetic program");
        let offsets: Vec<usize> = list.iter().map(|i| i.offset).collect();
        assert_eq!(offsets, vec![0, 4, 8, 12, 16]);
        assert_eq!(list[0].name(), Some("s_cbranch_scc1"));
        assert_eq!(list[2].name(), Some("s_endpgm"));
        assert_eq!(list[4].name(), Some("s_endpgm"));
    }

    #[test]
    fn scan_features_detects_bvh_perm_movrel_and_backward_branch_fail_closed() {
        let to_bytes = |words: &[u32]| -> Vec<u8> { words.iter().flat_map(|w| w.to_le_bytes()).collect() };

        // Plain forward branch + VALU + s_endpgm: no optional feature flags.
        let plain = to_bytes(&[0xBF85_0002, 0x0600_0200, 0xBF81_0000, 0x0E00_0200, 0xBF81_0000]);
        assert_eq!(scan_features(&plain), CodeFeatures::default());

        // Backward s_branch (offset 4 -> offset 0: delta = -8 bytes = -2 dwords = 0xFFFE).
        let back_br = to_bytes(&[0x0600_0200, 0xBF82_FFFE, 0xBF81_0000]);
        assert_eq!(
            scan_features(&back_br),
            CodeFeatures { backward_branch: true, ..CodeFeatures::default() }
        );

        // v_perm_b32 (VOP3 op 0x344 => 0xD400_0000 | (0x344 << 16)) + s_endpgm.
        let perm = to_bytes(&[0xD400_0000 | (0x344 << 16), 0x0402_0000, 0xBF81_0000]);
        assert_eq!(
            scan_features(&perm),
            CodeFeatures { perm_or_indexed_vgpr: true, ..CodeFeatures::default() }
        );

        // v_movrels_b32 (VOP1 op 0x43, src0=v0 => 0x7E00_8700) + s_endpgm.
        let movrel = to_bytes(&[0x7E00_0000 | (0x43 << 9) | 256, 0xBF81_0000]);
        assert_eq!(
            scan_features(&movrel),
            CodeFeatures { perm_or_indexed_vgpr: true, ..CodeFeatures::default() }
        );

        // image_bvh64_intersect_ray (MIMG op 0xE7 => bit 7 in bit 0, VADDR=1 dword0.. + dword1) + s_endpgm.
        let bvh = to_bytes(&[0xF000_0000 | (0x67u32 << 18) | 1, 0x0000_0000, 0xBF81_0000]);
        assert_eq!(
            scan_features(&bvh),
            CodeFeatures { bvh: true, ..CodeFeatures::default() }
        );

        // Forward-visited s_setpc_b64 whose far_jump resolves backward only after sorting:
        // 0x00: s_cbranch_scc0 +1 (-> 0x08, fallthrough 0x04 walked first)
        // 0x04: s_branch +3 (-> 0x14)
        // 0x08: s_getpc_b64 s[2:3]
        // 0x0c: s_add_u32 s2, s2, -8 (2 dwords; target = 0x08 + 4 - 8 = 0x04)
        // 0x14: s_setpc_b64 s[2:3]
        let far_jump_back = to_bytes(&[
            0xBF84_0001,
            0xBF82_0003,
            0xBE80_0000 | (2 << 16) | (0x1F << 8),
            0x8000_0000 | (2 << 16) | (0xFF << 8) | 2,
            (-8i32) as u32,
            0xBE80_0000 | (0x20 << 8) | 2,
        ]);
        assert!(decode(&far_jump_back).is_ok());
        assert_eq!(
            scan_features(&far_jump_back),
            CodeFeatures { backward_branch: true, ..CodeFeatures::default() }
        );

        // v_readfirstlane_b32 s4, v0 (VOP1 op 0x02) + s_endpgm.
        let rfl = to_bytes(&[0x7E00_0000 | (4 << 17) | (0x02 << 9) | 256, 0xBF81_0000]);
        assert_eq!(
            scan_features(&rfl),
            CodeFeatures { readfirstlane: true, ..CodeFeatures::default() }
        );

        // Fail-closed on empty, unaligned, truncated, or overlapping-instruction code.
        assert_eq!(scan_features(&[]), CodeFeatures::ALL);
        assert_eq!(scan_features(&[0, 1, 2]), CodeFeatures::ALL);
        assert_eq!(scan_features(&to_bytes(&[0xF000_0000 | (0x67u32 << 18) | 1])), CodeFeatures::ALL);
        let overlap = to_bytes(&[
            0xBF84_0001,
            0x8000_0000 | (2 << 16) | (0xFF << 8) | 2,
            0xBF81_0000,
            0xBF81_0000,
        ]);
        assert!(decode(&overlap).is_err());
        assert_eq!(scan_features(&overlap), CodeFeatures::ALL);
    }

    #[test]
    #[ignore = "benchmark"]
    fn benchmark_decode_and_ir_build() {
        use std::time::Instant;
        // 2,000-instruction synthetic GFX10 program (v_add_f32 / v_mul_f32 / v_cvt_f32_u32 + s_endpgm).
        let n = 2_000usize;
        let mut words = Vec::with_capacity(n + 1);
        for i in 0..n {
            let dst = (i % 32) as u32;
            let src1 = ((i + 1) % 32) as u32;
            let src0 = 256 + ((i + 2) % 32) as u32; // VGPR
            let w = match i % 3 {
                0 => (0x03 << 25) | (dst << 17) | (src1 << 9) | src0, // v_add_f32
                1 => (0x07 << 25) | (dst << 17) | (src1 << 9) | src0, // v_mul_f32
                _ => (0x3F << 25) | (dst << 17) | (0x06 << 9) | src0, // v_cvt_f32_u32 (VOP1)
            };
            words.push(w);
        }
        words.push(0xBF81_0000); // s_endpgm
        let code: Vec<u8> = words.iter().flat_map(|w| w.to_le_bytes()).collect();

        let iters = 200usize;
        let t0 = Instant::now();
        let mut count = 0usize;
        for _ in 0..iters {
            let p = crate::ir::build(&code, false, 64).expect("ir::build");
            count += p.blocks[0].insts.len();
        }
        let dt = t0.elapsed();
        std::hint::black_box(count);
        eprintln!(
            "gfx10::decode + ir::build ({iters} x {n} insts): {:.2} ms ({:.2} us/shader)",
            dt.as_secs_f64() * 1e3,
            dt.as_secs_f64() * 1e6 / iters as f64,
        );
    }
}
