"""Command line: `build` a map from a saved scan, or `scan` a folder with hddscan and build in one step."""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

from . import __version__, gpscan, page

SCANNER_SETTING = "HDD_MAP_AF_SCANNER"
DEFAULT_MIN_SIZE = 1_000_000
RELATIVE_MIN = 20_000  # blocks under 1/20000 of the whole scan are too small to see or click


def build(scan: Path, output: Path, min_size: int) -> dict:
    data = gpscan.parse(scan, min_size)
    gpscan.prune(data["tree"], max(min_size, data["tree"]["s"] // RELATIVE_MIN))
    # the page lists file names, so only this user may read it
    fd = os.open(output, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    os.fchmod(fd, 0o600)  # also when the file already existed
    with os.fdopen(fd, "w", encoding="utf-8", errors="replace") as handle:
        handle.write(page.render(data))
    return data


def find_scanner(flag: str | None) -> str:
    value = flag or os.environ.get(SCANNER_SETTING)
    if not value:
        raise SystemExit(
            f"error: no scanner set. Build scanner/hddscan.c (see README.md), then pass --scanner PATH or set {SCANNER_SETTING}."
        )
    path = Path(value).expanduser().resolve()
    if not path.is_file() or not os.access(path, os.X_OK):
        raise SystemExit(f"error: scanner is not an executable file: {path}")
    return str(path)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="python3 -m hdd_map_af", description="Draw a map of what fills a disk.")
    parser.add_argument("--version", action="version", version=__version__)
    commands = parser.add_subparsers(dest="command", required=True)
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("-o", "--output", type=Path, default=Path("hdd-map.html"), help="page to write (default: hdd-map.html)")
    common.add_argument("--min-size", type=int, default=DEFAULT_MIN_SIZE,
                        help="combine items under this many bytes (default: 1000000)")
    build_cmd = commands.add_parser("build", parents=[common], help="make a map from a .gpscan file")
    build_cmd.add_argument("scan_file", type=Path)
    scan_cmd = commands.add_parser("scan", parents=[common], help="scan a folder with hddscan (macOS), then make its map",
                                   epilog="Arguments after -- go to hddscan, for example: scan ~ -- --mode full")
    scan_cmd.add_argument("folder", type=Path)
    scan_cmd.add_argument("--scanner", help=f"path to the built hddscan (or set {SCANNER_SETTING})")

    argv = sys.argv[1:] if argv is None else argv
    cut = argv.index("--") if "--" in argv else len(argv)
    args, extra = parser.parse_args(argv[:cut]), argv[cut + 1:]
    if extra and args.command != "scan":
        parser.error("arguments after -- are only for scan")

    try:
        if args.command == "build":
            data = build(args.scan_file, args.output, args.min_size)
        else:
            scanner = find_scanner(args.scanner)
            with tempfile.TemporaryDirectory(prefix="hdd-map-af-") as tmp:
                scan_file = Path(tmp) / "scan.gpscan"
                run = subprocess.run([scanner, *extra, "-o", str(scan_file), "--", str(args.folder.expanduser())], check=False)
                if run.returncode:
                    print(f"error: hddscan exited with {run.returncode}", file=sys.stderr)
                    return run.returncode if run.returncode > 0 else 1
                data = build(scan_file, args.output, args.min_size)
    except (OSError, ValueError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    tree = data["tree"]
    print(f"{args.output}: {data['root_path']}, {tree['s'] / 1e9:.2f} GB in {tree['f']} files, "
          f"{len(data['unreadable'])} unreadable folders")
    return 0
