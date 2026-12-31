#!/system/bin/sh
# bixi-woa Stage 2B Helper: Stage Official Microsoft Windows 11 24H2 (Build 26100)
# ARM64 WinPE into rawdump (+1 MiB) as a virtual 512B-sector GPT/FAT32 disk.
#
# Safety & Compliance Guarantees:
#   - ZERO modifications to physical UFS GPT partition table.
#   - Preserves the stock 1 MiB Qualcomm Raw_Dmp! header on rawdump (sda25) untouched
#     and backs it up to /sdcard/Download/bixi_rawdump_head1m_bak.bin first.
#   - ZERO Microsoft proprietary binaries hosted in Akenari011/bixi-woa; all CABs are
#     fetched directly from Microsoft CDN (download.microsoft.com) with SHA-256 checks.
#   - Clean revert anytime:
#       dd if=/dev/zero of=/dev/block/by-name/rawdump bs=1M seek=1 count=299 conv=fsync
#
# SPDX-License-Identifier: BSD-2-Clause-Patent

set -eu

RELEASE_TAG="${BIXI_RELEASE_TAG:-v0.2.5-stage2-winpe}"
GH_BASE="${BIXI_GH_BASE:-https://github.com/Akenari011/bixi-woa/releases/download/${RELEASE_TAG}}"
MS_BASE="https://download.microsoft.com/download/a4a79e7a-f085-41c4-aebf-2538fd000790/adkwinpeaddons/Installers"

LOGFS="${BIXI_LOGFS:-/dev/logfs}"
RAWDUMP_LINK="/dev/block/by-name/rawdump"
CACHE="/data/local/tmp/bixi_ms_cache"
STAGE="/data/local/tmp/bixi_winpe_stage"
MNT="${STAGE}/mnt"
LOOPDEV=""

CAB_BIN="${CACHE}/cabextract"
WIM_BIN="${CACHE}/wimlib-imagex"
GPT_BIN="${CACHE}/bixi-mkvirtgpt"

CAB_UAP="e4ef343897232361feeab2810591d8ae.cab"
SHA_UAP="b2cda6e142ec4729d07c648e02b764df4163614c1366987e472b774a0b1e7007"

CAB_BCD="13334584cdbf659a8dd105fc34851ea3.cab"
SHA_BCD="9373cdbf85d192437b2b7f8fd003ba5e97c9c4265b568d26ef63a2d94034abfb"

CAB_MUI="e7a23bd4ab45aa717a3e0b2fa877dce9.cab"
SHA_MUI="500032ccd2a12db6da1963e0bcb7d0848cb3465dd32cda014aa5ca6aee0a1a84"

CAB_WIM="8686aa39453398c3a04c1edaac29ca7a.cab"
SHA_WIM="bcf2d10a27af94c98d1ebce25121cfbf39ae35cc629c71396f94730f813bb48a"

SHA_LOADER_DEFAULT="49ef46c78867cc45e7ed9bd031ed0bc787f8fd6212c28980c2e663d23f29cc25"
SHA_CAB_BIN="d5a7d0e30f073a5a6a534e0fce323f491f09cf2c7482e9f9aa0dcb4e5ba1ef5e"
SHA_WIM_BIN="9f7516d1cf90a2a3f177502ac284683d830cf1f1f3ce3153b8d73df1d9606622"
SHA_GPT_BIN="817753ce30515fa8dce63c211e798d6d8334eafac0a2bbfc68835cb4ffacb090"

SHA_BOOTMGFW="fae47d78487e781aa06466775cb461adeb7ff7f887fe2c15295bb2eb4f4954e1"
SHA_BCD_FILE="18582af647e3d089ff560500fa90ac8bf3cd55ba56011ed9707647f73bfa6e6c"
SHA_BOOTSDI="cd2c00ce027687ce4a8bdc967f26a8ab82f651c9becd703658ba282ec49702bd"

cleanup() {
  if [ -d "${MNT}" ]; then
    umount "${MNT}" 2>/dev/null || true
  fi
  if [ -n "${LOOPDEV}" ]; then
    losetup -d "${LOOPDEV}" 2>/dev/null || true
  fi
}
trap cleanup EXIT INT TERM

sha256_of() {
  sha256sum "$1" | awk '{print $1}'
}

verify_sha() {
  file="$1"
  expect="$2"
  got="$(sha256_of "$file")"
  if [ "$got" != "$expect" ]; then
    echo "[ERROR] SHA-256 mismatch for $file"
    echo "  expected: $expect"
    echo "  got     : $got"
    exit 1
  fi
  echo "  [OK] $(basename "$file") sha256=${got}"
}

fetch_cached() {
  url="$1"
  dest="$2"
  expect="$3"
  if [ -f "$dest" ] && [ "$(sha256_of "$dest")" = "$expect" ]; then
    echo "  [CACHE HIT] $(basename "$dest") sha256=${expect}"
    return 0
  fi
  echo "  Downloading $(basename "$dest")..."
  curl -fL --progress-bar "$url" -o "${dest}.tmp"
  verify_sha "${dest}.tmp" "$expect"
  mv -f "${dest}.tmp" "$dest"
}

echo "=================================================================="
echo " bixi-woa: Zero-Hub Win11 24H2 (26100) ARM64 WinPE rawdump Setup"
echo "=================================================================="

# 0. Strict safety checks on rawdump & logfs
if [ ! -d "${LOGFS}" ] || [ ! -w "${LOGFS}" ]; then
  echo "[ERROR] ${LOGFS} is not writable. Run as root on bixi."
  exit 1
fi
if [ ! -e "${RAWDUMP_LINK}" ]; then
  echo "[ERROR] ${RAWDUMP_LINK} does not exist."
  exit 1
fi
RAWDUMP="$(readlink -f "${RAWDUMP_LINK}")"
RAWDUMP_SZ="$(blockdev --getsize64 "${RAWDUMP}")"
if [ "${RAWDUMP_SZ}" -ne 314572800 ]; then
  echo "[ERROR] Refusing to touch ${RAWDUMP}: size=${RAWDUMP_SZ} != 314572800 (300 MiB)"
  exit 1
fi
if awk -v d="${RAWDUMP}" '$1==d {found=1} END{exit !found}' /proc/mounts; then
  echo "[ERROR] Refusing to touch ${RAWDUMP}: partition is currently mounted!"
  exit 1
fi
HEAD8="$(dd if="${RAWDUMP}" bs=8 count=1 2>/dev/null | od -An -tx1 | tr -d ' \n')"
echo "[SAFE] Verified rawdump=${RAWDUMP} (300 MiB, unmounted, head8=${HEAD8})"

if [ ! -f /sdcard/Download/bixi_rawdump_head1m_bak.bin ]; then
  dd if="${RAWDUMP}" of=/sdcard/Download/bixi_rawdump_head1m_bak.bin bs=1M count=1 2>/dev/null
  echo "[SAFE] Backed up original 1 MiB rawdump header -> /sdcard/Download/bixi_rawdump_head1m_bak.bin"
fi

mkdir -p "${CACHE}"
rm -rf "${STAGE}"
mkdir -p "${STAGE}/ext" "${MNT}"

echo "[1/7] Fetching open-source BixiWoaLoader (${RELEASE_TAG}) & static ARM64 tools..."
fetch_cached "${GH_BASE}/BOOTAA64.EFI"                "${CACHE}/BOOTAA64.EFI" "${SHA_LOADER_DEFAULT}"
fetch_cached "${GH_BASE}/cabextract-1.11-arm64-static" "${CAB_BIN}"            "${SHA_CAB_BIN}"
fetch_cached "${GH_BASE}/wimlib-imagex-arm64-static"   "${WIM_BIN}"            "${SHA_WIM_BIN}"
fetch_cached "${GH_BASE}/bixi-mkvirtgpt-arm64-static"  "${GPT_BIN}"            "${SHA_GPT_BIN}"
chmod 0755 "${CAB_BIN}" "${WIM_BIN}" "${GPT_BIN}"

echo "[2/7] Fetching official Microsoft Win11 24H2 (26100) ARM64 WinPE CABs (~322 MiB)..."
fetch_cached "${MS_BASE}/${CAB_UAP}" "${CACHE}/${CAB_UAP}" "${SHA_UAP}"
fetch_cached "${MS_BASE}/${CAB_BCD}" "${CACHE}/${CAB_BCD}" "${SHA_BCD}"
fetch_cached "${MS_BASE}/${CAB_MUI}" "${CACHE}/${CAB_MUI}" "${SHA_MUI}"
fetch_cached "${MS_BASE}/${CAB_WIM}" "${CACHE}/${CAB_WIM}" "${SHA_WIM}"

echo "[3/7] Extracting official ARM64 bootmgfw.efi, BCD, boot.sdi, fonts, MUI, and winpe.wim..."
"${CAB_BIN}" -q -d "${STAGE}/ext" \
  -F fil64d56a4a9083ab078bf24e6c06c7696d \
  -F fil321a21d291a416daf144125ab2d3ba5d \
  -F fil6f545033b0598fe01669236f240a8cf4 \
  -F fila67e8b3ac98241e38763460d4d0b2e57 \
  -F fila9173a41a7495d17b9282d42983dd3cd \
  -F filcd49672825a00f7eb126b7c4b8cc6211 \
  -F fil0044398d0b4b964d55fd6452f25bf0a3 \
  "${CACHE}/${CAB_UAP}"

"${CAB_BIN}" -q -d "${STAGE}/ext" \
  -F filf6356703147169a9a35ca5b2c66bd584 \
  "${CACHE}/${CAB_BCD}"

"${CAB_BIN}" -q -d "${STAGE}/ext" \
  -F fil4d1e1a24679993351570b3a1a9b1fb1c \
  "${CACHE}/${CAB_MUI}"

"${CAB_BIN}" -q -d "${STAGE}/ext" \
  -F fil5f72e8ecdc1570b7c59ebb89c3be8355 \
  "${CACHE}/${CAB_WIM}"

verify_sha "${STAGE}/ext/fil64d56a4a9083ab078bf24e6c06c7696d" "${SHA_BOOTMGFW}"
verify_sha "${STAGE}/ext/filf6356703147169a9a35ca5b2c66bd584" "${SHA_BCD_FILE}"
verify_sha "${STAGE}/ext/fil321a21d291a416daf144125ab2d3ba5d" "${SHA_BOOTSDI}"

echo "[4/7] Fast-trimming offline servicingstack + CJK boot fonts + emoji font (~3s, zero recompress)..."
WIM_WORK="${STAGE}/boot.wim"
mv -f "${STAGE}/ext/fil5f72e8ecdc1570b7c59ebb89c3be8355" "${WIM_WORK}"

"${WIM_BIN}" dir "${WIM_WORK}" 1 | awk '
{
  p = $0
  low = tolower(p)
  n = split(p, parts, "/")
  if (index(p, "/Windows/WinSxS/") == 1 && n == 4) {
    if (low ~ /servicingstack|s\.\.ck-mof-onecoreadmin|s\.\.-installers-onecore|s\.\.llers-onecore-extra|s\.\.gstack-boot-onecore|s\.\.stack-termsrv-extra|s\.\.cingstack-onecoreds|s\.\.stack-inetsrv-extra|s\.\.ransformers-onecore|fonts-chs-boot|fonts-cht-boot|fonts-jpn-boot|fonts-kor-boot/) {
      print "delete --recursive --force \"" p "\""
    }
  } else if (low == "/windows/fonts/seguiemj.ttf" ||
             low == "/windows/boot/fonts/chs_boot.ttf" ||
             low == "/windows/boot/fonts/cht_boot.ttf" ||
             low == "/windows/boot/fonts/jpn_boot.ttf" ||
             low == "/windows/boot/fonts/kor_boot.ttf" ||
             (index(low, "/windows/winsxs/") == 1 && index(low, "seguiemj.ttf") > 0)) {
    print "delete --force \"" p "\""
  }
}' > "${STAGE}/trim_cmds.txt"

RULE_CNT="$(wc -l < "${STAGE}/trim_cmds.txt")"
echo "  Generated ${RULE_CNT} safe non-runtime trim rules."
if [ "${RULE_CNT}" -lt 20 ]; then
  echo "[ERROR] Unexpected trim rule count (${RULE_CNT}); aborting."
  exit 1
fi

"${WIM_BIN}" update "${WIM_WORK}" 1 < "${STAGE}/trim_cmds.txt" >/dev/null
"${WIM_BIN}" optimize "${WIM_WORK}" >/dev/null
"${WIM_BIN}" verify "${WIM_WORK}" >/dev/null

WIM_SZ="$(stat -c %s "${WIM_WORK}")"
echo "  [OK] Trimmed & verified Build 26100 boot.wim: ${WIM_SZ} bytes ($((WIM_SZ / 1048576)) MiB)"
if [ "${WIM_SZ}" -gt 300000000 ]; then
  echo "[ERROR] boot.wim (${WIM_SZ} B) still exceeds 298 MiB virtual FAT32 budget!"
  exit 1
fi

echo "[5/7] Building 298.75 MiB 512B-sector FAT32 image (BIXI_WINPE)..."
FAT_IMG="${STAGE}/fat32.img"
dd if=/dev/zero of="${FAT_IMG}" bs=4096 count=0 seek=76480 2>/dev/null

if command -v newfs_msdos >/dev/null 2>&1; then
  newfs_msdos -F 32 -c 8 -L BIXI_WINPE -s 611840 "${FAT_IMG}"
elif command -v mkfs.vfat >/dev/null 2>&1; then
  mkfs.vfat -F 32 -s 8 -n BIXI_WINPE "${FAT_IMG}"
else
  echo "[ERROR] Neither newfs_msdos nor mkfs.vfat found on device."
  exit 1
fi

if ! mount -t vfat -o loop "${FAT_IMG}" "${MNT}" 2>/dev/null; then
  LOOPDEV="$(losetup -f -s "${FAT_IMG}" 2>/dev/null || losetup -f --show "${FAT_IMG}")"
  mount -t vfat "${LOOPDEV}" "${MNT}"
fi

mkdir -p "${MNT}/EFI/Microsoft/Boot/Fonts" \
         "${MNT}/EFI/Microsoft/Boot/Resources" \
         "${MNT}/EFI/Microsoft/Boot/en-us" \
         "${MNT}/boot" \
         "${MNT}/sources"

cp -f "${STAGE}/ext/fil64d56a4a9083ab078bf24e6c06c7696d"  "${MNT}/EFI/Microsoft/Boot/bootmgfw.efi"
cp -f "${STAGE}/ext/filf6356703147169a9a35ca5b2c66bd584"  "${MNT}/EFI/Microsoft/Boot/BCD"
cp -f "${STAGE}/ext/fil6f545033b0598fe01669236f240a8cf4"  "${MNT}/EFI/Microsoft/Boot/boot.stl"
cp -f "${STAGE}/ext/fila67e8b3ac98241e38763460d4d0b2e57"  "${MNT}/EFI/Microsoft/Boot/Resources/bootres.dll"
cp -f "${STAGE}/ext/fila9173a41a7495d17b9282d42983dd3cd"  "${MNT}/EFI/Microsoft/Boot/Fonts/segoe_slboot.ttf"
cp -f "${STAGE}/ext/filcd49672825a00f7eb126b7c4b8cc6211"  "${MNT}/EFI/Microsoft/Boot/Fonts/segmono_boot.ttf"
cp -f "${STAGE}/ext/fil0044398d0b4b964d55fd6452f25bf0a3"  "${MNT}/EFI/Microsoft/Boot/Fonts/wgl4_boot.ttf"
cp -f "${STAGE}/ext/fil4d1e1a24679993351570b3a1a9b1fb1c"  "${MNT}/EFI/Microsoft/Boot/en-us/bootmgfw.efi.mui"
cp -f "${STAGE}/ext/fil321a21d291a416daf144125ab2d3ba5d"  "${MNT}/boot/boot.sdi"
cp -f "${WIM_WORK}"                                       "${MNT}/sources/boot.wim"

sync
df -h "${MNT}"
umount "${MNT}"
if [ -n "${LOOPDEV}" ]; then
  losetup -d "${LOOPDEV}" 2>/dev/null || true
  LOOPDEV=""
fi

echo "[6/7] Writing Virtual GPT + FAT32 into ${RAWDUMP} at +1 MiB (leaving 0..1 MiB Raw_Dmp! intact)..."
"${GPT_BIN}" write-hdr "${RAWDUMP}" 1048576 313524224
dd if="${FAT_IMG}" of="${RAWDUMP}" bs=4096 seek=288 conv=fsync status=progress 2>&1 || \
  dd if="${FAT_IMG}" of="${RAWDUMP}" bs=4096 seek=288 conv=fsync
"${GPT_BIN}" verify "${RAWDUMP}" 1048576 313524224

HEAD8_AFTER="$(dd if="${RAWDUMP}" bs=8 count=1 2>/dev/null | od -An -tx1 | tr -d ' \n')"
if [ "${HEAD8_AFTER}" != "${HEAD8}" ]; then
  echo "[ERROR] Unexpected change in rawdump 0..8B header (${HEAD8} -> ${HEAD8_AFTER})!"
  exit 1
fi
echo "  [SAFE] Verified rawdump 0..8B stock Raw_Dmp! header untouched (${HEAD8_AFTER})"

echo "[7/7] Updating /dev/logfs/EFI/BOOT/BOOTAA64.EFI -> ${RELEASE_TAG}..."
mkdir -p "${LOGFS}/EFI/BOOT"
cp -f "${CACHE}/BOOTAA64.EFI" "${LOGFS}/EFI/BOOT/BOOTAA64.EFI"
sync

rm -rf "${STAGE}"
df -h "${LOGFS}"
echo "=================================================================="
echo " ALL DONE! Zero-Hub Win11 24H2 (26100) ARM64 WinPE is READY!"
echo " Next: svc power reboot pabl  ->  Reboot > UEFI ESP"
echo "=================================================================="
