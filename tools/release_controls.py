# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
# Provenance: LEGEND-FAC-ORIG-2026
# Repository: https://github.com/fixafail/Legend
# Community:  https://fluxer.fixafail.dev/
# Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
# please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

"""Stage controls with python tools/release_controls.py STAGING_DIR.
Verify the finished archive with python tools/release_controls.py PACKAGE.zip.
"""

import argparse
from pathlib import Path
from zipfile import ZipFile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("target", type=Path)
    target = parser.parse_args().target
    template = Path(__file__).resolve().parents[1] / "docs" / "controls.example.ini"
    data = template.read_bytes()
    if target.is_dir():
        # Never overwrite a personal file or inherit one from an older package.
        with (target / "controls.ini").open("xb") as staged:
            staged.write(data)
        return
    with ZipFile(target) as package:
        entries = [n for n in package.namelist() if Path(n).name.lower() == "controls.ini"]
        if entries != ["controls.ini"] or package.read("controls.ini") != data:
            parser.error("Expected one stock controls.ini at the archive root")


if __name__ == "__main__":
    main()
