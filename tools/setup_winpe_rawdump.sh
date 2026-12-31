#!/system/bin/sh
# bixi-woa Stage 2C Helper: Stage Official Microsoft Windows 11 24H2 (Build 26100)
# ARM64 WinPE + Clean-Room Synaptics S3910 Touch Driver into rawdump (+1 MiB).
#
# Safety & Compliance Guarantees:
#   - ZERO modifications to physical UFS GPT partition table.
#   - Preserves the stock 1 MiB Qualcomm Raw_Dmp! header on rawdump (sda25) untouched
#     and backs it up to /sdcard/Download/bixi_rawdump_head1m_bak.bin first.
#   - ZERO Microsoft proprietary binaries hosted in Akenari011/bixi-woa; all CABs are
#     fetched directly from Microsoft CDN (download.microsoft.com) with SHA-256 checks,
#     and BCD / SOFTWARE hives are patched locally on-device via open-source bixi-hivepatch.
#   - Reuses /data/local/tmp/bixi_ms_cache/ so incremental driver updates take ~15 seconds.
#   - Clean revert anytime:
#       dd if=/dev/zero of=/dev/block/by-name/rawdump bs=1M seek=1 count=299 conv=fsync
#
# SPDX-License-Identifier: BSD-2-Clause-Patent

set -eu

RELEASE_TAG="${BIXI_RELEASE_TAG:-v0.2.6-stage2-touch}"
GH_BASE="${BIXI_GH_BASE:-https://github.com/Akenari011/bixi-woa/releases/download/${RELEASE_TAG}}"
GH_BASE_PREV="https://github.com/Akenari011/bixi-woa/releases/download/v0.2.5-stage2-winpe"
MS_BASE="https://download.microsoft.com/download/a4a79e7a-f085-41c4-aebf-2538fd000790/adkwinpeaddons/Installers"

LOGFS="${BIXI_LOGFS:-/dev/logfs}"
RAWDUMP_LINK="/dev/block/by-name/rawdump"
CACHE="/data/local/tmp/bixi_ms_cache"
STAGE="/data/local/tmp/bixi_winpe_stage"

CAB_BIN="${CACHE}/cabextract"
WIM_BIN="${CACHE}/wimlib-imagex"
GPT_BIN="${CACHE}/bixi-mkvirtgpt"
MKFS_BIN="${CACHE}/mkfs.fat"
MTOOLS_BIN="${CACHE}/mtools"
HIVE_BIN="${CACHE}/bixi-hivepatch"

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
SHA_MKFS_BIN="31d666cddcbcdb2a719e5cea0d20c772313e25f600c996a4731d8efab6ddff3a"
SHA_MTOOLS_BIN="aa502e0754eedb9743dc2ba58f0eee4c7e30604091686e532dd8bd759031bdd4"

# Stage 2C open-source touch driver + hive patcher assets (r8)
SHA_HIVE_BIN="a90af851f4b98e6a9b321681ef465f8433f210fef2b4f461be3f634007993e5b"
SHA_TOUCH_SYS="f076e34c2bb75e762c239d76b887d8728336dd44234c20bbcb057ead5eadc930"
SHA_TOUCH_INF="4411783f94a5938515e90e619f537c1acbf33003252287f566098e2b102385d0"
SHA_TOUCH_CAT="144f25e1bee88ad4bbaa6d6446107040cbe7f6a21eca5a8c1a4d29fcbb5ce150"
SHA_CERT_BLOB="125a2b99009b5decefd440449c85ab11f5717bf7a17e425473fe38c9e4c52b60"
SHA_STARTNET="f55949178046e96dfa0dddbf35bd187cdc156217e8313982238bd6950df60fa7"
CERT_THUMB="64C54C4D732627535B0985BBD264F7749BBACA82"

SHA_BOOTMGFW="fae47d78487e781aa06466775cb461adeb7ff7f887fe2c15295bb2eb4f4954e1"
SHA_BCD_FILE="18582af647e3d089ff560500fa90ac8bf3cd55ba56011ed9707647f73bfa6e6c"
SHA_BOOTSDI="cd2c00ce027687ce4a8bdc967f26a8ab82f651c9becd703658ba282ec49702bd"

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
    echo "  [CACHE HIT] $(basename "$dest")"
    return 0
  fi
  echo "  Downloading $(basename "$dest")..."
  curl -fL --progress-bar "$url" -o "${dest}.tmp"
  verify_sha "${dest}.tmp" "$expect"
  mv -f "${dest}.tmp" "$dest"
}

echo "=================================================================="
echo " bixi-woa Stage 2C: Win11 24H2 WinPE + S3910 Touch Driver Setup"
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

mkdir -p "${CACHE}/touch_v026"
rm -rf "${STAGE}"
mkdir -p "${STAGE}/ext" "${STAGE}/bin" "${STAGE}/touch"

echo "[1/7] Fetching open-source tools & Stage 2C S3910 touch driver (cached tools skipped)..."
fetch_cached "${GH_BASE_PREV}/BOOTAA64.EFI"                     "${CACHE}/BOOTAA64.EFI" "${SHA_LOADER_DEFAULT}"
fetch_cached "${GH_BASE_PREV}/cabextract-1.11-arm64-static"     "${CAB_BIN}"            "${SHA_CAB_BIN}"
fetch_cached "${GH_BASE_PREV}/wimlib-imagex-arm64-static"       "${WIM_BIN}"            "${SHA_WIM_BIN}"
fetch_cached "${GH_BASE_PREV}/bixi-mkvirtgpt-arm64-static"      "${GPT_BIN}"            "${SHA_GPT_BIN}"
fetch_cached "${GH_BASE_PREV}/mkfs.fat-4.2-arm64-static"        "${MKFS_BIN}"           "${SHA_MKFS_BIN}"
fetch_cached "${GH_BASE_PREV}/mtools-4.0.44-noiconv-arm64-static" "${MTOOLS_BIN}"       "${SHA_MTOOLS_BIN}"

fetch_cached "${GH_BASE}/bixi-hivepatch-arm64-static"           "${HIVE_BIN}"                             "${SHA_HIVE_BIN}"
fetch_cached "${GH_BASE}/BixiTouchS3910_r8.sys"                 "${CACHE}/touch_v026/BixiTouchS3910_r8.sys" "${SHA_TOUCH_SYS}"
fetch_cached "${GH_BASE}/BixiTouchS3910.inf"                    "${CACHE}/touch_v026/BixiTouchS3910.inf"  "${SHA_TOUCH_INF}"
fetch_cached "${GH_BASE}/BixiTouchS3910_r8.cat"                 "${CACHE}/touch_v026/BixiTouchS3910_r8.cat" "${SHA_TOUCH_CAT}"
fetch_cached "${GH_BASE}/bixi_testsign.regblob"                 "${CACHE}/touch_v026/bixi_testsign.regblob" "${SHA_CERT_BLOB}"
fetch_cached "${GH_BASE}/startnet_r8.cmd"                       "${CACHE}/touch_v026/startnet_r8.cmd"     "${SHA_STARTNET}"

chmod 0755 "${CAB_BIN}" "${WIM_BIN}" "${GPT_BIN}" "${MKFS_BIN}" "${MTOOLS_BIN}" "${HIVE_BIN}"
ln -sf "${MTOOLS_BIN}" "${STAGE}/bin/mmd"
ln -sf "${MTOOLS_BIN}" "${STAGE}/bin/mcopy"
ln -sf "${MTOOLS_BIN}" "${STAGE}/bin/mdir"

echo "[2/7] Fetching official Microsoft Win11 24H2 (26100) ARM64 WinPE CABs (cached if present)..."
fetch_cached "${MS_BASE}/${CAB_UAP}" "${CACHE}/${CAB_UAP}" "${SHA_UAP}"
fetch_cached "${MS_BASE}/${CAB_BCD}" "${CACHE}/${CAB_BCD}" "${SHA_BCD}"
fetch_cached "${MS_BASE}/${CAB_MUI}" "${CACHE}/${CAB_MUI}" "${SHA_MUI}"
fetch_cached "${MS_BASE}/${CAB_WIM}" "${CACHE}/${CAB_WIM}" "${SHA_WIM}"

echo "[3/7] Extracting official ARM64 boot files & winpe.wim..."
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

echo "[4/7] Patching BCD (testsigning) + injecting S3910 driver, cert & startnet.cmd into boot.wim..."
"${HIVE_BIN}" patch-bcd "${STAGE}/ext/filf6356703147169a9a35ca5b2c66bd584"

WIM_WORK="${STAGE}/boot.wim"
mv -f "${STAGE}/ext/fil5f72e8ecdc1570b7c59ebb89c3be8355" "${WIM_WORK}"

# Extract SOFTWARE hive from WIM and inject test-signing root cert into ROOT + TrustedPublisher
"${WIM_BIN}" extract "${WIM_WORK}" 1 /Windows/System32/config/SOFTWARE --dest-dir="${STAGE}" --no-acls --no-attributes >/dev/null
"${HIVE_BIN}" inject-cert "${STAGE}/SOFTWARE" "${CERT_THUMB}" "${CACHE}/touch_v026/bixi_testsign.regblob"

cp -f "${CACHE}/touch_v026/BixiTouchS3910_r8.sys" "${STAGE}/touch/BixiTouchS3910.sys"
cp -f "${CACHE}/touch_v026/BixiTouchS3910.inf" "${STAGE}/touch/"
cp -f "${CACHE}/touch_v026/BixiTouchS3910_r8.cat" "${STAGE}/touch/BixiTouchS3910.cat"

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
}' > "${STAGE}/wim_cmds.txt"

cat >> "${STAGE}/wim_cmds.txt" <<EOF
delete --force "/Windows/System32/config/SOFTWARE"
add "${STAGE}/SOFTWARE" "/Windows/System32/config/SOFTWARE"
delete --force "/Windows/System32/startnet.cmd"
add "${CACHE}/touch_v026/startnet_r8.cmd" "/Windows/System32/startnet.cmd"
add "${STAGE}/touch" "/bixi/touch"
EOF

"${WIM_BIN}" update "${WIM_WORK}" 1 < "${STAGE}/wim_cmds.txt" >/dev/null
"${WIM_BIN}" optimize "${WIM_WORK}" >/dev/null
"${WIM_BIN}" verify "${WIM_WORK}" >/dev/null

WIM_SZ="$(stat -c %s "${WIM_WORK}")"
echo "  [OK] Patched & verified Build 26100 boot.wim: ${WIM_SZ} bytes ($((WIM_SZ / 1048576)) MiB)"
if [ "${WIM_SZ}" -gt 300000000 ]; then
  echo "[ERROR] boot.wim (${WIM_SZ} B) exceeds 298 MiB virtual FAT32 budget!"
  exit 1
fi

echo "[5/7] Building 298.75 MiB 512B-sector FAT32 image in userspace (mkfs.fat + mtools)..."
FAT_IMG="${STAGE}/fat32.img"
dd if=/dev/zero of="${FAT_IMG}" bs=131072 count=2390 2>/dev/null
"${MKFS_BIN}" -F 32 -S 512 -s 8 -n BIXI_WINPE "${FAT_IMG}"

export HOME="${STAGE}"
export MTOOLSRC="/dev/null"
export MTOOLS_SKIP_CHECK=1

"${STAGE}/bin/mmd" -i "${FAT_IMG}" \
  ::/EFI ::/EFI/Microsoft ::/EFI/Microsoft/Boot \
  ::/EFI/Microsoft/Boot/Fonts ::/EFI/Microsoft/Boot/Resources ::/EFI/Microsoft/Boot/en-us \
  ::/boot ::/sources

"${STAGE}/bin/mcopy" -i "${FAT_IMG}" "${STAGE}/ext/fil64d56a4a9083ab078bf24e6c06c7696d" ::/EFI/Microsoft/Boot/bootmgfw.efi
"${STAGE}/bin/mcopy" -i "${FAT_IMG}" "${STAGE}/ext/filf6356703147169a9a35ca5b2c66bd584" ::/EFI/Microsoft/Boot/BCD
"${STAGE}/bin/mcopy" -i "${FAT_IMG}" "${STAGE}/ext/fil6f545033b0598fe01669236f240a8cf4" ::/EFI/Microsoft/Boot/boot.stl
"${STAGE}/bin/mcopy" -i "${FAT_IMG}" "${STAGE}/ext/fila67e8b3ac98241e38763460d4d0b2e57" ::/EFI/Microsoft/Boot/Resources/bootres.dll
"${STAGE}/bin/mcopy" -i "${FAT_IMG}" "${STAGE}/ext/fila9173a41a7495d17b9282d42983dd3cd" ::/EFI/Microsoft/Boot/Fonts/segoe_slboot.ttf
"${STAGE}/bin/mcopy" -i "${FAT_IMG}" "${STAGE}/ext/filcd49672825a00f7eb126b7c4b8cc6211" ::/EFI/Microsoft/Boot/Fonts/segmono_boot.ttf
"${STAGE}/bin/mcopy" -i "${FAT_IMG}" "${STAGE}/ext/fil0044398d0b4b964d55fd6452f25bf0a3" ::/EFI/Microsoft/Boot/Fonts/wgl4_boot.ttf
"${STAGE}/bin/mcopy" -i "${FAT_IMG}" "${STAGE}/ext/fil4d1e1a24679993351570b3a1a9b1fb1c" ::/EFI/Microsoft/Boot/en-us/bootmgfw.efi.mui
"${STAGE}/bin/mcopy" -i "${FAT_IMG}" "${STAGE}/ext/fil321a21d291a416daf144125ab2d3ba5d" ::/boot/boot.sdi
"${STAGE}/bin/mcopy" -i "${FAT_IMG}" "${WIM_WORK}"                                      ::/sources/boot.wim

"${STAGE}/bin/mdir" -i "${FAT_IMG}" ::/sources/ ::/boot/ ::/EFI/Microsoft/Boot/ | tail -n 18

echo "[6/7] Writing Virtual GPT + FAT32 into ${RAWDUMP} at +1 MiB (0..1 MiB Raw_Dmp! intact)..."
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

echo "[7/7] Ensuring /dev/logfs/EFI/BOOT/BOOTAA64.EFI is up to date..."
mkdir -p "${LOGFS}/EFI/BOOT"
if [ ! -f "${LOGFS}/EFI/BOOT/BOOTAA64.EFI" ] || [ "$(sha256_of "${LOGFS}/EFI/BOOT/BOOTAA64.EFI")" != "${SHA_LOADER_DEFAULT}" ]; then
  cp -f "${CACHE}/BOOTAA64.EFI" "${LOGFS}/EFI/BOOT/BOOTAA64.EFI"
fi
sync

rm -rf "${STAGE}"
echo "=================================================================="
echo " ALL DONE! Stage 2C r8 (WinPE + S3910 Touch + TaskMgr) is READY!"
echo " Next: setprop sys.powerctl reboot,pabl  ->  Reboot > UEFI ESP"
echo "=================================================================="
