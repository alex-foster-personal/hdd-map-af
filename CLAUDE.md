# Notes for coding agents

- `scanner/hddscan.c`: macOS scanner, one file. `hdd_map_af/`: Python standard library only, plus the page (`template.html`, `map.js`, `map.css`).
- Test with `python3 -m unittest -v`. The scanner test is skipped outside macOS.
- File names are untrusted input: insert them with `textContent`, and embed data only through `page.embed_json`.
- The page must make no network requests.
- Never commit `.gpscan` files or generated pages; they list real file names. Use made-up test data.
- The tool only reads the scanned tree. Do not add deletion.
- `hdd_map_af/vendor/` holds third-party code; do not edit it, and keep `NOTICE` correct.
