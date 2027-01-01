#!/usr/bin/env bash
# Reproducible Linux/GitHub Actions cross-builder for bixi-woa static ARM64 phone utilities.
#
# Builds 100% static AArch64 binaries (zero dynamic libc/Termux dependencies) for
# direct execution in an Android / HyperOS root shell on Xiaomi MIX Flip 2 (bixi):
#   - bixi-wingpt-arm64-static          (Read-only LUN0 GPT verifier & GUID inspector)
#   - bixi-hivepatch-arm64-static       (Offline BCD / SOFTWARE / SYSTEM hive configurator)
#   - bixi-mkvirtgpt-arm64-static       (Virtual GPT builder for rawdump +1 MiB rescue WinPE)
#   - mkntfs-arm64-static               (ntfs-3g 2022.10.3 4K NTFS formatter)
#   - ntfsfix-arm64-static              (ntfs-3g 2022.10.3 unclean $LogFile & dirty flag fixer)
#   - ntfscp-arm64-static               (ntfs-3g 2022.10.3 userspace NTFS file injector)
#   - ntfscat-arm64-static              (ntfs-3g 2022.10.3 userspace NTFS file reader)
#   - ntfsls-arm64-static               (ntfs-3g 2022.10.3 userspace NTFS directory lister)
#   - wimlib-imagex-ntfs-arm64-static   (wimlib 1.14.4 linked with libntfs-3g.a for full ACL/SD apply)
#   - bsdtar-arm64-static               (libarchive 3.7.7 UDF >4 GiB Windows 11 ISO extractor)
#
# SPDX-License-Identifier: BSD-2-Clause-Patent

set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_DIR="${1:-${REPO_DIR}/out/phone_tools}"
WORK_DIR="${BIXI_ARM64_BUILD_DIR:-${REPO_DIR}/.work/arm64_static_build}"
TARBALL_DIR="${WORK_DIR}/tarballs"
SRC_DIR="${WORK_DIR}/src"
PREFIX="${WORK_DIR}/prefix"
JOBS="$(nproc 2>/dev/null || echo 4)"

CC_ARM64="${CC_ARM64:-aarch64-linux-gnu-gcc}"
STRIP_ARM64="${STRIP_ARM64:-aarch64-linux-gnu-strip}"

NTFS3G_VER="2022.10.3"
NTFS3G_SHA="f20e36ee68074b845e3629e6bced4706ad053804cbaf062fbae60738f854170c"
NTFS3G_URLS=(
  "https://sources.buildroot.net/ntfs-3g/ntfs-3g_ntfsprogs-${NTFS3G_VER}.tgz"
  "https://distfiles.macports.org/ntfs-3g/ntfs-3g_ntfsprogs-${NTFS3G_VER}.tgz"
  "https://tuxera.com/opensource/ntfs-3g_ntfsprogs-${NTFS3G_VER}.tgz"
)

WIMLIB_VER="1.14.4"
WIMLIB_SHA="3633db2b6c8b255eb86d3bf3df3059796bd1f08e50b8c9728c7eb66662e51300"
WIMLIB_URLS=(
  "https://archive.ubuntu.com/ubuntu/pool/universe/w/wimlib/wimlib_${WIMLIB_VER}.orig.tar.gz"
  "https://wimlib.net/downloads/wimlib-${WIMLIB_VER}.tar.gz"
)

LIBARCHIVE_VER="3.7.7"
LIBARCHIVE_SHA="4cc540a3e9a1eebdefa1045d2e4184831100667e6d7d5b315bb1cbc951f8ddff"
LIBARCHIVE_URLS=(
  "https://github.com/libarchive/libarchive/releases/download/v${LIBARCHIVE_VER}/libarchive-${LIBARCHIVE_VER}.tar.gz"
  "https://sources.buildroot.net/libarchive/libarchive-${LIBARCHIVE_VER}.tar.gz"
)

HIVEX_VER="1.3.23"
HIVEX_SHA="40cf5484f15c94672259fb3b99a90bef6f390e63f37a52a1c06808a2016a6bbd"
HIVEX_URLS=(
  "https://archive.ubuntu.com/ubuntu/pool/universe/h/hivex/hivex_${HIVEX_VER}.orig.tar.gz"
  "https://download.libguestfs.org/hivex/hivex-${HIVEX_VER}.tar.gz"
)

UDFREAD_VER="1.1.2"
UDFREAD_SHA="2bf16726ac98d093156195bb049a663e07d3323e079c26912546f4e05c77bac5"
UDFREAD_URLS=(
  "https://archive.ubuntu.com/ubuntu/pool/universe/libu/libudfread/libudfread_${UDFREAD_VER}.orig.tar.gz"
  "https://code.videolan.org/videolan/libudfread/-/archive/${UDFREAD_VER}/libudfread-${UDFREAD_VER}.tar.gz"
)

mkdir -p "${OUT_DIR}" "${TARBALL_DIR}" "${SRC_DIR}" "${PREFIX}/lib" "${PREFIX}/include"

fetch_tarball() {
  local dest="$1"
  local expect="$2"
  shift 2
  if [ -f "${dest}" ] && [ "$(sha256sum "${dest}" | awk '{print $1}')" = "${expect}" ]; then
    echo "  [CACHE] $(basename "${dest}")"
    return 0
  fi
  local url got
  for url in "$@"; do
    echo "  [FETCH] ${url}"
    if curl -fsSL --retry 2 "${url}" -o "${dest}.tmp"; then
      got="$(sha256sum "${dest}.tmp" | awk '{print $1}')"
      if [ "${got}" = "${expect}" ]; then
        mv -f "${dest}.tmp" "${dest}"
        echo "  [OK] $(basename "${dest}") sha256=${got}"
        return 0
      fi
      echo "  [WARN] SHA-256 mismatch from ${url} (got ${got}), trying next mirror..." >&2
    else
      echo "  [WARN] Mirror failed: ${url}, trying next mirror..." >&2
    fi
    rm -f "${dest}.tmp"
  done
  echo "[ERROR] Exhausted all mirrors for $(basename "${dest}")" >&2
  exit 1
}

echo "[1/6] Fetching & verifying pinned open-source tarballs..."
fetch_tarball "${TARBALL_DIR}/ntfs3g-${NTFS3G_VER}.tgz"         "${NTFS3G_SHA}"     "${NTFS3G_URLS[@]}"
fetch_tarball "${TARBALL_DIR}/wimlib-${WIMLIB_VER}.tar.gz"      "${WIMLIB_SHA}"     "${WIMLIB_URLS[@]}"
fetch_tarball "${TARBALL_DIR}/libarchive-${LIBARCHIVE_VER}.tgz" "${LIBARCHIVE_SHA}" "${LIBARCHIVE_URLS[@]}"
fetch_tarball "${TARBALL_DIR}/hivex-${HIVEX_VER}.tar.gz"        "${HIVEX_SHA}"      "${HIVEX_URLS[@]}"
fetch_tarball "${TARBALL_DIR}/libudfread-${UDFREAD_VER}.tar.gz" "${UDFREAD_SHA}"    "${UDFREAD_URLS[@]}"

echo "[2/6] Building static libntfs-3g + mkntfs / ntfsfix / ntfscp / ntfscat / ntfsls (ARM64)..."
if [ ! -f "${PREFIX}/lib/libntfs-3g.a" ] || [ ! -x "${WORK_DIR}/cached_bins/mkntfs-arm64-static" ] || [ ! -x "${WORK_DIR}/cached_bins/ntfsfix-arm64-static" ]; then
  rm -rf "${SRC_DIR}/ntfs-3g_ntfsprogs-${NTFS3G_VER}"
  tar -xzf "${TARBALL_DIR}/ntfs3g-${NTFS3G_VER}.tgz" -C "${SRC_DIR}"
  pushd "${SRC_DIR}/ntfs-3g_ntfsprogs-${NTFS3G_VER}" >/dev/null
  ./configure \
    --host=aarch64-linux-gnu \
    --prefix="${PREFIX}" \
    --disable-shared \
    --enable-static \
    --with-fuse=none \
    --disable-ldconfig \
    --enable-ntfsprogs \
    --disable-crypto \
    --without-uuid \
    --without-hd \
    CFLAGS="-O2" \
    LDFLAGS="-static" >/dev/null
  make -C include install >/dev/null
  make -C libntfs-3g -j"${JOBS}" >/dev/null
  cp -f libntfs-3g/.libs/libntfs-3g.a "${PREFIX}/lib/"
  cp -f libntfs-3g/libntfs-3g.la "${PREFIX}/lib/" || true
  make -C ntfsprogs mkntfs ntfsfix ntfscp ntfscat ntfsls LDFLAGS="-all-static" -j"${JOBS}" >/dev/null
  mkdir -p "${WORK_DIR}/cached_bins"
  for b in mkntfs ntfsfix ntfscp ntfscat ntfsls; do
    cp -f "ntfsprogs/${b}" "${WORK_DIR}/cached_bins/${b}-arm64-static"
    "${STRIP_ARM64}" "${WORK_DIR}/cached_bins/${b}-arm64-static"
  done
  popd >/dev/null
fi
cp -f "${WORK_DIR}/cached_bins/"{mkntfs,ntfsfix,ntfscp,ntfscat,ntfsls}-arm64-static "${OUT_DIR}/"

echo "[3/6] Building static wimlib-imagex with libntfs-3g integration (ARM64)..."
if [ ! -x "${WORK_DIR}/cached_bins/wimlib-imagex-ntfs-arm64-static" ]; then
  rm -rf "${SRC_DIR}/wimlib-${WIMLIB_VER}"
  tar -xzf "${TARBALL_DIR}/wimlib-${WIMLIB_VER}.tar.gz" -C "${SRC_DIR}"
  pushd "${SRC_DIR}/wimlib-${WIMLIB_VER}" >/dev/null
  ./configure \
    --host=aarch64-linux-gnu \
    --prefix="${PREFIX}" \
    --disable-shared \
    --enable-static \
    --without-fuse \
    --with-ntfs-3g \
    CPPFLAGS="-I${PREFIX}/include" \
    CFLAGS="-O2 -I${PREFIX}/include" \
    LDFLAGS="-L${PREFIX}/lib" \
    LIBNTFS_3G_CFLAGS="-I${PREFIX}/include/ntfs-3g" \
    LIBNTFS_3G_LIBS="${PREFIX}/lib/libntfs-3g.a -pthread" \
    LIBS="${PREFIX}/lib/libntfs-3g.a -pthread -lm" >/dev/null
  make -j"${JOBS}" wimlib-imagex LDFLAGS="-all-static -L${PREFIX}/lib" >/dev/null
  mkdir -p "${WORK_DIR}/cached_bins"
  cp -f wimlib-imagex "${WORK_DIR}/cached_bins/wimlib-imagex-ntfs-arm64-static"
  "${STRIP_ARM64}" "${WORK_DIR}/cached_bins/wimlib-imagex-ntfs-arm64-static"
  popd >/dev/null
fi
cp -f "${WORK_DIR}/cached_bins/wimlib-imagex-ntfs-arm64-static" "${OUT_DIR}/"

echo "[4/6] Building static bsdtar for >4 GiB UDF Windows 11 ISO extraction (ARM64)..."
if [ ! -x "${WORK_DIR}/cached_bins/bsdtar-arm64-static" ]; then
  rm -rf "${SRC_DIR}/libarchive-${LIBARCHIVE_VER}"
  tar -xzf "${TARBALL_DIR}/libarchive-${LIBARCHIVE_VER}.tgz" -C "${SRC_DIR}"
  pushd "${SRC_DIR}/libarchive-${LIBARCHIVE_VER}" >/dev/null
  ./configure \
    --host=aarch64-linux-gnu \
    --prefix="${PREFIX}" \
    --disable-shared \
    --enable-static \
    --enable-bsdtar=static \
    --disable-bsdcpio \
    --disable-bsdcat \
    --without-xml2 \
    --without-expat \
    --without-openssl \
    --without-nettle \
    --without-lz4 \
    --without-zstd \
    --without-lzma \
    --without-bz2lib \
    --without-zlib \
    --without-iconv \
    CFLAGS="-O2" >/dev/null
  make -j"${JOBS}" bsdtar LDFLAGS="-all-static" >/dev/null
  mkdir -p "${WORK_DIR}/cached_bins"
  cp -f bsdtar "${WORK_DIR}/cached_bins/bsdtar-arm64-static"
  "${STRIP_ARM64}" "${WORK_DIR}/cached_bins/bsdtar-arm64-static"
  popd >/dev/null
fi
cp -f "${WORK_DIR}/cached_bins/bsdtar-arm64-static" "${OUT_DIR}/"

echo "[5/6] Building static libhivex (ARM64)..."
if [ ! -f "${PREFIX}/lib/libhivex.a" ] || [ ! -f "${PREFIX}/lib/libhivex_gnu.a" ]; then
  rm -rf "${SRC_DIR}/hivex-${HIVEX_VER}"
  tar -xzf "${TARBALL_DIR}/hivex-${HIVEX_VER}.tar.gz" -C "${SRC_DIR}"
  pushd "${SRC_DIR}/hivex-${HIVEX_VER}" >/dev/null
  ./configure \
    --host=aarch64-linux-gnu \
    --prefix="${PREFIX}" \
    --disable-shared \
    --enable-static \
    --disable-ocaml \
    --disable-perl \
    --disable-python \
    --disable-ruby \
    --disable-nls \
    ac_cv_func_malloc_0_nonnull=yes \
    ac_cv_func_realloc_0_nonnull=yes \
    CFLAGS="-O2" >/dev/null
  make -C gnulib/lib -j"${JOBS}" >/dev/null
  make -C lib -j"${JOBS}" >/dev/null
  cp -f include/hivex.h "${PREFIX}/include/"
  cp -f lib/.libs/libhivex.a "${PREFIX}/lib/libhivex.a"
  cp -f gnulib/lib/.libs/libgnu.a "${PREFIX}/lib/libhivex_gnu.a"
  popd >/dev/null
fi

echo "[6/6] Compiling bixi-hivepatch, bixi-wingpt, bixi-mkvirtgpt, and bixi-udfextract (ARM64 static)..."
"${CC_ARM64}" -O2 -static -Wall -Wextra \
  -I"${PREFIX}/include" \
  "${REPO_DIR}/tools/bixi_hivepatch.c" \
  "${PREFIX}/lib/libhivex.a" \
  "${PREFIX}/lib/libhivex_gnu.a" \
  -o "${OUT_DIR}/bixi-hivepatch-arm64-static"
"${STRIP_ARM64}" "${OUT_DIR}/bixi-hivepatch-arm64-static"

"${CC_ARM64}" -O2 -static -Wall -Wextra \
  "${REPO_DIR}/tools/bixi_wingpt.c" \
  -o "${OUT_DIR}/bixi-wingpt-arm64-static"
"${STRIP_ARM64}" "${OUT_DIR}/bixi-wingpt-arm64-static"

"${CC_ARM64}" -O2 -static -Wall -Wextra \
  "${REPO_DIR}/tools/mk_virtgpt.c" \
  -o "${OUT_DIR}/bixi-mkvirtgpt-arm64-static"
"${STRIP_ARM64}" "${OUT_DIR}/bixi-mkvirtgpt-arm64-static"

rm -rf "${SRC_DIR}/libudfread-${UDFREAD_VER}"
tar -xzf "${TARBALL_DIR}/libudfread-${UDFREAD_VER}.tar.gz" -C "${SRC_DIR}"
sed \
  -e "s/@UDFREAD_VERSION@/${UDFREAD_VER}/g" \
  -e "s/@UDFREAD_VERSION_MAJOR@/1/g" \
  -e "s/@UDFREAD_VERSION_MINOR@/1/g" \
  -e "s/@UDFREAD_VERSION_MICRO@/2/g" \
  "${SRC_DIR}/libudfread-${UDFREAD_VER}/src/udfread-version.h.in" \
  > "${SRC_DIR}/libudfread-${UDFREAD_VER}/src/udfread-version.h"

# Apply upstream VideoLAN libudfread commit 631163b9 ("fix: Accept nonzero UDF partitions")
# required for Microsoft oscdimg Windows 11 ISOs where PartitionDescriptor.number != 0 (e.g. 8192),
# commit f30f836f (skip deleted FIDs), and export exact byte-granular UDF extent descriptors
# so bixi-udfextract never rounds multi-extent ad[i].length to 2048-byte block boundaries.
python3 - "${SRC_DIR}/libudfread-${UDFREAD_VER}/src/udfread.c" <<'PY'
import pathlib, sys
p = pathlib.Path(sys.argv[1])
src = p.read_text()
old_vds = "if (_read_vds(input, 0, &vds) < 0) {"
new_vds = "if (_read_vds(input, -1, &vds) < 0) {"
assert old_vds in src, "Expected _read_vds(input, 0, &vds) not found in udfread.c"
src = src.replace(old_vds, new_vds, 1)
old_fid = "if (fid.characteristic & CHAR_FLAG_PARENT) {\n            continue;\n        }"
new_fid = "if (fid.characteristic & (CHAR_FLAG_PARENT | 0x04)) {\n            continue;\n        }"
assert old_fid in src, "Expected CHAR_FLAG_PARENT check not found in udfread.c"
src = src.replace(old_fid, new_fid, 1)
src += """

/* Exact byte-granular extent export for bixi-udfextract */
struct bixi_udf_extent {
    uint64_t phys_byte_off;
    uint32_t byte_len;
    uint8_t  extent_type;
};

int bixi_udfread_is_inline(UDFFILE *p);
uint32_t bixi_udfread_num_extents(UDFFILE *p);
int bixi_udfread_get_extent(UDFFILE *p, uint32_t idx, struct bixi_udf_extent *out);

int bixi_udfread_is_inline(UDFFILE *p)
{
    if (!p || !p->fe) {
        return -1;
    }
    return p->fe->content_inline ? 1 : 0;
}

uint32_t bixi_udfread_num_extents(UDFFILE *p)
{
    if (!p || !p->fe || p->fe->content_inline) {
        return 0;
    }
    return p->fe->u.ads.num_ad;
}

int bixi_udfread_get_extent(UDFFILE *p, uint32_t idx, struct bixi_udf_extent *out)
{
    int part_idx;
    const struct long_ad *ad;

    if (!p || !p->fe || !out || p->fe->content_inline || idx >= p->fe->u.ads.num_ad) {
        return -1;
    }
    ad = &p->fe->u.ads.ad[idx];
    out->byte_len    = ad->length;
    out->extent_type = ad->extent_type;
    if (ad->extent_type == ECMA_AD_EXTENT_NORMAL) {
        part_idx = _partition_index(p->udf, ad->partition);
        if (part_idx < 0) {
            return -1;
        }
        out->phys_byte_off = ((uint64_t)p->udf->part.p[part_idx].lba + (uint64_t)ad->lba) * (uint64_t)UDF_BLOCK_SIZE;
    } else {
        out->phys_byte_off = 0;
    }
    return 0;
}
"""
p.write_text(src)
PY

"${CC_ARM64}" -O2 -static -Wall -Wextra \
  -D_FILE_OFFSET_BITS=64 -DHAVE_UNISTD_H=1 -DHAVE_FCNTL_H=1 \
  -I"${SRC_DIR}/libudfread-${UDFREAD_VER}/src" \
  "${REPO_DIR}/tools/bixi_udfextract.c" \
  "${SRC_DIR}/libudfread-${UDFREAD_VER}/src/udfread.c" \
  "${SRC_DIR}/libudfread-${UDFREAD_VER}/src/ecma167.c" \
  "${SRC_DIR}/libudfread-${UDFREAD_VER}/src/default_blockinput.c" \
  -o "${OUT_DIR}/bixi-udfextract-arm64-static"
"${STRIP_ARM64}" "${OUT_DIR}/bixi-udfextract-arm64-static"

# Verify every produced binary is statically linked ARM64 and wimlib includes ntfs-3g
for bin in "${OUT_DIR}"/*-arm64-static; do
  info="$(file "${bin}")"
  case "${info}" in
    *"ARM aarch64"*statically\ linked*) ;;
    *)
      echo "[ERROR] Binary is not statically linked ARM64: ${info}" >&2
      exit 1
      ;;
  esac
done

if strings "${OUT_DIR}/wimlib-imagex-ntfs-arm64-static" | grep -q "without-ntfs-3g"; then
  echo "[ERROR] wimlib-imagex-ntfs-arm64-static was built without libntfs-3g!" >&2
  exit 1
fi

echo "[OK] Built all 11 static ARM64 phone utilities in ${OUT_DIR}:"
ls -lh "${OUT_DIR}"/*-arm64-static
