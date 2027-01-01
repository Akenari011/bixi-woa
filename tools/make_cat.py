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
OID_PKCS7_SIGNED_DATA = "1.2.840.113549.1.7.2"
OID_SHA256 = "2.16.840.1.101.3.4.2.1"
OID_CTL = "1.3.6.1.4.1.311.10.1"
OID_CATALOG_LIST = "1.3.6.1.4.1.311.12.1.1"
OID_CATALOG_LIST_MEMBER2 = "1.3.6.1.4.1.311.12.1.3"
OID_CAT_NAMEVALUE = "1.3.6.1.4.1.311.12.2.1"
OID_CAT_MEMBERINFO = "1.3.6.1.4.1.311.12.2.2"
OID_CAT_MEMBERINFO2 = "1.3.6.1.4.1.311.12.2.3"
OID_SPC_INDIRECT_DATA = "1.3.6.1.4.1.311.2.1.4"
OID_SPC_PE_IMAGE_DATA = "1.3.6.1.4.1.311.2.1.15"
OID_SPC_CAB_DATA = "1.3.6.1.4.1.311.2.1.25"

# Fixed signing epoch: 2024-01-01 00:00:00 UTC (strictly <= phone pre-NTP Qualcomm RTC 2024-04-01)
SIGN_EPOCH_UTC = datetime(2024, 1, 1, 0, 0, 0, tzinfo=timezone.utc)
SIGN_EPOCH_UNIX = "1704067200"


# ---------------------------------------------------------------------------
# PE32/PE32+ Authenticode Digest (SHA-256 / SHA-1)
# ---------------------------------------------------------------------------

def pe_authenticode_digest(path: Path, algo: str = "sha256") -> bytes:
    """Compute Microsoft Authenticode digest (sha256 or sha1) of a PE32/PE32+ file."""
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

    h = hashlib.new(algo)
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


def pe_authenticode_sha256(path: Path) -> bytes:
    """Compute Microsoft Authenticode SHA-256 digest of a PE32/PE32+ file."""
    return pe_authenticode_digest(path, "sha256")


def _cat_namevalue_attr(name: str, value: str, flags: int = 0x10010001) -> bytes:
    """Encode CAT_NAMEVALUE_OBJID as an attribute (for member or extension)."""
    val_bytes = (value + "\x00").encode("utf-16-le")
    inner = der_seq(
        der_bmpstring(name),
        der_int(flags),
        der_octet(val_bytes),
    )
    return inner


def _build_member_entries(path: Path, is_pe: bool) -> list[tuple[bytes, bytes]]:
    """Build WDK 10.0.26100 ARM64 dual SHA-1 + SHA-256 CTL_ENTRY records with per-member OSAttr."""
    if is_pe:
        digest1 = pe_authenticode_digest(path, "sha1")
        digest256 = pe_authenticode_digest(path, "sha256")
        # Exact WDK 10.0.26100 SPC_PE_IMAGE_DATA: flags BIT STRING 03 02 05 a0 + empty SpcLink a0 04 a2 02 80 00
        spc_type_val = der_seq(
            der_bitstring(b"\xa0", 5),
            der_ctx(
                0,
                der_ctx(2, der_ctx(0, b"", constructed=False), constructed=True),
                constructed=True,
            ),
        )
        spc_data = der_seq(der_oid(OID_SPC_PE_IMAGE_DATA), spc_type_val)
        member_info2 = der_ctx(0, b"", constructed=False)
    else:
        raw = path.read_bytes()
        digest1 = hashlib.sha1(raw).digest()
        digest256 = hashlib.sha256(raw).digest()
        # Exact WDK 10.0.26100 flat/INF SPC_CAB_DATA (1.3.6.1.4.1.311.2.1.25) with empty SpcLink
        spc_data = der_seq(
            der_oid(OID_SPC_CAB_DATA),
            der_ctx(2, der_ctx(0, b"", constructed=False), constructed=True),
        )
        member_info2 = der_ctx(2, b"", constructed=False)

    digest_info = der_seq(
        der_seq(der_oid(OID_SHA256), der_null()),
        der_octet(digest256),
    )
    spc_indirect = der_seq(spc_data, digest_info)

    attr_memberinfo2 = der_seq(
        der_oid(OID_CAT_MEMBERINFO2),
        der_set(member_info2),
    )
    # Critical: wintrust.dll!DriverFinalPolicy checks OSAttr ("2:10.0") on each matched CTL_ENTRY member!
    attr_osattr = der_seq(
        der_oid(OID_CAT_NAMEVALUE),
        der_set(_cat_namevalue_attr("OSAttr", "2:10.0")),
    )
    attr_file = der_seq(
        der_oid(OID_CAT_NAMEVALUE),
        der_set(_cat_namevalue_attr("File", path.name.lower())),
    )
    attr_indirect = der_seq(
        der_oid(OID_SPC_INDIRECT_DATA),
        der_set(spc_indirect),
    )

    entry_sha1 = der_seq(
        der_octet(digest1),
        der_set(attr_memberinfo2, attr_osattr, attr_file),
    )
    entry_sha256 = der_seq(
        der_octet(digest256),
        der_set(attr_memberinfo2, attr_osattr, attr_file, attr_indirect),
    )
    return [(digest1, entry_sha1), (digest256, entry_sha256)]


def build_and_sign_catalog(
    files: list[tuple[Path, bool]],
    hwids: list[str],
    cert_pem: Path,
    key_pem: Path,
    out_cat: Path,
    ca_cert_pem: Path | None = None,
) -> None:
    """Build and Authenticode-sign a genuine PKCS#7 Windows Security Catalog v2 (.cat) file."""
    verify_ca = ca_cert_pem if ca_cert_pem is not None else cert_pem
    member_pairs: list[tuple[bytes, bytes]] = []
    for p, is_pe in files:
        member_pairs.extend(_build_member_entries(p, is_pe))
    # Sort members lexicographically by raw SubjectIdentifier digest bytes (WDK Inf2Cat order)
    member_pairs.sort(key=lambda item: item[0])
    members = [entry for _, entry in member_pairs]

    exts = [
        der_seq(
            der_oid(OID_CAT_NAMEVALUE),
            der_octet(_cat_namevalue_attr("WdkAssemblyVersion", "10.0.26100.4202")),
        ),
        der_seq(
            der_oid(OID_CAT_NAMEVALUE),
            der_octet(_cat_namevalue_attr("OS", "_v100_ARM64_RS3,Server_v100_ARM64")),
        ),
    ]
    for idx, hwid in enumerate(hwids, 1):
        exts.append(
            der_seq(
                der_oid(OID_CAT_NAMEVALUE),
                der_octet(_cat_namevalue_attr(f"HWID{idx}", hwid.lower())),
            )
        )
    exts.append(
        der_seq(
            der_oid(OID_CAT_NAMEVALUE),
            der_octet(_cat_namevalue_attr("WdkVersion", "10.0.26100.0")),
        )
    )

    ctl_body = der_seq(
        der_seq(der_oid(OID_CATALOG_LIST)),
        der_octet(os.urandom(16)),
        der_utctime(SIGN_EPOCH_UTC),
        der_seq(der_oid(OID_CATALOG_LIST_MEMBER2), der_null()),
        der_seq(*members),
        der_ctx(0, der_seq(*exts), constructed=True),
    )

    # Wrap CTL directly in RFC 2315 PKCS#7 SignedData ([0] EXPLICIT SEQUENCE, NOT CMS OCTET STRING)
    # so osslsigncode signs it with full Authenticode authenticatedAttributes (SPC_SP_OPUS_INFO,
    # contentType=1.3.6.1.4.1.311.10.1, signingTime=2024-01-01, messageDigest over CTL inner bytes).
    unsigned_pkcs7_cat = der_seq(
        der_oid(OID_PKCS7_SIGNED_DATA),
        der_ctx(
            0,
            der_seq(
                der_int(1),
                der_set(),
                der_seq(
                    der_oid(OID_CTL),
                    der_ctx(0, ctl_body, constructed=True),
                ),
                der_set(),
            ),
            constructed=True,
        ),
    )

    with tempfile.TemporaryDirectory() as td:
        unsigned_cat = Path(td) / "unsigned.cat"
        unsigned_cat.write_bytes(unsigned_pkcs7_cat)
        subprocess.run(
            [
                "osslsigncode", "sign",
                "-certs", str(cert_pem),
                "-key", str(key_pem),
                "-h", "sha256",
                "-time", SIGN_EPOCH_UNIX,
                "-n", f"bixi-woa {out_cat.stem} Security Catalog",
                "-i", "https://github.com/Akenari011/bixi-woa",
                "-in", str(unsigned_cat),
                "-out", str(out_cat),
            ],
            check=True,
            stdout=subprocess.DEVNULL,
        )
        # Verify catalog PKCS#7 signature + authenticatedAttributes against Root CA
        subprocess.run(
            [
                "osslsigncode", "verify",
                "-CAfile", str(verify_ca),
                "-in", str(out_cat),
            ],
            check=True,
            stdout=subprocess.DEVNULL,
        )
        # Verify every PE member resolves and validates against the signed .cat
        for p, is_pe in files:
            if is_pe:
                subprocess.run(
                    [
                        "osslsigncode", "verify",
                        "-CAfile", str(verify_ca),
                        "-catalog", str(out_cat),
                        "-in", str(p),
                    ],
                    check=True,
                    stdout=subprocess.DEVNULL,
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
