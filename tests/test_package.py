#!/usr/bin/env python3
"""Offline checks for the Control Map launcher package and its runtime files."""
import json
import os
import pathlib
import shutil
import subprocess
import sys
import unittest
import zipfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
APP = ROOT / "app"
VERSION = "0.0.0-ci-test"
TOP = "control-map"
REQUIRED = [
    "install.sh", "uninstall.sh", "launcher.json", "button.png", "run.sh",
    "armv7/cm-page", "arm64/cm-page",
    "fonts/TitilliumWeb-Regular.ttf", "fonts/TitilliumWeb-SemiBold.ttf",
    "fonts/TitilliumWeb-Bold.ttf",
]


class ControlMapPackageTests(unittest.TestCase):
    def test_launcher_manifest(self):
        manifest = json.loads((APP / "launcher.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["name"], "Control Map")
        for key in ("file32", "file64"):
            self.assertTrue((APP / manifest[key]).is_file(), key)
        self.assertTrue((APP / "button.png").is_file())

    def test_app_files_and_binaries(self):
        for rel in REQUIRED:
            p = APP / rel
            self.assertTrue(p.is_file(), rel)
            self.assertGreater(p.stat().st_size, 0, rel)
        for arch in ("armv7", "arm64"):
            data = (APP / arch / "cm-page").read_bytes()
            self.assertEqual(data[:4], b"\x7fELF", "%s/cm-page is not an ELF binary" % arch)

    def test_shell_scripts_parse(self):
        sh = shutil.which("sh")
        if not sh:
            self.skipTest("sh not installed")
        for name in ("run.sh", "install.sh", "uninstall.sh"):
            r = subprocess.run([sh, "-n", str(APP / name)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)

    def test_package_zip(self):
        dist = ROOT / "dist"
        out = dist / ("control-map-%s.zip" % VERSION)
        try:
            r = subprocess.run([sys.executable, str(ROOT / "package_app.py"), VERSION],
                               cwd=str(ROOT), capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertTrue(out.is_file())
            with zipfile.ZipFile(out) as z:
                names = set(z.namelist())
                self.assertTrue(all(n.startswith(TOP + "/") for n in names))
                for rel in REQUIRED:
                    self.assertIn(TOP + "/" + rel, names)
                manifest = json.loads(z.read(TOP + "/launcher.json").decode("utf-8"))
                self.assertEqual(manifest["file32"], "run.sh")
                self.assertEqual(manifest["file64"], "run.sh")
                # executable bits on the shell entry points and the two app binaries
                for rel in ("run.sh", "install.sh", "uninstall.sh", "armv7/cm-page", "arm64/cm-page"):
                    info = z.getinfo(TOP + "/" + rel)
                    self.assertTrue((info.external_attr >> 16) & 0o111, rel)
                self.assertEqual(z.read(TOP + "/button.png")[:4], b"\x89PNG")
        finally:
            try:
                out.unlink()
            except OSError:
                pass
            try:
                if dist.is_dir() and not any(dist.iterdir()):
                    dist.rmdir()
            except OSError:
                pass

    def test_test_console_page_present(self):
        html = (ROOT / "test-console" / "page.html").read_text(encoding="utf-8")
        self.assertIn("Control Map", html)
        self.assertIn("<script", html)

    def test_readme_screenshots(self):
        readme = (ROOT / "README.md").read_text(encoding="utf-8")
        self.assertIn("## Screenshots", readme)
        for rel in ("docs/screenshots/control-map-app.png",
                    "docs/screenshots/control-map-qlink-base.png",
                    "docs/screenshots/control-map-web-console.png"):
            p = ROOT / rel
            self.assertTrue(p.is_file(), rel)
            self.assertGreater(p.stat().st_size, 0, rel)
            self.assertIn("(" + rel + ")", readme)


if __name__ == "__main__":
    unittest.main()
