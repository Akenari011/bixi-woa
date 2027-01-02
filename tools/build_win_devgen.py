#!/usr/bin/env python3
"""Cross-compile and Authenticode-sign bixi_devgen.exe (Windows 11 ARM64 user-mode PnP helper).

Uses Clang + LLD against official Microsoft NuGet ARM64 SDK headers/libs in .work/wdk_nuget/,
and strictly audits for a non-empty ARM64 .reloc BaseRelocationTable required by Windows 11 ASLR.

SPDX-License-Identifier: BSD-2-Clause-Patent
"""

from __future__ import annotations

import argparse
import hashlib
import subprocess
from pathlib import Path

from build_win_driver import ensure_test_cert

REPO = Path(__file__).resolve().parent.parent
WDK_ROOT = REPO / ".work" / "wdk_nuget"
WORK_DIR = REPO / ".work" / "driver_build"
KIT = "10.0.26100.0"


def build_devgen(out_exe: Path) -> Path:
    sdk_inc = WDK_ROOT / "sdk" / "c" / "Include" / KIT
    um_libs = WDK_ROOT / "sdkarm64" / "c" / "um" / "arm64"
    vfs = WDK_ROOT / "wdk_vfs.yaml"
    if not (sdk_inc / "um").is_dir() or not (um_libs / "setupapi.lib").exists():
        raise RuntimeError(f"Windows ARM64 SDK not ready at {WDK_ROOT}; run python3 tools/fetch_wdk_nuget.py first")

    leaf_key, chain_pem, ca_pem, _, _ = ensure_test_cert()

    build_dir = WORK_DIR / "bixi_devgen"
    build_dir.mkdir(parents=True, exist_ok=True)
    obj = build_dir / "bixi_devgen.obj"
    unsigned_exe = build_dir / "bixi_devgen.unsigned.exe"

    src = REPO / "tools" / "win11" / "bixi_devgen.c"
    cflags = [
        "clang",
        "--target=aarch64-pc-windows-msvc",
        "-ivfsoverlay", str(vfs),
        "-fms-extensions",
        "-fms-compatibility",
        "-nostdinc",
        "-O2",
        "-c",
        "-ffreestanding",
        "-fno-builtin",
        "-fno-stack-protector",
        "-funwind-tables",
        "-D_ARM64_=1",
        "-DARM64=1",
        "-D_WIN64=1",
        "-DWIN32_LEAN_AND_MEAN=1",
        "-DNTDDI_VERSION=0x0A000010",
        "-D_WIN32_WINNT=0x0A00",
        "-isystem", str(WDK_ROOT / "wdk" / "c" / "Include" / KIT / "km" / "crt"),
        "-isystem", str(sdk_inc / "um"),
        "-isystem", str(sdk_inc / "shared"),
        "-Wno-unknown-pragmas",
        "-Wno-ignored-attributes",
        "-Wno-microsoft",
        "-Wno-pragma-pack",
        "-Wall",
        "-Wextra",
        "-o", str(obj),
        str(src),
    ]
    subprocess.run(cflags, check=True)

    link_cmd = [
        "lld-link",
        "/subsystem:console,10.0",
        "/machine:arm64",
        "/entry:MainEntry",
        "/include:BixiRelocAnchor",
        "/dynamicbase",
        "/fixed:no",
        "/nxcompat",
        "/nodefaultlib",
        "/release",
        f"/out:{unsigned_exe}",
        f"/libpath:{um_libs}",
        str(obj),
        "kernel32.lib",
        "setupapi.lib",
        "newdev.lib",
        "arm64rt.lib",
    ]
    subprocess.run(link_cmd, check=True)

    hdr = subprocess.check_output(["llvm-readobj", "--file-headers", "--sections", str(unsigned_exe)], text=True)
    for must in ("Arch: aarch64", "IMAGE_SUBSYSTEM_WINDOWS_CUI", "Name: .reloc", "Name: .pdata"):
        if must not in hdr:
            raise RuntimeError(f"PE audit failed for bixi_devgen.exe: missing {must}")
    if "BaseRelocationTableRVA: 0x0\n" in hdr or "BaseRelocationTableSize: 0x0\n" in hdr:
        raise RuntimeError("PE audit failed for bixi_devgen.exe: empty BaseRelocationTable")
    print("[AUDIT] bixi_devgen.unsigned.exe: PE32+ ARM64 CUI + .reloc + .pdata [PASS]")

    out_exe.parent.mkdir(parents=True, exist_ok=True)
    out_exe.unlink(missing_ok=True)
    subprocess.run(
        [
            "osslsigncode", "sign",
            "-certs", str(chain_pem),
            "-key", str(leaf_key),
            "-h", "sha256",
            "-time", "1704067200",
            "-n", "bixi-woa bixi_devgen",
            "-i", "https://github.com/Akenari011/bixi-woa",
            "-in", str(unsigned_exe),
            "-out", str(out_exe),
        ],
        check=True,
        stdout=subprocess.DEVNULL,
    )
    subprocess.run(
        ["osslsigncode", "verify", "-CAfile", str(ca_pem), "-in", str(out_exe)],
        check=True,
        stdout=subprocess.DEVNULL,
    )
    unsigned_exe.unlink(missing_ok=True)
    sha = hashlib.sha256(out_exe.read_bytes()).hexdigest()
    print(f"[UM BUILD OK] {out_exe} ({out_exe.stat().st_size} B | sha256={sha})")
    return out_exe


def main() -> int:
    ap = argparse.ArgumentParser(description="Build & sign ARM64 bixi_devgen.exe")
    ap.add_argument("--out", type=Path, default=WORK_DIR / "bixi_devgen" / "bixi_devgen.exe")
    args = ap.parse_args()
    build_devgen(args.out)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
