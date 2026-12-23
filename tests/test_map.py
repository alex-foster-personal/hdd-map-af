"""Mapper and command line tests. Every name below is made up."""

import contextlib
import gzip
import io
import json
import os
import re
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from hdd_map_af import cli, gpscan, page

SCAN = """<?xml version="1.1" encoding="UTF-8"?>
<GrandPerspectiveScanDump appVersion="4" formatVersion="7">
<ScanInfo volumePath="/System/Volumes/Data" scanTime="2030-01-10T12:00:00Z">
<Folder name="srv/example">
<File name="notes.txt" size="500" modified="2030-01-01T00:00:00Z"/>
<Folder name="Movies">
<File name="holiday.mov" size="9000000" modified="2029-06-02T00:00:00Z"/>
<File name="clip.mp4" size="3000000" modified="2029-07-03T00:00:00Z"/>
</Folder>
<Folder name="project" reclaim="2000000">
<File name="build.o" size="2000000" modified="2029-12-04T00:00:00Z"/>
<File name="a.py" size="100" modified="2029-12-05T00:00:00Z"/>
<File name="b.py" size="200" modified="2029-12-06T00:00:00Z"/>
</Folder>
<Folder name="locked" err="EACCES">
</Folder>
</Folder>
</ScanInfo>
</GrandPerspectiveScanDump>
"""


class MapTest(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.dir.cleanup)
        self.tmp = Path(self.dir.name)
        self.scan = self.tmp / "example.gpscan"
        self.scan.write_bytes(gzip.compress(SCAN.encode()))

    def run_cli(self, *args):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = cli.main(list(args))
        return code, out.getvalue(), err.getvalue()

    def test_totals_paths_and_unreadable(self):
        data = gpscan.parse(self.scan, 1_000_000)
        tree = data["tree"]
        self.assertEqual(data["root_path"], "/srv/example")
        self.assertEqual((tree["s"], tree["f"], tree["m"]), (14_000_800, 6, "2030-01-01"))
        self.assertEqual(data["unreadable"], [["/srv/example/locked", "EACCES"]])
        kids = {child["n"]: child for child in tree["k"]}
        self.assertEqual(kids["Movies"]["t"], "video")
        self.assertEqual(kids["project"]["r"], 2_000_000)

    def test_small_items_are_combined_without_losing_bytes(self):
        data = gpscan.parse(self.scan, 1_000_000)
        gpscan.prune(data["tree"], 1_000_000)

        def check(node):
            if "k" in node:
                self.assertEqual(sum(child["s"] for child in node["k"]), node["s"], node["n"])
                for child in node["k"]:
                    check(child)

        check(data["tree"])
        project = next(child for child in data["tree"]["k"] if child["n"] == "project")
        self.assertEqual([(c["n"], c["s"], c["f"]) for c in project["k"]], [("build.o", 2_000_000, 1), ("", 300, 2)])

    def test_uncompressed_scan_reads_the_same(self):
        plain = self.tmp / "plain.gpscan"
        plain.write_text(SCAN)
        self.assertEqual(gpscan.parse(plain, 0), gpscan.parse(self.scan, 0))

    def test_root_paths(self):
        self.assertEqual(gpscan.root_path("", "/Volumes/Spare"), "/Volumes/Spare")
        self.assertEqual(gpscan.root_path("Spare", "/Volumes/Spare"), "/Volumes/Spare/Spare")
        self.assertEqual(gpscan.root_path("/Volumes/Spare", "/"), "/Volumes/Spare")
        self.assertEqual(gpscan.root_path("", "/System/Volumes/Data"), "/")

    def test_build_writes_a_private_self_contained_page(self):
        out = self.tmp / "map.html"
        out.write_text("old")
        out.chmod(0o644)
        code, stdout, stderr = self.run_cli("build", str(self.scan), "-o", str(out))
        self.assertEqual(code, 0, stderr)
        self.assertIn("1 unreadable folders", stdout)
        html = out.read_text()
        self.assertEqual(out.stat().st_mode & 0o777, 0o600)
        self.assertNotRegex(html, r"<script[^>]+src=|<link ")
        payload = re.search(r'<script type="application/json" id="data">(.*?)</script>', html, re.S)[1]
        self.assertEqual(json.loads(payload)["tree"]["s"], 14_000_800)

    def test_a_hostile_file_name_cannot_close_the_script_element(self):
        name = "</script><img src=x>/*@JS@*/"
        embedded = page.embed_json({"n": name})
        self.assertNotIn("<", embedded)
        self.assertEqual(json.loads(embedded)["n"], name)
        html = page.render({"info": {}, "root_path": "/", "tree": {"n": name}, "unreadable": []})
        self.assertNotIn("<img src=x>", html)
        payload = re.search(r'<script type="application/json" id="data">(.*?)</script>', html, re.S)[1]
        self.assertEqual(json.loads(payload)["tree"]["n"], name)

    def test_a_file_that_is_not_a_scan_is_an_error(self):
        for content in (b"hello", b"<other/>", gzip.compress(SCAN.encode())[:40]):
            bad = self.tmp / "bad.gpscan"
            bad.write_bytes(content)
            code, _, stderr = self.run_cli("build", str(bad), "-o", str(self.tmp / "no.html"))
            self.assertEqual(code, 1, content)
            self.assertIn("error:", stderr)
            self.assertFalse((self.tmp / "no.html").exists())

    def test_scan_without_a_scanner_says_how_to_set_one(self):
        with mock.patch.dict(os.environ, clear=True), self.assertRaises(SystemExit) as raised:
            self.run_cli("scan", str(self.tmp))
        self.assertIn("HDD_MAP_AF_SCANNER", str(raised.exception))

    def test_scan_passes_arguments_to_the_scanner(self):
        fake = self.tmp / "fake-scanner"
        fake.write_text(f'#!/bin/sh\necho "$@" > "{self.tmp}/args"\nwhile [ "$1" != "-o" ]; do shift; done\n'
                        f'cp "{self.scan}" "$2"\n')
        fake.chmod(0o755)
        code, _, stderr = self.run_cli("scan", str(self.tmp), "--scanner", str(fake), "-o", str(self.tmp / "m.html"),
                                       "--", "--mode", "full")
        self.assertEqual(code, 0, stderr)
        args = (self.tmp / "args").read_text()
        self.assertTrue(args.startswith("--mode full -o "), args)
        self.assertTrue(args.endswith(f" -- {self.tmp}\n"), args)


if __name__ == "__main__":
    unittest.main()
