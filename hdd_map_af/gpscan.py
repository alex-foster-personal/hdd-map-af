"""Read a gzip or plain GrandPerspective XML scan into a tree of dicts.

Node keys (short, because the tree is embedded in the page):
  n name, s bytes, f file count, m newest modification date, t main file type, k children,
  d 1 for a folder, x why a folder could not be read, r bytes that deleting it would free (only if measured),
  g 1 for the combined "smaller items" block.
"""

from __future__ import annotations

import gzip
import posixpath
import xml.parsers.expat
from pathlib import Path

DATA_VOLUME = "/System/Volumes/Data"  # macOS mounts the user data volume here and firmlinks it into /

TYPES: dict[str, str] = {}
for _type, _extensions in {
    "video": "mp4 mov mkv avi m4v webm mts",
    "audio": "mp3 wav flac aiff aif m4a aac ogg",
    "image": "jpg jpeg png gif heic tif tiff raw cr2 nef arw dng psd webp",
    "archive": "zip tar gz tgz bz2 xz 7z rar dmg iso pkg",
    "code": "py js ts tsx jsx c h cpp rs go java rb swift sh json yaml yml toml html css md",
    "binary": "o a so dylib dll exe bin class jar wasm node rlib",
    "data": "db sqlite csv parquet npy pt onnx gguf safetensors",
    "document": "pdf doc docx xls xlsx ppt pptx txt pages numbers key",
}.items():
    TYPES.update(dict.fromkeys(_extensions.split(), _type))


def file_type(name: str) -> str:
    _, dot, ext = name.rpartition(".")
    return TYPES.get(ext.lower(), "other") if dot else "other"


def root_path(root_name: str, volume_path: str) -> str:
    """Absolute path of the scanned folder, from the root Folder name and ScanInfo volumePath."""
    volume = volume_path.rstrip("/") or "/"
    if root_name.startswith("/"):
        path = root_name
    else:
        path = posixpath.join(volume, root_name) if root_name else volume
    if path == DATA_VOLUME:
        return "/"
    return path.removeprefix(DATA_VOLUME) if path.startswith(DATA_VOLUME + "/") else path


class _Folder:
    def __init__(self, name: str, error: str | None, reclaim: str | None) -> None:
        self.node: dict = {"n": name, "d": 1, "s": 0, "f": 0, "m": "", "k": []}
        if error:
            self.node["x"] = error
        if reclaim is not None:
            self.node["r"] = int(reclaim)
        self.types: dict[str, int] = {}
        self.small = [0, 0, ""]  # bytes, files, newest

    def close(self) -> dict:
        node = self.node
        size, count, newest = self.small
        if count:
            node["k"].append({"n": "", "g": 1, "s": size, "f": count, "m": newest})
        if self.types:
            node["t"] = max(self.types, key=self.types.__getitem__)
        return node


def parse(path: Path, min_size: int) -> dict:
    """Return {"info", "root_path", "tree", "unreadable"}. Files under min_size bytes are combined per folder."""
    info: dict[str, str] = {}
    stack: list[_Folder] = []
    unreadable: list[list[str]] = []
    result: list[dict] = []
    seen_dump = False

    def start(tag: str, attrs: dict[str, str]) -> None:
        nonlocal seen_dump
        if tag == "File":
            if not stack:
                raise ValueError(f"{path}: File element outside any Folder")
            folder = stack[-1]
            name, size = attrs.get("name", ""), int(attrs.get("size", "0"))
            newest, kind = attrs.get("modified", "")[:10], file_type(attrs.get("name", ""))
            node = folder.node
            node["s"] += size
            node["f"] += 1
            node["m"] = max(node["m"], newest)
            folder.types[kind] = folder.types.get(kind, 0) + size
            if size >= min_size:
                node["k"].append({"n": name, "s": size, "f": 1, "m": newest, "t": kind})
            else:
                folder.small[0] += size
                folder.small[1] += 1
                folder.small[2] = max(folder.small[2], newest)
        elif tag == "Folder":
            stack.append(_Folder(attrs.get("name", ""), attrs.get("err"), attrs.get("reclaim")))
            if attrs.get("err"):
                unreadable.append(["/".join(f.node["n"] for f in stack[1:]), attrs["err"]])
        elif tag == "ScanInfo":
            info.update(attrs)
        elif tag == "GrandPerspectiveScanDump":
            seen_dump = True

    def end(tag: str) -> None:
        if tag != "Folder":
            return
        folder = stack.pop()
        node = folder.close()
        if not stack:
            result.append(node)
            return
        parent = stack[-1]
        parent.node["s"] += node["s"]
        parent.node["f"] += node["f"]
        parent.node["m"] = max(parent.node["m"], node["m"])
        for kind, size in folder.types.items():
            parent.types[kind] = parent.types.get(kind, 0) + size
        parent.node["k"].append(node)

    parser = xml.parsers.expat.ParserCreate()
    parser.StartElementHandler = start
    parser.EndElementHandler = end
    with open(path, "rb") as raw:
        compressed = raw.read(2) == b"\x1f\x8b"
    try:
        with (gzip.open if compressed else open)(path, "rb") as handle:
            parser.ParseFile(handle)
    except (xml.parsers.expat.ExpatError, EOFError, gzip.BadGzipFile) as error:
        raise ValueError(f"{path} is damaged or not an XML scan: {error}") from error
    if not seen_dump or not result:
        raise ValueError(f"{path} is not a GrandPerspective scan (no scan dump with a root Folder)")

    tree = result[0]
    full = root_path(tree["n"], info.get("volumePath", "/"))
    tree["n"] = full
    unreadable = [[posixpath.join(full, rel) if rel else full, why] for rel, why in unreadable]
    return {"info": info, "root_path": full, "tree": tree, "unreadable": unreadable}


def prune(node: dict, min_size: int) -> None:
    """Combine children smaller than min_size into one block and sort the rest, largest first."""
    if "k" not in node:
        return
    keep: list[dict] = []
    size = count = 0
    newest = ""
    for child in node["k"]:
        if child["s"] >= min_size and not child.get("g"):
            prune(child, min_size)
            keep.append(child)
        else:
            size += child["s"]
            count += child["f"]
            newest = max(newest, child["m"])
    keep.sort(key=lambda child: -child["s"])
    if size:
        keep.append({"n": "", "g": 1, "s": size, "f": count, "m": newest})
    node["k"] = keep
