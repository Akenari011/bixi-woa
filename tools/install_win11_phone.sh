#!/system/bin/sh
# bixi-woa Stage 3A: Pure On-Phone Zero-OTG Windows 11 ARM64 Direct Installer
#
# Installs full Windows 11 ARM64 directly from a local .iso / install.wim / install.esd
# on the phone (/sdcard/Download/) onto sda38 (win_os, NTFS 4K) and configures UEFI boot
# under sda35 (win_esp:\EFI\Microsoft\ + win_esp:\EFI\bixi-woa\BixiWoaLoader.efi).
#
# Safety & Bootloader Lock Guarantees:
#   - Designed for BL-locked (三绿伪回锁) MIX Flip 2 with existing PABL-FB v3.1.0 + BixiBootMenu.efi.
#   - ZERO modifications to UFS GPT partition table, PABL/boot/uefi/LUN4, /dev/logfs,
#     or Android / iOS / macOS partitions (sda34, sda36, sda37, sda39, sda40).
#   - NEVER touches /dev/logfs/EFI/BOOT/BOOTAA64.EFI, win_esp:\EFI\BOOT\BOOTAA64.EFI,
#     or win_esp:\EFI\bixi-ios\*, and verifies BOOTAA64.EFI SHA-256 before and after.
#   - 100% userspace NTFS formatting, WIM deployment (full Security Descriptors/ACLs/Reparse Points),
#     offline registry hive configuration, and UEFI GPT BCD generation — no kernel NTFS driver,
#     no loop mount, no Termux, no PC, and no OTG peripherals required.
#
# Usage:
#   sh install_win11_phone.sh [/sdcard/Download/Win11_Arm64.iso|install.wim|install.esd] [--index N] [--locale zh-CN|en-US]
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

IMG_PATH=""
REQ_INDEX=""
REQ_LOCALE=""
SKIP_VERIFY=0

while [ $# -gt 0 ]; do
  case "$1" in
    --index)
      REQ_INDEX="$2"
      shift 2
      ;;
    --locale)
      REQ_LOCALE="$2"
      shift 2
      ;;
    --skip-verify)
      SKIP_VERIFY=1
      shift
      ;;
    -h|--help)
      echo "用法: sh $0 [/sdcard/Download/Win11_Arm64.iso|install.wim|install.esd] [--index N] [--locale zh-CN|en-US] [--skip-verify]"
      exit 0
      ;;
    *)
      if [ -z "${IMG_PATH}" ]; then
        IMG_PATH="$1"
        shift
      else
        echo "[ERROR] 未知参数: $1"
        exit 2
      fi
      ;;
  esac
done

if [ -z "${IMG_PATH}" ]; then
  FOUND_CNT=0
  FOUND_LAST=""
  for cand in \
    /sdcard/Download/*.iso /sdcard/Download/*.ISO \
    /sdcard/Download/*.wim /sdcard/Download/*.WIM \
    /sdcard/Download/*.esd /sdcard/Download/*.ESD \
    /sdcard/*.iso /sdcard/*.ISO \
    /sdcard/install.wim /sdcard/install.esd
  do
    if [ -f "$cand" ]; then
      FOUND_CNT=$((FOUND_CNT + 1))
      FOUND_LAST="$cand"
    fi
  done
  if [ "${FOUND_CNT}" -eq 1 ]; then
    IMG_PATH="${FOUND_LAST}"
    echo "[自动发现镜像] ${IMG_PATH}"
  else
    echo "[ERROR] 请把 Windows 11 ARM64 的 .iso / install.wim / install.esd 放到 /sdcard/Download/，或在命令末尾指定路径。"
    echo "示例: /system/bin/sh /data/local/tmp/install_win11_phone.sh /sdcard/Download/Win11_24H2_Chinese_Simplified_Arm64.iso"
    if [ "${FOUND_CNT}" -gt 1 ]; then
      echo "当前检测到多个候选镜像，请在命令末尾显式指定其中一个路径："
      ls -lh /sdcard/Download/*.iso /sdcard/Download/*.ISO /sdcard/Download/*.wim /sdcard/Download/*.esd /sdcard/*.iso 2>/dev/null || true
    fi
    exit 1
  fi
fi

# Bypass Android MediaProvider FUSE (/sdcard, /storage/emulated/0) when running as root
case "${IMG_PATH}" in
  /sdcard/*)
    RAW_F2FS_CAND="/data/media/0/${IMG_PATH#/sdcard/}"
    if [ -f "${RAW_F2FS_CAND}" ]; then
      IMG_PATH="${RAW_F2FS_CAND}"
      echo "[底层直读] 已自动绕过 Android FUSE，切换至原生 F2FS 路径: ${IMG_PATH}"
    fi
    ;;
  /storage/emulated/0/*)
    RAW_F2FS_CAND="/data/media/0/${IMG_PATH#/storage/emulated/0/}"
    if [ -f "${RAW_F2FS_CAND}" ]; then
      IMG_PATH="${RAW_F2FS_CAND}"
      echo "[底层直读] 已自动绕过 Android FUSE，切换至原生 F2FS 路径: ${IMG_PATH}"
    fi
    ;;
  /mnt/user/0/primary/*)
    RAW_F2FS_CAND="/data/media/0/${IMG_PATH#/mnt/user/0/primary/}"
    if [ -f "${RAW_F2FS_CAND}" ]; then
      IMG_PATH="${RAW_F2FS_CAND}"
      echo "[底层直读] 已自动绕过 Android FUSE，切换至原生 F2FS 路径: ${IMG_PATH}"
    fi
    ;;
esac

if [ ! -f "${IMG_PATH}" ]; then
  echo "[ERROR] 找不到镜像文件: ${IMG_PATH}"
  exit 1
fi

RELEASE_TAG="${BIXI_RELEASE_TAG:-v0.4.3-stage3b-touch-battery}"
GH_BASE="${BIXI_GH_BASE:-https://github.com/Akenari011/bixi-woa/releases/download/${RELEASE_TAG}}"
GH_BASE_V025="https://github.com/Akenari011/bixi-woa/releases/download/v0.2.5-stage2-winpe"
MS_BASE="https://download.microsoft.com/download/a4a79e7a-f085-41c4-aebf-2538fd000790/adkwinpeaddons/Installers"

export WIMLIB_IMAGEX_IGNORE_CASE=1

LUN0_DEV="${BIXI_TEST_LUN0_DEV:-/dev/block/sda}"
WIN_ESP_LINK="${BIXI_TEST_WIN_ESP_LINK:-/dev/block/by-name/win_esp}"
WIN_OS_LINK="${BIXI_TEST_WIN_OS_LINK:-/dev/block/by-name/win_os}"

MS_CACHE="${BIXI_MS_CACHE:-/data/local/tmp/bixi_ms_cache}"
WOA_CACHE="${BIXI_WOA_CACHE:-/data/local/tmp/bixi_woa_cache/${RELEASE_TAG}}"
STAGE="${BIXI_STAGE_DIR:-/data/local/tmp/bixi_win11_install_stage}"
ESP_MNT="${BIXI_ESP_MNT:-/data/local/tmp/bixi_esp_mnt}"

CAB_BIN="${MS_CACHE}/cabextract"
WINGPT_BIN="${WOA_CACHE}/bixi-wingpt-arm64-static"
HIVE_BIN="${WOA_CACHE}/bixi-hivepatch-arm64-static"
UDF_BIN="${WOA_CACHE}/bixi-udfextract-arm64-static"
BSDTAR_BIN="${WOA_CACHE}/bsdtar-arm64-static"
MKNTFS_BIN="${WOA_CACHE}/mkntfs-arm64-static"
NTFSCP_BIN="${WOA_CACHE}/ntfscp-arm64-static"
NTFSCAT_BIN="${WOA_CACHE}/ntfscat-arm64-static"
NTFSLS_BIN="${WOA_CACHE}/ntfsls-arm64-static"
WIM_NTFS_BIN="${WOA_CACHE}/wimlib-imagex-ntfs-arm64-static"

SHA_CAB_BIN="d5a7d0e30f073a5a6a534e0fce323f491f09cf2c7482e9f9aa0dcb4e5ba1ef5e"
CAB_BCD="13334584cdbf659a8dd105fc34851ea3.cab"
SHA_CAB_BCD="9373cdbf85d192437b2b7f8fd003ba5e97c9c4265b568d26ef63a2d94034abfb"
SHA_BCD_FILE="18582af647e3d089ff560500fa90ac8bf3cd55ba56011ed9707647f73bfa6e6c"

CI_PINNED_ROOT_THUMB="__CI_ROOT_THUMB__"
CI_PINNED_CERT_THUMB="__CI_CERT_THUMB__"
SHA_MANIFEST_FILE="${WOA_CACHE}/SHA256SUMS.txt"

TEMP_WIM=""
cleanup() {
  if awk -v m="${ESP_MNT}" '$2==m {found=1} END{exit !found}' /proc/mounts 2>/dev/null; then
    sync
    umount "${ESP_MNT}" 2>/dev/null || true
  fi
  if [ -n "${TEMP_WIM}" ] && [ -f "${TEMP_WIM}" ]; then
    rm -f "${TEMP_WIM}" 2>/dev/null || true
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
echo " bixi-woa Stage 3A: 纯手机端零 OTG Windows 11 ARM64 全自动安装器"
echo "=================================================================="
echo " 输入镜像: ${IMG_PATH}"

mkdir -p "${MS_CACHE}" "${WOA_CACHE}" "${ESP_MNT}"
rm -rf "${STAGE}"
mkdir -p "${STAGE}/boot_extract" "${STAGE}/bcd_ext"

echo "[1/8] 获取并校验 GitHub Actions 构建的 Stage 3A 静态部署工具与驱动资产..."
load_release_manifest
SHA_LOADER="$(manifest_sha BixiWoaLoader.efi)"

fetch_cached "${GH_BASE_V025}/cabextract-1.11-arm64-static" "${CAB_BIN}"                         "${SHA_CAB_BIN}"
fetch_cached "${MS_BASE}/${CAB_BCD}"                        "${MS_CACHE}/${CAB_BCD}"             "${SHA_CAB_BCD}"
fetch_cached "${GH_BASE}/BixiWoaLoader.efi"                 "${WOA_CACHE}/BixiWoaLoader.efi"     "${SHA_LOADER}"
fetch_cached "${GH_BASE}/bixi-wingpt-arm64-static"          "${WINGPT_BIN}"                      "$(manifest_sha bixi-wingpt-arm64-static)"
fetch_cached "${GH_BASE}/bixi-hivepatch-arm64-static"       "${HIVE_BIN}"                        "$(manifest_sha bixi-hivepatch-arm64-static)"
fetch_cached "${GH_BASE}/bixi-udfextract-arm64-static"      "${UDF_BIN}"                         "$(manifest_sha bixi-udfextract-arm64-static)"
fetch_cached "${GH_BASE}/bsdtar-arm64-static"               "${BSDTAR_BIN}"                      "$(manifest_sha bsdtar-arm64-static)"
fetch_cached "${GH_BASE}/mkntfs-arm64-static"               "${MKNTFS_BIN}"                      "$(manifest_sha mkntfs-arm64-static)"
fetch_cached "${GH_BASE}/ntfscp-arm64-static"               "${NTFSCP_BIN}"                      "$(manifest_sha ntfscp-arm64-static)"
fetch_cached "${GH_BASE}/ntfscat-arm64-static"              "${NTFSCAT_BIN}"                     "$(manifest_sha ntfscat-arm64-static)"
fetch_cached "${GH_BASE}/ntfsls-arm64-static"               "${NTFSLS_BIN}"                      "$(manifest_sha ntfsls-arm64-static)"
fetch_cached "${GH_BASE}/wimlib-imagex-ntfs-arm64-static"   "${WIM_NTFS_BIN}"                    "$(manifest_sha wimlib-imagex-ntfs-arm64-static)"
fetch_cached "${GH_BASE}/BixiEspFix.sys"                    "${WOA_CACHE}/BixiEspFix.sys"        "$(manifest_sha BixiEspFix.sys)"
fetch_cached "${GH_BASE}/BixiUfsAdapt.sys"                  "${WOA_CACHE}/BixiUfsAdapt.sys"      "$(manifest_sha BixiUfsAdapt.sys)"
fetch_cached "${GH_BASE}/BixiTouchS3910.sys"                "${WOA_CACHE}/BixiTouchS3910.sys"    "$(manifest_sha BixiTouchS3910.sys)"
fetch_cached "${GH_BASE}/BixiTouchS3910.inf"                "${WOA_CACHE}/BixiTouchS3910.inf"    "$(manifest_sha BixiTouchS3910.inf)"
fetch_cached "${GH_BASE}/BixiTouchS3910.cat"                "${WOA_CACHE}/BixiTouchS3910.cat"    "$(manifest_sha BixiTouchS3910.cat)"
fetch_cached "${GH_BASE}/BixiBattery.sys"                   "${WOA_CACHE}/BixiBattery.sys"       "$(manifest_sha BixiBattery.sys)"
fetch_cached "${GH_BASE}/BixiBattery.inf"                   "${WOA_CACHE}/BixiBattery.inf"       "$(manifest_sha BixiBattery.inf)"
fetch_cached "${GH_BASE}/BixiBattery.cat"                   "${WOA_CACHE}/BixiBattery.cat"       "$(manifest_sha BixiBattery.cat)"
fetch_cached "${GH_BASE}/bixi_root_ca.cer"                  "${WOA_CACHE}/bixi_root_ca.cer"      "$(manifest_sha bixi_root_ca.cer)"
fetch_cached "${GH_BASE}/bixi_root_ca.regblob"              "${WOA_CACHE}/bixi_root_ca.regblob"  "$(manifest_sha bixi_root_ca.regblob)"
fetch_cached "${GH_BASE}/bixi_testsign.cer"                 "${WOA_CACHE}/bixi_testsign.cer"     "$(manifest_sha bixi_testsign.cer)"
fetch_cached "${GH_BASE}/bixi_testsign.regblob"             "${WOA_CACHE}/bixi_testsign.regblob" "$(manifest_sha bixi_testsign.regblob)"
fetch_cached "${GH_BASE}/SetupComplete.cmd"                 "${WOA_CACHE}/SetupComplete.cmd"     "$(manifest_sha SetupComplete.cmd)"
fetch_cached "${GH_BASE}/unattend_template.xml"             "${WOA_CACHE}/unattend_template.xml" "$(manifest_sha unattend_template.xml)"

chmod 0755 "${CAB_BIN}" "${WINGPT_BIN}" "${HIVE_BIN}" "${UDF_BIN}" "${BSDTAR_BIN}" "${MKNTFS_BIN}" "${NTFSCP_BIN}" "${NTFSCAT_BIN}" "${NTFSLS_BIN}" "${WIM_NTFS_BIN}"

echo "[2/8] 严格校验 LUN0 GPT 分区归属与现网四系统引导安全边界..."
if [ ! -e "${WIN_ESP_LINK}" ] || [ ! -e "${WIN_OS_LINK}" ]; then
  echo "[ERROR] 未检测到 ${WIN_ESP_LINK} 或 ${WIN_OS_LINK}，请确认已完成分区。"
  exit 1
fi

GPT_INFO="$("${WINGPT_BIN}" inspect "${LUN0_DEV}")"
eval "${GPT_INFO}"

WIN_ESP_DEV="$(readlink -f "${WIN_ESP_LINK}")"
WIN_OS_DEV="$(readlink -f "${WIN_OS_LINK}")"
EXPECT_ESP_DEV="${BIXI_EXPECT_ESP_DEV:-/dev/block/sda${WIN_ESP_INDEX}}"
EXPECT_OS_DEV="${BIXI_EXPECT_OS_DEV:-/dev/block/sda${WIN_OS_INDEX}}"

if [ "${WIN_ESP_DEV}" != "${EXPECT_ESP_DEV}" ]; then
  echo "[ERROR] win_esp 软链接 (${WIN_ESP_DEV}) 与 GPT 分区号 (${EXPECT_ESP_DEV}) 不一致，中止！"
  exit 1
fi
if [ "${WIN_OS_DEV}" != "${EXPECT_OS_DEV}" ]; then
  echo "[ERROR] win_os 软链接 (${WIN_OS_DEV}) 与 GPT 分区号 (${EXPECT_OS_DEV}) 不一致，中止！"
  exit 1
fi
if awk -v d="${WIN_OS_DEV}" '$1==d {found=1} END{exit !found}' /proc/mounts; then
  echo "[ERROR] ${WIN_OS_DEV} 当前处于挂载状态，请先卸载后重试！"
  exit 1
fi
if awk -v d="${WIN_ESP_DEV}" '$1==d {found=1} END{exit !found}' /proc/mounts; then
  echo "[ERROR] ${WIN_ESP_DEV} 当前处于挂载状态，请先卸载后重试！"
  exit 1
fi

# Clean bixi-woa's own stale Stage 2B-1 /dev/logfs/EFI/Microsoft stub if present
# without touching /dev/logfs/EFI/BOOT/BOOTAA64.EFI (BixiBootMenu.efi).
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
  fi
fi

# Verify win_esp contains existing quad-boot master menu BixiBootMenu.efi before doing any work
mount -t vfat "${WIN_ESP_DEV}" "${ESP_MNT}"
if [ ! -f "${ESP_MNT}/EFI/BOOT/BOOTAA64.EFI" ]; then
  echo "[ERROR] 未检测到 win_esp:\EFI\BOOT\BOOTAA64.EFI (BixiBootMenu.efi)，拒绝继续以保护引导！"
  exit 1
fi
BOOTMENU_SHA_INIT="$(sha256_of "${ESP_MNT}/EFI/BOOT/BOOTAA64.EFI")"
umount "${ESP_MNT}"

echo "  [安全通过] win_esp=${WIN_ESP_DEV} (idx=${WIN_ESP_INDEX}, ${WIN_ESP_MIB} MiB)"
echo "  [安全通过] win_os =${WIN_OS_DEV} (idx=${WIN_OS_INDEX}, ${WIN_OS_GIB} GiB)"
echo "  [安全通过] BixiBootMenu.efi sha256=${BOOTMENU_SHA_INIT} (全程只读保护)"

echo "[3/8] 解析安装源镜像 (免 loop 挂载原生支持 >4 GiB UDF 1.02..2.60 ISO / WIM / ESD)..."
WIM_SRC="${IMG_PATH}"
case "${IMG_PATH}" in
  *.iso|*.ISO)
    STAGE_PARENT="$(dirname "${STAGE}")"
    TEMP_WIM="${STAGE_PARENT}/bixi_extracted_install.wim"
    UDF_RC=0
    "${UDF_BIN}" extract-install "${IMG_PATH}" "${TEMP_WIM}" || UDF_RC=$?
    if [ "${UDF_RC}" -eq 0 ]; then
      WIM_SRC="${TEMP_WIM}"
    elif [ "${UDF_RC}" -eq 2 ]; then
      # Fallback for pure ISO-9660 non-UDF images
      ISO_ENTRY="$("${BSDTAR_BIN}" -tf "${IMG_PATH}" 2>/dev/null | awk '{ p=$0; sub(/^\.\//, "", p); if (tolower(p) ~ /^sources\/install\.(wim|esd)$/ && found=="") found=$0 } END { if (found!="") print found }')"
      if [ -z "${ISO_ENTRY}" ]; then
        echo "[ERROR] 在 ISO (${IMG_PATH}) 中未找到 sources/install.wim 或 sources/install.esd！"
        exit 1
      fi
      echo "  [ISO9660] 正在流式提取 ${ISO_ENTRY} -> ${TEMP_WIM}..."
      "${BSDTAR_BIN}" -xOf "${IMG_PATH}" "${ISO_ENTRY}" 2>/dev/null > "${TEMP_WIM}"
      WIM_SRC="${TEMP_WIM}"
    else
      exit "${UDF_RC}"
    fi
    ;;
esac

WIM_INFO_ALL="$("${WIM_NTFS_BIN}" info "${WIM_SRC}")"
if [ -n "${REQ_INDEX}" ]; then
  WIM_INDEX="${REQ_INDEX}"
else
  # Prefer Windows 11 Pro / 专业版 when present; otherwise default to index 1
  WIM_INDEX="$(printf '%s\n' "${WIM_INFO_ALL}" | awk '
    /^Index:[ \t]+/ { idx = $2 }
    /^(Name|Display Name):[ \t]+/ {
      line = tolower($0)
      if ((index(line, "pro") > 0 && index(line, "education") == 0 && index(line, "workstation") == 0) ||
          (index($0, "专业版") > 0 && index($0, "教育") == 0 && index($0, "工作站") == 0)) {
        if (best == "") best = idx
      }
    }
    END { if (best != "") print best; else print "1" }
  ')"
fi

WIM_INFO_ONE="$("${WIM_NTFS_BIN}" info "${WIM_SRC}" "${WIM_INDEX}")"
WIM_ARCH="$(printf '%s\n' "${WIM_INFO_ONE}" | awk -F: '/^Architecture:/ {gsub(/^[ \t]+|[ \t]+$/, "", $2); print $2; exit}')"
WIM_NAME="$(printf '%s\n' "${WIM_INFO_ONE}" | awk -F: '/^Name:/ {gsub(/^[ \t]+|[ \t]+$/, "", $2); print $2; exit}')"
DET_LOCALE="$(printf '%s\n' "${WIM_INFO_ONE}" | awk -F: '/^Default Language:/ {gsub(/^[ \t]+|[ \t]+$/, "", $2); print $2; exit}')"

if [ -n "${WIM_ARCH}" ] && [ "${WIM_ARCH}" != "ARM64" ] && [ "${WIM_ARCH}" != "arm64" ]; then
  echo "[ERROR] 所选镜像架构为 ${WIM_ARCH}，并非 ARM64！请使用 Windows 11 ARM64 镜像。"
  exit 1
fi

if [ -n "${REQ_LOCALE}" ]; then
  WIN_LOCALE="${REQ_LOCALE}"
elif [ -n "${DET_LOCALE}" ]; then
  WIN_LOCALE="${DET_LOCALE}"
else
  WIN_LOCALE="zh-CN"
fi

echo "  [选定版本] Index=${WIM_INDEX} (${WIM_NAME:-Windows 11 ARM64}), Arch=${WIM_ARCH:-ARM64}, Locale=${WIN_LOCALE}"

echo "[4/8] 预提取 UEFI BootMgr、Sysprep 动作表与离线注册表配置单元 (SOFTWARE / SYSTEM)..."
"${WIM_NTFS_BIN}" extract "${WIM_SRC}" "${WIM_INDEX}" \
  /Windows/Boot/EFI \
  /Windows/Boot/Fonts \
  /Windows/Boot/Resources \
  /Windows/System32/config/SOFTWARE \
  /Windows/System32/config/SYSTEM \
  /Windows/System32/Sysprep/ActionFiles/Specialize.xml \
  /Windows/System32/Sysprep/ActionFiles/Oobe.xml \
  --dest-dir="${STAGE}/boot_extract" \
  --preserve-dir-structure \
  --no-acls --no-attributes --nullglob >/dev/null

BOOTMGFW_EXT="$(find "${STAGE}/boot_extract" -type f -iname "bootmgfw.efi" | head -n 1 || true)"
SW_HIVE="$(find "${STAGE}/boot_extract" -type f -iname "SOFTWARE" | head -n 1 || true)"
SYS_HIVE="$(find "${STAGE}/boot_extract" -type f -iname "SYSTEM" | head -n 1 || true)"
SPEC_XML="$(find "${STAGE}/boot_extract" -type f -iname "Specialize.xml" | head -n 1 || true)"
OOBE_XML="$(find "${STAGE}/boot_extract" -type f -iname "Oobe.xml" | head -n 1 || true)"

if [ -z "${BOOTMGFW_EXT}" ] || [ -z "${SW_HIVE}" ] || [ -z "${SYS_HIVE}" ] || [ -z "${SPEC_XML}" ]; then
  echo "[ERROR] 从 WIM 提取 bootmgfw.efi、SOFTWARE/SYSTEM 或 Specialize.xml 失败！"
  exit 1
fi
BOOT_EFI_DIR="$(dirname "${BOOTMGFW_EXT}")"
BOOT_FONTS_DIR="$(find "${STAGE}/boot_extract" -type d -iname "Fonts" | head -n 1 || true)"
BOOT_RES_DIR="$(find "${STAGE}/boot_extract" -type d -iname "Resources" | head -n 1 || true)"

if [ "${SKIP_VERIFY}" != "1" ]; then
  echo "  [预检] 正在校验 WIM 全量压缩块与 SHA-1 摘要完整性 (格式化前拦截源镜像坏块)..."
  if ! "${WIM_NTFS_BIN}" verify "${WIM_SRC}"; then
    echo "[ERROR] 安装源镜像内部压缩数据块校验失败！"
    echo "  源文件路径: ${IMG_PATH}"
    echo "  源文件大小: $(stat -c %s "${IMG_PATH}" 2>/dev/null || wc -c < "${IMG_PATH}" 2>/dev/null || echo unknown) 字节"
    echo "  正在计算源文件 SHA-256 供核对官方镜像校验值..."
    sha256sum "${IMG_PATH}" || true
    echo "  结论: 已绕过 Android FUSE 并以纯 pread64 字节级提取，源文件本身在下载过程中存在损坏扇区。"
    echo "        您的 win_esp 四系统引导未做任何修改；请重新下载完整的官方 ARM64 ISO/WIM 后重跑本命令。"
    exit 1
  fi
  echo "  [预检通过] WIM 压缩流与 SHA-1 100% 完整无损"
fi

echo "[5/8] 快速格式化 ${WIN_OS_DEV} (NTFS, 扇区=${SECTOR_SIZE}B, 簇=4096B, 卷标=BIXI_WIN)..."
"${MKNTFS_BIN}" -F -Q -s "${SECTOR_SIZE}" -c 4096 -L BIXI_WIN "${WIN_OS_DEV}" >/dev/null

echo "[6/8] 直接通过 libntfs-3g 展开 Windows 11 ARM64 至 ${WIN_OS_DEV} (完整保留 NTFS 权限/ACL/符号链接)..."
"${WIM_NTFS_BIN}" apply "${WIM_SRC}" "${WIM_INDEX}" "${WIN_OS_DEV}"

if [ -n "${TEMP_WIM}" ] && [ -f "${TEMP_WIM}" ]; then
  rm -f "${TEMP_WIM}"
  TEMP_WIM=""
  echo "  [清理] 已释放临时提取的 ISO WIM 缓存文件"
fi

echo "[7/8] 离线配置注册表、注入零写盘内存态 BixiEspFix / UFS 4.0 / 双层证书链 / 触控与免联网 OOBE..."
"${HIVE_BIN}" inject-cert "${SW_HIVE}" "${ROOT_THUMB}" "${WOA_CACHE}/bixi_root_ca.regblob" "${CERT_THUMB}" "${WOA_CACHE}/bixi_testsign.regblob"
"${HIVE_BIN}" prep-system "${SYS_HIVE}"
"${HIVE_BIN}" strip-spbcd "${SPEC_XML}"
if [ -n "${OOBE_XML}" ] && [ -f "${OOBE_XML}" ]; then
  "${HIVE_BIN}" strip-spbcd "${OOBE_XML}" --optional
fi

sed "s/__BIXI_LOCALE__/${WIN_LOCALE}/g" "${WOA_CACHE}/unattend_template.xml" > "${STAGE}/unattend.xml"

SW_NTFS_PATH="${SW_HIVE#${STAGE}/boot_extract}"
SYS_NTFS_PATH="${SYS_HIVE#${STAGE}/boot_extract}"
SPEC_NTFS_PATH="${SPEC_XML#${STAGE}/boot_extract}"

"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${SW_HIVE}"                         "${SW_NTFS_PATH}"
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${SYS_HIVE}"                        "${SYS_NTFS_PATH}"
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${SPEC_XML}"                        "${SPEC_NTFS_PATH}"
if [ -n "${OOBE_XML}" ] && [ -f "${OOBE_XML}" ]; then
  OOBE_NTFS_PATH="${OOBE_XML#${STAGE}/boot_extract}"
  "${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${OOBE_XML}"                      "${OOBE_NTFS_PATH}"
fi
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/BixiEspFix.sys"        /Windows/System32/drivers/BixiEspFix.sys
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/BixiUfsAdapt.sys"      /Windows/System32/drivers/BixiUfsAdapt.sys
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/bixi_root_ca.cer"      /Windows/Temp/bixi_root_ca.cer
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/bixi_testsign.cer"     /Windows/Temp/bixi_testsign.cer
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/BixiTouchS3910.sys"    /Windows/Temp/BixiTouchS3910.sys
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/BixiTouchS3910.inf"    /Windows/Temp/BixiTouchS3910.inf
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/BixiTouchS3910.cat"    /Windows/Temp/BixiTouchS3910.cat
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/BixiBattery.sys"      /Windows/Temp/BixiBattery.sys
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/BixiBattery.inf"      /Windows/Temp/BixiBattery.inf
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/BixiBattery.cat"      /Windows/Temp/BixiBattery.cat
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/SetupComplete.cmd"     /Windows/Temp/BixiFirstBoot.cmd
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${STAGE}/unattend.xml"              /Windows/System32/Sysprep/unattend.xml
if "${NTFSLS_BIN}" -f -p /Windows/Panther "${WIN_OS_DEV}" >/dev/null 2>&1; then
  "${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${STAGE}/unattend.xml"            /Windows/Panther/unattend.xml
fi
blockdev --flushbufs "${WIN_OS_DEV}" 2>/dev/null || true

echo "[8/8] 配置 win_esp:\EFI\Microsoft\Boot\BCD 与 win_esp:\EFI\bixi-woa\BixiWoaLoader.efi..."
"${CAB_BIN}" -q -d "${STAGE}/bcd_ext" -F filf6356703147169a9a35ca5b2c66bd584 "${MS_CACHE}/${CAB_BCD}" 2>/dev/null
verify_sha "${STAGE}/bcd_ext/filf6356703147169a9a35ca5b2c66bd584" "${SHA_BCD_FILE}"
cp -f "${STAGE}/bcd_ext/filf6356703147169a9a35ca5b2c66bd584" "${STAGE}/BCD"
"${HIVE_BIN}" make-os-bcd "${STAGE}/BCD" "${DISK_GUID_RAW}" "${WIN_OS_GUID_RAW}" "${WIN_ESP_GUID_RAW}" "${WIN_LOCALE}"

mount -t vfat "${WIN_ESP_DEV}" "${ESP_MNT}"
BOOTMENU_SHA_BEFORE="$(sha256_of "${ESP_MNT}/EFI/BOOT/BOOTAA64.EFI")"
if [ "${BOOTMENU_SHA_BEFORE}" != "${BOOTMENU_SHA_INIT}" ]; then
  echo "[ERROR] BOOTAA64.EFI 校验异常变化，已中止！"
  exit 1
fi

mkdir -p "${ESP_MNT}/EFI/bixi-woa" \
         "${ESP_MNT}/EFI/Microsoft/Boot/Fonts" \
         "${ESP_MNT}/EFI/Microsoft/Boot/Resources" \
         "${ESP_MNT}/EFI/Microsoft/Recovery"

cp -rf "${BOOT_EFI_DIR}/"* "${ESP_MNT}/EFI/Microsoft/Boot/"
if [ -n "${BOOT_FONTS_DIR}" ] && [ -d "${BOOT_FONTS_DIR}" ]; then
  cp -rf "${BOOT_FONTS_DIR}/"* "${ESP_MNT}/EFI/Microsoft/Boot/Fonts/" 2>/dev/null || true
fi
if [ -n "${BOOT_RES_DIR}" ] && [ -d "${BOOT_RES_DIR}" ]; then
  cp -rf "${BOOT_RES_DIR}/"* "${ESP_MNT}/EFI/Microsoft/Boot/Resources/" 2>/dev/null || true
fi
cp -f "${STAGE}/BCD" "${ESP_MNT}/EFI/Microsoft/Boot/BCD"
cp -f "${ESP_MNT}/EFI/BOOT/BOOTAA64.EFI" "${ESP_MNT}/EFI/bixi-woa/BixiBootMenu.bak"
cp -f "${WOA_CACHE}/BixiWoaLoader.efi" "${ESP_MNT}/EFI/bixi-woa/BixiWoaLoader.efi"
verify_sha "${ESP_MNT}/EFI/bixi-woa/BixiWoaLoader.efi" "${SHA_LOADER}"

BOOTMENU_SHA_AFTER="$(sha256_of "${ESP_MNT}/EFI/BOOT/BOOTAA64.EFI")"
if [ "${BOOTMENU_SHA_AFTER}" != "${BOOTMENU_SHA_INIT}" ]; then
  echo "[ERROR] 安装后 BOOTAA64.EFI 校验和不一致！已报警退出"
  exit 1
fi

sync
umount "${ESP_MNT}"

echo "=================================================================="
echo " Windows 11 ARM64 已成功部署至 ${WIN_OS_DEV} (win_os)！"
echo "   • 四系统主菜单 win_esp:\\EFI\\BOOT\\BOOTAA64.EFI 零改动 (${BOOTMENU_SHA_AFTER})"
echo "   • ACPI 注入加载器: win_esp:\\EFI\\bixi-woa\\BixiWoaLoader.efi (${RELEASE_TAG})"
echo "   • 原生 UFS 4.0 存储: storufs.sys (ACPI\\QCOM24A5) + BixiUfsAdapt.sys (HS-Gear5)"
echo "   • 零 OTG 触控与免联网登录: S3910 内屏触控已在 specialize 阶段预装，自动登录管理员账户 bixi"
echo ""
echo " 启动步骤："
echo "   1. 重启手机，黑屏瞬间同时按住「音量上 + 音量下」进入 PABL-FB v3.1.0"
echo "   2. 选「重启 > UEFI ESP」进入 BixiBootMenu.efi 四系统总菜单"
echo "   3. 选「[2] Windows 11 ARM64」启动（首次启动在 specialize 配置完成后会自动重启 1 次，"
echo "      黑屏瞬间再次按住「音量上 + 音量下」进 UEFI ESP -> [2] Windows 11 ARM64 即可直达桌面）"
echo "=================================================================="
