# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
# Provenance: LEGEND-FAC-ORIG-2026
# Repository: https://github.com/fixafail/Legend
# Community:  https://fluxer.fixafail.dev/
# Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
# please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
import warnings
from zipfile import ZipFile

from release_shader_replace import package


class ShaderPackage(unittest.TestCase):
    def setUp(self):
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        self.build = root / "target/shader-replace"
        self.stage = root / "stage"
        self.zip = root / "test.zip"
        self.paths = [
            "test.compute.dxil",
            "test.compute.views",
            "test.compute.interface",
            "heap-2097152/test.compute.dxil",
            "nvidia-od/test.compute.dxil",
            "nvidia-od/heap-2097152/test.compute.dxil",
            "rt-counts/test.compute.dxil",
            "rt-counts/heap-2097152/test.compute.dxil",
            "sun-leaf/test.compute.dxil",
            "sun-leaf/heap-2097152/test.compute.dxil",
            # the layout and lamp forms of the shadow atlas (G08), each with its wide build
            "atlas/test.compute.dxil",
            "atlas/heap-2097152/test.compute.dxil",
            "lamp/test.compute.dxil",
            "lamp/heap-2097152/test.compute.dxil",
        ]
        for name in self.paths:
            file = self.build / name
            file.parent.mkdir(parents=True, exist_ok=True)
            file.write_bytes(name.encode())
        self.build.with_suffix(".files").write_text("\n".join(self.paths), encoding="utf-8")
        self.stage.mkdir()
        (self.stage / "controls.ini").write_bytes(b"keep")
        self.assertEqual(package("stage", self.stage, self.build), len(self.paths))

    def make_zip(self):
        with ZipFile(self.zip, "w") as archive:
            for file in self.stage.rglob("*"):
                archive.write(file, file.relative_to(self.stage))

    def test_roundtrip_and_no_overlay(self):
        self.make_zip()
        for target in (self.stage, self.zip):
            self.assertEqual(package("verify", target, self.build), len(self.paths))
        with self.assertRaises(FileExistsError):
            package("stage", self.stage, self.build)
        self.assertEqual((self.stage / "controls.ini").read_bytes(), b"keep")

    def test_every_file_is_required(self):
        for name in self.paths:
            with self.subTest(name=name):
                file = self.stage / "shader-replace" / name
                file.unlink()
                self.make_zip()
                for target in (self.stage, self.zip):
                    with self.assertRaisesRegex(ValueError, "missing"):
                        package("verify", target, self.build)
                file.write_bytes(name.encode())

    def test_the_atlas_forms_are_part_of_the_package(self):
        # A build without the atlas/ and lamp/ folders is incomplete, a package without them too:
        # the loader would fall back to the console's form (every program of the atlas must speak
        # one layout), so a release that lost them is not the build's.
        for name in self.paths:
            if name.startswith(("atlas/", "lamp/")):
                with self.subTest(name=name):
                    (self.stage / "shader-replace" / name).unlink()
                    with self.assertRaisesRegex(ValueError, "missing"):
                        package("verify", self.stage, self.build)
                    (self.stage / "shader-replace" / name).write_bytes(name.encode())
        self.assertEqual(package("verify", self.stage, self.build), len(self.paths))

    def test_incomplete_build(self):
        (self.build / self.paths[-1]).unlink()
        with self.assertRaisesRegex(ValueError, "missing"):
            package("verify", self.stage, self.build)

    def test_changed_or_extra_bytes(self):
        (self.stage / "shader-replace" / self.paths[3]).write_bytes(b"wrong")
        self.make_zip()
        for target in (self.stage, self.zip):
            with self.assertRaisesRegex(ValueError, "differs"):
                package("verify", target, self.build)
        (self.stage / "shader-replace/stale.dxil").touch()
        with self.assertRaisesRegex(ValueError, "unexpected"):
            package("verify", self.stage, self.build)

    def test_duplicate_and_ambiguous_names(self):
        original = "shader-replace/" + self.paths[-1]
        for name in (original, original.upper(), "sub/" + original, original.replace("/", "\\")):
            with self.subTest(name=name):
                self.make_zip()
                with ZipFile(self.zip, "a") as archive, warnings.catch_warnings():
                    warnings.filterwarnings("ignore", message="Duplicate name:", category=UserWarning)
                    archive.writestr(name, b"wrong")
                with self.assertRaises(ValueError):
                    package("verify", self.zip, self.build)


if __name__ == "__main__":
    unittest.main()
