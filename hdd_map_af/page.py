"""Build one self-contained HTML file: data, styles, D3 and the page script, with no network requests."""

from __future__ import annotations

import json
from pathlib import Path

HERE = Path(__file__).resolve().parent
D3 = [HERE / "vendor" / name for name in ("d3-hierarchy-3.1.2.min.js", "d3-selection-3.0.0.min.js")]


def embed_json(data: object) -> str:
    """JSON that is safe inside a <script> element, whatever the file names contain."""
    text = json.dumps(data, separators=(",", ":"))
    return text.replace("<", "\\u003c").replace(">", "\\u003e").replace("&", "\\u0026")


def render(data: dict) -> str:
    template = (HERE / "template.html").read_text(encoding="utf-8")
    parts = {
        "/*@CSS@*/": (HERE / "map.css").read_text(encoding="utf-8"),
        "/*@D3@*/": "\n".join(part.read_text(encoding="utf-8") for part in D3),
        "/*@DATA@*/": embed_json(data),
        "/*@JS@*/": (HERE / "map.js").read_text(encoding="utf-8"),
    }
    # split once on the markers, so text inside one part is never treated as another marker
    out = [template]
    for marker, content in parts.items():
        head, found, tail = out.pop().partition(marker)
        if not found:
            raise RuntimeError(f"template.html lacks the marker {marker}")
        out += [head, content, tail]
    return "".join(out)
