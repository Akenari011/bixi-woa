#!/usr/bin/env python3
"""Stage user-extracted Xiaomi MIX Flip 2 (bixi) stock UEFI DXEs and DTB into Mu-Silicium.

This script NEVER commits proprietary Qualcomm/Xiaomi binaries into the public repo.
It copies already-extracted stock bixi firmware from a local directory (or validates
an existing staging tree) into `.work/Mu-Silicium/Binaries/bixi/` and
`.work/Mu-Silicium/Resources/DTBs/bixi.dtb`.
"""

from __future__ import annotations

import argparse
import hashlib
import shutil
import sys
from pathlib import Path

REQUIRED_DRIVERS = [
    "QcomPkg/Drivers/EnvDxe/EnvDxe.inf",
    "QcomPkg/Drivers/QcomWDogDxe/QcomWDogDxe.inf",
    "QcomPkg/Drivers/SmemDxe/SmemDxe.inf",
    "QcomPkg/Drivers/UFSDxe/UFSDxe.inf",
    "QcomPkg/Drivers/PmicDxe/PmicDxe.inf",
    "QcomPkg/Drivers/ButtonsDxe/ButtonsDxe.inf",
    "QcomPkg/Drivers/UsbConfigDxe/UsbConfigDxe.inf",
    "QcomPkg/Drivers/XhciDxe/XhciDxe.inf",
]

REQUIRED_RAW = [
    "RawFiles/SecParti.cfg",
]


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def verify_staged(dest_bin: Path, dest_dtb: Path) -> bool:
    ok = True
    for rel in REQUIRED_DRIVERS + REQUIRED_RAW:
        p = dest_bin / rel
        if not p.is_file():
            print(f"[MISSING] {p}", file=sys.stderr)
            ok = False
    if not dest_dtb.is_file() or dest_dtb.stat().st_size < 4096:
        print(f"[MISSING/SMALL] {dest_dtb}", file=sys.stderr)
        ok = False
    return ok


def main() -> int:
    repo_root = Path(__file__).resolve().parent.parent
    default_mu = repo_root / ".work" / "Mu-Silicium"
    default_src = Path("/home/antigravity/edkii_tb522_work/mu_aloha_platforms/Platforms/PakalaPkg/Device/xiaomi-bixi")

    ap = argparse.ArgumentParser(description="Stage stock bixi DXEs & DTB into Mu-Silicium build tree.")
    ap.add_argument("--mu-root", type=Path, default=default_mu, help="Path to local Mu-Silicium checkout")
    ap.add_argument("--source", type=Path, default=default_src, help="Path to extracted xiaomi-bixi directory containing Binaries/ and DeviceTreeBlob/Android/android-bixi.dtb")
    ap.add_argument("--check", action="store_true", help="Only verify already staged firmware")
    args = ap.parse_args()

    dest_bin = args.mu_root / "Binaries" / "bixi"
    dest_dtb = args.mu_root / "Resources" / "DTBs" / "bixi.dtb"

    if args.check:
        if verify_staged(dest_bin, dest_dtb):
            print(f"[OK] bixi firmware verified in {dest_bin}")
            print(f"[OK] bixi DTB SHA-256: {sha256_file(dest_dtb)}")
            return 0
        return 1

    src_bin = args.source / "Binaries"
    src_dtb = args.source / "DeviceTreeBlob" / "Android" / "android-bixi.dtb"
    if not src_bin.is_dir():
        print(f"error: source Binaries directory not found: {src_bin}", file=sys.stderr)
        print("Extract stock bixi uefi_a/uefi_b DXEs first, then pass --source <dir>.", file=sys.stderr)
        return 1
    if not src_dtb.is_file():
        print(f"error: source Android DTB not found: {src_dtb}", file=sys.stderr)
        return 1

    if dest_bin.exists():
        shutil.rmtree(dest_bin)
    dest_bin.parent.mkdir(parents=True, exist_ok=True)
    shutil.copytree(src_bin, dest_bin)

    dest_dtb.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src_dtb, dest_dtb)

    if not verify_staged(dest_bin, dest_dtb):
        return 1

    inf_count = sum(1 for _ in dest_bin.rglob("*.inf"))
    ufs_efi = dest_bin / "QcomPkg/Drivers/UFSDxe/UFSDxe.efi"
    print(f"[OK] Staged {inf_count} stock bixi DXE INFs -> {dest_bin}")
    print(f"[OK] UFSDxe.efi SHA-256: {sha256_file(ufs_efi)}")
    print(f"[OK] bixi.dtb   SHA-256: {sha256_file(dest_dtb)} ({dest_dtb.stat().st_size} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
