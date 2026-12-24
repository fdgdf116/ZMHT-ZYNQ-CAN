#!/usr/bin/env python3
"""Negative tests for release guards; fixture binaries are never executed."""
import pathlib
import shutil
import struct
import subprocess
import tempfile
import unittest


@unittest.skipUnless(shutil.which("cpio"), "cpio is required")
class ReleaseGuardTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = pathlib.Path(self.temp.name)
        self.script = pathlib.Path(__file__).resolve().parents[1] / "scripts/verify_flash_rootfs.py"

    def archive_tool(self, elf_class=1, machine=40):
        source = self.root / "fixture"
        (source / "usr/bin").mkdir(parents=True)
        elf = bytearray(20)
        elf[:6] = b"\x7fELF" + bytes([elf_class, 1])
        struct.pack_into("<H", elf, 18, machine)
        (source / "usr/bin/dumpimage").write_bytes(elf)
        result = subprocess.run(["cpio", "-o", "--format=newc", "--quiet"],
                                input=b"usr/bin/dumpimage\n", cwd=source,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=True)
        (self.root / "rootfs.cpio").write_bytes(result.stdout)

    def verify(self, *extra):
        return subprocess.run(["python3", str(self.script), str(self.root), str(self.root)]
                              + list(extra), stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True)

    def test_rejects_host_elf(self):
        self.archive_tool(elf_class=2, machine=62)
        result = self.verify()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("not a little-endian ARM32 ELF", result.stderr)

    def test_rejects_oversized_image(self):
        self.archive_tool()
        with (self.root / "image.ub").open("wb") as image:
            image.truncate(16 * 1024 * 1024 + 1)
        result = self.verify()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("16 MiB kernel partition", result.stderr)

    def test_rejects_empty_image(self):
        self.archive_tool()
        (self.root / "image.ub").touch()
        result = self.verify()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("16 MiB kernel partition", result.stderr)

    def test_rejects_removed_runtime_package(self):
        (self.root / "before.manifest").write_text("original-driver arm 1.0\n")
        (self.root / "rootfs.manifest").write_text("u-boot-mkimage arm 2018.07\n")
        result = self.verify(str(self.root / "before.manifest"))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Existing packages removed: original-driver", result.stderr)


if __name__ == "__main__":
    unittest.main()
