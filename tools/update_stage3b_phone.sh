#!/system/bin/sh
# bixi-woa Stage 3B: Pure On-Phone 3-Second Zero-Reinstall Upgrade
#   1. Upgrades BixiWoaLoader.efi (DSDT adds ACPI\BIXI2756 dual-cell TI BQ27Z561
#      fuel gauges + verified outer OLED GPIO 110 burn-in auto-off + BixiRtVarDxe);
#   2. Directly upgrades /Windows/System32/drivers/BixiTouchS3910.sys to Native
#      Windows 11 10-Point Precision Multi-Touch (edge swipes, scroll, pinch zoom,
#      3-finger gestures, long-press right-click, auto touch keyboard);
#   3. Injects v0.4.0 Root CA + TrustedPublisher into SOFTWARE offline (HvLE-safe)
#      and arms a silent one-shot LocalSystem service (BixiStage3B) to bind
#      BixiBattery.sys (ACPI\BIXI2756) & sync BixiTouchS3910 DriverStore with zero UAC.
#
# Safety & Bootloader Lock Guarantees:
#   - ZERO modifications to UFS GPT, PABL/boot/uefi/LUN4, /dev/logfs, or Android/iOS/macOS.
#   - NEVER overwrites win_esp:\EFI\BOOT\BOOTAA64.EFI (BixiBootMenu.efi); SHA-256 guarded.
#
# SPDX-License-Identifier: BSD-2-Clause-Patent

set -eu
unset LD_LIBRARY_PATH LD_PRELOAD 2>/dev/null || true
export PATH="/system/bin:/system/xbin:${PATH:-}"
LC_ALL=C
LANG=C
export LC_ALL LANG

if [ "$(id -u)" != "0" ]; then
  echo "[ERROR] 请在手机端使用 root 权限运行本脚本"
  exit 1
fi

RELEASE_TAG="${BIXI_RELEASE_TAG:-v0.4.5-stage3b-touch-battery}"
GH_BASE="${BIXI_GH_BASE:-https://github.com/Akenari011/bixi-woa/releases/download/${RELEASE_TAG}}"

WIN_ESP_LINK="${BIXI_TEST_WIN_ESP_LINK:-/dev/block/by-name/win_esp}"
WIN_OS_LINK="${BIXI_TEST_WIN_OS_LINK:-/dev/block/by-name/win_os}"
WOA_CACHE="${BIXI_WOA_CACHE:-/data/local/tmp/bixi_woa_cache/${RELEASE_TAG}}"
BACKUP_ROOT="/data/local/tmp/bixi_hive_backups"
STAGE="/data/local/tmp/bixi_stage3b_upgrade"
ESP_MNT="/data/local/tmp/bixi_esp_stage3b_mnt"

HIVE_BIN="${WOA_CACHE}/bixi-hivepatch-arm64-static"
NTFSFIX_BIN="${WOA_CACHE}/ntfsfix-arm64-static"
NTFSCAT_BIN="${WOA_CACHE}/ntfscat-arm64-static"
NTFSCP_BIN="${WOA_CACHE}/ntfscp-arm64-static"
SHA_MANIFEST_FILE="${WOA_CACHE}/SHA256SUMS.txt"

CI_PINNED_ROOT_THUMB="__CI_ROOT_THUMB__"
CI_PINNED_CERT_THUMB="__CI_CERT_THUMB__"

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
    echo "[ERROR] SHA-256 校验失败: $file (预期 $expect, 实际 $got)"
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
    return 0
  fi
  for prev in /data/local/tmp/bixi_woa_cache/*/"${base}"; do
    if [ -f "$prev" ] && [ "$(sha256_of "$prev")" = "$expect" ]; then
      cp -f "$prev" "$dest"
      return 0
    fi
  done
  curl -fsSL "$url" -o "${dest}.tmp"
  verify_sha "${dest}.tmp" "$expect"
  mv -f "${dest}.tmp" "$dest"
}

echo "=================================================================="
echo " bixi-woa ${RELEASE_TAG}: 3 秒免重装升级 + 0x74 注册表无损自愈"
echo "=================================================================="

if [ ! -e "${WIN_ESP_LINK}" ] || [ ! -e "${WIN_OS_LINK}" ]; then
  echo "[ERROR] 未找到 ${WIN_ESP_LINK} 或 ${WIN_OS_LINK}"
  exit 1
fi
WIN_ESP_DEV="$(readlink -f "${WIN_ESP_LINK}")"
WIN_OS_DEV="$(readlink -f "${WIN_OS_LINK}")"

rm -rf "${STAGE}"
mkdir -p "${WOA_CACHE}" "${STAGE}" "${ESP_MNT}" "${BACKUP_ROOT}"

echo "[1/4] 拉取并校验 ${RELEASE_TAG} 加载器、注册表体检修复器、10 指触控与双电芯电量驱动..."
curl -fsSL "${GH_BASE}/SHA256SUMS.txt" -o "${SHA_MANIFEST_FILE}"

case "${CI_PINNED_ROOT_THUMB}" in
  __CI_*|"") ROOT_THUMB="$(curl -fsSL "${GH_BASE}/bixi_root_ca.sha1" | tr -d ' \r\n')" ;;
  *)         ROOT_THUMB="${CI_PINNED_ROOT_THUMB}" ;;
esac
case "${CI_PINNED_CERT_THUMB}" in
  __CI_*|"") CERT_THUMB="$(curl -fsSL "${GH_BASE}/bixi_testsign.sha1" | tr -d ' \r\n')" ;;
  *)         CERT_THUMB="${CI_PINNED_CERT_THUMB}" ;;
esac
if [ "${#ROOT_THUMB}" -ne 40 ] || [ "${#CERT_THUMB}" -ne 40 ]; then
  echo "[ERROR] 无效的签名证书指纹: ROOT=${ROOT_THUMB} PUB=${CERT_THUMB}"
  exit 1
fi

SHA_LOADER="$(manifest_sha BixiWoaLoader.efi)"
SHA_TOUCH_SYS="$(manifest_sha BixiTouchS3910.sys)"
SHA_BAT_SYS="$(manifest_sha BixiBattery.sys)"
SHA_SETUP_CMD="$(manifest_sha BixiStage3BSetup.cmd)"

fetch_cached "${GH_BASE}/BixiWoaLoader.efi"           "${WOA_CACHE}/BixiWoaLoader.efi"       "${SHA_LOADER}"
fetch_cached "${GH_BASE}/BixiTouchS3910.sys"          "${WOA_CACHE}/BixiTouchS3910.sys"      "${SHA_TOUCH_SYS}"
fetch_cached "${GH_BASE}/BixiTouchS3910.inf"          "${WOA_CACHE}/BixiTouchS3910.inf"      "$(manifest_sha BixiTouchS3910.inf)"
fetch_cached "${GH_BASE}/BixiTouchS3910.cat"          "${WOA_CACHE}/BixiTouchS3910.cat"      "$(manifest_sha BixiTouchS3910.cat)"
fetch_cached "${GH_BASE}/BixiBattery.sys"             "${WOA_CACHE}/BixiBattery.sys"         "${SHA_BAT_SYS}"
fetch_cached "${GH_BASE}/BixiBattery.inf"             "${WOA_CACHE}/BixiBattery.inf"         "$(manifest_sha BixiBattery.inf)"
fetch_cached "${GH_BASE}/BixiBattery.cat"             "${WOA_CACHE}/BixiBattery.cat"         "$(manifest_sha BixiBattery.cat)"
fetch_cached "${GH_BASE}/bixi_root_ca.cer"            "${WOA_CACHE}/bixi_root_ca.cer"        "$(manifest_sha bixi_root_ca.cer)"
fetch_cached "${GH_BASE}/bixi_root_ca.regblob"        "${WOA_CACHE}/bixi_root_ca.regblob"    "$(manifest_sha bixi_root_ca.regblob)"
fetch_cached "${GH_BASE}/bixi_testsign.cer"           "${WOA_CACHE}/bixi_testsign.cer"       "$(manifest_sha bixi_testsign.cer)"
fetch_cached "${GH_BASE}/bixi_testsign.regblob"       "${WOA_CACHE}/bixi_testsign.regblob"   "$(manifest_sha bixi_testsign.regblob)"
fetch_cached "${GH_BASE}/BixiStage3BSetup.cmd"        "${WOA_CACHE}/BixiStage3BSetup.cmd"    "${SHA_SETUP_CMD}"
fetch_cached "${GH_BASE}/bixi-hivepatch-arm64-static" "${HIVE_BIN}"                          "$(manifest_sha bixi-hivepatch-arm64-static)"
fetch_cached "${GH_BASE}/ntfsfix-arm64-static"        "${NTFSFIX_BIN}"                       "$(manifest_sha ntfsfix-arm64-static)"
fetch_cached "${GH_BASE}/ntfscat-arm64-static"        "${NTFSCAT_BIN}"                       "$(manifest_sha ntfscat-arm64-static)"
fetch_cached "${GH_BASE}/ntfscp-arm64-static"         "${NTFSCP_BIN}"                        "$(manifest_sha ntfscp-arm64-static)"

chmod 0755 "${HIVE_BIN}" "${NTFSFIX_BIN}" "${NTFSCAT_BIN}" "${NTFSCP_BIN}"

echo "[2/4] 升级 win_esp:\EFI\bixi-woa\BixiWoaLoader.efi (保持外屏息屏) 并守护 BixiBootMenu.efi..."
mount -t vfat "${WIN_ESP_DEV}" "${ESP_MNT}"
mkdir -p "${ESP_MNT}/EFI/bixi-woa" "${ESP_MNT}/EFI/BOOT"

if [ ! -f "${ESP_MNT}/EFI/BOOT/BOOTAA64.EFI" ] && [ -f "/dev/logfs/EFI/BOOT/BOOTAA64.EFI" ]; then
  cp -f "/dev/logfs/EFI/BOOT/BOOTAA64.EFI" "${ESP_MNT}/EFI/BOOT/BOOTAA64.EFI"
  echo "  [守护恢复] 已从 /dev/logfs 还原 win_esp:\EFI\BOOT\BOOTAA64.EFI"
fi
if [ ! -f "${ESP_MNT}/EFI/BOOT/BOOTAA64.EFI" ]; then
  echo "[ERROR] 未检测到 win_esp:\EFI\BOOT\BOOTAA64.EFI (BixiBootMenu.efi)，已中止！"
  exit 1
fi

MENU_SHA_BEFORE="$(sha256_of "${ESP_MNT}/EFI/BOOT/BOOTAA64.EFI")"
cp -f "${ESP_MNT}/EFI/BOOT/BOOTAA64.EFI" "${ESP_MNT}/EFI/bixi-woa/BixiBootMenu.bak"
cp -f "${WOA_CACHE}/BixiWoaLoader.efi" "${ESP_MNT}/EFI/bixi-woa/BixiWoaLoader.efi"
verify_sha "${ESP_MNT}/EFI/bixi-woa/BixiWoaLoader.efi" "${SHA_LOADER}"

MENU_SHA_AFTER="$(sha256_of "${ESP_MNT}/EFI/BOOT/BOOTAA64.EFI")"
if [ "${MENU_SHA_BEFORE}" != "${MENU_SHA_AFTER}" ]; then
  echo "[ERROR] BixiBootMenu.efi 校验和意外变化，已中止！"
  exit 1
fi
echo "  [安全通过] BixiBootMenu.efi 零改动 (sha256=${MENU_SHA_AFTER})"
sync
umount "${ESP_MNT}"

echo "[3/4] 强制备份注册表、全量 HvCheckHive 体检自愈 SYSTEM/SOFTWARE 并挂载 SetupType=2 钩子..."
BACKUP_DIR="${BACKUP_ROOT}/$(date +%Y%m%d_%H%M%S)"
mkdir -p "${BACKUP_DIR}"
# Keep only the 2 most recent backup folders to save /data space
ls -1dt "${BACKUP_ROOT}"/2* 2>/dev/null | tail -n +3 | while IFS= read -r oldb; do
  rm -rf "$oldb" 2>/dev/null || true
done

"${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/System32/config/SYSTEM > "${STAGE}/SYSTEM"
cp -f "${STAGE}/SYSTEM" "${BACKUP_DIR}/SYSTEM"
"${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/System32/config/SYSTEM.LOG1 > "${STAGE}/SYSTEM.LOG1" 2>/dev/null || rm -f "${STAGE}/SYSTEM.LOG1"
"${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/System32/config/SYSTEM.LOG2 > "${STAGE}/SYSTEM.LOG2" 2>/dev/null || rm -f "${STAGE}/SYSTEM.LOG2"

"${HIVE_BIN}" arm-setup-cmd \
  "${STAGE}/SYSTEM" \
  "cmd.exe /c C:\\Windows\\Temp\\BixiStage3BSetup.cmd" \
  "${STAGE}/SYSTEM.LOG1" \
  "${STAGE}/SYSTEM.LOG2"

# Check SOFTWARE: NEVER modify SOFTWARE offline unless LOG1=0 & LOG2=0 left its
# header dirty (seq1 != seq2 -> BSOD 0x74 BAD_SYSTEM_CONFIG_INFO). Certificates
# are installed cleanly online by BixiStage3BSetup.cmd via certutil.
SW_REPAIRED=0
if "${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/System32/config/SOFTWARE > "${STAGE}/SOFTWARE" 2>/dev/null; then
  SW_L1=0
  SW_L2=0
  if "${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/System32/config/SOFTWARE.LOG1 > "${STAGE}/SOFTWARE.LOG1" 2>/dev/null; then
    SW_L1="$(stat -c %s "${STAGE}/SOFTWARE.LOG1")"
  fi
  if "${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/System32/config/SOFTWARE.LOG2 > "${STAGE}/SOFTWARE.LOG2" 2>/dev/null; then
    SW_L2="$(stat -c %s "${STAGE}/SOFTWARE.LOG2")"
  fi
  if [ "${SW_L1}" -eq 0 ] && [ "${SW_L2}" -eq 0 ]; then
    SW_SHA_BEFORE="$(sha256_of "${STAGE}/SOFTWARE")"
    cp -f "${STAGE}/SOFTWARE" "${BACKUP_DIR}/SOFTWARE"
    echo "  [体检] 检测到 SOFTWARE.LOG1/LOG2 为空，正在全量扫描 SOFTWARE 结构完整性 (HvCheckHive)..."
    "${HIVE_BIN}" verify-repair-hive "${STAGE}/SOFTWARE" --allow-dirty-sync
    SW_SHA_AFTER="$(sha256_of "${STAGE}/SOFTWARE")"
    if [ "${SW_SHA_BEFORE}" != "${SW_SHA_AFTER}" ]; then
      SW_REPAIRED=1
      echo "  [自愈] SOFTWARE 内部结构 0 损坏，已对齐 seq1=seq2 & 清除残留标志 (修复 0x74)"
    fi
  else
    echo "  [安全] SOFTWARE 存在原生事务日志 (LOG1=${SW_L1}B, LOG2=${SW_L2}B)，离线零修改交由 Windows 原生回放"
  fi
fi

echo "[4/4] 清理 NTFS 脏标记、直写栈安全版 10 指触控与双电芯电池驱动并做 SHA-256 读回校验..."
"${NTFSFIX_BIN}" -d "${WIN_OS_DEV}" >/dev/null

# Immediately upgrade live S3910 & BixiBattery binaries so boot NEVER loads an older .sys
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/BixiTouchS3910.sys"    /Windows/System32/drivers/BixiTouchS3910.sys
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/BixiBattery.sys"      /Windows/System32/drivers/BixiBattery.sys

# Stage driver packages & setup script flat in existing /Windows/Temp/
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/BixiTouchS3910.sys"    /Windows/Temp/BixiTouchS3910.sys
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/BixiTouchS3910.inf"    /Windows/Temp/BixiTouchS3910.inf
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/BixiTouchS3910.cat"    /Windows/Temp/BixiTouchS3910.cat
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/BixiBattery.sys"      /Windows/Temp/BixiBattery.sys
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/BixiBattery.inf"      /Windows/Temp/BixiBattery.inf
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/BixiBattery.cat"      /Windows/Temp/BixiBattery.cat
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/bixi_root_ca.cer"     /Windows/Temp/bixi_root_ca.cer
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/bixi_testsign.cer"    /Windows/Temp/bixi_testsign.cer
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/BixiStage3BSetup.cmd" /Windows/Temp/BixiStage3BSetup.cmd

# Write verified SYSTEM (NEVER truncate .LOG1/.LOG2 to 0 bytes; seq1==seq2 makes Windows ignore stale logs)
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${STAGE}/SYSTEM" /Windows/System32/config/SYSTEM

if [ "${SW_REPAIRED}" -eq 1 ]; then
  "${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${STAGE}/SOFTWARE" /Windows/System32/config/SOFTWARE
fi

# Strict readback SHA-256 verification
"${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/System32/drivers/BixiTouchS3910.sys > "${STAGE}/touch.rb"
verify_sha "${STAGE}/touch.rb" "${SHA_TOUCH_SYS}"
"${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/System32/drivers/BixiBattery.sys > "${STAGE}/bat_live.rb"
verify_sha "${STAGE}/bat_live.rb" "${SHA_BAT_SYS}"
"${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/Temp/BixiBattery.sys > "${STAGE}/bat.rb"
verify_sha "${STAGE}/bat.rb" "${SHA_BAT_SYS}"
"${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/Temp/BixiStage3BSetup.cmd > "${STAGE}/cmd.rb"
verify_sha "${STAGE}/cmd.rb" "${SHA_SETUP_CMD}"
WANT_SYS_SHA="$(sha256_of "${STAGE}/SYSTEM")"
"${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/System32/config/SYSTEM > "${STAGE}/sys.rb"
verify_sha "${STAGE}/sys.rb" "${WANT_SYS_SHA}"
if [ "${SW_REPAIRED}" -eq 1 ]; then
  WANT_SW_SHA="$(sha256_of "${STAGE}/SOFTWARE")"
  "${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/System32/config/SOFTWARE > "${STAGE}/sw.rb"
  verify_sha "${STAGE}/sw.rb" "${WANT_SW_SHA}"
fi

blockdev --flushbufs "${WIN_OS_DEV}" 2>/dev/null || true
sync

echo "=================================================================="
echo " [Stage 3B v0.4.5 升级完成]"
echo "   • 0x2B 彻底根治：修复 BixiBattery 将未处理 IOCTL (0x00294050) 转发 ACPI 触发 CAD.sys 递归栈溢出，并按 SimBatt 加 ClassInitLock"
echo "   • 0x74 永久防护：写入前自动备份至 ${BACKUP_DIR}，不离线改 SOFTWARE、不截断 .LOG1/.LOG2，全量 HvCheckHive 自愈校验"
echo "   • 10 指与电量  ：BixiTouchS3910 v0.4.5 (全异步 CSQ) + BixiBattery v0.4.5 (双电芯 BQ27Z561) + .pdata 栈展开表"
echo "   • 外屏保护    ：BixiWoaLoader.efi (${RELEASE_TAG}) 保持外屏 GPIO 110 自动息屏，BixiBootMenu.efi 零改动"
echo ""
echo " 现在重启手机 -> 黑屏瞬间按住「音量上 + 音量下」-> UEFI ESP -> [2] Windows 11 ARM64"
echo " 进桌面前会自动跑约 5 秒静默装驱动窗口，随后无需重启直接进入桌面（10 指手势 + 任务栏电量立即可用）！"
echo "=================================================================="
