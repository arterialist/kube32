"""Build selection must change both the flash image and its web bundles."""

import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]


class EmbeddedProfiles(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.out = Path(tmp.name) / "embedded_blobs.cpp"

    def generate(self, selection, *args, valid=True):
        run = subprocess.run(
            [sys.executable, ROOT / "tools/embed_assets.py", "--host-out", self.out.parent, *args],
            env=dict(os.environ, KUBE32_EMBED_IMAGES=selection),
            capture_output=True, text=True, timeout=15)
        self.assertEqual(run.returncode == 0, valid, run.stderr)
        return self.out.read_text() if valid else run.stderr

    def test_subsets(self):
        complete = self.generate("all")
        self.assertIn('{"tessera-web", "/', complete)
        selected = self.generate("echo,driver-chip-temp")
        for name in ("echo", "driver-chip-temp"):
            digest = hashlib.sha256((ROOT / "images" / (name + ".wasm")).read_bytes()).hexdigest()
            self.assertIn('{"' + name + '", img_', selected)
            self.assertIn(digest, selected)
        self.assertIn('{"echo", "/', selected)
        self.assertNotIn("tessera-", selected)
        stamp = self.out.stat().st_mtime_ns
        self.assertEqual(self.generate("all", "--images", "driver-chip-temp, echo"), selected)
        self.assertEqual(self.out.stat().st_mtime_ns, stamp)
        empty = self.generate("none")
        self.assertNotIn("static const uint8_t", empty)
        self.assertEqual(empty.count("count = 0;"), 2)
        self.assertEqual(self.generate("all"), complete)

    def test_rejected_selection_preserves_last_build(self):
        expected = self.generate("echo")
        for bad in ("", "echo,echo", "echo,", "echo,not-a-module", "echo.wasm", "../echo"):
            self.assertIn("[embed]", self.generate(bad, valid=False))
            self.assertEqual(self.out.read_text(), expected)


if __name__ == "__main__":
    unittest.main()
