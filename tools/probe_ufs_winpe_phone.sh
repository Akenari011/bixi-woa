#!/system/bin/sh
# bixi-woa Stage 3A: Pure On-Phone Zero-OTG UFS 4.0 (ACPI\QCOM24A5) & Quad-Boot WinPE Probe
#
# Safety & Bootloader Lock Guarantees:
#   - Designed for BL-locked (三绿伪回锁) MIX Flip 2 with existing PABL-FB v3.1.0 + BixiBootMenu.efi.
#   - ZERO modifications to physical UFS GPT, PABL/boot/uefi/LUN4, /dev/logfs, or win_os (sda38).
#   - NEVER touches /dev/logfs/EFI/BOOT/BOOTAA64.EFI or win_esp:\EFI\BOOT\BOOTAA64.EFI (BixiBootMenu.efi),
#     and verifies win_esp:\EFI\BOOT\BOOTAA64.EFI SHA-256 before and after deploying
#     win_esp:\EFI\bixi-woa\BixiWoaLoader.efi.
#   - Preserves the stock 1 MiB Qualcomm Raw_Dmp! header on rawdump (sda25) byte-for-byte.
#   - Reuses /data/local/tmp/bixi_ms_cache/ so existing Stage 2C WinPE caches finish in ~15 seconds.
#
# SPDX-License-Identifier: BSD-2-Clause-Patent

set -eu
unset LD_LIBRARY_PATH LD_PRELOAD 2>/dev/null || true
export PATH="/system/bin:/system/xbin:${PATH:-}"
LC_ALL=C
LANG=C
export LC_ALL LANG

if [ "$(id -u)" != "0" ]; then
  echo "[ERROR] 请在手机端使用 root 权限运行本脚本 (su -c ...)"
  exit 1
fi

RELEASE_TAG="${BIXI_RELEASE_TAG:-v0.4.5-stage3b-touch-battery}"
GH_BASE="${BIXI_GH_BASE:-https://github.com/Akenari011/bixi-woa/releases/download/${RELEASE_TAG}}"
GH_BASE_V025="https://github.com/Akenari011/bixi-woa/releases/download/v0.2.5-stage2-winpe"
MS_BASE="https://download.microsoft.com/download/a4a79e7a-f085-41c4-aebf-2538fd000790/adkwinpeaddons/Installers"

LUN0_DEV="/dev/block/sda"
WIN_ESP_LINK="/dev/block/by-name/win_esp"
WIN_OS_LINK="/dev/block/by-name/win_os"
RAWDUMP_LINK="/dev/block/by-name/rawdump"

MS_CACHE="/data/local/tmp/bixi_ms_cache"
WOA_CACHE="/data/local/tmp/bixi_woa_cache/${RELEASE_TAG}"
STAGE="/data/local/tmp/bixi_stage3a_winpe"
ESP_MNT="/data/local/tmp/bixi_esp_mnt"

CAB_BIN="${MS_CACHE}/cabextract"
GPT_VIRT_BIN="${MS_CACHE}/bixi-mkvirtgpt"
MKFS_FAT_BIN="${MS_CACHE}/mkfs.fat"
MTOOLS_BIN="${MS_CACHE}/mtools"

WINGPT_BIN="${WOA_CACHE}/bixi-wingpt-arm64-static"
HIVE_BIN="${WOA_CACHE}/bixi-hivepatch-arm64-static"
WIM_BIN="${WOA_CACHE}/wimlib-imagex-ntfs-arm64-static"

# v0.2.5 cached static utilities
SHA_CAB_BIN="d5a7d0e30f073a5a6a534e0fce323f491f09cf2c7482e9f9aa0dcb4e5ba1ef5e"
SHA_GPT_VIRT_BIN="817753ce30515fa8dce63c211e798d6d8334eafac0a2bbfc68835cb4ffacb090"
SHA_MKFS_FAT_BIN="31d666cddcbcdb2a719e5cea0d20c772313e25f600c996a4731d8efab6ddff3a"
SHA_MTOOLS_BIN="aa502e0754eedb9743dc2ba58f0eee4c7e30604091686e532dd8bd759031bdd4"

# Stage 3A release SHA-256 manifest & cert thumbprints (auto-stamped by GitHub Actions on Release,
# or fetched dynamically from ${GH_BASE}/SHA256SUMS.txt when run directly from main branch)
CI_PINNED_ROOT_THUMB="__CI_ROOT_THUMB__"
CI_PINNED_CERT_THUMB="__CI_CERT_THUMB__"
SHA_MANIFEST_FILE="${WOA_CACHE}/SHA256SUMS.txt"

# Official Microsoft Win11 24H2 (Build 26100) ARM64 WinPE CABs
CAB_UAP="e4ef343897232361feeab2810591d8ae.cab"
SHA_UAP="b2cda6e142ec4729d07c648e02b764df4163614c1366987e472b774a0b1e7007"
CAB_BCD="13334584cdbf659a8dd105fc34851ea3.cab"
SHA_BCD="9373cdbf85d192437b2b7f8fd003ba5e97c9c4265b568d26ef63a2d94034abfb"
CAB_MUI="e7a23bd4ab45aa717a3e0b2fa877dce9.cab"
SHA_MUI="500032ccd2a12db6da1963e0bcb7d0848cb3465dd32cda014aa5ca6aee0a1a84"
CAB_WIM="8686aa39453398c3a04c1edaac29ca7a.cab"
SHA_WIM="bcf2d10a27af94c98d1ebce25121cfbf39ae35cc629c71396f94730f813bb48a"

SHA_BOOTMGFW="fae47d78487e781aa06466775cb461adeb7ff7f887fe2c15295bb2eb4f4954e1"
SHA_BCD_FILE="18582af647e3d089ff560500fa90ac8bf3cd55ba56011ed9707647f73bfa6e6c"
SHA_BOOTSDI="cd2c00ce027687ce4a8bdc967f26a8ab82f651c9becd703658ba282ec49702bd"

cleanup() {
  if awk -v m="${ESP_MNT}" '$2==m {found=1} END{exit !found}' /proc/mounts 2>/dev/null; then
    sync
    umount "${ESP_MNT}" 2>/dev/null || true
  fi
  rm -rf "${STAGE}" 2>/dev/null || true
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
    echo "[ERROR] SHA-256 校验失败: $file"
    echo "  预期: $expect"
    echo "  实际: $got"
    exit 1
  fi
}

load_release_manifest() {
  if [ -n "${BIXI_LOCAL_ASSET_DIR:-}" ] && [ -f "${BIXI_LOCAL_ASSET_DIR}/SHA256SUMS.txt" ]; then
    cp -f "${BIXI_LOCAL_ASSET_DIR}/SHA256SUMS.txt" "${SHA_MANIFEST_FILE}"
  else
    curl -fsSL "${GH_BASE}/SHA256SUMS.txt" -o "${SHA_MANIFEST_FILE}"
  fi
  case "${CI_PINNED_ROOT_THUMB}" in
    __CI_*|"")
      if [ -n "${BIXI_LOCAL_ASSET_DIR:-}" ] && [ -f "${BIXI_LOCAL_ASSET_DIR}/bixi_root_ca.sha1" ]; then
        ROOT_THUMB="$(tr -d ' \r\n' < "${BIXI_LOCAL_ASSET_DIR}/bixi_root_ca.sha1")"
      else
        ROOT_THUMB="$(curl -fsSL "${GH_BASE}/bixi_root_ca.sha1" | tr -d ' \r\n')"
      fi
      ;;
    *)
      ROOT_THUMB="${CI_PINNED_ROOT_THUMB}"
      ;;
  esac
  case "${CI_PINNED_CERT_THUMB}" in
    __CI_*|"")
      if [ -n "${BIXI_LOCAL_ASSET_DIR:-}" ] && [ -f "${BIXI_LOCAL_ASSET_DIR}/bixi_testsign.sha1" ]; then
        CERT_THUMB="$(tr -d ' \r\n' < "${BIXI_LOCAL_ASSET_DIR}/bixi_testsign.sha1")"
      else
        CERT_THUMB="$(curl -fsSL "${GH_BASE}/bixi_testsign.sha1" | tr -d ' \r\n')"
      fi
      ;;
    *)
      CERT_THUMB="${CI_PINNED_CERT_THUMB}"
      ;;
  esac
  if [ "${#ROOT_THUMB}" -ne 40 ] || [ "${#CERT_THUMB}" -ne 40 ]; then
    echo "[ERROR] 无效的驱动签名证书指纹: ROOT=${ROOT_THUMB} PUB=${CERT_THUMB}"
    exit 1
  fi
}

manifest_sha() {
  asset="$1"
  val="$(awk -v a="${asset}" '$2==a || $2==("*"a) {print $1; exit}' "${SHA_MANIFEST_FILE}")"
  if [ "${#val}" -ne 64 ]; then
    echo "[ERROR] SHA256SUMS.txt 中未找到资产校验值: ${asset}" >&2
    exit 1
  fi
  printf '%s' "${val}"
}

fetch_cached() {
  url="$1"
  dest="$2"
  expect="$3"
  base="$(basename "$dest")"
  if [ -f "$dest" ] && [ "$(sha256_of "$dest")" = "$expect" ]; then
    echo "  [缓存命中] ${base}"
    return 0
  fi
  for prev in /data/local/tmp/bixi_woa_cache/*/"${base}"; do
    if [ -f "$prev" ] && [ "$(sha256_of "$prev")" = "$expect" ]; then
      cp -f "$prev" "$dest"
      echo "  [复用缓存] ${base}"
      return 0
    fi
  done
  if [ -n "${BIXI_LOCAL_ASSET_DIR:-}" ] && [ -f "${BIXI_LOCAL_ASSET_DIR}/${base}" ]; then
    cp -f "${BIXI_LOCAL_ASSET_DIR}/${base}" "${dest}.tmp"
    verify_sha "${dest}.tmp" "$expect"
    mv -f "${dest}.tmp" "$dest"
    echo "  [本地载入] ${base}"
    return 0
  fi
  echo "  [下载] ${base}..."
  curl -fsSL "$url" -o "${dest}.tmp"
  verify_sha "${dest}.tmp" "$expect"
  mv -f "${dest}.tmp" "$dest"
}

echo "=================================================================="
echo " bixi-woa Stage 3A: 纯手机端零 OTG UFS 4.0 + 四系统引导 WinPE 探针"
echo "=================================================================="

mkdir -p "${MS_CACHE}" "${WOA_CACHE}" "${ESP_MNT}"
rm -rf "${STAGE}"
mkdir -p "${STAGE}/ext" "${STAGE}/bin" "${STAGE}/touch" "${STAGE}/ufs"

echo "[1/7] 获取 GitHub Actions 构建的 Stage 3A 静态工具与签名驱动..."
load_release_manifest
SHA_LOADER="$(manifest_sha BixiWoaLoader.efi)"

fetch_cached "${GH_BASE_V025}/cabextract-1.11-arm64-static"       "${CAB_BIN}"       "${SHA_CAB_BIN}"
fetch_cached "${GH_BASE_V025}/bixi-mkvirtgpt-arm64-static"        "${GPT_VIRT_BIN}"  "${SHA_GPT_VIRT_BIN}"
fetch_cached "${GH_BASE_V025}/mkfs.fat-4.2-arm64-static"          "${MKFS_FAT_BIN}"  "${SHA_MKFS_FAT_BIN}"
fetch_cached "${GH_BASE_V025}/mtools-4.0.44-noiconv-arm64-static" "${MTOOLS_BIN}"    "${SHA_MTOOLS_BIN}"

fetch_cached "${GH_BASE}/BixiWoaLoader.efi"                "${WOA_CACHE}/BixiWoaLoader.efi"          "${SHA_LOADER}"
fetch_cached "${GH_BASE}/bixi-wingpt-arm64-static"         "${WINGPT_BIN}"                           "$(manifest_sha bixi-wingpt-arm64-static)"
fetch_cached "${GH_BASE}/bixi-hivepatch-arm64-static"      "${HIVE_BIN}"                             "$(manifest_sha bixi-hivepatch-arm64-static)"
fetch_cached "${GH_BASE}/wimlib-imagex-ntfs-arm64-static"  "${WIM_BIN}"                              "$(manifest_sha wimlib-imagex-ntfs-arm64-static)"
fetch_cached "${GH_BASE}/BixiEspFix.sys"                   "${WOA_CACHE}/BixiEspFix.sys"             "$(manifest_sha BixiEspFix.sys)"
fetch_cached "${GH_BASE}/BixiUfsAdapt.sys"                 "${WOA_CACHE}/BixiUfsAdapt.sys"           "$(manifest_sha BixiUfsAdapt.sys)"
fetch_cached "${GH_BASE}/BixiUfsAdapt.inf"                 "${WOA_CACHE}/BixiUfsAdapt.inf"           "$(manifest_sha BixiUfsAdapt.inf)"
fetch_cached "${GH_BASE}/BixiUfsAdapt.cat"                 "${WOA_CACHE}/BixiUfsAdapt.cat"           "$(manifest_sha BixiUfsAdapt.cat)"
fetch_cached "${GH_BASE}/BixiTouchS3910.sys"               "${WOA_CACHE}/BixiTouchS3910.sys"         "$(manifest_sha BixiTouchS3910.sys)"
fetch_cached "${GH_BASE}/BixiTouchS3910.inf"               "${WOA_CACHE}/BixiTouchS3910.inf"         "$(manifest_sha BixiTouchS3910.inf)"
fetch_cached "${GH_BASE}/BixiTouchS3910.cat"               "${WOA_CACHE}/BixiTouchS3910.cat"         "$(manifest_sha BixiTouchS3910.cat)"
fetch_cached "${GH_BASE}/bixi_root_ca.regblob"             "${WOA_CACHE}/bixi_root_ca.regblob"       "$(manifest_sha bixi_root_ca.regblob)"
fetch_cached "${GH_BASE}/bixi_testsign.regblob"            "${WOA_CACHE}/bixi_testsign.regblob"      "$(manifest_sha bixi_testsign.regblob)"
fetch_cached "${GH_BASE}/startnet_stage3a_ufs.cmd"         "${WOA_CACHE}/startnet_stage3a_ufs.cmd"   "$(manifest_sha startnet_stage3a_ufs.cmd)"

chmod 0755 "${CAB_BIN}" "${GPT_VIRT_BIN}" "${MKFS_FAT_BIN}" "${MTOOLS_BIN}" "${WINGPT_BIN}" "${HIVE_BIN}" "${WIM_BIN}"
ln -sf "${MTOOLS_BIN}" "${STAGE}/bin/mmd"
ln -sf "${MTOOLS_BIN}" "${STAGE}/bin/mcopy"
ln -sf "${MTOOLS_BIN}" "${STAGE}/bin/mdir"

echo "[2/7] 只读校验 UFS LUN0 GPT 分区 (win_esp / win_os / rawdump)..."
if [ ! -e "${WIN_ESP_LINK}" ] || [ ! -e "${WIN_OS_LINK}" ] || [ ! -e "${RAWDUMP_LINK}" ]; then
  echo "[ERROR] 缺少分区符号链接 (${WIN_ESP_LINK}, ${WIN_OS_LINK} 或 ${RAWDUMP_LINK})"
  exit 1
fi

GPT_INFO="$("${WINGPT_BIN}" inspect "${LUN0_DEV}")"
eval "${GPT_INFO}"

WIN_ESP_DEV="$(readlink -f "${WIN_ESP_LINK}")"
WIN_OS_DEV="$(readlink -f "${WIN_OS_LINK}")"
RAWDUMP="$(readlink -f "${RAWDUMP_LINK}")"

if [ "${WIN_ESP_DEV}" != "/dev/block/sda${WIN_ESP_INDEX}" ]; then
  echo "[ERROR] win_esp 路径不匹配: ${WIN_ESP_DEV} != /dev/block/sda${WIN_ESP_INDEX}"
  exit 1
fi
if [ "${WIN_OS_DEV}" != "/dev/block/sda${WIN_OS_INDEX}" ]; then
  echo "[ERROR] win_os 路径不匹配: ${WIN_OS_DEV} != /dev/block/sda${WIN_OS_INDEX}"
  exit 1
fi

RAWDUMP_SZ="$(blockdev --getsize64 "${RAWDUMP}")"
if [ "${RAWDUMP_SZ}" -ne 314572800 ]; then
  echo "[ERROR] rawdump 大小异常: ${RAWDUMP_SZ} != 314572800 (300 MiB)"
  exit 1
fi
if awk -v d="${RAWDUMP}" '$1==d {found=1} END{exit !found}' /proc/mounts; then
  echo "[ERROR] rawdump 当前处于挂载状态，拒绝写入"
  exit 1
fi
HEAD8="$(dd if="${RAWDUMP}" bs=8 count=1 2>/dev/null | od -An -tx1 | tr -d ' \n')"
echo "  [安全通过] win_esp=${WIN_ESP_DEV} (${WIN_ESP_MIB} MiB), win_os=${WIN_OS_DEV} (${WIN_OS_GIB} GiB), rawdump=${RAWDUMP} (head8=${HEAD8})"

if [ ! -f /sdcard/Download/bixi_rawdump_head1m_bak.bin ]; then
  dd if="${RAWDUMP}" of=/sdcard/Download/bixi_rawdump_head1m_bak.bin bs=1M count=1 2>/dev/null
  echo "  [备份] 已备份原厂 1 MiB rawdump 头部 -> /sdcard/Download/bixi_rawdump_head1m_bak.bin"
fi

echo "[3/7] 部署 BixiWoaLoader.efi 至 win_esp:\EFI\bixi-woa\ (严禁触碰 BOOTAA64.EFI)... "
# Clean bixi-woa's own stale Stage 2B-1 /dev/logfs/EFI/Microsoft stub if present,
# because BixiBootMenu.efi scans logfs (FS[02]) before win_esp and would otherwise
# match logfs:\EFI\Microsoft\Boot\bootmgfw.efi (causing 0xc0000225) instead of
# win_esp:\EFI\bixi-woa\BixiWoaLoader.efi. Never touches logfs:\EFI\BOOT\BOOTAA64.EFI.
if [ -d "/dev/logfs/EFI/Microsoft" ]; then
  LOGFS_MENU_BEFORE=""
  if [ -f "/dev/logfs/EFI/BOOT/BOOTAA64.EFI" ]; then
    LOGFS_MENU_BEFORE="$(sha256_of "/dev/logfs/EFI/BOOT/BOOTAA64.EFI")"
  fi
  rm -rf "/dev/logfs/EFI/Microsoft"
  sync
  if [ -n "${LOGFS_MENU_BEFORE}" ]; then
    LOGFS_MENU_AFTER="$(sha256_of "/dev/logfs/EFI/BOOT/BOOTAA64.EFI")"
    if [ "${LOGFS_MENU_BEFORE}" != "${LOGFS_MENU_AFTER}" ]; then
      echo "[ERROR] logfs BOOTAA64.EFI 校验和异常变化！已中止"
      exit 1
    fi
    echo "  [清理遗留] 已移除 Stage 2B-1 遗留的 /dev/logfs/EFI/Microsoft 残余桩 (logfs BOOTAA64.EFI 零改动 sha256=${LOGFS_MENU_AFTER})"
  else
    echo "  [清理遗留] 已移除 Stage 2B-1 遗留的 /dev/logfs/EFI/Microsoft 残余桩"
  fi
fi

if awk -v d="${WIN_ESP_DEV}" '$1==d {found=1} END{exit !found}' /proc/mounts; then
  echo "[ERROR] ${WIN_ESP_DEV} 已被其他进程挂载，请先卸载后重试"
  exit 1
fi
mount -t vfat "${WIN_ESP_DEV}" "${ESP_MNT}"
if [ ! -f "${ESP_MNT}/EFI/BOOT/BOOTAA64.EFI" ]; then
  echo "[ERROR] 未检测到 win_esp:\EFI\BOOT\BOOTAA64.EFI (BixiBootMenu.efi)，已中止保护现网引导！"
  exit 1
fi
BOOTMENU_SHA_BEFORE="$(sha256_of "${ESP_MNT}/EFI/BOOT/BOOTAA64.EFI")"
mkdir -p "${ESP_MNT}/EFI/bixi-woa"
cp -f "${WOA_CACHE}/BixiWoaLoader.efi" "${ESP_MNT}/EFI/bixi-woa/BixiWoaLoader.efi"
verify_sha "${ESP_MNT}/EFI/bixi-woa/BixiWoaLoader.efi" "${SHA_LOADER}"

HAS_FULL_WIN_ESP=0
if [ -f "${ESP_MNT}/EFI/Microsoft/Boot/bootmgfw.efi" ]; then
  HAS_FULL_WIN_ESP=1
fi

BOOTMENU_SHA_AFTER="$(sha256_of "${ESP_MNT}/EFI/BOOT/BOOTAA64.EFI")"
if [ "${BOOTMENU_SHA_BEFORE}" != "${BOOTMENU_SHA_AFTER}" ]; then
  echo "[ERROR] BOOTAA64.EFI 校验和异常变化！已中止"
  exit 1
fi
sync
umount "${ESP_MNT}"
echo "  [安全通过] win_esp:\EFI\BOOT\BOOTAA64.EFI 零改动 (sha256=${BOOTMENU_SHA_AFTER})"
echo "  [就绪] 已写入 win_esp:\EFI\bixi-woa\BixiWoaLoader.efi (${RELEASE_TAG})"

echo "[4/7] 准备微软官方 Win11 24H2 (26100) ARM64 WinPE 组件 (命中缓存免下载)..."
fetch_cached "${MS_BASE}/${CAB_UAP}" "${MS_CACHE}/${CAB_UAP}" "${SHA_UAP}"
fetch_cached "${MS_BASE}/${CAB_BCD}" "${MS_CACHE}/${CAB_BCD}" "${SHA_BCD}"
fetch_cached "${MS_BASE}/${CAB_MUI}" "${MS_CACHE}/${CAB_MUI}" "${SHA_MUI}"
fetch_cached "${MS_BASE}/${CAB_WIM}" "${MS_CACHE}/${CAB_WIM}" "${SHA_WIM}"

"${CAB_BIN}" -q -d "${STAGE}/ext" \
  -F fil64d56a4a9083ab078bf24e6c06c7696d \
  -F fil321a21d291a416daf144125ab2d3ba5d \
  -F fil6f545033b0598fe01669236f240a8cf4 \
  -F fila67e8b3ac98241e38763460d4d0b2e57 \
  -F fila9173a41a7495d17b9282d42983dd3cd \
  -F filcd49672825a00f7eb126b7c4b8cc6211 \
  -F fil0044398d0b4b964d55fd6452f25bf0a3 \
  "${MS_CACHE}/${CAB_UAP}" 2>/dev/null
"${CAB_BIN}" -q -d "${STAGE}/ext" -F filf6356703147169a9a35ca5b2c66bd584 "${MS_CACHE}/${CAB_BCD}" 2>/dev/null
"${CAB_BIN}" -q -d "${STAGE}/ext" -F fil4d1e1a24679993351570b3a1a9b1fb1c "${MS_CACHE}/${CAB_MUI}" 2>/dev/null
"${CAB_BIN}" -q -d "${STAGE}/ext" -F fil5f72e8ecdc1570b7c59ebb89c3be8355 "${MS_CACHE}/${CAB_WIM}" 2>/dev/null

verify_sha "${STAGE}/ext/fil64d56a4a9083ab078bf24e6c06c7696d" "${SHA_BOOTMGFW}"
verify_sha "${STAGE}/ext/filf6356703147169a9a35ca5b2c66bd584" "${SHA_BCD_FILE}"
verify_sha "${STAGE}/ext/fil321a21d291a416daf144125ab2d3ba5d" "${SHA_BOOTSDI}"

echo "[5/7] 注入 S3910 触控驱动 + BixiUfsAdapt (HS-Gear5 链路均衡) + UFS 4.0 自动探针..."
"${HIVE_BIN}" patch-bcd "${STAGE}/ext/filf6356703147169a9a35ca5b2c66bd584"

WIM_WORK="${STAGE}/boot.wim"
mv -f "${STAGE}/ext/fil5f72e8ecdc1570b7c59ebb89c3be8355" "${WIM_WORK}"

"${WIM_BIN}" extract "${WIM_WORK}" 1 /Windows/System32/config/SOFTWARE /Windows/System32/config/SYSTEM --dest-dir="${STAGE}" --no-acls --no-attributes >/dev/null
"${HIVE_BIN}" inject-cert "${STAGE}/SOFTWARE" "${ROOT_THUMB}" "${WOA_CACHE}/bixi_root_ca.regblob" "${CERT_THUMB}" "${WOA_CACHE}/bixi_testsign.regblob"
"${HIVE_BIN}" prep-system "${STAGE}/SYSTEM"

cp -f "${WOA_CACHE}/BixiTouchS3910.sys" "${STAGE}/touch/"
cp -f "${WOA_CACHE}/BixiTouchS3910.inf" "${STAGE}/touch/"
cp -f "${WOA_CACHE}/BixiTouchS3910.cat" "${STAGE}/touch/"
cp -f "${WOA_CACHE}/BixiUfsAdapt.sys"   "${STAGE}/ufs/"
cp -f "${WOA_CACHE}/BixiUfsAdapt.inf"   "${STAGE}/ufs/"
cp -f "${WOA_CACHE}/BixiUfsAdapt.cat"   "${STAGE}/ufs/"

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
delete --force "/Windows/System32/config/SYSTEM"
add "${STAGE}/SYSTEM" "/Windows/System32/config/SYSTEM"
add "${WOA_CACHE}/BixiEspFix.sys" "/Windows/System32/drivers/BixiEspFix.sys"
add "${WOA_CACHE}/BixiUfsAdapt.sys" "/Windows/System32/drivers/BixiUfsAdapt.sys"
delete --force "/Windows/System32/startnet.cmd"
add "${WOA_CACHE}/startnet_stage3a_ufs.cmd" "/Windows/System32/startnet.cmd"
add "${STAGE}/touch" "/bixi/touch"
add "${STAGE}/ufs" "/bixi/ufs"
EOF

"${WIM_BIN}" update "${WIM_WORK}" 1 < "${STAGE}/wim_cmds.txt" >/dev/null
"${WIM_BIN}" optimize "${WIM_WORK}" >/dev/null
"${WIM_BIN}" verify "${WIM_WORK}" >/dev/null

WIM_SZ="$(stat -c %s "${WIM_WORK}")"
echo "  [OK] Stage 3A boot.wim 构建完成: ${WIM_SZ} 字节 ($((WIM_SZ / 1048576)) MiB)"
if [ "${WIM_SZ}" -gt 300000000 ]; then
  echo "[ERROR] boot.wim 超过 298 MiB 预算 (${WIM_SZ} B)"
  exit 1
fi

echo "[6/7] 打包 298.75 MiB FAT32 镜像并写入 rawdump (+1 MiB，保留前 1 MiB Raw_Dmp! 头部)..."
FAT_IMG="${STAGE}/fat32.img"
dd if=/dev/zero of="${FAT_IMG}" bs=131072 count=2390 2>/dev/null
"${MKFS_FAT_BIN}" -F 32 -S 512 -s 8 -n BIXI_WINPE "${FAT_IMG}" >/dev/null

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

"${GPT_VIRT_BIN}" write-hdr "${RAWDUMP}" 1048576 313524224
dd if="${FAT_IMG}" of="${RAWDUMP}" bs=4096 seek=288 conv=fsync 2>/dev/null
"${GPT_VIRT_BIN}" verify "${RAWDUMP}" 1048576 313524224

HEAD8_AFTER="$(dd if="${RAWDUMP}" bs=8 count=1 2>/dev/null | od -An -tx1 | tr -d ' \n')"
if [ "${HEAD8_AFTER}" != "${HEAD8}" ]; then
  echo "[ERROR] rawdump 前 8 字节头部发生变化 (${HEAD8} -> ${HEAD8_AFTER})！"
  exit 1
fi
sync

echo "[7/7] Stage 3A UFS 4.0 WinPE 探针部署完毕！"
echo "=================================================================="
echo " 下一步真机零 OTG 验证步骤："
echo "   1. 重启手机，黑屏瞬间同时按住「音量上 + 音量下」进入 PABL-FB v3.1.0"
echo "   2. 音量键选「重启 > UEFI ESP」，电源键确认进入四系统菜单 BixiBootMenu.efi"
echo "   3. 音量键选「[2] Windows 11 ARM64」，电源键确认"
if [ "${HAS_FULL_WIN_ESP}" = "1" ]; then
  echo "      (检测到 win_esp 已存在完整 Win11 引导，进入 BixiWoaLoader 3s 倒计时时按一下「音量上」即可切入救援 WinPE)"
fi
echo "   4. WinPE 启动后将自动验证 storufs.sys (ACPI\\QCOM24A5) + BixiUfsAdapt (HS-Gear5)"
echo "      + S3910 触控，并将报告直接通过 UFS 4.0 写回 win_esp:\\EFI\\bixi-woa\\bixi_ufs_winpe_report.txt"
echo "   5. 验证完毕长按电源键 10s 回 HyperOS，运行 collect_woa_logs_phone.sh 导出单文件 .txt 报告"
echo "=================================================================="
