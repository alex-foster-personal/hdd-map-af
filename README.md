# hdd-map-af

hdd-map-af scans a folder or volume on a Mac and writes one HTML page that shows, as a treemap or icicle chart, what is using the space. It is for people who want to see where their disk went, offline, before deciding what to clean up.

Started Tue 27 Oct 2026 as a private tool. This public copy was cleaned up and published, with a fresh history, on Wed 23 Dec 2026.

![Walkthrough of a disk map of a made-up home folder: picking a big file, copying its path, zooming into a folder, colouring by age and switching to columns.](docs/demo.gif)

## Requirements

- Python 3.10 or newer. No packages to install.
- To scan: macOS, and `clang` from the Xcode Command Line Tools (`xcode-select --install`).
- To only draw a map from an existing `.gpscan` file (GrandPerspective XML): macOS or Linux with Python.
- A current web browser to open the page.

## Install

```sh
git clone https://github.com/alex-foster-personal/hdd-map-af.git
cd hdd-map-af
clang -O2 -o scanner/hddscan scanner/hddscan.c -lz \
  -framework CoreServices -framework IOKit -framework CoreFoundation
export HDD_MAP_AF_SCANNER="$PWD/scanner/hddscan"
```

Run the commands below from the repository folder.

## Use

Scan your home folder and open the map:

```sh
python3 -m hdd_map_af scan ~ -o home.html
open home.html
```

Scan the whole data volume (`/` alone covers only the read-only system volume):

```sh
python3 -m hdd_map_af scan /System/Volumes/Data -o disk.html
```

Arguments after `--` go to the scanner:

```sh
python3 -m hdd_map_af scan ~/Projects -o projects.html -- --mode full --reclaim
```

- `--mode full` walks everything again.
- `--reclaim` also measures what deleting each folder would free, which differs from its size when files are APFS clones or hard links. It makes the scan slower.
- `--drive ssd` or `--drive hdd` is needed if the scanner cannot tell what kind of drive it is.
- `--min-free 0` lets it run with less than 1 GB free, which it otherwise refuses to do.
- `--no-save` does not update the saved state.

Draw a map from a scan you already have:

```sh
python3 -m hdd_map_af build some.gpscan -o map.html --min-size 10000000
```

In the page: click a block to select it and copy its path, double-click to zoom in, use the breadcrumbs or Esc to zoom out. Colour by file type or by the age of the newest change. The page never changes or deletes anything.

The page, any `.gpscan` file and the saved state list your file and folder names. The scanner and the mapper make them readable only by your user. Think before sharing them.

`scanner/hddscan` can also be run directly; `scanner/hddscan --help` lists its options.

## Permissions

macOS protects some folders. Without Full Disk Access for your terminal, the scanner skips other apps' containers, and macOS may ask before it reads folders such as Documents or Downloads. Folders that cannot be read are listed on the page (the first 200), apart from the skipped containers, which are reported in the scanner's output. iCloud folders that are not downloaded and `Library/CloudStorage` are not opened. It does not cross into other mounted volumes.

## How it works

`scanner/hddscan.c` reads directory entries in bulk with `getattrlistbulk`, on several threads for solid state drives and one for spinning disks, and writes a gzip XML scan of allocated sizes. A hard-linked file is counted once.

It keeps state in `~/.local/state/hdd-map-af/hddscan/`, including a copy of the last scan. On the next run of the same folder it asks macOS FSEvents what changed and reads only those folders again, and does a full walk, saying why, when it cannot trust the event history or the last full walk is more than 24 hours old.

`hdd_map_af/` reads the scan, combines small items, and writes one HTML file with the data, the script and the D3 code it uses inside. The page is readable only by your user and loads nothing from the network.

## Test

```sh
python3 -m unittest -v
```

The scanner test builds `hddscan` and runs only on macOS.

## Uninstall

Nothing is installed outside the clone, apart from the scanner's state. Delete the clone, the pages you made, and `~/.local/state/hdd-map-af`.

## Known gaps

- The scanner is macOS only.
- The one scanner test covers a full scan: sizes, hard links, empty files and an unreadable folder. Incremental refresh, `--reclaim`, `--reclaim-of`, `--reclaim-out`, `--watch`, `--delta`, `--progress` and spinning disks have no tests.
- Files are not marked as safe to delete. The map shows size, type and age only.
- Items under 1 MB, or under 1/20000 of the whole scan, are combined into one block.
- The chart draws three levels below the folder you are looking at. Zoom to see more.
- Very large scans make large pages that can be slow to open.
- File types are guessed from the extension.

## Licence

Apache-2.0, see [LICENSE](LICENSE). Copyright 2026 Alex Foster. Two D3 modules, d3-hierarchy and d3-selection, are included under the ISC licence, see [NOTICE](NOTICE).
