"""Reuse v12 shader entries when both compiler builds emit the same DXC inputs.

Each tab-separated proof row contains the container path, root binding key,
cache key, HLSL SHA-256, entry point, decoded count and dropped count. Both
builds must target SM 6.6. A recipe directory holds the actual dxcompiler.dll,
dxil.dll and dxc_compiler.cpp used for that build.
"""
import argparse
import hashlib
import os
from pathlib import Path
import re
import struct
import tempfile


HEADER = struct.Struct("<8sIIIIQ32s")
HEX_KEY = re.compile(r"[0-9a-f]{64}")


def digest(data):
    return hashlib.sha256(data).digest()


def proofs(path):
    result = {}
    for line in path.read_text(encoding="utf-8-sig").splitlines():
        name, binding, key, hlsl, entry, decoded, dropped = line.split("\t")
        if not HEX_KEY.fullmatch(key) or not HEX_KEY.fullmatch(hlsl):
            raise ValueError(f"Invalid hash in {path}")
        row = (key, hlsl, entry, int(decoded), int(dropped))
        if result.setdefault((name, int(binding)), row) != row:
            raise ValueError(f"Conflicting proof for {name}")
    return result


def input_key(source, stage, binding, fingerprint):
    prefix = struct.pack("<IBI", 0x324c4958, stage, 6) + b"\x0c\x00\x00"
    h = hashlib.sha256(prefix + struct.pack("<Q", fingerprint))
    h.update(source)
    if binding:
        h.update(struct.pack("<Q", binding))
    return h.hexdigest()


def valid_payload(data, fp, decoded, dropped):
    if len(data) <= HEADER.size:
        return False
    magic, ver, n, drops, count, stamp, checksum = HEADER.unpack_from(data)
    payload = memoryview(data)[HEADER.size:]
    return ((magic, ver, n, drops, count, stamp) ==
            (b"XSXDXIL2", 12, len(payload), dropped, decoded, fp)
            and payload[:4] == b"DXBC" and len(payload) >= 32 and any(payload[4:20])
            and struct.unpack_from("<I", payload, 24)[0] == len(payload)
            and digest(payload) == checksum)


def publish_cache(path, data):
    # Link a finished sibling exclusively. A concurrent compiler owns its own
    # result, and a reader can never see a partly written cache header.
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as out:
        tmp = Path(out.name)
        try:
            out.write(data)
        except BaseException:
            out.close()
            tmp.unlink(missing_ok=True)
            raise
    try:
        try:
            os.link(tmp, path)
            return True
        except FileExistsError:
            return False
    finally:
        tmp.unlink(missing_ok=True)


def native_names(cache, fp):
    path = cache / f"native_stage_names_{fp:016x}.tsv"
    if not path.exists():
        return None, {}
    lines = path.read_text(encoding="ascii").splitlines()
    if not lines or not re.fullmatch(r"[0-9a-f]{16}", lines[0]):
        raise ValueError(f"Invalid predecessor in {path}")
    names = {}
    for line in lines[1:]:
        key, target = line.split("\t")
        if not HEX_KEY.fullmatch(key) or not HEX_KEY.fullmatch(target) or names.setdefault(key, target) != target:
            raise ValueError(f"Invalid stage alias in {path}")
    return int(lines[0], 16), names


def migrate(args):
    old, new = args.old_fp, args.new_fp
    if old == new:
        raise ValueError("The source and destination fingerprints are identical")
    for file in ("dxcompiler.dll", "dxil.dll", "dxc_compiler.cpp"):
        if digest((args.old_recipe / file).read_bytes()) != digest((args.new_recipe / file).read_bytes()):
            raise ValueError(f"Compilation recipe changed in {file}")
    original = proofs(args.old_proof)
    revised = proofs(args.new_proof)
    _, inherited = native_names(args.cache, old)
    predecessor, aliases = native_names(args.cache, new)
    if predecessor is not None and predecessor != old:
        raise ValueError("A different predecessor already owns this mapping")
    copied = 0
    reused = 0
    previous_path = None
    for ident, row in revised.items():
        before = original.get(ident)
        if not before or before[1:] != row[1:]:
            continue
        name, binding = ident
        if name != previous_path:
            source = Path(name).read_bytes()
            previous_path = name
        stage = next((s for s in range(8) if input_key(source, s, binding, old) == before[0]), None)
        if stage is None or input_key(source, stage, binding, new) != row[0]:
            raise ValueError(f"Container, target or root layout changed for {name}")
        cached = args.cache / (before[0] + ".dxilc")
        if not cached.is_file():
            continue
        data = cached.read_bytes()
        if not valid_payload(data, old, row[3], row[4]):
            continue
        target = args.cache / (row[0] + ".dxilc")
        converted = data[:24] + struct.pack("<Q", new) + data[32:]
        if not target.exists() and publish_cache(target, converted):
            copied += 1
        elif target.read_bytes() == converted:
            reused += 1
        else:
            continue
        aliases[row[0]] = inherited.get(before[0], before[0])
    if aliases:
        target = args.cache / f"native_stage_names_{new:016x}.tsv"
        with tempfile.NamedTemporaryFile(dir=args.cache, delete=False, mode="w", encoding="ascii") as out:
            tmp = Path(out.name)
            out.write(f"{old:016x}\n")
            for key, canonical in sorted(aliases.items()):
                out.write(f"{key}\t{canonical}\n")
        try:
            os.replace(tmp, target)
        finally:
            tmp.unlink(missing_ok=True)
    print(f"{len(original)} previous, {len(revised)} current, {copied} copied, "
          f"{reused} already identical, {len(aliases)} native stage names")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for item in ("cache", "old_proof", "new_proof", "old_recipe", "new_recipe"):
        parser.add_argument(item, type=Path)
    for item in ("old_fp", "new_fp"):
        parser.add_argument(item, type=lambda s: int(s, 16))
    migrate(parser.parse_args())
