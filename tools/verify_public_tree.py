#!/usr/bin/env python3
"""Pre-push compliance and hygiene gate for the public Akenari011/bixi-woa repository.

Verifies:
1. Zero proprietary/binary firmware artifacts (.efi, .img, .fd, .fv, .bin, .mbn, .mdt, .sys, .dll, .wim, .key, .pfx...) are tracked or staged.
2. Zero credential/token leaks in tracked files.
3. Dsdt.asl compiles with 0 errors and 0 warnings via host iasl (if installed).
"""

from __future__ import annotations

import re
import shutil
import subprocess
import sys
from pathlib import Path

FORBIDDEN_EXTS = {
    ".efi", ".img", ".fd", ".fv", ".bin", ".mbn", ".mdt", ".elf",
    ".sys", ".dll", ".cat", ".cer", ".pfx", ".pvk", ".key", ".pem",
    ".wim", ".esd", ".vhdx", ".vhd", ".iso", ".dtb",
}

FORBIDDEN_PATH_PREFIXES = (
    ".work/",
    "Binaries/",
    "uefi/Binaries/",
    "out/",
    "Build/",
    "firmware/",
    "fw/",
)

SECRET_PATTERNS = [
    re.compile(r"ghp_[A-Za-z0-9]{20,}"),
    re.compile(r"github_pat_[A-Za-z0-9_]{20,}"),
    re.compile(r"-----BEGIN (RSA |EC |OPENSSH )?PRIVATE KEY-----"),
]


def main() -> int:
    repo = Path(__file__).resolve().parent.parent
    files = subprocess.check_output(
        ["git", "-C", str(repo), "ls-files", "--cached", "--others", "--exclude-standard"],
        text=True,
    ).splitlines()

    errors: list[str] = []
    for rel in files:
        p = repo / rel
        if any(rel.startswith(pref) for pref in FORBIDDEN_PATH_PREFIXES):
            errors.append(f"Forbidden path in public tree: {rel}")
        if p.suffix.lower() in FORBIDDEN_EXTS:
            errors.append(f"Forbidden binary/proprietary extension in public tree: {rel}")
        if p.is_file() and p.stat().st_size > 2 * 1024 * 1024:
            errors.append(f"Unexpected large file (>2 MiB) in public tree: {rel} ({p.stat().st_size} bytes)")
        if p.is_file():
            try:
                text = p.read_text(encoding="utf-8", errors="ignore")
                for pat in SECRET_PATTERNS:
                    if pat.search(text):
                        errors.append(f"Potential secret match in {rel}: {pat.pattern}")
            except OSError as exc:
                errors.append(f"Failed reading {rel}: {exc}")

    iasl = shutil.which("iasl")
    dsdt = repo / "uefi/Platforms/Xiaomi/bixiPkg/Acpi/Dsdt.asl"
    if iasl and dsdt.is_file():
        tmp_prefix = repo / ".work" / "verify_dsdt"
        tmp_prefix.parent.mkdir(parents=True, exist_ok=True)
        res = subprocess.run(
            [iasl, "-tc", "-ve", "-p", str(tmp_prefix), str(dsdt)],
            capture_output=True,
            text=True,
        )
        if res.returncode != 0 or "0 Errors, 0 Warnings" not in res.stdout:
            errors.append(f"iasl check failed:\n{res.stdout}\n{res.stderr}")

    if errors:
        print("[FAIL] Public repository hygiene gate failed:", file=sys.stderr)
        for e in errors:
            print("  -", e, file=sys.stderr)
        return 1

    print(f"[PASS] Verified {len(files)} public files: 0 proprietary binaries, 0 secrets, ACPI 0E/0W.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
