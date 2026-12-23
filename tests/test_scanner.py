"""Builds hddscan with clang and runs it on a small temporary tree. macOS only."""

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from hdd_map_af import gpscan

SOURCE = Path(__file__).resolve().parents[1] / "scanner" / "hddscan.c"


@unittest.skipUnless(sys.platform == "darwin", "hddscan is macOS only")
class ScannerTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.dir = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.dir.cleanup)
        cls.tmp = Path(cls.dir.name).resolve()
        cls.exe = cls.tmp / "hddscan"
        subprocess.run(["clang", "-O2", "-o", str(cls.exe), str(SOURCE), "-lz", "-framework", "CoreServices",
                        "-framework", "IOKit", "-framework", "CoreFoundation"], check=True)

    def scan(self, root):
        out = self.tmp / "out.gpscan"
        run = subprocess.run([str(self.exe), "--mode", "full", "--no-save", "--state", str(self.tmp / "state"),
                              "--drive", "ssd", "--fda", "yes", "--min-free", "0", "-o", str(out), str(root)],
                             capture_output=True, text=True, timeout=60)
        self.assertEqual(run.returncode, 0, run.stderr)
        return gpscan.parse(out, 0)

    def test_counts_allocated_bytes_once_per_hardlink_and_marks_unreadable(self):
        root = self.tmp / "tree"
        (root / "a").mkdir(parents=True)
        (root / "locked").mkdir()
        (root / "a" / "one").write_bytes(os.urandom(300_000))
        (root / "two").write_bytes(os.urandom(50_000))
        os.link(root / "a" / "one", root / "one-again")
        (root / "empty-file").write_bytes(b"")
        (root / "locked").chmod(0)
        self.addCleanup((root / "locked").chmod, 0o755)
        data = self.scan(root)
        expected = sum((root / p).stat().st_blocks * 512 for p in ("a/one", "two"))
        self.assertEqual((data["tree"]["s"], data["tree"]["f"]), (expected, 2))
        self.assertEqual(data["root_path"], str(root))
        self.assertEqual(data["unreadable"], [[str(root / "locked"), "EACCES"]])


if __name__ == "__main__":
    unittest.main()
