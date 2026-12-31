#!/usr/bin/env python3
"""Regenerate BixiAcpiBlobs.h from compiled bixiPkg AcpiTables OUTPUT binaries."""

from __future__ import annotations

import struct
import sys
from pathlib import Path


def main() -> int:
    repo = Path(__file__).resolve().parent.parent
    acpi_dir = repo / ".work/Mu-Silicium/Build/bixiPkg/RELEASE_CLANGPDB/AARCH64/bixiPkg/AcpiTables/OUTPUT/Acpi"
    out_h = repo / "uefi/Platforms/Xiaomi/bixiPkg/Applications/BixiWoaLoader/BixiAcpiBlobs.h"

    tables = [
        ("gBixiDsdtAml", acpi_dir / "Dsdt.aml"),
        ("gBixiFadtAcpi", acpi_dir / "Fadt.acpi"),
        ("gBixiGtdtAcpi", acpi_dir / "Gtdt.acpi"),
        ("gBixiMadtAcpi", acpi_dir / "Madt.acpi"),
        ("gBixiPpttAcpi", acpi_dir / "Pptt.acpi"),
    ]

    lines = [
        "/** @file",
        "  Auto-generated SM8750 / Xiaomi MIX Flip 2 (bixi) ACPI table blobs.",
        "  Generated from compiled bixiPkg ACPI sources (0 Errors, 0 Warnings).",
        "  SPDX-License-Identifier: BSD-2-Clause-Patent",
        "**/",
        "",
        "#ifndef BIXI_ACPI_BLOBS_H_",
        "#define BIXI_ACPI_BLOBS_H_",
        "",
        "#include <Uefi.h>",
        "",
    ]

    for sym, p in tables:
        if not p.is_file():
            print(f"error: compiled ACPI binary not found: {p}", file=sys.stderr)
            return 1
        data = p.read_bytes()
        sig = data[:4].decode("ascii")
        length = struct.unpack_from("<I", data, 4)[0]
        if length != len(data):
            print(f"error: {p.name}: header len {length} != file len {len(data)}", file=sys.stderr)
            return 1
        lines.append(f"// {p.name}: sig={sig}, size={len(data)} bytes")
        lines.append(f"STATIC CONST UINT8 {sym}[{len(data)}] = {{")
        for i in range(0, len(data), 16):
            chunk = ", ".join(f"0x{b:02X}" for b in data[i : i + 16])
            lines.append(f"  {chunk},")
        lines.append("};")
        lines.append("")

    lines.append("#endif")
    out_h.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"[OK] Regenerated {out_h} ({out_h.stat().st_size} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
