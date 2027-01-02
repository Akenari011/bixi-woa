#!/usr/bin/env python3
"""Build bixi-tuned Adreno 830 User-Mode Graphics DLLs (nxd3d ARM64X + x86) & stage open-source UMD bundle.

Runs in GitHub Actions (ubuntu-24.04) with .work/gpu_umd_cache cached via actions/cache:
  1. Downloads & caches official llvm-mingw (20261215 UCRT), upstream AGPL-3.0 nxd3d source
     (devnotcc/nx789j-woa v2027.01.02), and open-source Mesa Turnip/Zink/vkd3d-proton binaries.
  2. Patches nxd3d/nxtag.h for Xiaomi MIX Flip 2 (bixi) 1224x2912 inner OLED (pitch 4896)
     and archives the patched source as bixi-nxd3d-source.tar.xz for AGPL-3.0 compliance.
  3. Cross-compiles nxd3d.dll (ARM64X hybrid for ARM64 + x64) and nxd3d32.dll (i686 x86).
  4. Stages nxvk*.dll, nxicd*.dll, nxgl*.dll, nxd3d*.dll, and licences/ into .work/gpu_umd_out/.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import shutil
import subprocess
import tarfile
import urllib.request
import zipfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
CACHE_DIR = REPO / ".work" / "gpu_umd_cache"
BUILD_DIR = REPO / ".work" / "gpu_umd_build"
OUT_DIR = REPO / ".work" / "gpu_umd_out"

LLVM_MINGW_VER = "20261215"
LLVM_MINGW_NAME = f"llvm-mingw-{LLVM_MINGW_VER}-ucrt-ubuntu-22.04-x86_64"
LLVM_MINGW_URL = f"https://github.com/mstorsjo/llvm-mingw/releases/download/{LLVM_MINGW_VER}/{LLVM_MINGW_NAME}.tar.xz"

NX_TAG = "v2027.01.02"
NX_D3D_SRC_URL = f"https://github.com/devnotcc/nx789j-woa/releases/download/{NX_TAG}/nxd3d-source-2027.01.02.tar.xz"
NX_GFX_ZIP_URL = f"https://github.com/devnotcc/nx789j-woa/releases/download/{NX_TAG}/nx789j-woa-graphics-2027.01.02.zip"


def download_cached(url: str, dest: Path) -> Path:
    if dest.is_file() and dest.stat().st_size > 1024:
        print(f"[CACHE] {dest.name} ({dest.stat().st_size // 1024} KiB)")
        return dest
    dest.parent.mkdir(parents=True, exist_ok=True)
    tmp = dest.with_suffix(dest.suffix + ".tmp")
    print(f"[FETCH] {url} ...")
    req = urllib.request.Request(url, headers={"User-Agent": "bixi-woa-ci/1.0"})
    with urllib.request.urlopen(req, timeout=300) as resp, open(tmp, "wb") as f:
        shutil.copyfileobj(resp, f)
    tmp.replace(dest)
    print(f"        saved {dest.name} ({dest.stat().st_size / (1024 * 1024):.1f} MiB)")
    return dest


def ensure_llvm_mingw() -> Path:
    tc_dir = CACHE_DIR / LLVM_MINGW_NAME
    if (tc_dir / "bin" / "aarch64-w64-mingw32-clang++").is_file():
        print(f"[CACHE] llvm-mingw ready at {tc_dir}")
        return tc_dir / "bin"
    tb = download_cached(LLVM_MINGW_URL, CACHE_DIR / f"{LLVM_MINGW_NAME}.tar.xz")
    print(f"[EXTRACT] {tb.name} ...")
    subprocess.run(["tar", "-xf", str(tb), "-C", str(CACHE_DIR)], check=True)
    assert (tc_dir / "bin" / "aarch64-w64-mingw32-clang++").is_file()
    return tc_dir / "bin"


def stage_winddk_headers(winddk_dir: Path) -> None:
    """Populate nxd3d/include/winddk/ from cached NuGet WDK/SDK (.work/wdk_nuget)."""
    wdk_root = REPO / ".work" / "wdk_nuget"
    if not wdk_root.is_dir():
        raise RuntimeError(f"WDK not ready at {wdk_root}; run tools/fetch_wdk_nuget.py first")

    search_dirs = [
        wdk_root / "wdk" / "c" / "Include" / "10.0.26100.0" / "um",
        wdk_root / "wdk" / "c" / "Include" / "10.0.26100.0" / "shared",
        wdk_root / "wdk" / "c" / "Include" / "10.0.26100.0" / "km",
        wdk_root / "sdk" / "c" / "Include" / "10.0.26100.0" / "um",
        wdk_root / "sdk" / "c" / "Include" / "10.0.26100.0" / "shared",
    ]
    index: dict[str, Path] = {}
    for d in search_dirs:
        if d.is_dir():
            for p in d.iterdir():
                if p.is_file():
                    index.setdefault(p.name.lower(), p)

    want_headers = [
        ("d3d10TokenizedProgramFormat.hpp", ["d3d10TokenizedProgramFormat.hpp", "d3d10tokenizedprogramformat.hpp"]),
        ("d3d10umddi.h", ["d3d10umddi.h"]),
        ("d3d11TokenizedProgramFormat.hpp", ["d3d11TokenizedProgramFormat.hpp", "d3d11tokenizedprogramformat.hpp"]),
        ("d3d12TokenizedProgramFormat.hpp", ["d3d12TokenizedProgramFormat.hpp", "d3d12tokenizedprogramformat.hpp"]),
        ("d3dkmddi.h", ["d3dkmddi.h"]),
        ("d3dkmdt.h", ["d3dkmdt.h"]),
        ("d3dkmthk.h", ["d3dkmthk.h"]),
        ("d3dukmdt.h", ["d3dukmdt.h"]),
        ("d3dumddi.h", ["d3dumddi.h"]),
        ("dxgiddi.h", ["dxgiddi.h"]),
        ("dxgiformat.h", ["dxgiformat.h"]),
        ("dxgitype.h", ["dxgitype.h"]),
        ("dxmini.h", ["dxmini.h"]),
        ("wmidata.h", ["wmidata.h"]),
    ]
    winddk_dir.mkdir(parents=True, exist_ok=True)
    for canonical, aliases in want_headers:
        src = index.get(canonical.lower())
        if not src:
            raise RuntimeError(f"Missing WDK/SDK header in {wdk_root}: {canonical}")
        data = src.read_bytes()
        if canonical.lower() == "d3dkmddi.h":
            guard = (
                b"#if !defined(_NTDEF_) && !defined(_NTSECAPI_)\n"
                b"typedef struct _UNICODE_STRING UNICODE_STRING, *PUNICODE_STRING;\n"
                b"#endif\n"
            )
            if b"typedef struct _UNICODE_STRING UNICODE_STRING" not in data:
                data = guard + data
        for alias in aliases:
            (winddk_dir / alias).write_bytes(data)
    print(f"[WDK] Staged {len(want_headers)} WDK/SDK headers into {winddk_dir}")


def build_nxd3d(mingw_bin: Path, src_tar: Path) -> tuple[Path, Path, Path]:
    nxd3d_dir = BUILD_DIR / "nxd3d"
    if nxd3d_dir.exists():
        shutil.rmtree(nxd3d_dir)
    BUILD_DIR.mkdir(parents=True, exist_ok=True)
    subprocess.run(["tar", "-xf", str(src_tar), "-C", str(BUILD_DIR)], check=True)
    assert (nxd3d_dir / "Makefile").is_file()

    # Patch nxtag.h for Xiaomi MIX Flip 2 (bixi) 1224x2912 inner OLED (pitch 4896)
    nxtag = nxd3d_dir / "nxtag.h"
    txt = nxtag.read_text(encoding="utf-8")
    for old, new in (
        ("#define NX_SLOT_W        1216u", "#define NX_SLOT_W        1224u"),
        ("#define NX_SLOT_H        2688u", "#define NX_SLOT_H        2912u"),
        ("#define NX_SLOT_PITCH    4864u", "#define NX_SLOT_PITCH    4896u"),
    ):
        assert old in txt, f"Expected {old} in nxd3d/nxtag.h"
        txt = txt.replace(old, new, 1)
    nxtag.write_text(txt, encoding="utf-8")
    print("[PATCH] nxd3d/nxtag.h updated for bixi 1224x2912 (pitch 4896)")

    # Publish patched AGPL-3.0 source tarball alongside release binaries (WITHOUT Microsoft WDK headers)
    patched_src = OUT_DIR / "bixi-nxd3d-source.tar.xz"
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    subprocess.run(["tar", "-cJf", str(patched_src), "-C", str(BUILD_DIR), "nxd3d"], check=True)

    # Populate nxd3d/include/winddk/ from cached NuGet WDK/SDK (.work/wdk_nuget)
    stage_winddk_headers(nxd3d_dir / "include" / "winddk")

    env = os.environ.copy()
    env["PATH"] = f"{mingw_bin}:{env['PATH']}"
    jobs = str(os.cpu_count() or 4)

    # 1. Build ARM64 objects + static DXVK/triton libs
    print(f"[BUILD] nxd3d ARM64 (-j{jobs})...")
    subprocess.run(["make", f"-j{jobs}"], cwd=nxd3d_dir, env=env, check=True)

    # 2. Build ARM64EC objects + static libs for hybrid ARM64X nxd3d.dll (runs ARM64 & x64 apps)
    print(f"[BUILD] nxd3d ARM64EC (-j{jobs})...")
    subprocess.run(
        ["make", f"-j{jobs}", "PREFIX=arm64ec-w64-mingw32", "BUILD_DIR=build-ec"],
        cwd=nxd3d_dir,
        env=env,
        check=True,
    )

    objs = [
        "adapter.o", "device.o", "dxgi.o", "resource.o", "nxvk.o", "dxvk.o", "nine.o",
        "dxvk-d3d9.a", "dxvk-d3d11.a", "dxvk-dxgi.a", "dxvk.a", "triton.a",
    ]
    bx = nxd3d_dir / "build-x"
    bx.mkdir(exist_ok=True)
    link_cmd = [
        "aarch64-w64-mingw32-clang++", "-marm64x", "-shared",
        "-o", str(bx / "nxd3d.dll"),
        *[f"build/{o}" for o in objs],
        *[f"build-ec/{o}" for o in objs],
        "nxd3d.def",
        "-static", "-static-libgcc", "-static-libstdc++",
        "-Wl,--gc-sections", "-lversion", "-lgdi32", "-lsetupapi",
    ]
    subprocess.run(link_cmd, cwd=nxd3d_dir, env=env, check=True)
    out_d3d64 = OUT_DIR / "nxd3d.dll"
    subprocess.run(
        ["aarch64-w64-mingw32-strip", "--strip-debug", "--strip-unneeded", "-o", str(out_d3d64), str(bx / "nxd3d.dll")],
        env=env,
        check=True,
    )

    # 3. Build 32-bit x86 nxd3d32.dll (for 32-bit x86 apps/games)
    print(f"[BUILD] nxd3d32 i686 (-j{jobs})...")
    subprocess.run(
        [
            "make", f"-j{jobs}",
            "PREFIX=i686-w64-mingw32",
            "BUILD_DIR=build-x86",
            "LTO=-msse2 -mfpmath=sse -mstackrealign",
        ],
        cwd=nxd3d_dir,
        env=env,
        check=True,
    )
    out_d3d32 = OUT_DIR / "nxd3d32.dll"
    subprocess.run(
        ["llvm-strip", "-o", str(out_d3d32), str(nxd3d_dir / "build-x86" / "dist" / "nxd3d.dll")],
        env=env,
        check=True,
    )
    print(f"[OK] nxd3d.dll (ARM64X) = {out_d3d64.stat().st_size} B | nxd3d32.dll (x86) = {out_d3d32.stat().st_size} B")
    return out_d3d64, out_d3d32, patched_src


def stage_open_source_vk_gl(gfx_zip: Path) -> None:
    """Extract resolution-independent MIT Mesa Turnip/Zink DLLs & open-source licences."""
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    lic_dir = OUT_DIR / "licences"
    lic_dir.mkdir(exist_ok=True)

    want_disp = {"nxvk.dll", "nxvk64.dll", "nxvk32.dll", "nxgl.dll", "nxgl32.dll"}
    want_vk = {"nxicd.dll", "nxicd32.dll"}

    with zipfile.ZipFile(gfx_zip) as zf:
        for info in zf.infolist():
            norm = info.filename.replace("\\", "/")
            base = Path(norm).name
            if "/nxdisp/" in norm and base in want_disp:
                (OUT_DIR / base).write_bytes(zf.read(info))
            elif "/vulkan/" in norm and base in want_vk:
                (OUT_DIR / base).write_bytes(zf.read(info))
            elif "/licences/" in norm and base.endswith(".txt"):
                (lic_dir / base).write_bytes(zf.read(info))

    for req in (*want_disp, *want_vk):
        p = OUT_DIR / req
        assert p.is_file() and p.stat().st_size > 1024, f"Missing staged DLL: {req}"
    print("[OK] Staged open-source Mesa Turnip (nxvk*/nxicd*) + Zink (nxgl*) + licences/")


def main() -> int:
    expected = (
        "nxd3d.dll", "nxd3d32.dll", "nxvk.dll", "nxvk64.dll", "nxvk32.dll",
        "nxgl.dll", "nxgl32.dll", "nxicd.dll", "nxicd32.dll",
        "bixi-nxd3d-source.tar.xz", "bixi-gpu-vk-icd.tar.gz",
    )
    if all((OUT_DIR / f).is_file() and (OUT_DIR / f).stat().st_size > 1024 for f in expected) and (OUT_DIR / "licences").is_dir():
        print(f"[CACHE] Reusing prebuilt bixi 1224x2912 GPU UMD bundle in {OUT_DIR}")
        return 0

    mingw_bin = ensure_llvm_mingw()
    src_tar = download_cached(NX_D3D_SRC_URL, CACHE_DIR / "nxd3d-source-2027.01.02.tar.xz")
    gfx_zip = download_cached(NX_GFX_ZIP_URL, CACHE_DIR / "nx789j-woa-graphics-2027.01.02.zip")

    build_nxd3d(mingw_bin, src_tar)
    stage_open_source_vk_gl(gfx_zip)

    # Create compact tarball of Vulkan ICDs + licences for on-phone staging
    vk_bundle = OUT_DIR / "bixi-gpu-vk-icd.tar.gz"
    with tarfile.open(vk_bundle, "w:gz") as tf:
        for name in ("nxicd.dll", "nxicd32.dll", "nxvk.dll", "nxvk64.dll", "nxvk32.dll"):
            tf.add(OUT_DIR / name, arcname=name)
        for lic in sorted((OUT_DIR / "licences").glob("*.txt")):
            tf.add(lic, arcname=f"licences/{lic.name}")
    print(f"[OK] Packed {vk_bundle.name} ({vk_bundle.stat().st_size / (1024 * 1024):.1f} MiB)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
