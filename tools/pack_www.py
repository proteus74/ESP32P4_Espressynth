#!/usr/bin/env python3
"""
Packs the web files for the www partition: text as <file>.gz, everything else unchanged.

  python tools/pack_www.py data build/www

Run by the build (root CMakeLists.txt). The web server sends the .gz files with
"Content-Encoding: gzip". Files that did not change are left alone, removed ones disappear.
"""

import gzip
import shutil
import sys
from pathlib import Path

TEXT = {".html", ".htm", ".css", ".js", ".mjs", ".json", ".svg", ".txt", ".map", ".md"}


def main():
    source, target = Path(sys.argv[1]), Path(sys.argv[2])
    target.mkdir(parents=True, exist_ok=True)
    wanted = set()
    for file in source.rglob("*"):
        if not file.is_file():
            continue
        packed = file.suffix.lower() in TEXT
        out = target / file.relative_to(source)
        if packed:
            out = out.with_name(out.name + ".gz")
        wanted.add(out)
        stamp = file.stat().st_mtime_ns
        if out.exists() and out.stat().st_mtime_ns == stamp:
            continue
        out.parent.mkdir(parents=True, exist_ok=True)
        if packed:
            out.write_bytes(gzip.compress(file.read_bytes(), 9, mtime=0))
        else:
            shutil.copyfile(file, out)
        shutil.copystat(file, out)
    for path in sorted(target.rglob("*"), reverse=True):  # files before their directories
        if path.is_file() and path not in wanted:
            path.unlink()
        elif path.is_dir() and not any(path.iterdir()):
            path.rmdir()


if __name__ == "__main__":
    main()
