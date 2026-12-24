#!/usr/bin/env python3
"""Offline tests for managed recipe staging; no Docker build or Flash access."""
import os
import pathlib
import subprocess
import tempfile
import unittest


class RecipeStagingTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = pathlib.Path(self.temp.name)
        self.project = self.root / "sdk/zynq_flash"
        self.meta = self.project / "project-spec/meta-user"
        (self.meta / "conf").mkdir(parents=True)
        (self.meta / "conf/layer.conf").touch()
        (self.root / "petalinux").mkdir()
        (self.root / "petalinux/settings.sh").touch()
        (self.root / "tools").mkdir()
        (self.root / "bin").mkdir()
        docker = self.root / "bin/docker"
        docker.write_text('#!/bin/sh\n[ "$1" = image ] && [ "$2" = inspect ]\n')
        docker.chmod(0o755)
        self.env = dict(os.environ, ZMHT_SDK_DIR=str(self.root / "sdk"),
                        ZMHT_PETALINUX_DIR=str(self.root / "petalinux"),
                        ZMHT_TOOLS_DIR=str(self.root / "tools"),
                        PATH=str(self.root / "bin") + os.pathsep + os.environ["PATH"])
        self.script = pathlib.Path(__file__).resolve().parents[1] / "scripts/build_flash_image.sh"

    def run_script(self, *args):
        return subprocess.run(["bash", str(self.script)] + list(args), env=self.env,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)

    def test_check_is_read_only(self):
        self.assertEqual(self.run_script("--check").returncode, 0)
        self.assertFalse((self.project / ".zmht-image-build.lock").exists())
        self.assertFalse((self.meta / "recipes-bsp").exists())

    def test_prepare_is_idempotent_and_preserves_existing_recipes(self):
        original = self.meta / "recipes-core/images/petalinux-user-image.bbappend"
        original.parent.mkdir(parents=True)
        original.write_text('IMAGE_INSTALL_append = " original-driver"\n')
        self.assertEqual(self.run_script("--prepare-only").returncode, 0)
        managed = self.meta / "recipes-bsp/zmht-upgrade-tools/u-boot-mkimage_%.bbappend"
        timestamp = managed.stat().st_mtime_ns
        self.assertEqual(self.run_script("--prepare-only").returncode, 0)
        self.assertEqual(managed.stat().st_mtime_ns, timestamp)
        self.assertIn("original-driver", original.read_text())
        self.assertFalse((self.project / "zmht-upgrade-build/recipe-backups").exists())

    def test_compact_is_optional_and_reversible(self):
        compact = self.meta / "recipes-core/zmht-upgrade-tools/zmht-compact.inc"
        self.assertEqual(self.run_script("--prepare-only", "--compact-artifacts").returncode, 0)
        self.assertIn('IMAGE_FSTYPES = "cpio cpio.gz cpio.gz.u-boot tar.gz"', compact.read_text())
        self.assertEqual(self.run_script("--prepare-only").returncode, 0)
        self.assertFalse(compact.exists())
        backups = list((self.project / "zmht-upgrade-build/recipe-backups").rglob("zmht-compact.inc"))
        self.assertEqual(len(backups), 1)

    def test_changed_managed_recipe_is_backed_up(self):
        self.assertEqual(self.run_script("--prepare-only").returncode, 0)
        managed = self.meta / "recipes-bsp/zmht-upgrade-tools/u-boot-mkimage_%.bbappend"
        managed.write_text("# local modification\n")
        self.assertEqual(self.run_script("--prepare-only").returncode, 0)
        backups = list((self.project / "zmht-upgrade-build/recipe-backups").rglob(managed.name))
        self.assertEqual(len(backups), 1)
        self.assertEqual(backups[0].read_text(), "# local modification\n")


if __name__ == "__main__":
    unittest.main()
