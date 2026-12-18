# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
# Provenance: LEGEND-FAC-ORIG-2026
# Repository: https://github.com/fixafail/Legend
# Community:  https://fluxer.fixafail.dev/
# Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
# please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

"""Stage or verify the complete shader-replace tree at the package root."""

import argparse
import hashlib
from pathlib import Path
import shutil
import stat
from zipfile import BadZipFile, ZipFile

NAME = "shader-replace"
BUILD = Path(__file__).resolve().parents[1] / "target" / NAME


def directory(root: Path) -> dict[str, bytes]:
    if not root.is_dir() or root.is_symlink():
        raise ValueError(f"Expected a directory at {root}")
    files = {}
    for path in root.rglob("*"):
        if path.is_symlink():
            raise ValueError(f"Unexpected link: {path}")
        if not path.is_dir():
            if not path.is_file():
                raise ValueError(f"Expected a regular file: {path}")
            files[path.relative_to(root).as_posix()] = hashlib.sha256(path.read_bytes()).digest()
    return files


def archive(path: Path) -> dict[str, bytes]:
    files = {}
    with ZipFile(path) as package:
        for entry in package.infolist():
            parts = entry.filename.replace("\\", "/").split("/")
            if NAME not in (part.casefold() for part in parts):
                continue
            if parts[0] != NAME or "\\" in entry.filename or any(
                part in ("", ".", "..") or ":" in part for part in parts[:-1]
            ):
                raise ValueError(f"Noncanonical archive entry: {entry.filename}")
            if stat.S_ISLNK(entry.external_attr >> 16):
                raise ValueError(f"Unexpected link: {entry.filename}")
            if entry.is_dir():
                continue
            key = "/".join(parts[1:])
            if key in files:
                raise ValueError(f"Duplicate archive entry: {entry.filename}")
            with package.open(entry) as stream:
                files[key] = hashlib.file_digest(stream, "sha256").digest()
    return files


def check_paths(expected, actual, label):
    missing = sorted(set(expected) - set(actual))
    extra = sorted(set(actual) - set(expected))
    if missing or extra:
        raise ValueError(f"{label}: missing {missing}, unexpected {extra}")


def package(action: str, target: Path, build: Path = BUILD) -> int:
    expected = build.with_suffix(".files").read_text(encoding="utf-8").splitlines()
    if not expected or len(set(expected)) != len(expected):
        raise ValueError("Empty or duplicate build manifest. Rebuild larp.")
    source = directory(build)
    check_paths(expected, source, build)
    if action == "stage":
        dest = target / NAME
        if dest.resolve().is_relative_to(build.resolve()):
            raise ValueError("Cannot stage inside the build tree")
        # No overlay on a stale tree. Unrelated package files stay intact.
        shutil.copytree(build, dest)
    elif action != "verify":
        raise ValueError(f"Unknown action: {action}")
    actual = directory(target / NAME) if target.is_dir() else archive(target)
    check_paths(source, actual, target)
    changed = sorted(name for name, digest in source.items() if actual[name] != digest)
    if changed:
        raise ValueError(f"{target}: content differs for {changed}")
    return len(source)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("stage", "verify"))
    parser.add_argument("target", type=Path, help="package directory or, for verify, ZIP")
    args = parser.parse_args()
    try:
        count = package(args.action, args.target)
    except (OSError, ValueError, BadZipFile, RuntimeError) as error:
        parser.error(str(error))
    print(f"Verified {count} files in {args.target}")


if __name__ == "__main__":
    main()
