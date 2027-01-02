#!/usr/bin/env python3
"""Cross-compile and test-sign Windows ARM64 WDK/KMDF/WiFiCx/WDDM kernel drivers on Linux.

Uses Clang + LLD against official Microsoft NuGet ARM64 WDK/SDK packages fetched into
.work/wdk_nuget/ (by tools/fetch_wdk_nuget.py), then Authenticode-signs the resulting
.sys and builds a signed .cat catalog using the shared bixi-woa test certificate.

SPDX-License-Identifier: BSD-2-Clause-Patent
"""

from __future__ import annotations

import argparse
import hashlib
import shutil
import subprocess
import sys
from pathlib import Path

from build_win_driver import ensure_test_cert
from make_cat import build_and_sign_catalog, cert_der_to_reg_blob, pe_authenticode_sha256

REPO = Path(__file__).resolve().parent.parent
COMMON_DIR = REPO / "drivers" / "common"
WDK_ROOT = REPO / ".work" / "wdk_nuget"
WORK_DIR = REPO / ".work" / "driver_build"

KIT = "10.0.26100.0"
KMDF = "1.33"
NETCX = "2.1"
NETCX_MBB = "2.0"
WIFICX = "1.0"
MBBCX = "1.0"


def audit_wdk_driver(sys_path: Path) -> None:
    hdr = subprocess.check_output(["llvm-readobj", "--file-headers", "--sections", str(sys_path)], text=True)
    for must in (
        "Arch: aarch64",
        "IMAGE_SUBSYSTEM_NATIVE",
        "IMAGE_DLL_CHARACTERISTICS_DYNAMIC_BASE",
        "IMAGE_DLL_CHARACTERISTICS_FORCE_INTEGRITY",
        "Name: .reloc",
        "Name: .pdata",
    ):
        if must not in hdr:
            raise RuntimeError(f"PE audit failed: missing '{must}' in {sys_path}")
    if "BaseRelocationTableRVA: 0x0\n" in hdr or "BaseRelocationTableSize: 0x0\n" in hdr:
        raise RuntimeError(f"PE audit failed: empty BaseRelocationTable in {sys_path}")
    print(f"[AUDIT] {sys_path.name}: PE32+ ARM64 + .reloc + .pdata + ForceIntegrity [PASS]")


def build_wdk_driver(
    driver_dir: Path,
    name: str,
    mode: str,
    hwids: list[str],
    extra_libs: list[str],
    extra_cat_files: list[Path],
    no_inf: bool,
    extra_defines: list[str],
    reloc_anchor: bool,
) -> Path:
    wdk = WDK_ROOT / "wdk" / "c"
    sdk = WDK_ROOT / "sdk" / "c" / "Include" / KIT
    sdkarm64 = WDK_ROOT / "sdkarm64" / "c" / "um" / "arm64"
    if not (wdk / "Include" / KIT / "km").is_dir():
        raise RuntimeError(f"WDK not ready at {WDK_ROOT}; run python3 tools/fetch_wdk_nuget.py first")

    out_dir = WORK_DIR / name
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    leaf_key, chain_pem, ca_pem, ca_der, leaf_der = ensure_test_cert()

    srcs = sorted(p for p in driver_dir.glob("*.c") if p.name != "stub.c")
    if not srcs:
        raise RuntimeError(f"No .c sources found in {driver_dir}")

    vfs = WDK_ROOT / "wdk_vfs.yaml"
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
        "-funwind-tables",
        "-mstrict-align",
        "-D_ARM64_=1",
        "-DARM64=1",
        "-D_WIN64=1",
        "-DNTDDI_VERSION=0x0A000010",
        "-D_WIN32_WINNT=0x0A00",
        "-DPOOL_NX_OPTIN=1",
        "-isystem", str(wdk / "Include" / KIT / "km"),
        "-isystem", str(wdk / "Include" / KIT / "km" / "crt"),
        "-isystem", str(sdk / "shared"),
        "-isystem", str(sdk / "km"),
        "-isystem", str(wdk / "Include" / KIT / "shared"),
        f"-I{driver_dir}",
        f"-I{COMMON_DIR}",
        "-Wno-unknown-pragmas",
        "-Wno-ignored-attributes",
        "-Wno-microsoft",
        "-Wno-pragma-pack",
        "-Wno-ignored-pragma-intrinsic",
    ]
    if mode in ("kmdf", "netcx", "wificx", "mbbcx"):
        cflags += [
            "-DKMDF_VERSION_MAJOR=1",
            "-DKMDF_VERSION_MINOR=33",
            "-isystem", str(wdk / "Include" / "wdf" / "kmdf" / KMDF),
        ]
    if mode in ("netcx", "wificx"):
        cflags += [
            "-isystem", str(sdk / "shared" / "netcx" / "shared" / "1.0"),
            "-isystem", str(wdk / "Include" / KIT / "km" / "netcx" / "kmdf" / "adapter" / NETCX),
        ]
    if mode == "wificx":
        cflags += [
            "-isystem", str(wdk / "Include" / KIT / "km" / "wificx" / WIFICX),
        ]
    if mode == "mbbcx":
        cflags += [
            "-isystem", str(sdk / "shared" / "netcx" / "shared" / "1.0"),
            "-isystem", str(wdk / "Include" / KIT / "km" / "netcx" / "kmdf" / "adapter" / NETCX_MBB),
            "-isystem", str(wdk / "Include" / KIT / "km" / "mbbcx" / MBBCX),
        ]
    if mode in ("wdm", "wddm"):
        cflags += ["-fno-stack-protector"]
    for d in extra_defines:
        cflags.append(f"-D{d}")

    objs: list[Path] = []
    for src in srcs:
        obj = out_dir / (src.stem + ".obj")
        cmd = cflags + ["-Wall", "-Wextra", "-Wno-unused-function", "-o", str(obj), str(src)]
        subprocess.run(cmd, check=True)
        objs.append(obj)

    if mode in ("wdm", "wddm"):
        loadcfg_obj = out_dir / "bixi_loadcfg.obj"
        lc_cmd = cflags + (["-DGS_LIB"] if mode == "wddm" else []) + ["-o", str(loadcfg_obj), str(COMMON_DIR / "bixi_loadcfg.c")]
        subprocess.run(lc_cmd, check=True)
        objs.append(loadcfg_obj)

    unsigned_sys = out_dir / f"{name}.unsigned.sys"
    signed_sys = out_dir / f"{name}.sys"

    entry = "FxDriverEntry" if mode in ("kmdf", "netcx", "wificx", "mbbcx") else "DriverEntry"
    link_cmd = [
        "lld-link",
        "/driver",
        "/subsystem:native,10.0",
        "/dynamicbase",
        "/fixed:no",
        "/integritycheck",
        "/machine:arm64",
        f"/entry:{entry}",
        "/nodefaultlib",
        "/release",
        "/version:10.0",
        "/tsaware:no",
        f"/out:{unsigned_sys}",
        f"/libpath:{wdk / 'Lib' / KIT / 'km' / 'ARM64'}",
    ]
    if reloc_anchor:
        link_cmd.append("/include:NxRelocAnchor")
    if mode in ("kmdf", "netcx", "wificx", "mbbcx"):
        link_cmd += [
            "/include:_load_config_used",
            "/guard:cf",
            f"/libpath:{wdk / 'Lib' / 'wdf' / 'kmdf' / 'ARM64' / KMDF}",
        ]
    if mode in ("netcx", "wificx"):
        link_cmd += [
            f"/libpath:{wdk / 'Lib' / KIT / 'km' / 'ARM64' / 'netcx' / 'kmdf' / 'adapter' / NETCX}",
        ]
    if mode == "wificx":
        link_cmd += [
            f"/libpath:{wdk / 'Lib' / KIT / 'km' / 'ARM64' / 'wificx' / WIFICX}",
        ]
    if mode == "mbbcx":
        link_cmd += [
            "/include:_NetAdapterCx_BIND_INFO",
            "/include:_MbbCx_BIND_INFO",
            f"/libpath:{wdk / 'Lib' / KIT / 'km' / 'ARM64' / 'netcx' / 'kmdf' / 'adapter' / NETCX_MBB}",
            f"/libpath:{wdk / 'Lib' / KIT / 'km' / 'ARM64' / 'mbbcx' / MBBCX}",
        ]

    link_cmd += [str(o) for o in objs]

    if mode == "kmdf":
        link_cmd += ["wdfdriverentry.lib", "wdfldr.lib", "bufferoverflowfastfailk.lib", "ntoskrnl.lib", "hal.lib"]
    elif mode == "netcx":
        link_cmd += [
            "wdfdriverentry.lib", "wdfldr.lib", "netadaptercxstub.lib",
            "bufferoverflowfastfailk.lib", "ntstrsafe.lib", "ntoskrnl.lib", "hal.lib", "ndis.lib",
        ]
    elif mode == "wificx":
        link_cmd += [
            "wdfdriverentry.lib", "wdfldr.lib", "netadaptercxstub.lib", "wificxstub.lib",
            "bufferoverflowfastfailk.lib", "ntoskrnl.lib", "hal.lib", "ndis.lib",
        ]
    elif mode == "mbbcx":
        link_cmd += [
            "wdfdriverentry.lib", "wdfldr.lib", "netadaptercxstub.lib", "mbbcxstub.lib",
            "bufferoverflowfastfailk.lib", "ntstrsafe.lib", "ntoskrnl.lib", "hal.lib", "ndis.lib",
        ]
    elif mode == "wdm":
        link_cmd += ["ntoskrnl.lib", "hal.lib"]
    elif mode == "wddm":
        link_cmd += [
            "displib.lib", "ntstrsafe.lib", "bufferoverflowfastfailk.lib",
            str(sdkarm64 / "arm64rt.lib"), "ntoskrnl.lib", "hal.lib",
        ]

    link_cmd += extra_libs
    subprocess.run(link_cmd, check=True)
    audit_wdk_driver(unsigned_sys)

    subprocess.run(
        [
            "osslsigncode", "sign",
            "-certs", str(chain_pem),
            "-key", str(leaf_key),
            "-h", "sha256",
            "-time", "1704067200",
            "-n", f"bixi-woa {name}",
            "-i", "https://github.com/Akenari011/bixi-woa",
            "-in", str(unsigned_sys),
            "-out", str(signed_sys),
        ],
        check=True,
        stdout=subprocess.DEVNULL,
    )
    subprocess.run(
        ["osslsigncode", "verify", "-CAfile", str(ca_pem), "-in", str(signed_sys)],
        check=True,
        stdout=subprocess.DEVNULL,
    )
    unsigned_sys.unlink()

    if not no_inf:
        inf_src = driver_dir / f"{name}.inf"
        inf_dst = out_dir / f"{name}.inf"
        shutil.copy2(inf_src, inf_dst)
        cat_files: list[tuple[Path, bool]] = [(signed_sys, True), (inf_dst, False)]
        for ef in extra_cat_files:
            dst = out_dir / ef.name
            shutil.copy2(ef, dst)
            is_pe = ef.suffix.lower() in (".dll", ".sys", ".exe")
            cat_files.append((dst, is_pe))
        cat_dst = out_dir / f"{name}.cat"
        build_and_sign_catalog(
            files=cat_files,
            hwids=hwids,
            cert_pem=chain_pem,
            key_pem=leaf_key,
            out_cat=cat_dst,
            ca_cert_pem=ca_pem,
        )

    pe_hash = pe_authenticode_sha256(signed_sys).hex()
    sys_sha = hashlib.sha256(signed_sys.read_bytes()).hexdigest()
    print(f"[WDK BUILD OK] {out_dir}")
    print(f"  {signed_sys.name}: {signed_sys.stat().st_size} B | sha256={sys_sha} | authenticode={pe_hash}")
    return out_dir


def main() -> int:
    ap = argparse.ArgumentParser(description="Build & sign ARM64 WDK/KMDF/NetAdapterCx/WiFiCx/MBBCx/WDDM driver")
    ap.add_argument("--driver", required=True, help="Subdirectory under drivers/")
    ap.add_argument("--name", required=True, help="Output driver basename")
    ap.add_argument("--mode", required=True, choices=("kmdf", "netcx", "wificx", "mbbcx", "wdm", "wddm"))
    ap.add_argument("--hwid", action="append", default=[], help="Target hardware ID(s) for .cat")
    ap.add_argument("--lib", action="append", default=[], help="Extra link libraries (e.g. cng.lib)")
    ap.add_argument("--extra-file", action="append", default=[], help="Extra files to bundle & catalog")
    ap.add_argument("--define", action="append", default=[], help="Extra preprocessor defines")
    ap.add_argument("--no-inf", action="store_true", help="Build standalone kernel service .sys without .inf/.cat")
    ap.add_argument("--no-reloc-anchor", action="store_true", help="Do not pass /include:NxRelocAnchor")
    args = ap.parse_args()

    drv_dir = REPO / "drivers" / args.driver
    if not drv_dir.is_dir():
        print(f"[ERROR] Driver directory not found: {drv_dir}", file=sys.stderr)
        return 1
    build_wdk_driver(
        driver_dir=drv_dir,
        name=args.name,
        mode=args.mode,
        hwids=args.hwid or [rf"ROOT\{args.name.upper()}"],
        extra_libs=args.lib,
        extra_cat_files=[Path(p) for p in args.extra_file],
        no_inf=args.no_inf,
        extra_defines=args.define,
        reloc_anchor=not args.no_reloc_anchor,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
