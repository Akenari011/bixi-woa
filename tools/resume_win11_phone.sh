#!/system/bin/sh
# bixi-woa Stage 3A: Pure On-Phone 3-Second Fast Resume & Diagnostic Exporter (v0.3.12+)
#
# For an already-applied Windows 11 ARM64 installation on sda38 (win_os) that paused at
# specialize's final UEFI boot-configuration step ("Windows 无法更新计算机的启动配置"):
#   1. Exports all UEFI loader + specialize + Panther logs into /sdcard/Download/bixi_woa_stage3a_report.txt
#      and prints key status lines right in terminal;
#   2. Upgrades win_esp:\EFI\bixi-woa\BixiWoaLoader.efi (with embedded BixiRtVarDxe.efi in-RAM
#      Runtime UEFI Variable Emulator), self-heals win_esp:\EFI\BOOT\BOOTAA64.EFI from /dev/logfs
#      if Windows bfsvc touched it, and saves win_esp:\EFI\bixi-woa\BixiBootMenu.bak;
#   3. Updates BixiEspFix.sys and BixiFirstBoot.cmd on sda38 (win_os);
#   4. Marks HKLM\SYSTEM\Setup\Status\ChildCompletion\setup.exe = 3 on sda38's cleanly flushed
#      SYSTEM hive so the very next boot enters OOBE auto-logon -> Windows 11 Desktop without
#      re-extracting or re-applying the 15 GiB WIM!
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

RELEASE_TAG="${BIXI_RELEASE_TAG:-v0.3.12-stage3a-ufs}"
GH_BASE="${BIXI_GH_BASE:-https://github.com/Akenari011/bixi-woa/releases/download/${RELEASE_TAG}}"

WIN_ESP_LINK="${BIXI_TEST_WIN_ESP_LINK:-/dev/block/by-name/win_esp}"
WIN_OS_LINK="${BIXI_TEST_WIN_OS_LINK:-/dev/block/by-name/win_os}"
WOA_CACHE="${BIXI_WOA_CACHE:-/data/local/tmp/bixi_woa_cache/${RELEASE_TAG}}"
STAGE="/data/local/tmp/bixi_win11_resume_stage"
ESP_MNT="/data/local/tmp/bixi_esp_resume_mnt"
REPORT_OUT="/sdcard/Download/bixi_woa_stage3a_report.txt"

HIVE_BIN="${WOA_CACHE}/bixi-hivepatch-arm64-static"
NTFSCAT_BIN="${WOA_CACHE}/ntfscat-arm64-static"
NTFSCP_BIN="${WOA_CACHE}/ntfscp-arm64-static"
COLLECT_SH="${WOA_CACHE}/collect_woa_logs_phone.sh"
SHA_MANIFEST_FILE="${WOA_CACHE}/SHA256SUMS.txt"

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
echo " bixi-woa ${RELEASE_TAG}: 免重装 3 秒快修续航 + 诊断日志导出"
echo "=================================================================="

if [ ! -e "${WIN_ESP_LINK}" ] || [ ! -e "${WIN_OS_LINK}" ]; then
  echo "[ERROR] 未找到 ${WIN_ESP_LINK} 或 ${WIN_OS_LINK}"
  exit 1
fi
WIN_ESP_DEV="$(readlink -f "${WIN_ESP_LINK}")"
WIN_OS_DEV="$(readlink -f "${WIN_OS_LINK}")"

mkdir -p "${WOA_CACHE}" "${STAGE}" "${ESP_MNT}"

echo "[1/4] 拉取并校验 ${RELEASE_TAG} 内存态 UEFI 变量运行库加载器与工具..."
curl -fsSL "${GH_BASE}/SHA256SUMS.txt" -o "${SHA_MANIFEST_FILE}"
SHA_LOADER="$(manifest_sha BixiWoaLoader.efi)"

fetch_cached "${GH_BASE}/BixiWoaLoader.efi"           "${WOA_CACHE}/BixiWoaLoader.efi" "${SHA_LOADER}"
fetch_cached "${GH_BASE}/BixiEspFix.sys"              "${WOA_CACHE}/BixiEspFix.sys"    "$(manifest_sha BixiEspFix.sys)"
fetch_cached "${GH_BASE}/SetupComplete.cmd"           "${WOA_CACHE}/SetupComplete.cmd" "$(manifest_sha SetupComplete.cmd)"
fetch_cached "${GH_BASE}/bixi-hivepatch-arm64-static" "${HIVE_BIN}"                    "$(manifest_sha bixi-hivepatch-arm64-static)"
fetch_cached "${GH_BASE}/ntfscat-arm64-static"        "${NTFSCAT_BIN}"                 "$(manifest_sha ntfscat-arm64-static)"
fetch_cached "${GH_BASE}/ntfscp-arm64-static"         "${NTFSCP_BIN}"                  "$(manifest_sha ntfscp-arm64-static)"
fetch_cached "${GH_BASE}/collect_woa_logs_phone.sh"   "${COLLECT_SH}"                  "$(manifest_sha collect_woa_logs_phone.sh)"

chmod 0755 "${HIVE_BIN}" "${NTFSCAT_BIN}" "${NTFSCP_BIN}" "${COLLECT_SH}"

echo "[2/4] 导出上一轮 specialize 诊断报告 (${REPORT_OUT})..."
/system/bin/sh "${COLLECT_SH}" "${REPORT_OUT}" || true
if "${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/Temp/bixi_win11_boot_report.txt > "${STAGE}/boot_rep.txt" 2>/dev/null; then
  echo "  --- 上一轮触控/服务自检摘要 ---"
  tr -d '\r\000' < "${STAGE}/boot_rep.txt" | grep -E "Published Name|Driver Package|STATE|BIXI3910|QCOM24A5|WARN" | head -n 16 || true
fi
if "${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/Panther/setuperr.log > "${STAGE}/setuperr.txt" 2>/dev/null; then
  echo "  --- Panther setuperr.log 关键行 ---"
  tr -d '\r\000' < "${STAGE}/setuperr.txt" | tail -n 8 || true
fi

echo "[3/4] 升级 win_esp:\EFI\bixi-woa\BixiWoaLoader.efi 并守护 BixiBootMenu.efi..."
mount -t vfat "${WIN_ESP_DEV}" "${ESP_MNT}"
mkdir -p "${ESP_MNT}/EFI/bixi-woa" "${ESP_MNT}/EFI/BOOT"

if [ -f "/dev/logfs/EFI/BOOT/BOOTAA64.EFI" ]; then
  LOGFS_SHA="$(sha256_of "/dev/logfs/EFI/BOOT/BOOTAA64.EFI")"
  ESP_SHA=""
  if [ -f "${ESP_MNT}/EFI/BOOT/BOOTAA64.EFI" ]; then
    ESP_SHA="$(sha256_of "${ESP_MNT}/EFI/BOOT/BOOTAA64.EFI")"
  fi
  if [ "${ESP_SHA}" != "${LOGFS_SHA}" ]; then
    cp -f "/dev/logfs/EFI/BOOT/BOOTAA64.EFI" "${ESP_MNT}/EFI/BOOT/BOOTAA64.EFI"
    echo "  [守护恢复] 已从 /dev/logfs 还原 win_esp:\EFI\BOOT\BOOTAA64.EFI (BixiBootMenu.efi)"
  fi
fi

if [ -f "${ESP_MNT}/EFI/BOOT/BOOTAA64.EFI" ]; then
  cp -f "${ESP_MNT}/EFI/BOOT/BOOTAA64.EFI" "${ESP_MNT}/EFI/bixi-woa/BixiBootMenu.bak"
  MENU_SHA="$(sha256_of "${ESP_MNT}/EFI/BOOT/BOOTAA64.EFI")"
  echo "  [安全通过] BixiBootMenu.efi sha256=${MENU_SHA} (已同步自愈备份 BixiBootMenu.bak)"
fi

cp -f "${WOA_CACHE}/BixiWoaLoader.efi" "${ESP_MNT}/EFI/bixi-woa/BixiWoaLoader.efi"
verify_sha "${ESP_MNT}/EFI/bixi-woa/BixiWoaLoader.efi" "${SHA_LOADER}"
sync
umount "${ESP_MNT}"

echo "[4/4] 热更新 win_os (${WIN_OS_DEV}) 驱动脚本并推进 specialize -> OOBE 完成位..."
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/BixiEspFix.sys"    /Windows/System32/drivers/BixiEspFix.sys
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/SetupComplete.cmd" /Windows/Temp/BixiFirstBoot.cmd

"${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/System32/config/SYSTEM > "${STAGE}/SYSTEM"
HIVE_RC=0
"${HIVE_BIN}" finish-specialize "${STAGE}/SYSTEM" || HIVE_RC=$?

if [ "${HIVE_RC}" -eq 0 ]; then
  "${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${STAGE}/SYSTEM" /Windows/System32/config/SYSTEM
  blockdev --flushbufs "${WIN_OS_DEV}" 2>/dev/null || true
  sync
  echo "=================================================================="
  echo " [快修完成] 免重装热续接成功！"
  echo "   • BixiWoaLoader.efi 已升级至 ${RELEASE_TAG} (内置 BixiRtVarDxe 内存态 UEFI 变量运行库)"
  echo "   • SYSTEM\\Setup\\Status\\ChildCompletion\\setup.exe 已置为 3 (直接跨过启动配置弹窗进 OOBE)"
  echo "   • 诊断报告已导出至: ${REPORT_OUT}"
  echo ""
  echo " 现在直接重启手机 -> 黑屏按住「音量上 + 音量下」-> 重启 > UEFI ESP -> [2] Windows 11 ARM64"
  echo " 即可直接进入 OOBE 自动登录 bixi 桌面！"
  echo "=================================================================="
elif [ "${HIVE_RC}" -eq 10 ]; then
  blockdev --flushbufs "${WIN_OS_DEV}" 2>/dev/null || true
  sync
  echo "=================================================================="
  echo " [提示] 检测到当前 SYSTEM 注册表处于强制断电未落盘状态 (dirty .LOG)，"
  echo " 为保护 NTFS 注册表一致性未执行离线改写，但 BixiWoaLoader.efi (${RELEASE_TAG}) 已升级完毕！"
  echo " 您可以直接执行以下完整重刷命令（已内置 BixiRtVarDxe + SetupWatch 双保险，一气呵成直达桌面）："
  echo "   curl -fsSL ${GH_BASE}/install_win11_phone.sh -o /data/local/tmp/install_win11_phone.sh && /system/bin/sh /data/local/tmp/install_win11_phone.sh /data/media/0/Download/Win11_Arm64_Official.iso --index 3 --skip-verify"
  echo "=================================================================="
else
  echo "[ERROR] finish-specialize 返回异常状态码: ${HIVE_RC}"
  exit "${HIVE_RC}"
fi
