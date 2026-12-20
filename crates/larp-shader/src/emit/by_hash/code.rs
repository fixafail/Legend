// The entries of `by_hash::CODE`: data only, read by the code there (which says what
// an entry means); not part of the translator's identity (`crate::sources`): each
// program's cache key takes what applies to it (`crate::emit::rules_for`).
{
// PS_PedTexturedCutOutTint_Zero's entry into its ordered section with no earlier wave to
// wait for: the stretch of the entries of its ten builds below, from the first read of
// s18 (+0x00) to the last read of the exiting wave's id (+0x88). The words are those of
// the title's code but the nine marked.
const POPS_NOTHING_TO_WAIT_FOR: &[u32] = &[
    0xBE81_0380, // +0x00 s_mov_b32 s1, 0 (s_bfe_u32 s1, s18, 28, 2 in the title's code: the packer)
    0xBF80_0000, // +0x04 s_nop 0 (the literal of the s_bfe_u32)
    0x7E18_0F0C, // +0x08 v_cvt_u32_f32 v12, v12
    0x7E1C_0F0E, // +0x0c v_cvt_u32_f32 v14, v14
    0xBE82_0381, // +0x10 s_mov_b32 s2, 1 (s_bfe_u32 s2, s18, 0, 10: the wave's own id)
    0xBF80_0000, // +0x14 s_nop 0
    0x7E16_0F0B, // +0x18 v_cvt_u32_f32 v11, v11
    0x8F01_8101, // +0x1c s_lshl_b32 s1, s1, 1
    0x3418_1886, // +0x20 v_lshlrev_b32 v12, 6, v12
    0x341C_1C8B, // +0x24 v_lshlrev_b32 v14, 11, v14
    0xBE85_0380, // +0x28 s_mov_b32 s5, 0 (s_bfe_u32 s5, s18, 16, 10: the newest overlapped wave's id)
    0xBF80_0000, // +0x2c s_nop 0
    0xBE84_0702, // +0x30 s_not_b32 s4, s2
    0xBE80_0380, // +0x34 s_mov_b32 s0, 0 (s_lshr_b32 s0, s18, 31: whether an earlier wave overlaps)
    0x8801_8101, // +0x38 s_or_b32 s1, s1, 1
    0x8105_0405, // +0x3c s_add_i32 s5, s5, s4
    0xD772_000B, // +0x40 v_or3_b32 v11, v12, v11, v14
    0x043A_170C, // +0x44
    0x7E08_0F04, // +0x48 v_cvt_u32_f32 v4, v4
    0xBF06_8000, // +0x4c s_cmp_eq_u32 s0, 0
    0xB981_1019, // +0x50 s_setreg_b32 hwreg(HW_REG_POPS_PACKER, 0, 3), s1
    0x8580_807E, // +0x54 s_cselect_b64 s[0:1], exec, 0
    0x8102_0481, // +0x58 s_add_i32 s2, 1, s4 (src_pops_exiting_wave_id for the 1)
    0x3418_1690, // +0x5c v_lshlrev_b32 v12, 16, v11
    0x3616_08FF, // +0x60 v_and_b32 v11, lit(0x0000ffff), v4
    0x0000_FFFF, // +0x64
    0xBF08_0502, // +0x68 s_cmp_gt_u32 s2, s5
    0x8582_807E, // +0x6c s_cselect_b64 s[2:3], exec, 0
    0xD76F_0004, // +0x70 v_lshl_or_b32 v4, v11, 4, 15
    0x023D_090B, // +0x74
    0x8880_0200, // +0x78 s_or_b64 s[0:1], s[0:1], s[2:3]
    0x87EA_007E, // +0x7c s_and_b64 vcc, exec, s[0:1]
    0xBF87_0004, // +0x80 s_cbranch_vccnz to +0x94 (past the wait)
    0xBF8E_FFFF, // +0x84 s_sleep 0xffff
    0x8100_0481, // +0x88 s_add_i32 s0, 1, s4 (src_pops_exiting_wave_id for the 1)
];
&[
    // CS_TemporalResolve2_Water (9a33a94e28209a2f), GI Ultra's water reflections: these five
    // rules as skuza-oss/vodka 0.7.3 (8ae22b0) has them, paired with the dispatch of the
    // full-size record (larp-gpu `draw/water.rs`). Nerr/larp-nerr f73e22b, via aqu1nex
    // (VODKA #533). Full resolution dispatches four groups per tile. Half resolution still
    // doubles coordinates.
    Code {
        len: 78528,
        fnv: 0x50dd_1599_dd20_8467,
        from: 0x88,
        to: 0xe0,
        every_host: true,
        words: &[
            0x9007_814B, // s7 = s75 >> 1 (half: 0, full: 1)
            0x8F08_8107, // s8 = s7 << 1
            0x9006_080A, // s6 = group >> s8
            0x8111_C110, // s17 = s75 * s75 - 1
            0x8711_110A, // s17 = group & s17
            0x81E0_0781, // s96 = 1 - s7
        ],
    },
    Code {
        len: 78528,
        fnv: 0x50dd_1599_dd20_8467,
        from: 0x1d0,
        to: 0x1d8,
        every_host: true,
        words: &[
            0x3402_1660, // v1 = v11 << s96
            0x3400_1460, // v0 = v10 << s96
        ],
    },
    // PoolBoyVI, VODKA #1285. The nine history candidates are in-bounds
    // integer pixels (0x11e5c..0x11e88). The original multiplies both axes
    // by 0.5 even when equal widths (s[6:7], 0x1b8) skip reconstruction
    // of the previous frame's pixel at 0x11ea8..0x11f48. Convert first
    // and halve only on that reconstruction path. For nonnegative pixels
    // uint(p) >> 1 equals uint(p * 0.5). The last word is s_nop padding.
    Code {
        len: 78528,
        fnv: 0x50dd_1599_dd20_8467,
        from: 0x11e8c,
        to: 0x11ea8,
        every_host: true,
        words: &[
            0x87EA_067E, // s_and_b64 vcc, exec, s[6:7]
            0x7E1C_0F0E, // v_cvt_u32_f32 v14, v14
            0x7E1E_0F0F, // v_cvt_u32_f32 v15, v15
            0xBF87_002B, // s_cbranch_vccnz 0x11f48
            0x2C1C_1C81, // v_lshrrev_b32 v14, 1, v14
            0x2C1E_1E81, // v_lshrrev_b32 v15, 1, v15
        ],
    },
    // Both output formats join at the first store. The three following
    // stores at (+1,0), (0,+1), (+1,+1) belong only to a half-resolution
    // ray. At full resolution they race the lanes for those pixels, even
    // across tile boundaries. The first store is the lane's own pixel.
    // s96 still holds the shift above. Use the nop at 0x12f8c and the
    // waitcnt (a no-op in translation) to branch after that store. Leave
    // VCC for the next format choice at 0x12fa4 unchanged.
    Code {
        len: 78528,
        fnv: 0x50dd_1599_dd20_8467,
        from: 0x12f7c,
        to: 0x12f80,
        every_host: true,
        words: &[0xBF82_0003], // packed output joins at 0x12f8c
    },
    Code {
        len: 78528,
        fnv: 0x50dd_1599_dd20_8467,
        from: 0x12f8c,
        to: 0x12fa4,
        every_host: true,
        words: &[
            0x4A0C_0081, // v_add_nc_u32 v6, 1, v0
            0x87EA_087E, // s_and_b64 vcc, exec, s[8:9]
            0xBF06_8060, // s_cmp_eq_u32 s96, 0
            0xF020_1F08, // image_store at (v0, v1), originally 0x12f9c
            0x0000_0D00,
            0xBF85_008C, // s_cbranch_scc1 0x131d4 (s_endpgm)
        ],
    },
    // CS_DefragHeap_ComputeRelocations: thread groups of 128, two console waves, LDS.
    //
    // What the program does, between its `s_barrier`s (LDS offsets in bytes):
    //   0x000-0x0b0  thread 0 zeroes LDS[0], [4], [8] and copies six constants to [12]..[32].
    //   0x0b4-0x5e4  the scan. Threads 0..63 (`v_cmpx_gt_u32 64, v0` at 0xcc: console wave 0)
    //                walk the heap's blocks up from the first (LDS[20]) and list the free ones
    //                of two units or more: tag word to LDS[0x2024 + 4n], footer offset to
    //                LDS[0x3024 + 4n], count in LDS[4]. Threads 64..127 (the other lanes, 0x34c:
    //                wave 1) walk down from the last block's footer (LDS[16]) and list the used
    //                ones: tag word to LDS[0x24 + 4n], header offset to LDS[0x1024 + 4n], count
    //                in LDS[0].
    //   0x5e8-0x618  thread 0 clamps both counts to the lists' capacity (LDS[12]).
    //   0x61c-0x8f4  every thread t takes the used blocks t, t + 128, ... and looks for room in
    //                the free blocks in list order, claiming it with `ds_cmpst_rtn_b32` on the
    //                free block's word (retried until it holds or the room is gone); a block
    //                that found room takes a slot of the output with `ds_add_rtn_u32` on LDS[8].
    //   0x8f8-0xa68  per thread: the lists' tags written back to the heap.
    //   0xa6c-       thread 0 writes (LDS[8], 1, 1), the number of moves, to a buffer of its
    //                own (by its shape the arguments of a later dispatch).
    //
    // What the two console waves of a group share through LDS. In the scan: nothing but the
    // constants thread 0 wrote before the first barrier. Wave 0 reads and writes LDS[4] and the
    // lists at 0x2024 and 0x3024 only; wave 1 LDS[0] and the lists at 0x24 and 0x1024 only.
    // After the barrier at 0x5e4 they share everything, and the code is written for that: the
    // counts and the lists are only read (0x624-0x6cc, 0x8cc, 0x900-0xa28) except the free
    // blocks' words, which change by compare-and-store alone (0x7a4), and LDS[8], by atomic
    // add alone (0x898). No lane relies on what another lane of its wave did an instruction
    // earlier, so from 0x5e4 on the program is right a lane at a time, as every multi-wave
    // program with LDS is translated; the order in which threads win a free block or an output
    // slot is as open on the console (its two waves race) as on the host.
    //
    // The scan is the part that needs a wave of 64, and no exchange between host waves can
    // give it one: the two console waves run different loops for different numbers of rounds,
    // so a group barrier inside either would wait for threads that never come. But the scan is
    // a serial walk that the console only spreads over a wave. Each round takes the next 64
    // blocks: lane i walks i blocks on from the round's first (0x15c-0x1d0, the loop that ends
    // for a lane when `s21 >= v0`) and holds block i, or -1 once the walk passes the heap's
    // end (0x154, 0x1c8); the lanes whose block qualifies (0x214-0x234) take the list slots
    // LDS[4] + `v_mbcnt` (0x24c-0x26c) and store while the slot is below the capacity
    // (0x274-0x288); lane 63 adds `s_bcnt1_i32_b64` of them to LDS[4] (0x2b4-0x2c4) and, if
    // it held a block, the list is not full and the heap not at its end, steps to block 64
    // (0x2d8-0x31c), which `v_readlane_b32 ..., 63` hands the next round as its first
    // (0x32c-0x348). So block n of the walk is lane n % 64 of round n / 64, its list slot is
    // the number of qualifying blocks before it, and the walk goes on, round by round, to the
    // heap's end or to the first round's end at which the count has reached the capacity
    // (blocks that qualify past the capacity are counted and not stored; the clamp at 0x5e8
    // takes the count back). Wave 1's scan (0x34c-0x5d8) is the same downwards with `v0 - 64`
    // for the lane, a signed compare against the first block (0x3f4, 0x468, 0x578) and "used"
    // (0x4b8) for the test.
    //
    // The replacement is that walk, done once by one lane for each console wave (thread 0
    // for wave 0, thread 64 for wave 1; all other threads skip it): the same blocks' tags
    // loaded (each once, where the console's lanes load it up to 64 times over) and no
    // other dword of the heap, the same words to the same LDS dwords, the same final counts.
    // It keeps the console's rounds (an inner loop of 64, an outer one), so no loop runs
    // more often than the console's, which matters where the translation cuts loops short
    // (`lower::LOOP_LIMIT`). It has no cross-lane instruction, and it is itself valid console
    // code with the same result. Registers: it writes v5..v12 and s2, s3, which the code after
    // 0x5dc sets before reading (the console's scan leaves v2, v5..v11, v14, v15 and
    // s2..s7, s14, s18..s25 behind as scratch too); it reads v0, v4, v24, v25 and the heap's
    // descriptor (s8..s11) and touches no other register.
    //
    // Checked outside the translator by interpreting both codes, the console's in waves of 64
    // and the replacement a lane at a time, on well-formed and on arbitrary heaps: LDS after
    // the scan and the heap dwords read are identical, and so are the program's final outputs
    // wherever the order of the atomics is fixed.
    // The program 02384a60fda6f2d0 (the first 16 hex digits of its container's BLAKE3).
    Code {
        len: 2880,
        fnv: 0xbb0a_7864_d480_5479,
        from: 0xcc,
        to: 0x5dc,
        every_host: false,
        words: DEFRAG_SCAN,
    },
    // The same program in another build, 22338086ea4c5364: 2880 bytes too, and outside
    // 0xcc..0x5dc its instruction words are those of 02384a60fda6f2d0 but for the payloads of the
    // two `v_nop`s at 0x0 and 0xc. Inside, the compiler ordered independent instructions
    // otherwise: the moves at 0x130/0x138, 0x208/0x20c and 0x3d4/0x3d8 swapped, the operands of
    // `s_and_b64` at 0x230 commuted. So what the replacement reads (v0, v4, v24, v25, s8..s11,
    // set before 0xcc) and what the code after 0x5dc reads of it are the same.
    Code {
        len: 2880,
        fnv: 0xd18d_1f34_9527_02ae,
        from: 0xcc,
        to: 0x5dc,
        every_host: false,
        words: DEFRAG_SCAN,
    },
    // CalcChunkOffsets (the tessellation's compute pass): the mesh dispatch record it writes.
    //
    // A mesh dispatch of the console has one dimension. Its indirect signature is a single
    // mesh argument of 12 bytes (the title's descriptor at 0x1424794E8), its direct call is
    // always (x, 1, 1) (`gctx_dispatch_mesh` 0x14555E640), and the console's mesh programs
    // read the group's x alone: a record means x groups whatever its second and third
    // dwords hold. On the host the same 12 bytes are the three counts of `DispatchMesh`, and
    // the dispatch runs x * y * z groups. The host reads the record itself, so the rule
    // "x groups" can be kept only where a record is written. Every writer of mesh records
    // stores (x, 1, 1) (the batch cull's InitArgs; the frame heap's defaults, the title's
    // constant at 0x14615D5E0) but this program: at 0x24c it stores v[4:7] = (the groups of
    // the three chunk sizes summed at 0x224, 0, 0, 0), the record
    // `pass_meshlet_tess_draw_groups_q` 0x14325B330 executes, which on the host is a dispatch
    // of x * 0 * 0 groups: every tessellated draw empty.
    //
    // The replacement stores (x, 1, 1, 0): the two moves of 0 into v5 and v6 at 0x1c4 and
    // 0x1c8 become moves of 1. Nothing reads v5 or v6 between them and the store at 0x24c
    // (the stores at 0x230-0x240 take v[14:17], v[0:3] and v[10:13]), and v7, the record's
    // fourth dword, stays 0. On the console the code is as valid and draws the same.
    // The program 792af18f4ca4c474 (the first 16 hex digits of its container's BLAKE3).
    Code {
        len: 768,
        fnv: 0x89a2_528d_b866_59d0,
        from: 0x1c4,
        to: 0x1cc,
        every_host: true,
        words: &[
            0x7E0A_0281, // 1c4 v_mov_b32 v5, 1
            0x7E0C_0281, // 1c8 v_mov_b32 v6, 1
        ],
    },
    // PS_PedTexturedCutOutTint_Zero, ten builds: the console's lowering of rasterizer-ordered
    // views (primitive-ordered pixel shading). Their stage word SPI_SHADER_PGM_RSRC2_PS (stage
    // data +0x128) has LOAD_COLLISION_WAVEID (bit 25) set, the only ten of the title's pixel
    // programs with it, so the hardware loads the collision wave id into s18, the register
    // after the user registers. The stretch (`POPS_NOTHING_TO_WAIT_FOR`, at 0x2d3c in the
    // builds of 12,544 bytes of code and at 0x2f94 in those of 13,120; the same words in all
    // ten) decodes it: bits 28-29 the packer, written to HW_REG_POPS_PACKER (+0x50); bits 0-9
    // the wave's own id; bits 16-25 the newest earlier wave that covers a pixel of this one;
    // bit 31 whether there is one. With bit 31 clear, s[0:1] = EXEC (+0x54) and the branch at
    // +0x80 skips the wait; else, unless the newest overlapped wave has already gone, the wave
    // sleeps at +0x84 and reads src_pops_exiting_wave_id (operand 239) until it has. Behind
    // the stretch the program reads and writes three UAVs at the pixel (the images of the
    // table at 0x1de0, 0x1e00, 0x1e60: loads with glc dlc, stores with glc) and sends
    // MSG_ORDERED_PS_DONE.
    //
    // The host has neither value, and the translator refuses both. The replacement decodes
    // the collision wave id 1 (wave 1, packer 0, nothing overlapping: bit 31 clear) and reads
    // 1 for the exiting wave. For a wave that has nothing to wait for, that is the title's own
    // path: s[0:1] = EXEC, the branch skips the wait. What differs is only in values nothing
    // reads behind the stretch: s1, s2, s4, s5, SCC and the packer's field (s[0:1], s[4:5] and
    // VCC are written right after it, s[2:3] before any read on either way on, the fall-through
    // and the branch to the end of the section). The exiting id is 1 and not 0 so that the
    // loop, if it were entered, would leave after one round (1 + !1 = 0xffffffff is above
    // s5 = 0 + !1); with 0 it would never leave.
    //
    // Every wave so runs the section at once, with no wait of its own: the ordering the
    // console's wait gives comes from the three UAVs declared rasterizer ordered
    // (`by_hash::ORDERED_VIEWS`), under which the host orders the accesses of overlapping
    // fragments at one pixel in primitive order.
    // The program 8c5ae9ea0f2158eb (the first 16 hex digits of its container's BLAKE3).
    Code {
        len: 12544,
        fnv: 0xc0b5_fee4_8189_eac6,
        from: 0x2d3c,
        to: 0x2dc8,
        every_host: true,
        words: POPS_NOTHING_TO_WAIT_FOR,
    },
    // The same, a76619e2dcb45652.
    Code {
        len: 12544,
        fnv: 0x0d3d_a701_c314_2bfc,
        from: 0x2d3c,
        to: 0x2dc8,
        every_host: true,
        words: POPS_NOTHING_TO_WAIT_FOR,
    },
    // The same, aafcf40b30b9df18.
    Code {
        len: 12544,
        fnv: 0x9dae_2159_b3ba_f2da,
        from: 0x2d3c,
        to: 0x2dc8,
        every_host: true,
        words: POPS_NOTHING_TO_WAIT_FOR,
    },
    // The same, c1dacd75698a5db8.
    Code {
        len: 12544,
        fnv: 0x360c_f888_fda3_ba53,
        from: 0x2d3c,
        to: 0x2dc8,
        every_host: true,
        words: POPS_NOTHING_TO_WAIT_FOR,
    },
    // The same, c94ff21793ffd81e.
    Code {
        len: 12544,
        fnv: 0xb9e3_5213_7512_6957,
        from: 0x2d3c,
        to: 0x2dc8,
        every_host: true,
        words: POPS_NOTHING_TO_WAIT_FOR,
    },
    // The same, f0296ce9fbe481cb.
    Code {
        len: 12544,
        fnv: 0x6e52_c079_642e_05b6,
        from: 0x2d3c,
        to: 0x2dc8,
        every_host: true,
        words: POPS_NOTHING_TO_WAIT_FOR,
    },
    // The same, 09cee52e3ebbdf51.
    Code {
        len: 13120,
        fnv: 0xafe8_a8de_c021_bf16,
        from: 0x2f94,
        to: 0x3020,
        every_host: true,
        words: POPS_NOTHING_TO_WAIT_FOR,
    },
    // The same, 1b1bee1ab00a82b5.
    Code {
        len: 13120,
        fnv: 0x666d_e27d_4f9d_bbb1,
        from: 0x2f94,
        to: 0x3020,
        every_host: true,
        words: POPS_NOTHING_TO_WAIT_FOR,
    },
    // The same, 5ac9e7769a54e90c.
    Code {
        len: 13120,
        fnv: 0x05f9_7ee1_33cf_94b3,
        from: 0x2f94,
        to: 0x3020,
        every_host: true,
        words: POPS_NOTHING_TO_WAIT_FOR,
    },
    // The same, bb3f113d13bd2788.
    Code {
        len: 13120,
        fnv: 0x3865_f318_9dcb_baa7,
        from: 0x2f94,
        to: 0x3020,
        every_host: true,
        words: POPS_NOTHING_TO_WAIT_FOR,
    },
    // PS_VoxelizeVisiblity: v56 is a park for scalars, lanes 0-4 (`v_writelane_b32` /
    // `v_readlane_b32`, and no other instruction names v56). The lane mask s[34:35] is parked
    // in lanes 3 and 4 at 0xa18/0xa38 and taken back at 0xe44/0xe4c; later, in the block
    // 0x2dac-0x31f0, which only the fall-through enters and leaves (no branch from outside
    // lands in 0x2dfc-0x3188 and none inside leaves it), s59 alone is parked in lane 3
    // (0x2df8) and taken back (0x3184). Where the two ways meet behind that block (0x3378),
    // the translator holds lane 3 as a mask on one edge and an opaque scalar on the other, and
    // refuses the program at 0x1020 ("an opaque lane mask"), though nothing reads lane 3 after
    // 0x3184 (the only later read of v56 is lane 0, at 0x3c6c, and no branch goes back to
    // 0xe44).
    //
    // The replacement parks s59 in lane 5, which no instruction of the program writes or
    // reads: the lane operand of the `v_writelane_b32` at 0x2df8 (its second word, 0x2dfc) and
    // of the `v_readlane_b32` at 0x3184 (0x3188). The write dominates the read and nothing
    // between writes lane 5, so s59 comes back the same, and lane 3 keeps the mask's low word,
    // which nothing reads either. On the console the code is as valid and does the same. The
    // stretch is every word from 0x2df8 to 0x3188 (whole instructions, from the
    // `v_writelane_b32` to the `v_readlane_b32`), the title's but those two.
    // The program 405bfb31f54125ae (the first 16 hex digits of its container's BLAKE3).
    Code {
        len: 17024,
        fnv: 0xa936_ffd2_ae90_59be,
        from: 0x2df8,
        to: 0x318c,
        every_host: true,
        words: &[
                0xD761_0038, // 2df8 v_writelane_b32 v56, s59 (the lane in the next word)
                0x0001_0A3B, // 2dfc the lane of v_writelane_b32 v56, s59 at 0x2df8: 5 (3 in the title's code)
                0xF408_1504, // 2e00 s_load_dwordx4 s[84:87], s[8:9], 0x000060
                0xFA00_0060, // 2e04
                0x812E_FF68, // 2e08 s_add_i32 s46, s104, lit(0x00000850)
                0x0000_0850, // 2e0c
                0xBE80_045E, // 2e10 s_mov_b64 s[0:1], s[94:95]
                0xBF8C_C07F, // 2e14 s_waitcnt lgkmcnt(0)
                0xF430_052A, // 2e18 s_buffer_load_dwordx16 s[20:35], s[84:87], s31
                0x3E00_0000, // 2e1c
                0xF430_0C2A, // 2e20 s_buffer_load_dwordx16 s[48:63], s[84:87], s92
                0xB800_0000, // 2e24
                0xBF8C_C07F, // 2e28 s_waitcnt lgkmcnt(0)
                0x7E10_0218, // 2e2c v_mov_b32 v8, s24
                0x0210_1014, // 2e30 v_cndmask_b32 v8, s20, v8, vcc
                0xD501_0008, // 2e34 v_cndmask_b32 v8, v8, s28, s[2:3]
                0x0008_3908, // 2e38
                0xD501_0008, // 2e3c v_cndmask_b32 v8, v8, s32, s[4:5]
                0x0010_4108, // 2e40
                0xD501_0008, // 2e44 v_cndmask_b32 v8, v8, s48, s[6:7]
                0x0018_6108, // 2e48
                0xF430_092A, // 2e4c s_buffer_load_dwordx16 s[36:51], s[84:87], s46
                0x5C00_0000, // 2e50
                0xD501_0008, // 2e54 v_cndmask_b32 v8, v8, s52, s[18:19]
                0x0048_6908, // 2e58
                0xD501_0008, // 2e5c v_cndmask_b32 v8, v8, s56, s[12:13]
                0x0030_7108, // 2e60
                0xD501_0008, // 2e64 v_cndmask_b32 v8, v8, s60, s[16:17]
                0x0040_7908, // 2e68
                0xF430_0D2A, // 2e6c s_buffer_load_dwordx16 s[52:67], s[84:87], s88
                0xB000_0000, // 2e70
                0xBF8C_C07F, // 2e74 s_waitcnt lgkmcnt(0)
                0xBEC2_047E, // 2e78 s_mov_b64 s[66:67], exec
                0x3412_1084, // 2e7c v_lshlrev_b32 v9, 4, v8
                0x7E10_0238, // 2e80 v_mov_b32 v8, s56
                0x0210_1034, // 2e84 v_cndmask_b32 v8, s52, v8, vcc
                0xD501_0008, // 2e88 v_cndmask_b32 v8, v8, s60, s[2:3]
                0x0008_7908, // 2e8c
                0xD501_0008, // 2e90 v_cndmask_b32 v8, v8, s64, s[4:5]
                0x0010_8108, // 2e94
                0xBEC0_047E, // 2e98 s_mov_b64 s[64:65], exec
                0xD501_0008, // 2e9c v_cndmask_b32 v8, v8, s36, s[6:7]
                0x0018_4908, // 2ea0
                0xD501_0008, // 2ea4 v_cndmask_b32 v8, v8, s40, s[18:19]
                0x0048_5108, // 2ea8
                0xD501_0008, // 2eac v_cndmask_b32 v8, v8, s44, s[12:13]
                0x0030_5908, // 2eb0
                0xD501_0008, // 2eb4 v_cndmask_b32 v8, v8, s48, s[16:17]
                0x0040_6108, // 2eb8
                0x341C_1085, // 2ebc v_lshlrev_b32 v14, 5, v8
                0x7E28_0509, // 2ec0 v_readfirstlane_b32 s20, v9
                0x7DA4_1214, // 2ec4 v_cmpx_eq_u32 exec, s20, v9
                0xBEC4_047E, // 2ec8 s_mov_b64 s[68:69], exec
                0xBEC6_047E, // 2ecc s_mov_b64 s[70:71], exec
                0x7E30_050E, // 2ed0 v_readfirstlane_b32 s24, v14
                0x7DA4_1C18, // 2ed4 v_cmpx_eq_u32 exec, s24, v14
                0xF408_0F07, // 2ed8 s_load_dwordx4 s[60:63], s[14:15], s20
                0x2800_0000, // 2edc
                0xF40C_0D31, // 2ee0 s_load_dwordx8 s[52:59], s[98:99], s24
                0x3000_0000, // 2ee4
                0xBF8C_C07F, // 2ee8 s_waitcnt lgkmcnt(0)
                0xBF80_0000, // 2eec s_nop 0x0000
                0xBF80_0000, // 2ef0 s_nop 0x0000
                0xF080_010A, // 2ef4 image_sample v8, [v28,v29], s[52:59], s[60:63] dim:SQ_RSRC_IMG_2D
                0x01ED_081C, // 2ef8
                0x0000_001D, // 2efc
                0xBEC6_3A46, // 2f00 s_andn2_wrexec_b64 s[70:71], s[70:71]
                0xBF89_FFF2, // 2f04 s_cbranch_execnz label_2ED0
                0xBEFE_0444, // 2f08 s_mov_b64 exec, s[68:69]
                0xBEC2_3A42, // 2f0c s_andn2_wrexec_b64 s[66:67], s[66:67]
                0xBF89_FFEB, // 2f10 s_cbranch_execnz label_2EC0
                0xBEFE_0440, // 2f14 s_mov_b64 exec, s[64:65]
                0xF430_112A, // 2f18 s_buffer_load_dwordx16 s[68:83], s[84:87], s88
                0xB000_0000, // 2f1c
                0x7E12_0219, // 2f20 v_mov_b32 v9, s25
                0xF430_0D2A, // 2f24 s_buffer_load_dwordx16 s[52:67], s[84:87], s92
                0xB800_0000, // 2f28
                0xBE98_047E, // 2f2c s_mov_b64 s[24:25], exec
                0x0212_1215, // 2f30 v_cndmask_b32 v9, s21, v9, vcc
                0xBE94_047E, // 2f34 s_mov_b64 s[20:21], exec
                0xD501_0009, // 2f38 v_cndmask_b32 v9, v9, s29, s[2:3]
                0x0008_3B09, // 2f3c
                0xD501_0009, // 2f40 v_cndmask_b32 v9, v9, s33, s[4:5]
                0x0010_4309, // 2f44
                0xBF8C_C07F, // 2f48 s_waitcnt lgkmcnt(0)
                0x7E1C_0249, // 2f4c v_mov_b32 v14, s73
                0xD501_0009, // 2f50 v_cndmask_b32 v9, v9, s53, s[6:7]
                0x0018_6B09, // 2f54
                0x021C_1C45, // 2f58 v_cndmask_b32 v14, s69, v14, vcc
                0xD501_0009, // 2f5c v_cndmask_b32 v9, v9, s57, s[18:19]
                0x0048_7309, // 2f60
                0xD501_000E, // 2f64 v_cndmask_b32 v14, v14, s77, s[2:3]
                0x0008_9B0E, // 2f68
                0xD501_0009, // 2f6c v_cndmask_b32 v9, v9, s61, s[12:13]
                0x0030_7B09, // 2f70
                0xD501_000E, // 2f74 v_cndmask_b32 v14, v14, s81, s[4:5]
                0x0010_A30E, // 2f78
                0xD501_0009, // 2f7c v_cndmask_b32 v9, v9, s65, s[16:17]
                0x0040_8309, // 2f80
                0xD501_000E, // 2f84 v_cndmask_b32 v14, v14, s37, s[6:7]
                0x0018_4B0E, // 2f88
                0xD501_000E, // 2f8c v_cndmask_b32 v14, v14, s41, s[18:19]
                0x0048_530E, // 2f90
                0xD501_000E, // 2f94 v_cndmask_b32 v14, v14, s45, s[12:13]
                0x0030_5B0E, // 2f98
                0xD501_000F, // 2f9c v_cndmask_b32 v15, v14, s49, s[16:17]
                0x0040_630E, // 2fa0
                0x341C_1284, // 2fa4 v_lshlrev_b32 v14, 4, v9
                0x341E_1E85, // 2fa8 v_lshlrev_b32 v15, 5, v15
                0xBF80_0000, // 2fac s_nop 0x0000
                0x7E38_050E, // 2fb0 v_readfirstlane_b32 s28, v14
                0x7DA4_1C1C, // 2fb4 v_cmpx_eq_u32 exec, s28, v14
                0xF408_0F07, // 2fb8 s_load_dwordx4 s[60:63], s[14:15], s28
                0x3800_0000, // 2fbc
                0xBE9C_047E, // 2fc0 s_mov_b64 s[28:29], exec
                0xBEA0_047E, // 2fc4 s_mov_b64 s[32:33], exec
                0x7E48_050F, // 2fc8 v_readfirstlane_b32 s36, v15
                0x7DA4_1E24, // 2fcc v_cmpx_eq_u32 exec, s36, v15
                0xF40C_0D31, // 2fd0 s_load_dwordx8 s[52:59], s[98:99], s36
                0x4800_0000, // 2fd4
                0xBF8C_C07F, // 2fd8 s_waitcnt lgkmcnt(0)
                0xBF80_0000, // 2fdc s_nop 0x0000
                0xBF80_0000, // 2fe0 s_nop 0x0000
                0xBF80_0000, // 2fe4 s_nop 0x0000
                0xF080_010A, // 2fe8 image_sample v9, [v26,v27], s[52:59], s[60:63] dim:SQ_RSRC_IMG_2D
                0x01ED_091A, // 2fec
                0x0000_001B, // 2ff0
                0xBEA0_3A20, // 2ff4 s_andn2_wrexec_b64 s[32:33], s[32:33]
                0xBF89_FFF3, // 2ff8 s_cbranch_execnz label_2FC8
                0xBF80_0000, // 2ffc s_nop 0x0000
                0xBEFE_041C, // 3000 s_mov_b64 exec, s[28:29]
                0xBE98_3A18, // 3004 s_andn2_wrexec_b64 s[24:25], s[24:25]
                0xBF89_FFE9, // 3008 s_cbranch_execnz label_2FB0
                0xBEFE_0414, // 300c s_mov_b64 exec, s[20:21]
                0xF430_112A, // 3010 s_buffer_load_dwordx16 s[68:83], s[84:87], s88
                0xB000_0000, // 3014
                0x7E1C_021A, // 3018 v_mov_b32 v14, s26
                0xF430_0D2A, // 301c s_buffer_load_dwordx16 s[52:67], s[84:87], s92
                0xB800_0000, // 3020
                0xBE94_047E, // 3024 s_mov_b64 s[20:21], exec
                0xBE98_047E, // 3028 s_mov_b64 s[24:25], exec
                0x021C_1C16, // 302c v_cndmask_b32 v14, s22, v14, vcc
                0xD501_000E, // 3030 v_cndmask_b32 v14, v14, s30, s[2:3]
                0x0008_3D0E, // 3034
                0xD501_000E, // 3038 v_cndmask_b32 v14, v14, s34, s[4:5]
                0x0010_450E, // 303c
                0xBF8C_C07F, // 3040 s_waitcnt lgkmcnt(0)
                0x7E1E_024A, // 3044 v_mov_b32 v15, s74
                0xD501_000E, // 3048 v_cndmask_b32 v14, v14, s54, s[6:7]
                0x0018_6D0E, // 304c
                0x021E_1E46, // 3050 v_cndmask_b32 v15, s70, v15, vcc
                0xD501_000E, // 3054 v_cndmask_b32 v14, v14, s58, s[18:19]
                0x0048_750E, // 3058
                0xD501_000F, // 305c v_cndmask_b32 v15, v15, s78, s[2:3]
                0x0008_9D0F, // 3060
                0xD501_000E, // 3064 v_cndmask_b32 v14, v14, s62, s[12:13]
                0x0030_7D0E, // 3068
                0xD501_000F, // 306c v_cndmask_b32 v15, v15, s82, s[4:5]
                0x0010_A50F, // 3070
                0xD501_000E, // 3074 v_cndmask_b32 v14, v14, s66, s[16:17]
                0x0040_850E, // 3078
                0xD501_000F, // 307c v_cndmask_b32 v15, v15, s38, s[6:7]
                0x0018_4D0F, // 3080
                0xD501_000F, // 3084 v_cndmask_b32 v15, v15, s42, s[18:19]
                0x0048_550F, // 3088
                0xD501_000F, // 308c v_cndmask_b32 v15, v15, s46, s[12:13]
                0x0030_5D0F, // 3090
                0xD501_0010, // 3094 v_cndmask_b32 v16, v15, s50, s[16:17]
                0x0040_650F, // 3098
                0x341E_1C84, // 309c v_lshlrev_b32 v15, 4, v14
                0x3420_2085, // 30a0 v_lshlrev_b32 v16, 5, v16
                0xBF80_0000, // 30a4 s_nop 0x0000
                0x7E2C_050F, // 30a8 v_readfirstlane_b32 s22, v15
                0x7DA4_1E16, // 30ac v_cmpx_eq_u32 exec, s22, v15
                0xF408_1707, // 30b0 s_load_dwordx4 s[92:95], s[14:15], s22
                0x2C00_0000, // 30b4
                0xBE9C_047E, // 30b8 s_mov_b64 s[28:29], exec
                0xBEA0_047E, // 30bc s_mov_b64 s[32:33], exec
                0x7E2C_0510, // 30c0 v_readfirstlane_b32 s22, v16
                0x7DA4_2016, // 30c4 v_cmpx_eq_u32 exec, s22, v16
                0xF40C_1531, // 30c8 s_load_dwordx8 s[84:91], s[98:99], s22
                0x2C00_0000, // 30cc
                0xBF8C_C07F, // 30d0 s_waitcnt lgkmcnt(0)
                0xBF80_0000, // 30d4 s_nop 0x0000
                0xBF80_0000, // 30d8 s_nop 0x0000
                0xBF80_0000, // 30dc s_nop 0x0000
                0xF080_0108, // 30e0 image_sample v14, v[12:13], s[84:91], s[92:95] dim:SQ_RSRC_IMG_2D
                0x02F5_0E0C, // 30e4
                0xBEA0_3A20, // 30e8 s_andn2_wrexec_b64 s[32:33], s[32:33]
                0xBF89_FFF4, // 30ec s_cbranch_execnz label_30C0
                0xBEFE_041C, // 30f0 s_mov_b64 exec, s[28:29]
                0xBE98_3A18, // 30f4 s_andn2_wrexec_b64 s[24:25], s[24:25]
                0xBF89_FFEB, // 30f8 s_cbranch_execnz label_30A8
                0xBEFE_0414, // 30fc s_mov_b64 exec, s[20:21]
                0x7E18_021B, // 3100 v_mov_b32 v12, s27
                0x7E1A_024B, // 3104 v_mov_b32 v13, s75
                0xBEDE_0400, // 3108 s_mov_b64 s[94:95], s[0:1]
                0x0218_1817, // 310c v_cndmask_b32 v12, s23, v12, vcc
                0x021A_1A47, // 3110 v_cndmask_b32 v13, s71, v13, vcc
                0xD501_000C, // 3114 v_cndmask_b32 v12, v12, s31, s[2:3]
                0x0008_3F0C, // 3118
                0xD501_000D, // 311c v_cndmask_b32 v13, v13, s79, s[2:3]
                0x0008_9F0D, // 3120
                0xBE82_047E, // 3124 s_mov_b64 s[2:3], exec
                0xD501_000C, // 3128 v_cndmask_b32 v12, v12, s35, s[4:5]
                0x0010_470C, // 312c
                0xD501_000D, // 3130 v_cndmask_b32 v13, v13, s83, s[4:5]
                0x0010_A70D, // 3134
                0xD501_000C, // 3138 v_cndmask_b32 v12, v12, s55, s[6:7]
                0x0018_6F0C, // 313c
                0xD501_000D, // 3140 v_cndmask_b32 v13, v13, s39, s[6:7]
                0x0018_4F0D, // 3144
                0xD501_000C, // 3148 v_cndmask_b32 v12, v12, s59, s[18:19]
                0x0048_770C, // 314c
                0xD501_000D, // 3150 v_cndmask_b32 v13, v13, s43, s[18:19]
                0x0048_570D, // 3154
                0xD501_000C, // 3158 v_cndmask_b32 v12, v12, s63, s[12:13]
                0x0030_7F0C, // 315c
                0xD501_000D, // 3160 v_cndmask_b32 v13, v13, s47, s[12:13]
                0x0030_5F0D, // 3164
                0xBE8C_047E, // 3168 s_mov_b64 s[12:13], exec
                0xD501_000C, // 316c v_cndmask_b32 v12, v12, s67, s[16:17]
                0x0040_870C, // 3170
                0xD501_000F, // 3174 v_cndmask_b32 v15, v13, s51, s[16:17]
                0x0040_670D, // 3178
                0x341A_1884, // 317c v_lshlrev_b32 v13, 4, v12
                0x341E_1E85, // 3180 v_lshlrev_b32 v15, 5, v15
                0xD760_003B, // 3184 v_readlane_b32 s59, v56, 5 (3 in the title's code)
                0x0001_0B38, // 3188
        ],
    },
    // CS_TV_Tiled (transmission volumetrics for water): thread groups of 8x8, one console
    // wave; v0, v1 the thread's x and y in the tile. The lanes taken out of EXEC on the way in
    // (outside the image at 0x94; the dry pixels at 0x128, by the test of the two gathers at
    // 0x118 with s6, which store nothing; and at 0x1f0 the lanes whose four texels picked at
    // 0x130-0x148 are all zero, which have stored their defaults at 0x1d4-0x1e4) are never put
    // back but for the wave sums of 0x570-0x6f0, which touch no LDS; each of those
    // `s_cbranch_execz` goes to the `s_endpgm` at 0x3834. So
    // from 0x1f0 (`s_andn2_b64 exec`) EXEC holds the tile's water lanes, or a part of them, at
    // every LDS access below. The tile's shared words: at 0x21c-0x238 thread 0 alone
    // (`v_or_b32 v19, v1, v0`, `v_cmpx_eq_u32 exec, 0, v19` at 0x224, EXEC put back from
    // s[10:11] at 0x238) writes LDS[0] = 0 and LDS[4] = -1 (`ds_write2_b32` at 0x230): the
    // identities of the `ds_max_u32` into LDS[0] at 0x440 and the `ds_min_u32` into LDS[4] at
    // 0x408, whose values are the f16 of a depth over the lane's y and x bytes (0x39c,
    // 0x3ec-0x3fc, 0x434-0x43c). The `ds_read2_b32` at 0x4c4 reads both words back, and
    // 0x4fc-0x530 pick the max lane and the min lane by those coordinate bytes. Nothing else
    // in the program touches LDS.
    //
    // When thread 0 of a tile is a dry pixel and other lanes are water, nothing writes the two
    // words: the min, the max and the two lanes picked from them come from whatever the memory
    // held, which on the host is undefined (a group's shared memory starts with no value). The
    // replacement is the `v_cmpx` at 0x224, so that every water lane writes the same two
    // constants to the same two dwords: the title's initial values in every tile that goes on
    // to use them, since EXEC at 0x408, 0x440 and 0x4c4 is a part of EXEC at 0x230. Nothing
    // between 0x224 and 0x238 reads EXEC but the store, v19 and v20 are written again at 0x24c
    // and 0x254 before any read, and the `v_cmpx` writes no other register. Where thread 0 is
    // water the words get the values they got before. On the console the code is as valid and
    // gives the same words.
    // The program 5dc3b25986622949 (the first 16 hex digits of its container's BLAKE3).
    Code {
        len: 14528,
        fnv: 0xdd96_a4a9_16a1_62b7,
        from: 0x224,
        to: 0x228,
        every_host: true,
        words: &[
            0xBF80_0000, // 224 s_nop 0 (v_cmpx_eq_u32 exec, 0, v19 in the title's code)
        ],
    },
    // TV_Tiled_LocalLights 6f225b641c5b0708: the same tile and the same words as
    // CS_TV_Tiled 5dc3b25986622949 above. EXEC holds the water lanes from 0x200
    // (`s_andn2_b64 exec`; the lanes taken out on the way in are put back only for the wave
    // sums of 0x580-0x700, which touch no LDS, and their `s_cbranch_execz` go to the
    // `s_endpgm` at 0x5794); thread 0 alone (`v_cmpx_eq_u32 exec, 0, v19` at 0x238, EXEC put
    // back at 0x24c) writes LDS[0] = 0 and LDS[4] = -1 (0x244); `ds_min_u32` at 0x41c,
    // `ds_max_u32` at 0x454, `ds_read2_b32` at 0x4e4, the lanes picked by the coordinate bytes
    // from 0x520. The replacement is the `v_cmpx` at 0x238, for the same reason; v19 and v20
    // are written again at 0x260 and 0x268.
    Code {
        len: 22592,
        fnv: 0x8ea4_3934_218a_8a8f,
        from: 0x238,
        to: 0x23c,
        every_host: true,
        words: &[
            0xBF80_0000, // 238 s_nop 0 (v_cmpx_eq_u32 exec, 0, v19 in the title's code)
        ],
    },
    // TV_Tiled_LocalLights 6f225b641c5b0708 again (a second stretch of the same code): the loop
    // over the light bits of one word, 0x3038-0x48bc, inside the loop over the words
    // 0x2f50-0x48c4 ([`WHOLE`]). On entry s0 is the word's bits in range (0x301c: the
    // exchanged first-lane read at 0x3018 ANDed with the wave OR at 0x2fe4), and the compiler
    // carries the bits still to visit through a VGPR: `v_mov_b32 v105, s0` (0x3030) or
    // `v_mov_b32 v105, s6` (0x3038, s6 = s89 ^ s88 from 0x48b4) and back with
    // `v_readfirstlane_b32 s88, v105` (0x3040). The loop ends when one bit is left
    // (`s_cmp_eq_u32 s88, s89`, 0x48b8; s89 = 1 << ff1(s88), 0x3048-0x3050), after at most 32
    // rounds. EXEC at 0x3030 and 0x3038 is the lanes of the region at 0x2ea4 (none taken out
    // until 0x3058; 0x48b0 puts back EXEC of 0x3044), never empty there, so the console's s88
    // is s0, then s6: scalars of the wave. On a host of 32-lane waves the read at 0x3040 stands
    // where not every lane runs and is the host wave's own first lane; a host wave with no lane
    // of the region (the other one has them, or the region's lanes skip at 0x3028 when s0 is 0
    // while the others go round) reads a thread whose v105 the v_movs never wrote. Its s88
    // then never changes, and unless that stale number has one bit set the loop goes to the
    // iteration limit and the wave leaves the program before its stores at 0x5774-0x578c.
    // The replacement moves the scalar itself: s_mov_b32 s88, s0 and s88, s6 in place of the
    // two v_movs, and no read at 0x3040. v105 is written again at 0x3054 under the same EXEC
    // before any other read (0x3058; 0x4880 on), so no lane's v105 changes for anything that
    // reads it. On the console the code gives the same s88.
    Code {
        len: 22592,
        fnv: 0x8ea4_3934_218a_8a8f,
        from: 0x3030,
        to: 0x3044,
        every_host: false,
        words: &[
            0xBED8_0300, // 3030 s_mov_b32 s88, s0 (v_mov_b32 v105, s0 in the title's code)
            0xBF82_0002, // 3034 s_branch 2 (to 0x3040, as in the title's code)
            0xBED8_0306, // 3038 s_mov_b32 s88, s6 (v_mov_b32 v105, s6)
            // 303c s_nop 0; 3040 s_nop 0 (v_readfirstlane_b32 s88, v105)
        ],
    },
    // CS_TransmissionVolumetrics 6871d6e4b3ac9a10, the transmission volumetrics for water
    // run over the whole half-size image (8x8 groups, one console wave, group ids x and y
    // from s7 and s8), where CS_TV_Tiled 5dc3b25986622949 runs over a tile list: the title
    // dispatches it directly at ceil(W/8) x ceil(H/8) of the half-size image (140x79 at a
    // render size of 2227x1252). Each lane gathers two depths at 0xc0
    // and 0xc8: table +0x160 (the water depth) and +0x100 (a 1x1 fallback texture in the
    // runs looked at). At 0x100 the lanes whose first gather is all zero branch to 0x108; of them those
    // whose second is all zero too store their defaults at 0x178-0x180 and leave, the rest
    // run the first copy of the body (0x194 to 0x587c); the other lanes, those with water,
    // run the second copy (from 0x5880, EXEC from `s_andn2_b64 exec, s[80:81]`). The two
    // copies are the same code. Each begins as CS_TV_Tiled's tile does: thread 0 alone
    // (`v_or_b32 v20, v1, v0`, `v_cmpx_eq_u32 exec, 0, v20`, EXEC put back from s[14:15]
    // after the store) writes LDS[0] = 0 and LDS[4] = -1 (`ds_write2_b32`, 0x1cc and
    // 0x58c4), the identities of the `ds_min_u32` into LDS[4] (0x3c0, 0x5ac0) and the
    // `ds_max_u32` into LDS[0] (0x414, 0x5b18), and the `ds_read2_b32` (0x4b4, 0x5ba8)
    // reads both back to pick the group's min and max lanes. Nothing else touches LDS.
    //
    // A group whose thread 0 is a dry pixel and whose other lanes are water runs the second
    // copy with nothing having written the two words: the min, the max and the lanes picked
    // come from undefined memory, and the group's texels of the transmission data are
    // wrong (CS_Transmission cad2edef5ecea3ba then finds no weight at its taps and writes
    // black 16x16 blocks of render pixels along the waterline). The replacement is each
    // `v_cmpx`, as for CS_TV_Tiled: every lane of the copy writes the same two constants
    // to the same two dwords before its `ds_min`/`ds_max`, since EXEC at those is a part of
    // EXEC at the store. The first copy has no lanes where the second gather reads a zero
    // texture, so no group runs both copies and inherits words from the other; where thread
    // 0 runs the copy the words are those it wrote before. v19 and v20 are written again
    // before any read (0x1d8 and 0x1e0; 0x5934 and 0x5a88), the `v_cmpx` writes no other
    // register, and nothing between it and the EXEC restore reads EXEC but the store.
    Code {
        len: 44800,
        fnv: 0x19f9_5310_bb6c_3a94,
        from: 0x1c0,
        to: 0x1c4,
        every_host: true,
        words: &[
            0xBF80_0000, // 1c0 s_nop 0 (v_cmpx_eq_u32 exec, 0, v20 in the title's code)
        ],
    },
    // CS_TransmissionVolumetrics 6871d6e4b3ac9a10 again: the second copy's thread 0 store.
    Code {
        len: 44800,
        fnv: 0x19f9_5310_bb6c_3a94,
        from: 0x58b8,
        to: 0x58bc,
        every_host: true,
        words: &[
            0xBF80_0000, // 58b8 s_nop 0 (v_cmpx_eq_u32 exec, 0, v20 in the title's code)
        ],
    },
    // CS_TransmissionVolumetrics_VolumePortalsOnly a10179ab7eda0dc3: the same program with
    // the same two copies and the same words (first copy `v_cmpx_eq_u32 exec, 0, v19` at
    // 0x1c0 before the `ds_write2_b32` at 0x1cc, v19 and v20 written again at 0x1e0 and
    // 0x1e8; second copy from 0x5714, the `v_cmpx` at 0x5728 before the store at 0x5734, v19
    // and v20 written again at 0x5748 and 0x57b8). The replacement is each `v_cmpx`, for the
    // same reason.
    Code {
        len: 44032,
        fnv: 0x3167_8bb5_96b1_579e,
        from: 0x1c0,
        to: 0x1c4,
        every_host: true,
        words: &[
            0xBF80_0000, // 1c0 s_nop 0 (v_cmpx_eq_u32 exec, 0, v19 in the title's code)
        ],
    },
    Code {
        len: 44032,
        fnv: 0x3167_8bb5_96b1_579e,
        from: 0x5728,
        to: 0x572c,
        every_host: true,
        words: &[
            0xBF80_0000, // 5728 s_nop 0 (v_cmpx_eq_u32 exec, 0, v19 in the title's code)
        ],
    },
    // VS_WaterResolveTiled_Variant 24abbd85477b8da6, the vertex program of the four water surface
    // draws (PS_ResolveDeferred_0..3): six vertices for each 128x128 block of the screen, the
    // block the vertex number / 6, two triangles that cover it. The corner comes from bits 1
    // and 0 of the vertex number, after `v_cndmask_b32 v0, v0, v7, vcc` at 0x1d8 adds 2 to it
    // (v7 = v0 + 2 at 0x1a4) for the vertices whose place in the block, v3 = v0 - 6 * block at
    // 0x1c8, is above 2 (`v_cmp_lt_u32 vcc, 2, v3` at 0x1cc): places 0..5 take the corners of
    // vertex numbers 0, 1, 2, 5, 6, 7 of the block's start, and the two triangles cover the
    // block. The translation rebuilds vcc at 0x1cc from the mask tests whose results vcc held
    // before (a chain of i1 selects over the block masks' bits and the user data flags, which
    // reduces to the compare wherever a lane reaches it), and the host runs it as if the compare
    // were false: in PIX's vertex outputs of a capture (frame at 2304x1296, the first of the four
    // draws, 1188 vertices) places 3..5 take the corners of numbers 3, 4, 5, the second triangle
    // of each block crosses the first, and half-blocks along a diagonal are never covered: the
    // water's stencil and colour have diamond and rectangle holes there.
    //
    // The replacement computes the same number without vcc: v3 = ((place + 1) >> 1) & 2 (2 for
    // places 3, 4, 5, 0 for 0, 1, 2) added to v0, with 6 * block as one `v_mul_u32_u24` (the
    // block is below 2^24) in place of the shift and `v_lshl_add_u32`, so that the stretch keeps
    // its length. The other instructions are the title's, in its order but the block product
    // before the second `v_rcp_f32` that reuses v4. vcc and v7 are read nowhere after 0x1d8, and
    // v3 and v4 are written again before any other read (0x1dc and 0x1d0).
    Code {
        len: 704,
        fnv: 0x38bf_6bf8_a176_2414,
        from: 0x1a4,
        to: 0x1dc,
        every_host: true,
        words: &[
            0x7E0A_540F, // 1a4 v_rcp_f32 v5, s15 (the title's at 0x1a8)
            0x7E02_0D01, // 1a8 v_cvt_f32_u32 v1, v1 (0x1ac)
            0x7E04_0D02, // 1ac v_cvt_f32_u32 v2, v2 (0x1b0)
            0x2C06_0682, // 1b0 v_lshrrev_b32 v3, 2, v3 (0x1b4): the block
            0x1608_0686, // 1b4 v_mul_u32_u24 v4, 6, v3 (0x1b8 and 0x1bc: 6 * block)
            0x4C06_0900, // 1b8 v_sub_nc_u32 v3, v0, v4 (0x1c8: the place in the block)
            0x7E08_540E, // 1bc v_rcp_f32 v4, s14 (0x1c4)
            0x4A06_0681, // 1c0 v_add_nc_u32 v3, 1, v3
            0x2C06_0681, // 1c4 v_lshrrev_b32 v3, 1, v3
            0x3606_0682, // 1c8 v_and_b32 v3, 2, v3
            0x4A00_0700, // 1cc v_add_nc_u32 v0, v0, v3 (0x1d8, without vcc and v7)
            0x0E08_08FF, // 1d0 v_mul_legacy_f32 v4, lit(0x43800000), v4 (0x1d0)
            0x4380_0000, // 1d4
            // 1d8 s_nop 0
        ],
    },
    // CS_GenerateRayCoords (022eb4531da1421b) emits a 2x2 block of fog
    // reconstruction tiles per group. The final group can extend one tile
    // past the visible grid on either axis. Padding must never take a slot
    // from either compacted list. Use the same dimensions as the list stride.
    // A 16384x16384 D3D12 fog image has at most 2048x2048 8x8 tiles,
    // so even two lists of width*height entries fit signed 32-bit indices.
    // Keep the last instruction at its original offset: the code is followed
    // by a PC-relative lookup table read during the preceding texture work.
    Code { len: 2240, fnv: 0x344d95a200f626b7, every_host: true, from: 0x708, to: 0x718,
        words: &[
            0xBF88_002A,              // s_cbranch_execz 0x7b4 (same exit, after the last barrier)
            0xF424_0318, 0xFA00_0B90, // s_buffer_load_dwordx2 s[12:13], s[48:51], 0xb90
            0xBF8C_C07F,              // s_waitcnt lgkmcnt(0)
        ],
    },
    Code { len: 2240, fnv: 0x344d95a200f626b7, every_host: true, from: 0x750, to: 0x75c,
        words: include!("fog_tile_bounds.rs"),
    },
    Code { len: 2240, fnv: 0x344d95a200f626b7, every_host: true, from: 0x76c, to: 0x780,
        words: &[
            0xD501_0002, 0x0011_0081, // v_cndmask_b32 v2, 1, 0, s4 (fold the list-select XOR)
            0xD76F_0000, 0x0415_2100, // v_lshl_or_b32 v0, v0, 16, v5 (pack x:y)
            0x7E02_0280,              // v_mov_b32 v1, 0 (unused output channel)
        ],
    },
    Code { len: 2240, fnv: 0x344d95a200f626b7, every_host: true, from: 0x798, to: 0x79c,
        words: &[0x9304_0D0C] }, // s_mul_i32 s4, s12, s13 (the list stride)
    // Raw reflections while DLSS Ray Reconstruction takes the frames (`LARP_RR`, off unless asked
    // for): the rules of ten programs, from 808squigg/Fidelity 1.4.2 (4d6b8d4, GPL-3.0-or-later;
    // the word and the cull's, the mask's and the sample cycle's ideas from Foxhound's beer
    // 0.13.0). The two spatial filters and the opaque resolve ("the three above" in the notes
    // below) have theirs in `gi_ultra_reflect.rs`, behind the rules they build on. The layer
    // gives each a word in its user data (`larp_gpu`'s `rr::raw` and `rr::rays`): 0 unless Ray
    // Reconstruction took the last frame, and by 0 each computes what the title's code does.
    // `tests/reflection_raw.rs` and `tests/reflection_raw_rays.rs` hold the words.
    //
    // Raw reflections at GI Ultra. Resolved directly (`larp_hle`'s `q3_guard`), the
    // reflections traced at the screen's resolution go through neither the two filters above nor
    // the resolve below (71883e40620a567a): the title runs
    // CS_TemporalResolveOpaque_FrameStatistics (4031c6c05fa7ec48) in its place, then
    // BilateralBlur (dce085c07b9414b6), the log of a run of December 19 at tier 3 shows, the
    // resolve first. Each has a rule here that reads the same word as the three above, kept in
    // `s97` (which neither program names) as it is entered.
    //
    // 4031c6c05fa7ec48, the resolve. A group is 8 x 8 pixels, and a pixel reads a signed number,
    // `v10`, at its own position (0x328: table 1's dword 40, t397). At 0 the pixel has no
    // reflection (0x334). Otherwise `|v10|` is a view depth: the history is looked up where the
    // point at that depth on the pixel's view ray falls in the last frame (0x10e4-0x1110), the
    // reflected point's mirror image. Below 0 it marks a pixel with a ray this frame (0x364,
    // `s[20:21]`). The pixel stores `current + (history - current) * w` for each of its colour's
    // three numbers (0x1ea0-0x1eb4), where `w`, `v13` (0x1e98), is `1 - 1 / n` for `n` frames
    // kept (0x1e7c-0x1e94, `v11`) at a pixel with a ray this frame, and 1.0 or 0.9 at one without
    // (0x1e48-0x1e70: the history alone, or nearly).
    //
    // The rule: `1 - 1 / n` is shifted right by `s97` where it is made (0x1e94). It is a positive
    // float, so by 31 it is 0.0 and a pixel with a ray this frame stores that ray's colour. The
    // 0.9 becomes `s98` (which neither program names) in place of the literal, so the seven
    // instructions after it move up a word and the shift takes the last. A pixel without a ray
    // this frame keeps the history, as the title has it: it has nothing else. The word is at
    // dword 7, `s7` as the program is entered: this program reads dword 6 (`s6` at 0x1080, the
    // title's argument), and writes `s7` at 0x38 before anything reads it. The two moves stand in
    // the first of the two `v_nop` of three words the program starts with.
    //
    // dce085c07b9414b6, the blur. A pixel whose packed word (table 1's dword 24, `.y`) is not 0
    // (0x100) reads a colour (0x11c: t389, the register the resolve reads its colour from) and
    // stores it, or a weighted mean of it and its neighbours' (0x24c-0x724), to u31 or u36, the
    // registers the resolve stores to (0x848, 0x864). It takes the mean where bit 2 of the word
    // is clear (0x110-0x124), a 7-bit value read at table 1's dword 8 is above the title's
    // threshold (0x144-0x164) and the fourth number read at dword 32 is above about 0.03
    // (0x17c-0x194); otherwise it branches to the store (0x788) with the colour as it read it.
    //
    // The rule: the bit is `or`ed with `s97` where it is tested (0x110), so by 31 no pixel takes
    // the mean and each stores the colour it read; by 0 the test is the title's. The
    // `s_waitcnt` at 0x118, a no-op in translation, makes room: the `s_mov_b64` before it moves
    // down a word. The word is at dword 6, as for the three above: the program writes `s6` at
    // 0x1c before anything reads it. `s97` is made in the first of the program's two `v_nop` of
    // three words.
    //
    // 4031c6c05fa7ec48.
    Code {
        len: 8768,
        fnv: 0xe827_beb1_db4e_c962,
        from: 0x0,
        to: 0xc,
        every_host: true,
        words: &[
            0xBEE1_0307, // 0 s_mov_b32 s97, s7: the word (v_nop, three words)
            0xBEE2_03FF, // 4 s_mov_b32 s98, 0.9
            0x3F66_6666,
        ],
    },
    Code {
        len: 8768,
        fnv: 0xe827_beb1_db4e_c962,
        from: 0x1e70,
        to: 0x1e98,
        every_host: true,
        words: &[
            0xD501_0004, // 1e70 v_cndmask_b32 v4, 1.0, s98, s[4:5] (lit(0x3f666666))
            0x0010_C4F2,
            0x0E12_1909, // 1e78 v_mul_legacy_f32 v9, v9, v12 (0x1e7c)
            0x0818_0F10, // 1e7c v_sub_f32 v12, v16, v7 (0x1e80)
            0x2012_12F2, // 1e80 v_max_f32 v9, 1.0, v9 (0x1e84)
            0x7E12_1109, // 1e84 v_cvt_i32_f32 v9, v9 (0x1e88)
            0x7E16_0B09, // 1e88 v_cvt_f32_i32 v11, v9 (0x1e8c)
            0x7E16_570B, // 1e8c v_rcp_iflag_f32 v11, v11 (0x1e90)
            0x0816_16F2, // 1e90 v_sub_f32 v11, 1.0, v11 (0x1e94)
            0x2C16_1661, // 1e94 v_lshrrev_b32 v11, s97, v11: no earlier frame mixed in
        ],
    },
    // dce085c07b9414b6.
    Code {
        len: 2304,
        fnv: 0x6721_298c_9635_0f88,
        from: 0x0,
        to: 0xc,
        every_host: true,
        words: &[
            0xBEE1_0306, // 0 s_mov_b32 s97, s6: the word (v_nop, three words)
            0xBF80_0000, // 4 s_nop 0
            0xBF80_0000, // 8 s_nop 0
        ],
    },
    Code {
        len: 2304,
        fnv: 0x6721_298c_9635_0f88,
        from: 0x110,
        to: 0x11c,
        every_host: true,
        words: &[
            0xD771_0002, // 110 v_and_or_b32 v2, v2, 4, s97 (v_and_b32 v2, 4, v2): no mean taken
            0x0185_0902,
            0xBEB4_047E, // 118 s_mov_b64 s[52:53], exec (0x114; s_waitcnt lgkmcnt(0))
        ],
    },
    // Raw reflections at GI Ultra, from the rays on: six programs before and beside the resolve,
    // where Foxhound's beer 0.13.0 changes them for its raw reflections (`beer-shader`'s
    // `emit::raw_program`), here as rules of the title's code. Each is given the word the other
    // five raw programs are given (`larp_gpu`'s `rr::raw`) only where each pixel's reflection is
    // its own (GI Ultra, resolved directly): 31 while Ray Reconstruction takes the frames, else 0,
    // and 0 at every other tier, where each computes what the title has it compute. None reads
    // user-data dword 7, so the word is there: `s7` as a program is entered, kept in `s97` (which
    // none of them names) in the first of the two `v_nop` of three words each starts with, before
    // anything writes `s7`. The log of a run of December 19 names four of them at tier 3 (the cull
    // and the SSR pre-pass at tier 2 too, where they are given 0); it does not watch the material
    // mask or the opaque pre-pass.
    //
    // 03e3e26783a5799b, CS_RayBudgeting_Cull_RayBinning (once a layer, opaque, glass and water:
    // the layer in `s6`, beer's notes). A pixel with a reflection to trace (`v21`, set at
    // 0xa08) stays in EXEC at 0xa3c, and is given a ray this frame where `v20` is not 0
    // (0xa4c): the title's pick, by the pixel's class in `v12`, of all four pixels of each 2x2
    // block, three, two or one, turning with the frame (0x990-0xa00). The others are filled
    // from their neighbours' rays. Nothing else reads `v20`.
    //
    // The rule: `v20` is `or`ed with `s97` in the `s_waitcnt` before the two tests (0xa38, a
    // no-op in translation). By 31 every such pixel is given a ray, as beer's host mask 0x444
    // has it for the three layers; by 0 the pick is the title's.
    //
    // 03e3e26783a5799b.
    Code {
        len: 3456,
        fnv: 0xeb2a_d04b_8505_73f6,
        from: 0x0,
        to: 0xc,
        every_host: true,
        words: &[
            0xBEE1_0307, // 0 s_mov_b32 s97, s7: the word (v_nop, three words)
        ],
    },
    Code {
        len: 3456,
        fnv: 0xeb2a_d04b_8505_73f6,
        from: 0xa38,
        to: 0xa3c,
        every_host: true,
        words: &[
            0x3828_2861, // a38 v_or_b32 v20, s97, v20: a ray for every pixel (s_waitcnt lgkmcnt(0))
        ],
    },
    // f0c91b4d2578f5bf, the material mask (beer's name). In each of its eight material branches
    // it marks a pixel to be given no ray (beer: stencil bit 2, and the opaque pre-pass traces
    // none there) where a term of its roughness and view angle is above an interleaved gradient
    // noise, `v_cmp_gt_f32 vcc, term, noise` at 0x334c, 0x3408, 0x34b8, 0x3730, 0x37dc, 0x3a68,
    // 0x3b14 and 0x3bc4. The noise is `fract(52.98 * fract(0.0671 x + 0.00584 y))` of the
    // pixel's position moved by 5.588 a frame (0x3448-0x34b0, for the third), so the marked
    // pixels change every frame: a dither the title's denoising averages over. Raw, each is a
    // pixel with no ray of its own, which the resolve fills with the earlier frames' colour:
    // grain on rough floors seen at a low angle (beer's notes).
    //
    // The rule: each test's `52.98 *` (`v_mul_legacy_f32 v, lit(52.98), v`, two words, on a
    // `fract`, which is finite) becomes `v_fma_f32 v, s99, v, s98`. By the word 0, `s99` is
    // 52.98 and `s98` 0: the same noise. By 31, `s99` is 0 and `s98` -2^-24: the noise is
    // `fract(-2^-24)`, 1 - 2^-24, the greatest float below 1, and a pixel is marked only where
    // its term is 1 or more, which is beer's test. `s98` and `s99`, which the program does not
    // name, are made from `s7` in its two `v_nop`. (The noise at 0x2948, `v34`, is no such test
    // and stays.)
    //
    // f0c91b4d2578f5bf.
    Code {
        len: 16512,
        fnv: 0xdba2_8495_e5b3_36c0,
        from: 0x0,
        to: 0x18,
        every_host: true,
        words: &[
            0xBEE1_0307, // 0 s_mov_b32 s97, s7: the word (v_nop, three words)
            0xBF07_8007, // 4 s_cmp_lg_u32 s7, 0
            0x8563_FF80, // 8 s_cselect_b32 s99, 0, 52.98
            0x4253_EE82,
            0x8562_80FF, // 10 s_cselect_b32 s98, -2^-24, 0 (from 0xc: v_nop, three words)
            0xB380_0000,
        ],
    },
    Code {
        len: 16512,
        fnv: 0xdba2_8495_e5b3_36c0,
        from: 0x3330,
        to: 0x3338,
        every_host: true,
        words: &[
            0xD54B_0006, // 3330 v_fma_f32 v6, s99, v6, s98: the noise (v_mul_legacy_f32 v6, lit(52.98), v6)
            0x018A_0C63,
        ],
    },
    Code {
        len: 16512,
        fnv: 0xdba2_8495_e5b3_36c0,
        from: 0x33ec,
        to: 0x33f4,
        every_host: true,
        words: &[
            0xD54B_0006, // 33ec v_fma_f32 v6, s99, v6, s98 (v_mul_legacy_f32 v6, lit(52.98), v6)
            0x018A_0C63,
        ],
    },
    Code {
        len: 16512,
        fnv: 0xdba2_8495_e5b3_36c0,
        from: 0x34a0,
        to: 0x34a8,
        every_host: true,
        words: &[
            0xD54B_0005, // 34a0 v_fma_f32 v5, s99, v5, s98 (v_mul_legacy_f32 v5, lit(52.98), v5)
            0x018A_0A63,
        ],
    },
    Code {
        len: 16512,
        fnv: 0xdba2_8495_e5b3_36c0,
        from: 0x3714,
        to: 0x371c,
        every_host: true,
        words: &[
            0xD54B_0006, // 3714 v_fma_f32 v6, s99, v6, s98 (v_mul_legacy_f32 v6, lit(52.98), v6)
            0x018A_0C63,
        ],
    },
    Code {
        len: 16512,
        fnv: 0xdba2_8495_e5b3_36c0,
        from: 0x37c4,
        to: 0x37cc,
        every_host: true,
        words: &[
            0xD54B_0005, // 37c4 v_fma_f32 v5, s99, v5, s98 (v_mul_legacy_f32 v5, lit(52.98), v5)
            0x018A_0A63,
        ],
    },
    Code {
        len: 16512,
        fnv: 0xdba2_8495_e5b3_36c0,
        from: 0x3a4c,
        to: 0x3a54,
        every_host: true,
        words: &[
            0xD54B_0006, // 3a4c v_fma_f32 v6, s99, v6, s98 (v_mul_legacy_f32 v6, lit(52.98), v6)
            0x018A_0C63,
        ],
    },
    Code {
        len: 16512,
        fnv: 0xdba2_8495_e5b3_36c0,
        from: 0x3afc,
        to: 0x3b04,
        every_host: true,
        words: &[
            0xD54B_0005, // 3afc v_fma_f32 v5, s99, v5, s98 (v_mul_legacy_f32 v5, lit(52.98), v5)
            0x018A_0A63,
        ],
    },
    Code {
        len: 16512,
        fnv: 0xdba2_8495_e5b3_36c0,
        from: 0x3ba8,
        to: 0x3bb0,
        every_host: true,
        words: &[
            0xD54B_0005, // 3ba8 v_fma_f32 v5, s99, v5, s98 (v_mul_legacy_f32 v5, lit(52.98), v5)
            0x018A_0A63,
        ],
    },
    // 7168dd781ca7efb9, CS_RayPrePass_Opaque_SSR, and fd8393c7f4e0e3da, the opaque ray
    // pre-pass (beer's name): the sample cycle. Offsets 7168dd781ca7efb9's, fd8393c7f4e0e3da's
    // in brackets. A pixel reads its ray's numbers from a table of 128 x 128 at the texel
    // `(x & 127) | (y & 127) << 7` of its position (0x195c-0x1980 [0x1914-0x1930]), and the
    // frame picks only which of them, `frame mod n` (from 0x1a3c [0x19dc]), so a
    // pixel's rays come round again every `n` frames in a pattern fixed to the screen, which
    // Ray Reconstruction cannot tell from the scene.
    //
    // The rule: the texel is moved by `(37k, 89k)` on its two axes, each mod 128, with
    // `k = (frame >> 3) & s97` (the frame is `s64` [`s56`], the constants' 0x180, loaded at
    // 0x370 [0x360]). By 31 it moves every 8 frames, to 32 places before it comes back (37 and
    // 89 are odd; beer takes 8 of them); by 0 it is the title's. `s100` and `s101`, which the
    // program does not name, hold `89k` and `37k`, made in four words of its head that are
    // no-ops in translation (`v_nop`, `s_waitcnt`) after the frame is loaded and on every path:
    // the first is where the branch at 0x43c [0x420] goes, and the code before it comes on to
    // it; nothing between them branches, and SCC is next written at 0x4b4 [0x490] with nothing
    // reading it before. At the texel, `x + 37k` takes the `and`'s place and `(y + 89k) << 7`
    // the shift's, and `v_bfi_b32` with the mask 0x3f80 the `v_and_or_b32`'s: bits 7 to 13 of
    // the shifted `y`, and the rest of `x + 37k`, whose bits from 14 up are 0 below a width of
    // 16384 - 37 * 31. `x + 37k` is in `v25` [`v17`], which nothing reads before the next
    // instruction writes it.
    //
    // 7168dd781ca7efb9.
    Code {
        len: 12544,
        fnv: 0xaae9_fff3_0468_3566,
        from: 0x0,
        to: 0xc,
        every_host: true,
        words: &[
            0xBEE1_0307, // 0 s_mov_b32 s97, s7: the word (v_nop, three words)
        ],
    },
    Code {
        len: 12544,
        fnv: 0xaae9_fff3_0468_3566,
        from: 0x458,
        to: 0x45c,
        every_host: true,
        words: &[
            0x9064_8340, // 458 s_lshr_b32 s100, s64, 3 (v_nop)
        ],
    },
    Code {
        len: 12544,
        fnv: 0xaae9_fff3_0468_3566,
        from: 0x47c,
        to: 0x480,
        every_host: true,
        words: &[
            0x8764_6164, // 47c s_and_b32 s100, s100, s97: k (s_waitcnt lgkmcnt(0))
        ],
    },
    Code {
        len: 12544,
        fnv: 0xaae9_fff3_0468_3566,
        from: 0x498,
        to: 0x49c,
        every_host: true,
        words: &[
            0x9365_A564, // 498 s_mul_i32 s101, s100, 37 (v_nop)
        ],
    },
    Code {
        len: 12544,
        fnv: 0xaae9_fff3_0468_3566,
        from: 0x4b0,
        to: 0x4b4,
        every_host: true,
        words: &[
            0xB864_0059, // 4b0 s_mulk_i32 s100, 89 (s_waitcnt lgkmcnt(0))
        ],
    },
    Code {
        len: 12544,
        fnv: 0xaae9_fff3_0468_3566,
        from: 0x195c,
        to: 0x1968,
        every_host: true,
        words: &[
            0x4A32_3265, // 195c v_add_nc_u32 v25, s101, v25 (v_and_b32 v25, lit(0x7f), v25)
            0xD747_001A, // 1960 v_add_lshl_u32 v26, v26, s100, 7 (0x1964 v_lshlrev_b32 v26, 7, v26)
            0x021C_C91A,
        ],
    },
    Code {
        len: 12544,
        fnv: 0xaae9_fff3_0468_3566,
        from: 0x1980,
        to: 0x198c,
        every_host: true,
        words: &[
            0xD54A_001A, // 1980 v_bfi_b32 v26, lit(0x3f80), v26, v25 (v_and_or_b32 v26, v26, lit(0x3f80), v25)
            0x0466_34FF,
            0x0000_3F80,
        ],
    },
    // fd8393c7f4e0e3da: the same.
    Code {
        len: 9472,
        fnv: 0xa722_cd79_7e15_a6b9,
        from: 0x0,
        to: 0xc,
        every_host: true,
        words: &[
            0xBEE1_0307, // 0 s_mov_b32 s97, s7: the word (v_nop, three words)
        ],
    },
    Code {
        len: 9472,
        fnv: 0xa722_cd79_7e15_a6b9,
        from: 0x438,
        to: 0x43c,
        every_host: true,
        words: &[
            0x9064_8338, // 438 s_lshr_b32 s100, s56, 3 (v_nop)
        ],
    },
    Code {
        len: 9472,
        fnv: 0xa722_cd79_7e15_a6b9,
        from: 0x448,
        to: 0x44c,
        every_host: true,
        words: &[
            0x8764_6164, // 448 s_and_b32 s100, s100, s97: k (s_waitcnt lgkmcnt(0))
        ],
    },
    Code {
        len: 9472,
        fnv: 0xa722_cd79_7e15_a6b9,
        from: 0x454,
        to: 0x458,
        every_host: true,
        words: &[
            0x9365_A564, // 454 s_mul_i32 s101, s100, 37 (v_nop)
        ],
    },
    Code {
        len: 9472,
        fnv: 0xa722_cd79_7e15_a6b9,
        from: 0x468,
        to: 0x46c,
        every_host: true,
        words: &[
            0xB864_0059, // 468 s_mulk_i32 s100, 89 (s_waitcnt lgkmcnt(0))
        ],
    },
    Code {
        len: 9472,
        fnv: 0xa722_cd79_7e15_a6b9,
        from: 0x1914,
        to: 0x1920,
        every_host: true,
        words: &[
            0x4A22_2265, // 1914 v_add_nc_u32 v17, s101, v17 (v_and_b32 v17, lit(0x7f), v17)
            0xD747_0012, // 1918 v_add_lshl_u32 v18, v18, s100, 7 (0x191c v_lshlrev_b32 v18, 7, v18)
            0x021C_C912,
        ],
    },
    Code {
        len: 9472,
        fnv: 0xa722_cd79_7e15_a6b9,
        from: 0x1930,
        to: 0x193c,
        every_host: true,
        words: &[
            0xD54A_0012, // 1930 v_bfi_b32 v18, lit(0x3f80), v18, v17 (v_and_or_b32 v18, v18, lit(0x3f80), v17)
            0x0446_24FF,
            0x0000_3F80,
        ],
    },
    // 049459e0c78e0d50 and 11276d0c8bbe180a, the water's ray pre-passes (larp-gpu
    // `rr/layers.rs`): the same sample cycle. Offsets 049459e0c78e0d50's, 11276d0c8bbe180a's in
    // brackets. A pixel reads its ray's numbers at the texel `(x & 127) | (y & 127) << 7` of
    // its position (0x5f4-0x688 [0x728-0x740]) of a table whose slice the frame picks,
    // `frame mod n`, so its rays come round again every `n` frames in a pattern fixed to the
    // screen. Foxhound's beer 0.13.0 hashes fresh numbers there for each pixel and frame; the
    // rule moves the texel as the opaque pre-pass's does, by `(37k, 89k)`, each mod 128, with
    // `k` the word at user-data dword 7 (larp-gpu `rr/rays.rs`): the frames presented, `>> 3`
    // and `& 31`, while Ray Reconstruction takes the frames, else 0, by which the texel is the
    // title's. Neither program has no-ops between its load of the frame and the texel, so the
    // layer gives `k` itself, and the head's first `v_nop` (three words) makes `37k` in `s101`
    // and `89k` in `s100` from `s7` as the program is entered: each program writes `s7` before
    // it reads it, and names neither register. At the texel, `x + 37k` takes the `and`'s place,
    // `(y + 89k) << 7` the shift's and `v_bfi_b32` with the mask 0x3f80 the `v_and_or_b32`'s,
    // as above. `x + 37k` is in `v26` [`v19`] and `(y + 89k) << 7` in `v27` [`v20`], which
    // nothing reads before they are next written.
    //
    // 049459e0c78e0d50.
    Code {
        len: 3968,
        fnv: 0xd28b_9c54_f7b3_33fa,
        from: 0x0,
        to: 0xc,
        every_host: true,
        words: &[
            0x9365_A507, // 0 s_mul_i32 s101, s7, 37: 37k, k the word (v_nop, three words)
            0x9364_FF07, // 4 s_mul_i32 s100, s7, lit(89): 89k
            0x0000_0059,
        ],
    },
    Code {
        len: 3968,
        fnv: 0xd28b_9c54_f7b3_33fa,
        from: 0x5f4,
        to: 0x600,
        every_host: true,
        words: &[
            0x4A34_3465, // 5f4 v_add_nc_u32 v26, s101, v26 (v_and_b32 v26, lit(0x7f), v26)
            0xD747_001B, // 5f8 v_add_lshl_u32 v27, v27, s100, 7 (0x5fc v_lshlrev_b32 v27, 7, v27)
            0x021C_C91B,
        ],
    },
    Code {
        len: 3968,
        fnv: 0xd28b_9c54_f7b3_33fa,
        from: 0x67c,
        to: 0x688,
        every_host: true,
        words: &[
            0xD54A_001F, // 67c v_bfi_b32 v31, lit(0x3f80), v27, v26 (v_and_or_b32 v31, v27, lit(0x3f80), v26)
            0x046A_36FF,
            0x0000_3F80,
        ],
    },
    // 11276d0c8bbe180a: the same.
    Code {
        len: 6592,
        fnv: 0xdc7f_bbab_bafa_d7e6,
        from: 0x0,
        to: 0xc,
        every_host: true,
        words: &[
            0x9365_A507, // 0 s_mul_i32 s101, s7, 37: 37k, k the word (v_nop, three words)
            0x9364_FF07, // 4 s_mul_i32 s100, s7, lit(89): 89k
            0x0000_0059,
        ],
    },
    Code {
        len: 6592,
        fnv: 0xdc7f_bbab_bafa_d7e6,
        from: 0x728,
        to: 0x734,
        every_host: true,
        words: &[
            0x4A26_2665, // 728 v_add_nc_u32 v19, s101, v19 (v_and_b32 v19, lit(0x7f), v19)
            0xD747_0014, // 72c v_add_lshl_u32 v20, v20, s100, 7 (0x730 v_lshlrev_b32 v20, 7, v20)
            0x021C_C914,
        ],
    },
    Code {
        len: 6592,
        fnv: 0xdc7f_bbab_bafa_d7e6,
        from: 0x734,
        to: 0x740,
        every_host: true,
        words: &[
            0xD54A_0027, // 734 v_bfi_b32 v39, lit(0x3f80), v20, v19 (v_and_or_b32 v39, v20, lit(0x3f80), v19)
            0x044E_28FF,
            0x0000_3F80,
        ],
    },
    // 441c0b3940ddfa2d, CS_TemporalResolveWater, and 1069ceb574bc92ca, CS_TemporalResolveAlpha:
    // the water's and the glass's resolve at GI Ultra, one program. Offsets 441c0b3940ddfa2d's,
    // 1069ceb574bc92ca's in brackets.
    //
    // A group of 8 x 8 pixels first gathers the 10 x 10 texels around it (0x1c8-0x4e4
    // [0x1d0-0x4ec]). A texel takes the ray of its 2x2 block where the block's word (bits 24
    // and 25) names it as the pixel that traced (0x2d4-0x2f8 [0x2dc-0x300]); otherwise, and
    // where the word is -1 or has bit 29 (no ray), a ray at a random texel near it. Each is
    // kept with its sign, + for the texel's own ray. A pixel has a ray of its own where the
    // centre's sign is + (`vcc`, made at 0x730 [0x870]; nothing writes it again before the
    // stores). The pixel then stores (0x1138 [0x1608]), where it has history (`v21` [`v20`] not
    // 0), `current + (history - current) * s58` (0x10fc [0x15cc]) with its own ray as
    // `current`, or the history alone (clipped to the window where the title asks) where it has
    // none; and where it has no history the window's mean. It has none where its point falls
    // outside the last frame (0xd60 [0xea0]), where the title's flag at the constants' 0x274 is
    // 0 (0xd78 [0xeb8]), and where the history's taps have no weight (0x1060 [0x119c]).
    //
    // The rules. By 0 each computes what the title's code does.
    // - Whose ray a texel takes: the test drops its "another pixel of the block traced" term
    //   (`s_andn2_b64 s[2:3], s[2:3], s[98:99]`; `s[98:99]` is all ones by 31 and 0 by 0, made
    //   as the program is entered). With the cull's rule above every pixel traced, and each
    //   texel takes its own ray; one with no ray still takes a neighbour's. The four
    //   instructions after it move down a word, over an `s_nop`, and the branch is a word
    //   shorter.
    // - `s58` is cleared after its load (`s_andn2_b32 s58, s58, s98`, in the `s_waitcnt` at
    //   0xf0 [0x100]; nothing else writes `s58`, and SCC is written again before anything
    //   reads it): a pixel with its own ray stores that ray, one without the history as before.
    // - A pixel with its own ray counts as having history: `v42` [`v52`], which the program
    //   does not name, holds the word from its entry on, and is kept only where the pixel has
    //   its own ray (0xca8 [0xdf0], in place of `v_mov_b32 v21, 0` [of an `s_waitcnt`]).
    //   Where the title sets `v21` [`v20`] to 0 (0xcb4, in an `s_waitcnt`, [0xe88]; 0x111c
    //   [0x15ec]) or to whether the history's taps have weight (0x1068 [0x11a4]: 1 where they
    //   have, else 0), it is set to `v42` [`v52`] in place of the 0. Such a pixel stores its
    //   own ray where the title stores the window's mean: where the view uncovers a surface,
    //   at the first frame.
    //
    // 441c0b3940ddfa2d.
    Code {
        len: 4800,
        fnv: 0x804f_9c3b_337e_69ad,
        from: 0x0,
        to: 0x18,
        every_host: true,
        words: &[
            0xBEE1_0307, // 0 s_mov_b32 s97, s7: the word (v_nop, three words)
            0xBF07_8007, // 4 s_cmp_lg_u32 s7, 0
            0x85E2_80C1, // 8 s_cselect_b64 s[98:99], -1, 0
            0x7E54_0261, // c v_mov_b32 v42, s97 (v_nop, three words)
        ],
    },
    Code {
        len: 4800,
        fnv: 0x804f_9c3b_337e_69ad,
        from: 0xf0,
        to: 0xf4,
        every_host: true,
        words: &[
            0x8A3A_623A, // f0 s_andn2_b32 s58, s58, s98: no earlier frame mixed in (s_waitcnt lgkmcnt(0))
        ],
    },
    Code {
        len: 4800,
        fnv: 0x804f_9c3b_337e_69ad,
        from: 0x2ec,
        to: 0x300,
        every_host: true,
        words: &[
            0x8A82_6202, // 2ec s_andn2_b64 s[2:3], s[2:3], s[98:99]: each texel its own ray
            0x8882_0206, // 2f0 s_or_b64 s[2:3], s[6:7], s[2:3] (the title's 0x2ec)
            0x8880_0200, // 2f4 s_or_b64 s[0:1], s[0:1], s[2:3] (0x2f0)
            0xBE82_2400, // 2f8 s_and_saveexec_b64 s[2:3], s[0:1] (0x2f4)
            0xBF88_0040, // 2fc s_cbranch_execz 0x400 (0x2f8; s_nop)
        ],
    },
    Code {
        len: 4800,
        fnv: 0x804f_9c3b_337e_69ad,
        from: 0xca8,
        to: 0xcac,
        every_host: true,
        words: &[
            0x0254_5480, // ca8 v_cndmask_b32 v42, 0, v42, vcc: a ray of its own (v_mov_b32 v21, 0)
        ],
    },
    Code {
        len: 4800,
        fnv: 0x804f_9c3b_337e_69ad,
        from: 0xcb4,
        to: 0xcb8,
        every_host: true,
        words: &[
            0x7E2A_032A, // cb4 v_mov_b32 v21, v42 (s_waitcnt lgkmcnt(0))
        ],
    },
    Code {
        len: 4800,
        fnv: 0x804f_9c3b_337e_69ad,
        from: 0x1068,
        to: 0x1070,
        every_host: true,
        words: &[
            0xD501_0015, // 1068 v_cndmask_b32 v21, v42, 1, s[0:1] (v_cndmask_b32 v21, 0, 1, s[0:1])
            0x0001_032A,
        ],
    },
    Code {
        len: 4800,
        fnv: 0x804f_9c3b_337e_69ad,
        from: 0x111c,
        to: 0x1120,
        every_host: true,
        words: &[
            0x7E2A_032A, // 111c v_mov_b32 v21, v42 (v_mov_b32 v21, 0)
        ],
    },
    // 1069ceb574bc92ca: the same.
    Code {
        len: 6016,
        fnv: 0x5457_de77_af45_e6a7,
        from: 0x0,
        to: 0x18,
        every_host: true,
        words: &[
            0xBEE1_0307, // 0 s_mov_b32 s97, s7: the word (v_nop, three words)
            0xBF07_8007, // 4 s_cmp_lg_u32 s7, 0
            0x85E2_80C1, // 8 s_cselect_b64 s[98:99], -1, 0
            0x7E68_0261, // c v_mov_b32 v52, s97 (v_nop, three words)
        ],
    },
    Code {
        len: 6016,
        fnv: 0x5457_de77_af45_e6a7,
        from: 0x100,
        to: 0x104,
        every_host: true,
        words: &[
            0x8A3A_623A, // 100 s_andn2_b32 s58, s58, s98: no earlier frame mixed in (s_waitcnt lgkmcnt(0))
        ],
    },
    Code {
        len: 6016,
        fnv: 0x5457_de77_af45_e6a7,
        from: 0x2f4,
        to: 0x308,
        every_host: true,
        words: &[
            0x8A82_6202, // 2f4 s_andn2_b64 s[2:3], s[2:3], s[98:99]: each texel its own ray
            0x8882_0206, // 2f8 s_or_b64 s[2:3], s[6:7], s[2:3] (the title's 0x2f4)
            0x8880_0200, // 2fc s_or_b64 s[0:1], s[0:1], s[2:3] (0x2f8)
            0xBE82_2400, // 300 s_and_saveexec_b64 s[2:3], s[0:1] (0x2fc)
            0xBF88_0040, // 304 s_cbranch_execz 0x408 (0x300; s_nop)
        ],
    },
    Code {
        len: 6016,
        fnv: 0x5457_de77_af45_e6a7,
        from: 0xdf0,
        to: 0xdf4,
        every_host: true,
        words: &[
            0x0268_6880, // df0 v_cndmask_b32 v52, 0, v52, vcc: a ray of its own (s_waitcnt lgkmcnt(0))
        ],
    },
    Code {
        len: 6016,
        fnv: 0x5457_de77_af45_e6a7,
        from: 0xe88,
        to: 0xe8c,
        every_host: true,
        words: &[
            0x7E28_0334, // e88 v_mov_b32 v20, v52 (v_mov_b32 v20, 0)
        ],
    },
    Code {
        len: 6016,
        fnv: 0x5457_de77_af45_e6a7,
        from: 0x11a4,
        to: 0x11ac,
        every_host: true,
        words: &[
            0xD501_0014, // 11a4 v_cndmask_b32 v20, v52, 1, s[0:1] (v_cndmask_b32 v20, 0, 1, s[0:1])
            0x0001_0334,
        ],
    },
    Code {
        len: 6016,
        fnv: 0x5457_de77_af45_e6a7,
        from: 0x15ec,
        to: 0x15f0,
        every_host: true,
        words: &[
            0x7E28_0334, // 15ec v_mov_b32 v20, v52 (v_mov_b32 v20, 0)
        ],
    },
]
}
