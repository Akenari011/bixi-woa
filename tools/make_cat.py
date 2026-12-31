#!/usr/bin/env python3
"""Pure-Python Windows Security Catalog v2 (.cat) generator & Cert Store Blob helper.

Generates standards-compliant Microsoft Security Catalog v2 (SHA-256) CTL files
signed with OpenSSL CMS, plus Windows Serialized Certificate Store blobs for
offline WinPE SOFTWARE hive trust injection.

SPDX-License-Identifier: BSD-2-Clause-Patent
"""

from __future__ import annotations

import hashlib
import os
import struct
import subprocess
import sys
import tempfile
from datetime import datetime, timezone
from pathlib import Path


# ---------------------------------------------------------------------------
# Minimal DER ASN.1 encoder
# ---------------------------------------------------------------------------

def _der_len(n: int) -> bytes:
    if n < 0x80:
        return bytes([n])
    b = n.to_bytes((n.bit_length() + 7) // 8, "big")
    return bytes([0x80 | len(b)]) + b


def der_tlv(tag: int, body: bytes) -> bytes:
    return bytes([tag]) + _der_len(len(body)) + body


def der_seq(*items: bytes) -> bytes:
    return der_tlv(0x30, b"".join(items))


def der_set(*items: bytes) -> bytes:
    # DER SET elements must be sorted lexicographically
    return der_tlv(0x31, b"".join(sorted(items)))


def der_ctx(num: int, body: bytes, constructed: bool = True) -> bytes:
    tag = (0xA0 if constructed else 0x80) | num
    return der_tlv(tag, body)


def der_null() -> bytes:
    return b"\x05\x00"


def der_int(val: int) -> bytes:
    if val == 0:
        return der_tlv(0x02, b"\x00")
    b = val.to_bytes((val.bit_length() + 8) // 8, "big", signed=True)
    return der_tlv(0x02, b)


def der_octet(data: bytes) -> bytes:
    return der_tlv(0x04, data)


def der_bitstring(data: bytes, unused_bits: int = 0) -> bytes:
    return der_tlv(0x03, bytes([unused_bits]) + data)


def der_bmpstring(text: str) -> bytes:
    return der_tlv(0x1E, text.encode("utf-16-be"))


def der_utctime(dt: datetime) -> bytes:
    s = dt.astimezone(timezone.utc).strftime("%y%m%d%H%M%SZ").encode("ascii")
    return der_tlv(0x17, s)


def der_oid(oid_str: str) -> bytes:
    parts = [int(x) for x in oid_str.split(".")]
    out = bytearray([parts[0] * 40 + parts[1]])
    for p in parts[2:]:
        if p == 0:
            out.append(0)
        else:
            chunks = []
            while p:
                chunks.append(p & 0x7F)
                p >>= 7
            for c in reversed(chunks[1:]):
                out.append(c | 0x80)
            out.append(chunks[0])
    return der_tlv(0x06, bytes(out))


# Standard OIDs
OID_SHA256 = "2.16.840.1.101.3.4.2.1"
OID_CTL = "1.3.6.1.4.1.311.10.1"
OID_CATALOG_LIST = "1.3.6.1.4.1.311.12.1.1"
OID_CATALOG_LIST_MEMBER2 = "1.3.6.1.4.1.311.12.1.3"
OID_CAT_NAMEVALUE = "1.3.6.1.4.1.311.12.2.1"
OID_CAT_MEMBERINFO2 = "1.3.6.1.4.1.311.12.2.3"
OID_SPC_INDIRECT_DATA = "1.3.6.1.4.1.311.2.1.4"
OID_SPC_PE_IMAGE_DATA = "1.3.6.1.4.1.311.2.1.15"
OID_SPC_CAB_DATA = "1.3.6.1.4.1.311.2.1.25"


# ---------------------------------------------------------------------------
# PE32/PE32+ Authenticode SHA-256 Digest
# ---------------------------------------------------------------------------

def pe_authenticode_sha256(path: Path) -> bytes:
    """Compute Microsoft Authenticode SHA-256 digest of a PE32/PE32+ file."""
    data = path.read_bytes()
    if data[:2] != b"MZ":
        raise ValueError(f"{path} is not a PE image")
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe_off:pe_off + 4] != b"PE\x00\x00":
        raise ValueError(f"{path} invalid PE signature")

    num_sections = struct.unpack_from("<H", data, pe_off + 6)[0]
    opt_size = struct.unpack_from("<H", data, pe_off + 20)[0]
    opt_off = pe_off + 24
    opt_magic = struct.unpack_from("<H", data, opt_off)[0]
    if opt_magic == 0x20B:  # PE32+
        checksum_off = opt_off + 64
        secdir_off = opt_off + 112 + 4 * 8
    elif opt_magic == 0x10B:  # PE32
        checksum_off = opt_off + 64
        secdir_off = opt_off + 96 + 4 * 8
    else:
        raise ValueError(f"Unsupported PE optional magic 0x{opt_magic:x}")

    size_of_headers = struct.unpack_from("<I", data, opt_off + 60)[0]
    cert_rva, cert_size = struct.unpack_from("<II", data, secdir_off)

    h = hashlib.sha256()
    # 1. From start to CheckSum (exclude 4-byte CheckSum)
    h.update(data[0:checksum_off])
    # 2. After CheckSum to Security Directory entry (exclude 8-byte Security Dir)
    h.update(data[checksum_off + 4:secdir_off])
    # 3. After Security Directory entry to SizeOfHeaders
    h.update(data[secdir_off + 8:size_of_headers])

    # 4. Sort sections by PointerToRawData and hash them
    sec_tbl = opt_off + opt_size
    sections = []
    for i in range(num_sections):
        off = sec_tbl + i * 40
        raw_sz, raw_ptr = struct.unpack_from("<II", data, off + 16)
        if raw_sz > 0:
            sections.append((raw_ptr, raw_sz))
    sections.sort(key=lambda x: x[0])

    sum_of_bytes = size_of_headers
    for raw_ptr, raw_sz in sections:
        h.update(data[raw_ptr:raw_ptr + raw_sz])
        sum_of_bytes += raw_sz

    # 5. Hash any extra trailing bytes before the Authenticode certificate table
    end_off = len(data) - cert_size if (cert_rva and cert_size) else len(data)
    if end_off > sum_of_bytes:
        h.update(data[sum_of_bytes:end_off])

    return h.digest()


def _cat_namevalue_attr(name: str, value: str, flags: int = 0x10010001) -> bytes:
    """Encode CAT_NAMEVALUE_OBJID as an attribute (for member or extension)."""
    val_bytes = (value + "\x00").encode("utf-16-le")
    inner = der_seq(
        der_bmpstring(name),
        der_int(flags),
        der_octet(val_bytes),
    )
    return inner


def _build_member(path: Path, is_pe: bool) -> bytes:
    if is_pe:
        digest = pe_authenticode_sha256(path)
        # SPC_PE_IMAGE_DATA: { BIT STRING (00), [0] { [2] { [0] "" } } }
        spc_type_val = der_seq(
            der_bitstring(b"\x00", 0),
            der_ctx(0, der_ctx(2, der_ctx(0, b"", constructed=False), constructed=True), constructed=True),
        )
        spc_data = der_seq(der_oid(OID_SPC_PE_IMAGE_DATA), spc_type_val)
        member_info2 = der_ctx(0, b"", constructed=False)
    else:
        digest = hashlib.sha256(path.read_bytes()).digest()
        # Flat file / INF uses SPC_CAB_DATA (1.3.6.1.4.1.311.2.1.25) with empty SpcLink
        spc_data = der_seq(
            der_oid(OID_SPC_CAB_DATA),
            der_ctx(2, der_ctx(0, b"", constructed=False), constructed=True),
        )
        member_info2 = der_ctx(2, b"", constructed=False)

    digest_info = der_seq(
        der_seq(der_oid(OID_SHA256), der_null()),
        der_octet(digest),
    )
    spc_indirect = der_seq(spc_data, digest_info)

    attr_memberinfo2 = der_seq(
        der_oid(OID_CAT_MEMBERINFO2),
        der_set(member_info2),
    )
    attr_indirect = der_seq(
        der_oid(OID_SPC_INDIRECT_DATA),
        der_set(spc_indirect),
    )
    attr_file = der_seq(
        der_oid(OID_CAT_NAMEVALUE),
        der_set(_cat_namevalue_attr("File", path.name.lower())),
    )
    attr_osattr = der_seq(
        der_oid(OID_CAT_NAMEVALUE),
        der_set(_cat_namevalue_attr("OSAttr", "2:10.0")),
    )

    return der_seq(
        der_octet(digest),
        der_set(attr_memberinfo2, attr_indirect, attr_file, attr_osattr),
    )


def build_and_sign_catalog(
    files: list[tuple[Path, bool]],
    hwids: list[str],
    cert_pem: Path,
    key_pem: Path,
    out_cat: Path,
) -> None:
    """Build a signed Windows Security Catalog v2 (.cat) file."""
    members = [_build_member(p, is_pe) for p, is_pe in files]
    # Sort members by digest bytes for deterministic output
    members.sort()

    exts = [
        der_seq(
            der_oid(OID_CAT_NAMEVALUE),
            der_octet(_cat_namevalue_attr("OS", "10_0_ARM64")),
        ),
        der_seq(
            der_oid(OID_CAT_NAMEVALUE),
            der_octet(_cat_namevalue_attr("OSAttr", "2:10.0")),
        ),
    ]
    for idx, hwid in enumerate(hwids, 1):
        exts.append(
            der_seq(
                der_oid(OID_CAT_NAMEVALUE),
                der_octet(_cat_namevalue_attr(f"HWID{idx}", hwid.lower())),
            )
        )

    ctl_body = der_seq(
        der_seq(der_oid(OID_CATALOG_LIST)),
        der_octet(os.urandom(16)),
        der_utctime(datetime(2018, 1, 1, 0, 0, 0, tzinfo=timezone.utc)),
        der_seq(der_oid(OID_CATALOG_LIST_MEMBER2), der_null()),
        der_seq(*members),
        der_ctx(0, der_seq(*exts), constructed=True),
    )

    with tempfile.TemporaryDirectory() as td:
        ctl_bin = Path(td) / "ctl.der"
        ctl_bin.write_bytes(ctl_body)
        subprocess.run(
            [
                "openssl", "cms", "-sign",
                "-nodetach", "-binary",
                "-in", str(ctl_bin),
                "-out", str(out_cat),
                "-outform", "DER",
                "-signer", str(cert_pem),
                "-inkey", str(key_pem),
                "-econtent_type", OID_CTL,
                "-md", "sha256",
                "-noattr",
            ],
            check=True,
        )
        # Verify signature immediately
        subprocess.run(
            [
                "openssl", "cms", "-verify",
                "-inform", "DER",
                "-in", str(out_cat),
                "-CAfile", str(cert_pem),
                "-noverify",
                "-out", str(Path(td) / "verified.der"),
            ],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )


def cert_der_to_reg_blob(der_cert: bytes) -> tuple[str, bytes]:
    """Build Windows Registry SystemCertificates\\...\\Certificates\\<SHA1>\\Blob."""
    sha1 = hashlib.sha1(der_cert).digest()
    sha256 = hashlib.sha256(der_cert).digest()

    def prop(prop_id: int, data: bytes) -> bytes:
        return struct.pack("<III", prop_id, 1, len(data)) + data

    # Standard Microsoft Serialized Certificate Store Element:
    #   Prop 0x03 = CERT_SHA1_HASH_PROP_ID (20 bytes)
    #   Prop 0x6B = CERT_SHA256_HASH_PROP_ID (32 bytes)
    #   Prop 0x20 = CERT_CERT_PROP_ID (raw X.509 DER bytes)
    blob = prop(0x00000003, sha1) + prop(0x0000006B, sha256) + prop(0x00000020, der_cert)
    return sha1.hex().upper(), blob


if __name__ == "__main__":
    if len(sys.argv) < 5:
        print("Usage: make_cat.py <out.cat> <cert.pem> <key.pem> <hwid> <file1[:pe|:flat]> ...")
        sys.exit(2)
    out = Path(sys.argv[1])
    cert = Path(sys.argv[2])
    key = Path(sys.argv[3])
    hwid = sys.argv[4]
    items: list[tuple[Path, bool]] = []
    for arg in sys.argv[5:]:
        if arg.endswith(":pe"):
            items.append((Path(arg[:-3]), True))
        elif arg.endswith(":flat"):
            items.append((Path(arg[:-5]), False))
        else:
            p = Path(arg)
            items.append((p, p.suffix.lower() in {".sys", ".dll", ".exe"}))
    build_and_sign_catalog(items, [hwid], cert, key, out)
    print(f"[OK] Generated and verified Security Catalog: {out} ({out.stat().st_size} bytes)")
