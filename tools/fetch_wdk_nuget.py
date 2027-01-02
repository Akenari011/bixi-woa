#!/usr/bin/env python3
"""Fetch and cache official Microsoft NuGet ARM64 WDK/SDK headers & import libs.

Extracts only the headers and ARM64 kernel/UM import libraries needed to cross-compile
KMDF 1.33, BthX, WiFiCx 1.0, NetAdapterCx 2.1, and WDDM ARM64 drivers on Linux using
Clang + LLD. All downloaded artifacts stay strictly inside .work/wdk_nuget/ (gitignored)
and are cached across GitHub Actions runs via actions/cache.

SPDX-License-Identifier: BSD-2-Clause-Patent
"""

from __future__ import annotations

import io
import os
import sys
import urllib.request
import zipfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
OUT_DIR = REPO / ".work" / "wdk_nuget"
STAMP = OUT_DIR / ".stamp-26100-v1"

PACKAGES = [
    ("wdk", "microsoft.windows.wdk.arm64", "10.0.26100.6584"),
    ("sdk", "microsoft.windows.sdk.cpp", "10.0.26100.7705"),
    ("sdkarm64", "microsoft.windows.sdk.cpp.arm64", "10.0.26100.7705"),
]


def should_extract(slot: str, member: str) -> bool:
    low = member.lower()
    if low.endswith("/"):
        return False
    if slot == "wdk":
        return (
            low.startswith("c/include/")
            or low.startswith("c/lib/10.0.26100.0/km/arm64/")
            or low.startswith("c/lib/wdf/kmdf/arm64/1.33/")
        )
    if slot == "sdk":
        return (
            low.startswith("c/include/10.0.26100.0/shared/")
            or low.startswith("c/include/10.0.26100.0/km/")
            or low.startswith("c/include/10.0.26100.0/um/")
            or low.startswith("c/include/10.0.26100.0/ucrt/")
        )
    if slot == "sdkarm64":
        return low.startswith("c/um/arm64/") and low.endswith(".lib")
    return False


def ensure_lowercase_aliases(root: Path) -> int:
    """Create lowercase symlinks for headers/libs whose case differs on Linux filesystems."""
    added = 0
    for dirpath, _, filenames in os.walk(root):
        dp = Path(dirpath)
        existing = set(filenames)
        for fn in filenames:
            low = fn.lower()
            if low != fn and low not in existing:
                try:
                    os.symlink(fn, dp / low)
                    existing.add(low)
                    added += 1
                except FileExistsError:
                    pass
    return added


def write_vfs_overlay(root: Path) -> Path:
    """Generate a Clang RedirectingFileSystem VFS overlay with case-sensitive: false."""
    import json

    def build_node(d: Path) -> dict:
        contents = []
        for entry in sorted(d.iterdir(), key=lambda p: p.name):
            if entry.is_symlink():
                continue
            if entry.is_dir():
                contents.append(build_node(entry))
            elif entry.is_file():
                contents.append({
                    "type": "file",
                    "name": entry.name,
                    "external-contents": str(entry),
                })
        return {"type": "directory", "name": d.name, "contents": contents}

    roots = []
    for slot in ("wdk", "sdk"):
        inc = root / slot / "c" / "Include"
        if inc.is_dir():
            roots.append({
                "type": "directory",
                "name": str(inc),
                "contents": build_node(inc)["contents"],
            })
    vfs_path = root / "wdk_vfs.yaml"
    vfs = {"version": 0, "case-sensitive": False, "roots": roots}
    vfs_path.write_text(json.dumps(vfs, separators=(",", ":")), encoding="utf-8")
    return vfs_path


def main() -> int:
    vfs_path = OUT_DIR / "wdk_vfs.yaml"
    if STAMP.is_file() and vfs_path.is_file():
        print(f"[CACHE] WDK/SDK NuGet tree already ready at {OUT_DIR}")
        return 0

    OUT_DIR.mkdir(parents=True, exist_ok=True)
    for slot, pkg, ver in PACKAGES:
        dest = OUT_DIR / slot
        if (dest / ".ok").is_file():
            print(f"[CACHE] {pkg} {ver} already extracted")
            continue
        url = f"https://api.nuget.org/v3-flatcontainer/{pkg}/{ver}/{pkg}.{ver}.nupkg"
        print(f"[FETCH] {url} ...")
        req = urllib.request.Request(url, headers={"User-Agent": "bixi-woa-ci/1.0"})
        with urllib.request.urlopen(req, timeout=180) as resp:
            data = resp.read()
        print(f"        downloaded {len(data) / (1024 * 1024):.1f} MiB, extracting needed files...")
        count = 0
        with zipfile.ZipFile(io.BytesIO(data)) as zf:
            for info in zf.infolist():
                if not should_extract(slot, info.filename):
                    continue
                target = dest / info.filename
                target.parent.mkdir(parents=True, exist_ok=True)
                with zf.open(info) as src, open(target, "wb") as dst:
                    dst.write(src.read())
                count += 1
        aliases = ensure_lowercase_aliases(dest)
        (dest / ".ok").write_text(f"{pkg} {ver}\n", encoding="utf-8")
        print(f"        extracted {count} files (+{aliases} lowercase symlinks)")

    write_vfs_overlay(OUT_DIR)
    STAMP.write_text("ok\n", encoding="utf-8")
    print(f"[OK] WDK/SDK ARM64 ready at {OUT_DIR}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
