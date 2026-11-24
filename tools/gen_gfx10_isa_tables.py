#!/usr/bin/env python3
"""Generates src/shader/gfx10_isa_tables.inl from official Valve/Mesa aco_opcodes.py & sid.h / llvm-mc (gfx10)."""

import os
import re
import struct
import subprocess
import sys


def query_llvm_tables(llvm_mc_path: str):
    mtbuf_probe = [
        " ".join(f"0x{x:02x}" for x in struct.pack("<II", (0x3A << 26) | (u << 19) | (1 << 12), 0x00000402))
        for u in range(128)
    ]
    mp_out = [
        l
        for l in subprocess.run(
            [llvm_mc_path, "-arch=amdgcn", "-mcpu=gfx1030", "--disassemble"],
            input="\n".join(mtbuf_probe) + "\n",
            capture_output=True,
            text=True,
            check=True,
        ).stdout.splitlines()
        if "tbuffer_" in l
    ]
    buf_fmts = [re.search(r"format:\[([^\]]+)\]", l).group(1) if "format:[" in l else str(i) for i, l in enumerate(mp_out)]

    hwreg_probe = [
        " ".join(f"0x{x:02x}" for x in struct.pack("<I", (0xB << 28) | (18 << 23) | (31 << 11) | h))
        for h in range(64)
    ]
    hp_out = [
        l
        for l in subprocess.run(
            [llvm_mc_path, "-arch=amdgcn", "-mcpu=gfx1030", "--disassemble"],
            input="\n".join(hwreg_probe) + "\n",
            capture_output=True,
            text=True,
            check=True,
        ).stdout.splitlines()
        if "s_getreg" in l
    ]
    hwregs = [re.search(r"hwreg\(([^,)]+)", l).group(1) for l in hp_out]
    return buf_fmts, hwregs


def main() -> int:
    if len(sys.argv) < 3:
        print("Usage: gen_gfx10_isa_tables.py <path_to_aco_opcodes.py> <output_inl> [path_to_llvm_mc]")
        return 1

    aco_dir = os.path.dirname(os.path.abspath(sys.argv[1]))
    sys.path.insert(0, aco_dir)
    import aco_opcodes as ao  # type: ignore

    F = ao.Format
    tables = [
        ("kGfx10Sop1Mnemonics",    256,  lambda f: (f & 0x7F) == int(F.SOP1)),
        ("kGfx10Sop2Mnemonics",    128,  lambda f: (f & 0x7F) == int(F.SOP2)),
        ("kGfx10SopcMnemonics",    128,  lambda f: (f & 0x7F) == int(F.SOPC)),
        ("kGfx10SopkMnemonics",    32,   lambda f: (f & 0x7F) == int(F.SOPK)),
        ("kGfx10SoppMnemonics",    128,  lambda f: (f & 0x7F) == int(F.SOPP)),
        ("kGfx10SmemMnemonics",    256,  lambda f: (f & 0x7F) == int(F.SMEM)),
        ("kGfx10Vop1Mnemonics",    256,  lambda f: (f & int(F.VOP1)) != 0),
        ("kGfx10Vop2Mnemonics",    64,   lambda f: (f & int(F.VOP2)) != 0),
        ("kGfx10VopcMnemonics",    256,  lambda f: (f & int(F.VOPC)) != 0),
        ("kGfx10Vop3Mnemonics",    1024, lambda f: (f & 0x7F) == 0 and (f & int(F.VOP3)) != 0 and (f & (int(F.VOP1) | int(F.VOP2) | int(F.VOPC) | int(F.VOP3P))) == 0),
        ("kGfx10Vop3pMnemonics",   128,  lambda f: (f & int(F.VOP3P)) != 0),
        ("kGfx10VintrpMnemonics",  4,    lambda f: (f & 0x7F) == int(F.VINTRP)),
        ("kGfx10LdsdirMnemonics",  16,   lambda f: (f & 0x7F) == int(F.LDSDIR)),
        ("kGfx10DsMnemonics",      256,  lambda f: (f & 0x7F) == int(F.DS)),
        ("kGfx10MubufMnemonics",   128,  lambda f: (f & 0x7F) == int(F.MUBUF)),
        ("kGfx10MtbufMnemonics",   16,   lambda f: (f & 0x7F) == int(F.MTBUF)),
        ("kGfx10MimgMnemonics",    128,  lambda f: (f & 0x7F) == int(F.MIMG)),
        ("kGfx10FlatMnemonics",    128,  lambda f: (f & 0x7F) == int(F.FLAT)),
        ("kGfx10GlobalMnemonics",  128,  lambda f: (f & 0x7F) == int(F.GLOBAL)),
        ("kGfx10ScratchMnemonics", 128,  lambda f: (f & 0x7F) == int(F.SCRATCH)),
    ]

    arrays = {name: [None] * sz for name, sz, _ in tables}

    for mnem, ins in sorted(ao.instructions.items()):
        op10 = ins.op.gfx10
        if op10 is None or op10 < 0:
            continue
        fval = int(ins.format)
        for arr_name, sz, pred in tables:
            if pred(fval) and 0 <= op10 < sz and arrays[arr_name][op10] is None:
                arrays[arr_name][op10] = mnem

    llvm_vop2_renames = {
        37: "v_add_nc_u32",
        38: "v_sub_nc_u32",
        39: "v_subrev_nc_u32",
        40: "v_add_co_ci_u32",
        41: "v_sub_co_ci_u32",
        42: "v_subrev_co_ci_u32",
    }
    for idx, nm in llvm_vop2_renames.items():
        arrays["kGfx10Vop2Mnemonics"][idx] = nm

    for idx in range(0x80, 0x100):
        m = arrays["kGfx10VopcMnemonics"][idx]
        if m and "_lg_" in m and any(m.endswith(suf) for suf in ("_i16", "_u16", "_i32", "_u32", "_i64", "_u64")):
            arrays["kGfx10VopcMnemonics"][idx] = m.replace("_lg_", "_ne_")

    vop3 = arrays["kGfx10Vop3Mnemonics"]
    for idx in range(len(vop3)):
        if vop3[idx] and vop3[idx].endswith("_e64"):
            vop3[idx] = vop3[idx][:-4]

    arrays["kGfx10LdsdirMnemonics"][0] = "lds_param_load"
    arrays["kGfx10LdsdirMnemonics"][1] = "lds_direct_load"

    for i in range(256):
        if vop3[i] is None and arrays["kGfx10VopcMnemonics"][i] is not None:
            vop3[i] = arrays["kGfx10VopcMnemonics"][i]
    for i in range(64):
        if vop3[256 + i] is None and arrays["kGfx10Vop2Mnemonics"][i] is not None:
            vop3[256 + i] = arrays["kGfx10Vop2Mnemonics"][i]
    for i in range(128):
        if vop3[384 + i] is None and arrays["kGfx10Vop1Mnemonics"][i] is not None:
            vop3[384 + i] = arrays["kGfx10Vop1Mnemonics"][i]

    llvm_mc_path = sys.argv[3] if len(sys.argv) >= 4 else r"I:\1-gta6xbox\emulator\build\_deps\llvm\bin\llvm-mc.exe"
    buf_fmts, hwregs = query_llvm_tables(llvm_mc_path)

    lines = [
        "// Auto-generiert durch tools/gen_gfx10_isa_tables.py aus Valve/Mesa aco_opcodes.py & LLVM amdgcn (gfx10 / RDNA 2).",
        "// NICHT MANUELL BEARBEITEN — Primaerquelle fuer 0-Diff-Dekodierung.",
        "",
    ]

    def append_str_array(arr_name: str, vals):
        lines.append(f"inline constexpr const char* {arr_name}[{len(vals)}] = {{")
        row = []
        for idx, v in enumerate(vals):
            lit = f'"{v}"' if v is not None else "nullptr"
            row.append(lit)
            if len(row) == 8 or idx == len(vals) - 1:
                lines.append("    " + ", ".join(row) + ",")
                row = []
        lines.append("};")
        lines.append("")

    for arr_name, _, _ in tables:
        append_str_array(arr_name, arrays[arr_name])

    append_str_array("kGfx10BufFormatNames", buf_fmts)
    append_str_array("kGfx10HwregNames", hwregs)

    out_path = os.path.abspath(sys.argv[2])
    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    with open(out_path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))
    print(f"Generated {out_path} ({len(lines)} lines)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
