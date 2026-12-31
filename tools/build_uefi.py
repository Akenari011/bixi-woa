#!/usr/bin/env python3
"""Overlay bixiPkg onto local Mu-Silicium, validate ACPI with iasl, and build Mu-bixi.img."""

from __future__ import annotations

import argparse
import hashlib
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path


def run(cmd: list[str], cwd: Path, env: dict[str, str] | None = None) -> None:
    print("+", " ".join(cmd), flush=True)
    subprocess.run(cmd, cwd=cwd, env=env, check=True)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def verify_boot_img(img_path: Path) -> None:
    data = img_path.read_bytes()
    if data[:8] != b"ANDROID!":
        raise RuntimeError(f"{img_path}: invalid Android boot image magic {data[:8]!r}")
    kernel_sz, ramdisk_sz, os_ver, header_sz = struct.unpack_from("<4I", data, 8)
    header_ver = struct.unpack_from("<I", data, 40)[0]
    print(f"[BOOTIMG] {img_path.name}: size={len(data)} bytes, header_v={header_ver}, "
          f"kernel={kernel_sz} bytes, ramdisk={ramdisk_sz} bytes, header_sz={header_sz}")
    if header_ver != 4 or kernel_sz < 65536:
        raise RuntimeError(f"{img_path}: unexpected header_v={header_ver} or kernel_sz={kernel_sz}")


def main() -> int:
    repo_root = Path(__file__).resolve().parent.parent
    mu_root = repo_root / ".work" / "Mu-Silicium"
    venv_bin = repo_root / ".work" / "venv" / "bin"
    out_dir = repo_root / "out"

    ap = argparse.ArgumentParser(description="Build Xiaomi MIX Flip 2 (bixi) Mu-Silicium UEFI image.")
    ap.add_argument("-r", "--release", choices=["RELEASE", "DEBUG"], default="RELEASE")
    ap.add_argument("--skip-acpi-check", action="store_true")
    ap.add_argument("--clean", action="store_true")
    args = ap.parse_args()

    if not (mu_root / "build_uefi.py").is_file():
        print(f"error: Mu-Silicium checkout not found at {mu_root}", file=sys.stderr)
        return 1

    # 1. Pre-flight ACPI compile check using host iasl
    dsdt_asl = repo_root / "uefi/Platforms/Xiaomi/bixiPkg/Acpi/Dsdt.asl"
    if not args.skip_acpi_check:
        iasl = shutil.which("iasl")
        if not iasl:
            print("error: iasl not installed on PATH", file=sys.stderr)
            return 1
        tmp_aml_prefix = repo_root / ".work" / "dsdt_check"
        run([iasl, "-tc", "-ve", "-p", str(tmp_aml_prefix), str(dsdt_asl)], cwd=repo_root)
        aml_file = Path(str(tmp_aml_prefix) + ".aml")
        print(f"[OK] iasl preflight passed: {aml_file.name} ({aml_file.stat().st_size} bytes)")

    # 2. Overlay clean bixiPkg & bixi.toml into Mu-Silicium
    dst_pkg = mu_root / "Platforms/Xiaomi/bixiPkg"
    if dst_pkg.exists():
        shutil.rmtree(dst_pkg)
    shutil.copytree(repo_root / "uefi/Platforms/Xiaomi/bixiPkg", dst_pkg)

    dst_toml = mu_root / "Resources/Configs/bixi.toml"
    dst_toml.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(repo_root / "uefi/Resources/Configs/bixi.toml", dst_toml)

    # 3. Verify stock firmware is staged
    py = str(venv_bin / "python3") if (venv_bin / "python3").is_file() else sys.executable
    run([py, str(repo_root / "tools/stage_bixi_firmware.py"), "--check", "--mu-root", str(mu_root)], cwd=repo_root)

    # 4. Invoke Mu-Silicium build_uefi.py
    env = os.environ.copy()
    if venv_bin.is_dir():
        env["PATH"] = f"{venv_bin}:{env.get('PATH', '')}"

    cmd = [py, "build_uefi.py", "-d", "bixi", "-r", args.release]
    if args.clean:
        cmd.append("-c")
    run(cmd, cwd=mu_root, env=env)

    # 5. Collect and verify output image
    built_img = mu_root / "Mu-bixi.img"
    built_fd = mu_root / f"Build/bixiPkg/{args.release}_CLANGPDB/FV/SILICIUM_UEFI.fd"
    if not built_img.is_file():
        print(f"error: expected output image not found: {built_img}", file=sys.stderr)
        return 1

    out_dir.mkdir(parents=True, exist_ok=True)
    final_img = out_dir / f"Mu-bixi-{args.release.lower()}.img"
    shutil.copy2(built_img, final_img)
    verify_boot_img(final_img)

    print(f"[OK] Output image : {final_img}")
    print(f"[OK] Image SHA-256: {sha256_file(final_img)}")
    if built_fd.is_file():
        print(f"[OK] UEFI FD size : {built_fd.stat().st_size} bytes (SHA-256: {sha256_file(built_fd)})")

    for src_name, out_name in [
        ("BixiStage1Diag.efi", "BixiStage1Diag.efi"),
        ("BixiWoaLoader.efi", "BixiWoaLoader.efi"),
        ("BixiOtgProbe.efi", "BixiOtgProbe.efi"),
    ]:
        efi_src = mu_root / f"Build/bixiPkg/{args.release}_CLANGPDB/AARCH64/{src_name}"
        if efi_src.is_file():
            efi_dst = out_dir / out_name
            shutil.copy2(efi_src, efi_dst)
            pe = efi_dst.read_bytes()
            if pe[:2] != b"MZ":
                raise RuntimeError(f"{out_name} missing MZ header")
            pe_off = struct.unpack_from("<I", pe, 0x3C)[0]
            mach = struct.unpack_from("<H", pe, pe_off + 4)[0]
            if pe[pe_off:pe_off+4] != b"PE\0\0" or mach != 0xAA64:
                raise RuntimeError(f"{out_name} invalid PE/AArch64 header (machine=0x{mach:04x})")
            print(f"[OK] Chainload EFI: {efi_dst} ({len(pe)} bytes, AArch64 PE/COFF, SHA-256: {sha256_file(efi_dst)})")
    # Default BOOTAA64.EFI points to latest Stage 2 loader if built
    loader_dst = out_dir / "BixiWoaLoader.efi"
    if loader_dst.is_file():
        shutil.copy2(loader_dst, out_dir / "BOOTAA64.EFI")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
