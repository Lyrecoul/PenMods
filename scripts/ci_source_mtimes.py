#!/usr/bin/env python3
"""Preserve unchanged checkout mtimes alongside xmake's incremental build cache."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess


MANIFEST = Path("build/ci-source-mtimes.json")


def source_files():
    paths = subprocess.check_output(
        ["git", "ls-files", "-z", "--", "xmake.lua", "xmake", "src", "resource", "external", "tools/update"]
    )
    for name in paths.split(b"\0"):
        if not name:
            continue
        path = Path(os.fsdecode(name))
        # Gitlinks are directories; symlinks must not change their target's mtime.
        if path.is_symlink() or not path.is_file():
            continue
        with path.open("rb") as source:
            digest = hashlib.file_digest(source, "sha256").hexdigest()
        yield path, digest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("operation", choices=("restore", "save"))
    args = parser.parse_args()

    if args.operation == "save":
        files = {
            str(path): {"sha256": digest, "mtime_ns": path.stat().st_mtime_ns}
            for path, digest in source_files()
        }
        MANIFEST.parent.mkdir(parents=True, exist_ok=True)
        MANIFEST.write_text(json.dumps(files, sort_keys=True) + "\n")
        print(f"Saved timestamps for {len(files)} source files")
        return

    if not MANIFEST.exists():
        print("No cached source timestamps; building from the current checkout")
        return

    files = json.loads(MANIFEST.read_text())
    restored = 0
    for path, digest in source_files():
        previous = files.get(str(path))
        if previous is not None and previous["sha256"] == digest:
            os.utime(path, ns=(path.stat().st_atime_ns, previous["mtime_ns"]))
            restored += 1
    print(f"Restored timestamps for {restored} unchanged source files")


if __name__ == "__main__":
    main()
