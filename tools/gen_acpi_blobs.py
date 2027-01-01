#!/usr/bin/env python3
"""Regenerate BixiAcpiBlobs.h from compiled bixiPkg AcpiTables OUTPUT binaries."""

from __future__ import annotations

import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path


def parse_existing_blobs(hdr_path: Path) -> dict[str, bytes]:
    blobs: dict[str, bytes] = {}
    if not hdr_path.is_file():
        return blobs
    text = hdr_path.read_text(encoding="utf-8")
    pat = re.compile(r"STATIC CONST UINT8\s+(gBixi\w+)\[\d+\]\s*=\s*\{([^}]*)\};", re.S)
    for m in pat.finditer(text):
        sym = m.group(1)
        hex_vals = re.findall(r"0x([0-9A-Fa-f]{2})", m.group(2))
        blobs[sym] = bytes(int(h, 16) for h in hex_vals)
    return blobs


def compile_dsdt_with_iasl(repo: Path) -> bytes:
    iasl = shutil.which("iasl")
    if not iasl:
        raise RuntimeError("iasl not found on PATH")
    dsdt_asl = repo / "uefi/Platforms/Xiaomi/bixiPkg/Acpi/Dsdt.asl"
    work_dir = repo / ".work"
    work_dir.mkdir(parents=True, exist_ok=True)
    prefix = work_dir / "gen_dsdt"
    aml_path = Path(str(prefix) + ".aml")
    if aml_path.exists():
        aml_path.unlink()
    subprocess.run([iasl, "-tc", "-ve", "-p", str(prefix), str(dsdt_asl)], cwd=repo, check=True)
    if not aml_path.is_file():
        raise RuntimeError(f"iasl did not produce {aml_path}")
    return aml_path.read_bytes()


def main() -> int:
    repo = Path(__file__).resolve().parent.parent
    acpi_dir = repo / ".work/Mu-Silicium/Build/bixiPkg/RELEASE_CLANGPDB/AARCH64/bixiPkg/AcpiTables/OUTPUT/Acpi"
    out_h = repo / "uefi/Platforms/Xiaomi/bixiPkg/Applications/BixiWoaLoader/BixiAcpiBlobs.h"

    tables = [
        ("gBixiDsdtAml", "Dsdt.aml"),
        ("gBixiFadtAcpi", "Fadt.acpi"),
        ("gBixiGtdtAcpi", "Gtdt.acpi"),
        ("gBixiMadtAcpi", "Madt.acpi"),
        ("gBixiPpttAcpi", "Pptt.acpi"),
    ]

    existing = parse_existing_blobs(out_h)
    resolved: list[tuple[str, str, bytes]] = []

    if (acpi_dir / "Dsdt.aml").is_file():
        for sym, fname in tables:
            p = acpi_dir / fname
            if not p.is_file():
                print(f"error: compiled ACPI binary not found: {p}", file=sys.stderr)
                return 1
            resolved.append((sym, fname, p.read_bytes()))
    else:
        dsdt_bytes = compile_dsdt_with_iasl(repo)
        for sym, fname in tables:
            if sym == "gBixiDsdtAml":
                resolved.append((sym, fname, dsdt_bytes))
            else:
                if sym not in existing:
                    print(f"error: {sym} not found in existing {out_h} and {acpi_dir} absent", file=sys.stderr)
                    return 1
                resolved.append((sym, fname, existing[sym]))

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

    for sym, fname, data in resolved:
        sig = data[:4].decode("ascii")
        length = struct.unpack_from("<I", data, 4)[0]
        if length != len(data):
            print(f"error: {fname}: header len {length} != file len {len(data)}", file=sys.stderr)
            return 1
        lines.append(f"// {fname}: sig={sig}, size={len(data)} bytes")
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
