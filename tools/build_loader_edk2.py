#!/usr/bin/env python3
"""Standalone open-source EDK2 builder for bixi-woa UEFI applications.

Builds BixiWoaLoader.efi (and optional diagnostic apps) against upstream
tianocore/edk2 MdePkg + MdeModulePkg with ZERO proprietary Qualcomm DXEs.

SPDX-License-Identifier: BSD-2-Clause-Patent
"""

from __future__ import annotations

import hashlib
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

STANDALONE_DSC = """\
[Defines]
  PLATFORM_NAME                  = BixiApps
  PLATFORM_GUID                  = B1C1A995-2505-4F12-9B1C-5849414F4D49
  PLATFORM_VERSION               = 0.3
  DSC_SPECIFICATION              = 0x00010005
  OUTPUT_DIRECTORY               = Build/BixiApps
  SUPPORTED_ARCHITECTURES        = AARCH64
  BUILD_TARGETS                  = RELEASE|DEBUG
  SKUID_IDENTIFIER               = DEFAULT

[BuildOptions]
  GCC:*_*_AARCH64_CC_FLAGS = -fno-stack-protector -Wno-error=unused-but-set-variable

!include MdePkg/MdeLibs.dsc.inc

[LibraryClasses]
  NULL|ArmPkg/Library/CompilerIntrinsicsLib/CompilerIntrinsicsLib.inf
  BaseLib|MdePkg/Library/BaseLib/BaseLib.inf
  BaseMemoryLib|MdePkg/Library/BaseMemoryLib/BaseMemoryLib.inf
  DebugLib|MdePkg/Library/BaseDebugLibNull/BaseDebugLibNull.inf
  DebugPrintErrorLevelLib|MdePkg/Library/BaseDebugPrintErrorLevelLib/BaseDebugPrintErrorLevelLib.inf
  DevicePathLib|MdePkg/Library/UefiDevicePathLib/UefiDevicePathLib.inf
  MemoryAllocationLib|MdePkg/Library/UefiMemoryAllocationLib/UefiMemoryAllocationLib.inf
  PcdLib|MdePkg/Library/BasePcdLibNull/BasePcdLibNull.inf
  PrintLib|MdePkg/Library/BasePrintLib/BasePrintLib.inf
  RegisterFilterLib|MdePkg/Library/RegisterFilterLibNull/RegisterFilterLibNull.inf
  UefiApplicationEntryPoint|MdePkg/Library/UefiApplicationEntryPoint/UefiApplicationEntryPoint.inf
  UefiBootServicesTableLib|MdePkg/Library/UefiBootServicesTableLib/UefiBootServicesTableLib.inf
  UefiLib|MdePkg/Library/UefiLib/UefiLib.inf
  UefiRuntimeServicesTableLib|MdePkg/Library/UefiRuntimeServicesTableLib/UefiRuntimeServicesTableLib.inf

[Components]
  bixiPkg/Applications/BixiWoaLoader/BixiWoaLoader.inf
  bixiPkg/Applications/BixiStage1Diag/BixiStage1Diag.inf
  bixiPkg/Applications/BixiOtgProbe/BixiOtgProbe.inf
"""


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def verify_efi_pe(efi_path: Path) -> None:
    pe = efi_path.read_bytes()
    if pe[:2] != b"MZ":
        raise RuntimeError(f"{efi_path.name}: missing MZ header")
    pe_off = struct.unpack_from("<I", pe, 0x3C)[0]
    mach = struct.unpack_from("<H", pe, pe_off + 4)[0]
    if pe[pe_off : pe_off + 4] != b"PE\0\0" or mach != 0xAA64:
        raise RuntimeError(f"{efi_path.name}: invalid PE32+ AArch64 header (machine=0x{mach:04x})")


def main() -> int:
    repo = Path(__file__).resolve().parent.parent
    edk2_dir = repo / ".work" / "edk2"
    ws_dir = repo / ".work" / "edk2_ws"
    out_dir = repo / "out"

    if not (edk2_dir / "edksetup.sh").is_file():
        edk2_dir.parent.mkdir(parents=True, exist_ok=True)
        print("[EDK2] Cloning upstream tianocore/edk2 (edk2-stable202408, shallow)...")
        subprocess.run(
            [
                "git", "clone", "--depth", "1",
                "--branch", "edk2-stable202408",
                "https://github.com/tianocore/edk2.git",
                str(edk2_dir),
            ],
            check=True,
        )

    brotli_hdr = edk2_dir / "BaseTools" / "Source" / "C" / "BrotliCompress" / "brotli" / "c" / "common" / "constants.h"
    if not brotli_hdr.is_file():
        print("[EDK2] Initializing BaseTools brotli submodule...")
        subprocess.run(
            [
                "git", "-C", str(edk2_dir),
                "submodule", "update", "--init", "--depth", "1",
                "BaseTools/Source/C/BrotliCompress/brotli",
            ],
            check=True,
        )

    # Ensure MdePkg / MdeModulePkg submodule include paths exist without pulling 1 GB of submodules
    for sub_inc in (
        edk2_dir / "MdePkg" / "Library" / "MipiSysTLib" / "mipisyst" / "library" / "include",
        edk2_dir / "MdeModulePkg" / "Library" / "BrotliCustomDecompressLib" / "brotli" / "c" / "include",
    ):
        sub_inc.mkdir(parents=True, exist_ok=True)

    # 1. Regenerate BixiAcpiBlobs.h from latest Dsdt.asl
    subprocess.run([sys.executable, str(repo / "tools" / "gen_acpi_blobs.py")], cwd=repo, check=True)

    # 2. Build EDK2 BaseTools C tools once
    genfw = edk2_dir / "BaseTools" / "Source" / "C" / "bin" / "GenFw"
    if not genfw.is_file():
        subprocess.run(["make", "-C", str(edk2_dir / "BaseTools"), f"-j{os.cpu_count() or 4}"], check=True)

    # 3. Prepare clean PACKAGES_PATH workspace with standalone DSC
    ws_dir.mkdir(parents=True, exist_ok=True)
    pkg_link = ws_dir / "bixiPkg"
    if pkg_link.is_symlink() or pkg_link.exists():
        if pkg_link.is_symlink() or pkg_link.is_file():
            pkg_link.unlink()
        else:
            shutil.rmtree(pkg_link)
    pkg_link.symlink_to(repo / "uefi" / "Platforms" / "Xiaomi" / "bixiPkg")

    dsc_path = ws_dir / "BixiApps.dsc"
    dsc_path.write_text(STANDALONE_DSC, encoding="utf-8")

    # 4. Run EDK2 build for AARCH64 GCC5 RELEASE
    build_cmd = (
        f"export WORKSPACE='{ws_dir}' && "
        f"export PACKAGES_PATH='{ws_dir}:{edk2_dir}' && "
        f"export GCC5_AARCH64_PREFIX='aarch64-linux-gnu-' && "
        f"cd '{edk2_dir}' && . ./edksetup.sh >/dev/null && "
        f"build -a AARCH64 -t GCC5 -b RELEASE -p '{dsc_path}'"
    )
    subprocess.run(["bash", "-c", build_cmd], check=True)

    # 5. Collect and verify PE32+ AArch64 EFI outputs
    out_dir.mkdir(parents=True, exist_ok=True)
    built_base = ws_dir / "Build" / "BixiApps" / "RELEASE_GCC5" / "AARCH64"
    for name in ("BixiWoaLoader.efi", "BixiStage1Diag.efi", "BixiOtgProbe.efi"):
        matches = list(built_base.rglob(name))
        if not matches:
            raise RuntimeError(f"Expected built EFI not found: {name}")
        src = matches[0]
        dst = out_dir / name
        shutil.copy2(src, dst)
        verify_efi_pe(dst)
        print(f"[OK] {dst.name}: {dst.stat().st_size} bytes | AArch64 PE32+ EFI | sha256={sha256_file(dst)}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
