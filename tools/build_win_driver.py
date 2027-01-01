#!/usr/bin/env python3
"""Cross-compile and test-sign Windows ARM64 WDM kernel drivers on Linux.

Uses Clang + LLD + llvm-dlltool + OpenSSL + osslsigncode with zero Microsoft WDK
proprietary binaries. Test-signing private keys stay strictly inside .work/test_cert/
(gitignored) and are never committed to the public repository.

SPDX-License-Identifier: BSD-2-Clause-Patent
"""

from __future__ import annotations

import argparse
import hashlib
import shutil
import subprocess
import sys
from pathlib import Path

from make_cat import build_and_sign_catalog, cert_der_to_reg_blob, pe_authenticode_sha256

REPO = Path(__file__).resolve().parent.parent
COMMON_DIR = REPO / "drivers" / "common"
WORK_DIR = REPO / ".work" / "driver_build"
CERT_DIR = REPO / ".work" / "test_cert"


def ensure_test_cert() -> tuple[Path, Path, Path, Path, Path]:
    """Ensure a 2-cert PKI chain (Root CA CA:TRUE -> Leaf Publisher CA:FALSE) exists in .work/test_cert/.

    Windows CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_AUTHENTICODE) rejects end-entity
    code-signing certificates that assert BasicConstraints CA:TRUE (TRUST_E_BASIC_CONSTRAINTS).
    Using a proper Root CA (in ROOT store) + CA:FALSE Leaf Code-Signing Publisher (in TrustedPublisher)
    satisfies both Windows WinVerifyTrust/SetupAPI and OpenSSL osslsigncode chain verification.
    """
    CERT_DIR.mkdir(parents=True, exist_ok=True)
    ca_key = CERT_DIR / "bixi_root_ca.key"
    ca_pem = CERT_DIR / "bixi_root_ca.pem"
    ca_der = CERT_DIR / "bixi_root_ca.cer"
    leaf_key = CERT_DIR / "bixi_testsign.key"
    leaf_pem = CERT_DIR / "bixi_testsign.pem"
    leaf_der = CERT_DIR / "bixi_testsign.cer"
    chain_pem = CERT_DIR / "bixi_chain.pem"

    if all(p.is_file() for p in (ca_key, ca_pem, ca_der, leaf_key, leaf_pem, leaf_der, chain_pem)):
        leaf_txt = subprocess.check_output(
            ["openssl", "x509", "-in", str(leaf_pem), "-noout", "-text"],
            text=True,
        )
        if "CA:FALSE" in leaf_txt and "1.3.6.1.4.1.311.10.3.6" not in leaf_txt:
            return leaf_key, chain_pem, ca_pem, ca_der, leaf_der
        shutil.rmtree(CERT_DIR)
        CERT_DIR.mkdir(parents=True, exist_ok=True)

    ca_cnf = CERT_DIR / "bixi_ca.cnf"
    ca_cnf.write_text(
        "[ca]\n"
        "default_ca = ca_default\n"
        "[ca_default]\n"
        f"dir = {CERT_DIR}\n"
        "new_certs_dir = $dir\n"
        "database = $dir/index.txt\n"
        "serial = $dir/serial\n"
        "default_md = sha256\n"
        "policy = policy_any\n"
        "default_startdate = 20180101000000Z\n"
        "default_enddate = 20491231235959Z\n"
        "[policy_any]\n"
        "commonName = supplied\n"
        "organizationName = optional\n"
        "organizationalUnitName = optional\n"
        "[req]\n"
        "distinguished_name = dn_ca\n"
        "prompt = no\n"
        "[dn_ca]\n"
        "CN = bixi-woa Test Signing Root CA\n"
        "O = bixi-woa Open Source Project\n"
        "OU = SM8750 ARM64 Trust Anchor\n"
        "[v3_root_ca]\n"
        "basicConstraints = critical,CA:TRUE,pathlen:0\n"
        "keyUsage = critical,keyCertSign,cRLSign\n"
        "subjectKeyIdentifier = hash\n"
        "authorityKeyIdentifier = keyid:always\n"
        "[v3_leaf_codesign]\n"
        "basicConstraints = critical,CA:FALSE\n"
        "keyUsage = critical,digitalSignature\n"
        "extendedKeyUsage = codeSigning\n"
        "subjectKeyIdentifier = hash\n"
        "authorityKeyIdentifier = keyid:always,issuer\n",
        encoding="utf-8",
    )
    leaf_cnf = CERT_DIR / "bixi_leaf.cnf"
    leaf_cnf.write_text(
        "[req]\n"
        "distinguished_name = dn_leaf\n"
        "prompt = no\n"
        "[dn_leaf]\n"
        "CN = bixi-woa Kernel Driver Publisher\n"
        "O = bixi-woa Open Source Project\n"
        "OU = SM8750 ARM64 Kernel Drivers\n",
        encoding="utf-8",
    )

    ca_csr = CERT_DIR / "bixi_root_ca.csr"
    leaf_csr = CERT_DIR / "bixi_testsign.csr"
    (CERT_DIR / "index.txt").write_text("", encoding="utf-8")
    (CERT_DIR / "serial").write_text("01\n", encoding="utf-8")

    # 1. Generate Root CA key & self-signed CA:TRUE certificate
    subprocess.run(
        ["openssl", "req", "-new", "-newkey", "rsa:2048", "-nodes",
         "-keyout", str(ca_key), "-out", str(ca_csr), "-config", str(ca_cnf)],
        check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    ca_key.chmod(0o600)
    subprocess.run(
        ["openssl", "ca", "-batch", "-selfsign", "-config", str(ca_cnf),
         "-extensions", "v3_root_ca", "-keyfile", str(ca_key),
         "-in", str(ca_csr), "-out", str(ca_pem)],
        check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    subprocess.run(
        ["openssl", "x509", "-in", str(ca_pem), "-outform", "DER", "-out", str(ca_der)],
        check=True,
    )

    # 2. Generate Leaf Code-Signing key & CA:FALSE certificate signed by Root CA
    subprocess.run(
        ["openssl", "req", "-new", "-newkey", "rsa:2048", "-nodes",
         "-keyout", str(leaf_key), "-out", str(leaf_csr), "-config", str(leaf_cnf)],
        check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    leaf_key.chmod(0o600)
    subprocess.run(
        ["openssl", "ca", "-batch", "-config", str(ca_cnf),
         "-extensions", "v3_leaf_codesign", "-cert", str(ca_pem), "-keyfile", str(ca_key),
         "-in", str(leaf_csr), "-out", str(leaf_pem)],
        check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    subprocess.run(
        ["openssl", "x509", "-in", str(leaf_pem), "-outform", "DER", "-out", str(leaf_der)],
        check=True,
    )

    # 3. Write pure X.509 PEM chain (leaf first, then Root CA) for osslsigncode -certs
    leaf_clean = subprocess.check_output(["openssl", "x509", "-in", str(leaf_pem)], text=True)
    ca_clean = subprocess.check_output(["openssl", "x509", "-in", str(ca_pem)], text=True)
    chain_pem.write_text(leaf_clean + ca_clean, encoding="utf-8")

    print("[CERT] Created 2-cert PKI chain (Root CA CA:TRUE + Leaf Publisher CA:FALSE, 2018..2049)")
    return leaf_key, chain_pem, ca_pem, ca_der, leaf_der


def build_import_libs(lib_dir: Path) -> tuple[Path, Path]:
    lib_dir.mkdir(parents=True, exist_ok=True)
    ntos_lib = lib_dir / "ntoskrnl.lib"
    hid_lib = lib_dir / "hidclass.lib"
    subprocess.run(
        ["llvm-dlltool", "-m", "arm64", "-d", str(COMMON_DIR / "ntoskrnl.def"), "-l", str(ntos_lib)],
        check=True,
    )
    subprocess.run(
        ["llvm-dlltool", "-m", "arm64", "-d", str(COMMON_DIR / "hidclass.def"), "-l", str(hid_lib)],
        check=True,
    )
    return ntos_lib, hid_lib


def audit_arm64_driver(sys_path: Path) -> None:
    """Verify PE32+ ARM64 Native WDM headers, non-empty .reloc, NOT_PAGED, and 0 x18 clobbers."""
    hdr = subprocess.check_output(["llvm-readobj", "--file-headers", "--sections", str(sys_path)], text=True)
    for must in (
        "Arch: aarch64",
        "IMAGE_SUBSYSTEM_NATIVE",
        "IMAGE_DLL_CHARACTERISTICS_FORCE_INTEGRITY",
        "IMAGE_DLL_CHARACTERISTICS_DYNAMIC_BASE",
        "IMAGE_DLL_CHARACTERISTICS_WDM_DRIVER",
        "IMAGE_SCN_MEM_NOT_PAGED",
        "IMAGE_SCN_MEM_EXECUTE",
        "IMAGE_SCN_MEM_READ",
        "IMAGE_SCN_MEM_WRITE",
        "Name: .reloc",
    ):
        if must not in hdr:
            raise RuntimeError(f"PE header audit failed: missing '{must}' in {sys_path}")
    if "BaseRelocationTableRVA: 0x0\n" in hdr or "BaseRelocationTableSize: 0x0\n" in hdr:
        raise RuntimeError(f"PE header audit failed: empty BaseRelocationTable (causes 0xC0000018) in {sys_path}")

    dis = subprocess.check_output(["llvm-objdump", "-d", str(sys_path)], text=True)
    bad_x18 = []
    for line in dis.splitlines():
        parts = line.split("\t")
        if len(parts) >= 4:
            ops = parts[3]
            first_op = ops.split(",")[0].strip()
            if first_op in ("x18", "w18"):
                bad_x18.append(line.strip())
    if bad_x18:
        raise RuntimeError(f"ARM64 Windows ABI violation: driver writes to x18 (KPCR):\n" + "\n".join(bad_x18[:5]))
    print(f"[AUDIT] {sys_path.name}: PE32+ ARM64 WDM + .reloc + NOT_PAGED(ERP/RP/RWP) + ForceIntegrity + 0 x18 [PASS]")


def build_driver(driver_dir: Path, name: str, hwid: str) -> Path:
    out_dir = WORK_DIR / name
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    lib_dir = WORK_DIR / "libs"
    ntos_lib, hid_lib = build_import_libs(lib_dir)
    leaf_key, chain_pem, ca_pem, ca_der, leaf_der = ensure_test_cert()

    srcs = sorted(driver_dir.glob("*.c"))
    if not srcs:
        raise RuntimeError(f"No .c sources found in {driver_dir}")

    objs: list[Path] = []
    for src in srcs:
        obj = out_dir / (src.stem + ".obj")
        cmd = [
            "clang",
            "--target=aarch64-pc-windows-msvc",
            "-ffreestanding",
            "-fno-stack-protector",
            "-mno-outline-atomics",
            "-mgeneral-regs-only",
            "-fno-builtin",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-Wno-unused-function",
            f"-I{COMMON_DIR}",
            f"-I{driver_dir}",
            "-c",
            str(src),
            "-o",
            str(obj),
        ]
        subprocess.run(cmd, check=True)
        objs.append(obj)

    unsigned_sys = out_dir / f"{name}.unsigned.sys"
    signed_sys = out_dir / f"{name}.sys"

    link_cmd = [
        "lld-link",
        "/DRIVER:WDM",
        "/SUBSYSTEM:NATIVE,10.0",
        "/MACHINE:ARM64",
        "/BASE:0x1C0000000",
        "/DYNAMICBASE",
        "/HIGHENTROPYVA",
        "/NXCOMPAT",
        "/TSAWARE:NO",
        "/ENTRY:DriverEntry",
        "/INTEGRITYCHECK",
        "/NODEFAULTLIB",
        "/INCREMENTAL:NO",
        "/OPT:REF",
        "/OPT:ICF",
        "/RELEASE",
        "/SECTION:.text,ERP",
        "/SECTION:.rdata,RP",
        "/SECTION:.data,RWP",
        "/SECTION:.pdata,RP",
        f"/OUT:{unsigned_sys}",
        *[str(o) for o in objs],
        str(ntos_lib),
        str(hid_lib),
    ]
    subprocess.run(link_cmd, check=True)
    audit_arm64_driver(unsigned_sys)

    # Authenticode sign .sys with 2-cert chain (pinned to 2024-01-01 UTC <= phone pre-NTP RTC)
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
    subprocess.run(["osslsigncode", "verify", "-CAfile", str(ca_pem), "-in", str(signed_sys)], check=True, stdout=subprocess.DEVNULL)
    unsigned_sys.unlink()

    # Copy INF and build signed Security Catalog (.cat)
    inf_src = driver_dir / f"{name}.inf"
    inf_dst = out_dir / f"{name}.inf"
    shutil.copy2(inf_src, inf_dst)

    cat_dst = out_dir / f"{name}.cat"
    build_and_sign_catalog(
        files=[(signed_sys, True), (inf_dst, False)],
        hwids=[hwid],
        cert_pem=chain_pem,
        key_pem=leaf_key,
        out_cat=cat_dst,
        ca_cert_pem=ca_pem,
    )

    # Stage Root CA (for ROOT store) + Leaf Publisher (for TrustedPublisher store) .cer & .regblob
    ca_dst = out_dir / "bixi_root_ca.cer"
    shutil.copy2(ca_der, ca_dst)
    ca_thumb, ca_blob = cert_der_to_reg_blob(ca_der.read_bytes())
    (out_dir / "bixi_root_ca.sha1").write_text(ca_thumb + "\n", encoding="utf-8")
    (out_dir / "bixi_root_ca.regblob").write_bytes(ca_blob)

    cer_dst = out_dir / "bixi_testsign.cer"
    shutil.copy2(leaf_der, cer_dst)
    thumb, blob = cert_der_to_reg_blob(leaf_der.read_bytes())
    (out_dir / "bixi_testsign.sha1").write_text(thumb + "\n", encoding="utf-8")
    (out_dir / "bixi_testsign.regblob").write_bytes(blob)

    pe_hash = pe_authenticode_sha256(signed_sys).hex()
    sys_sha = hashlib.sha256(signed_sys.read_bytes()).hexdigest()
    inf_sha = hashlib.sha256(inf_dst.read_bytes()).hexdigest()
    cat_sha = hashlib.sha256(cat_dst.read_bytes()).hexdigest()
    ca_sha = hashlib.sha256(ca_dst.read_bytes()).hexdigest()
    cer_sha = hashlib.sha256(cer_dst.read_bytes()).hexdigest()
    print(f"[BUILD OK] {out_dir}")
    print(f"  {signed_sys.name}: {signed_sys.stat().st_size} B | sha256={sys_sha} | authenticode={pe_hash}")
    print(f"  {inf_dst.name}: {inf_dst.stat().st_size} B | sha256={inf_sha}")
    print(f"  {cat_dst.name}: {cat_dst.stat().st_size} B | sha256={cat_sha}")
    print(f"  {ca_dst.name} : {ca_dst.stat().st_size} B | sha1={ca_thumb} | sha256={ca_sha}")
    print(f"  {cer_dst.name}: {cer_dst.stat().st_size} B | sha1={thumb} | sha256={cer_sha}")
    return out_dir


def main() -> int:
    ap = argparse.ArgumentParser(description="Build & test-sign Windows ARM64 driver on Linux")
    ap.add_argument("--driver", default="bixi-touch-s3910", help="Subdirectory under drivers/")
    ap.add_argument("--name", default="BixiTouchS3910", help="Driver output basename")
    ap.add_argument("--hwid", default=r"ACPI\BIXI3910", help="Target hardware ID for .cat")
    args = ap.parse_args()

    drv_dir = REPO / "drivers" / args.driver
    if not drv_dir.is_dir():
        print(f"[ERROR] Driver directory not found: {drv_dir}", file=sys.stderr)
        return 1
    build_driver(drv_dir, args.name, args.hwid)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
