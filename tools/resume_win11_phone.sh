#!/system/bin/sh
# bixi-woa Stage 3A: Pure On-Phone 3-Second Fast Resume & Diagnostic Exporter (v0.3.13+)
#
# For an already-applied Windows 11 ARM64 installation on sda38 (win_os) that paused at
# specialize's final UEFI boot-configuration step ("Windows 无法更新计算机的启动配置"):
#   1. Exports all UEFI loader + specialize + Panther logs into /sdcard/Download/bixi_woa_stage3a_report.txt
#      and prints clean ASCII-filtered status lines right in terminal;
#   2. Upgrades win_esp:\EFI\bixi-woa\BixiWoaLoader.efi (with embedded BixiRtVarDxe.efi in-RAM
#      Runtime UEFI Variable Emulator), marks win_esp:\EFI\Microsoft\Boot\BCD with
#      Description\System=1 & TreatAsSystem=1 (fixing BiIsSystemStore 0xC0000098 / 0x3EE),
#      self-heals win_esp:\EFI\BOOT\BOOTAA64.EFI from /dev/logfs if needed, and backs up BixiBootMenu.bak;
#   3. Safely replays SYSTEM.LOG1 / SYSTEM.LOG2 (Marvin32-verified HvLE transaction log recovery)
#      even after a hard power-off, clears sda38 NTFS dirty $LogFile via ntfsfix -d, updates
#      BixiEspFix.sys + BixiFirstBoot.cmd, and sets HKLM\SYSTEM\Setup\Status\ChildCompletion\setup.exe = 3
#      so the very next boot enters OOBE auto-logon -> Windows 11 Desktop in 3 seconds without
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

RELEASE_TAG="${BIXI_RELEASE_TAG:-v0.4.5-stage3b-touch-battery}"
GH_BASE="${BIXI_GH_BASE:-https://github.com/Akenari011/bixi-woa/releases/download/${RELEASE_TAG}}"

WIN_ESP_LINK="${BIXI_TEST_WIN_ESP_LINK:-/dev/block/by-name/win_esp}"
WIN_OS_LINK="${BIXI_TEST_WIN_OS_LINK:-/dev/block/by-name/win_os}"
WOA_CACHE="${BIXI_WOA_CACHE:-/data/local/tmp/bixi_woa_cache/${RELEASE_TAG}}"
STAGE="/data/local/tmp/bixi_win11_resume_stage"
ESP_MNT="/data/local/tmp/bixi_esp_resume_mnt"
REPORT_OUT="/sdcard/Download/bixi_woa_stage3a_report.txt"

HIVE_BIN="${WOA_CACHE}/bixi-hivepatch-arm64-static"
NTFSFIX_BIN="${WOA_CACHE}/ntfsfix-arm64-static"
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
echo " bixi-woa ${RELEASE_TAG}: 免重装 3 秒快修直进桌面 (外屏自动息屏 + 绕过 OOBE 循环)"
echo "=================================================================="

if [ ! -e "${WIN_ESP_LINK}" ] || [ ! -e "${WIN_OS_LINK}" ]; then
  echo "[ERROR] 未找到 ${WIN_ESP_LINK} 或 ${WIN_OS_LINK}"
  exit 1
fi
WIN_ESP_DEV="$(readlink -f "${WIN_ESP_LINK}")"
WIN_OS_DEV="$(readlink -f "${WIN_OS_LINK}")"

rm -rf "${STAGE}"
mkdir -p "${WOA_CACHE}" "${STAGE}/esp_bcd" "${ESP_MNT}"

echo "[1/4] 拉取并校验 ${RELEASE_TAG} 加载器（外屏息屏保护）、OOBE 终结器与 HvLE/ntfsfix 工具..."
curl -fsSL "${GH_BASE}/SHA256SUMS.txt" -o "${SHA_MANIFEST_FILE}"
SHA_LOADER="$(manifest_sha BixiWoaLoader.efi)"
SHA_FINOOBE="$(manifest_sha BixiFinishOobe.cmd)"

fetch_cached "${GH_BASE}/BixiWoaLoader.efi"           "${WOA_CACHE}/BixiWoaLoader.efi"   "${SHA_LOADER}"
fetch_cached "${GH_BASE}/BixiEspFix.sys"              "${WOA_CACHE}/BixiEspFix.sys"      "$(manifest_sha BixiEspFix.sys)"
fetch_cached "${GH_BASE}/SetupComplete.cmd"           "${WOA_CACHE}/SetupComplete.cmd"   "$(manifest_sha SetupComplete.cmd)"
fetch_cached "${GH_BASE}/BixiFinishOobe.cmd"          "${WOA_CACHE}/BixiFinishOobe.cmd"  "${SHA_FINOOBE}"
fetch_cached "${GH_BASE}/bixi-hivepatch-arm64-static" "${HIVE_BIN}"                      "$(manifest_sha bixi-hivepatch-arm64-static)"
fetch_cached "${GH_BASE}/ntfsfix-arm64-static"        "${NTFSFIX_BIN}"                   "$(manifest_sha ntfsfix-arm64-static)"
fetch_cached "${GH_BASE}/ntfscat-arm64-static"        "${NTFSCAT_BIN}"                   "$(manifest_sha ntfscat-arm64-static)"
fetch_cached "${GH_BASE}/ntfscp-arm64-static"         "${NTFSCP_BIN}"                    "$(manifest_sha ntfscp-arm64-static)"
fetch_cached "${GH_BASE}/collect_woa_logs_phone.sh"   "${COLLECT_SH}"                    "$(manifest_sha collect_woa_logs_phone.sh)"

chmod 0755 "${HIVE_BIN}" "${NTFSFIX_BIN}" "${NTFSCAT_BIN}" "${NTFSCP_BIN}" "${COLLECT_SH}"

echo "[2/4] 导出上一轮诊断报告 (${REPORT_OUT})..."
/system/bin/sh "${COLLECT_SH}" "${REPORT_OUT}" >/dev/null 2>&1 || true
if "${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/Temp/bixi_win11_boot_report.txt > "${STAGE}/boot_rep.txt" 2>/dev/null; then
  echo "  --- 上一轮触控/硬件实例自检 ---"
  tr -cd '\11\12\40-\176' < "${STAGE}/boot_rep.txt" | grep -E "STATE|BIXI3910|QCOM24A5|WARN" | head -n 12 || true
fi

echo "[3/4] 升级 win_esp 加载器（外屏 GPIO 110 自动息屏防烧屏 + BixiRtVarDxe）并守护 BixiBootMenu.efi..."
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

if [ -f "${ESP_MNT}/EFI/Microsoft/Boot/BCD" ]; then
  cp -f "${ESP_MNT}/EFI/Microsoft/Boot/BCD" "${STAGE}/esp_bcd/BCD"
  for sfx in LOG LOG1 LOG2; do
    if [ -f "${ESP_MNT}/EFI/Microsoft/Boot/BCD.${sfx}" ]; then
      cp -f "${ESP_MNT}/EFI/Microsoft/Boot/BCD.${sfx}" "${STAGE}/esp_bcd/BCD.${sfx}"
    fi
  done
  "${HIVE_BIN}" mark-system-bcd \
    "${STAGE}/esp_bcd/BCD" \
    "${STAGE}/esp_bcd/BCD.LOG" \
    "${STAGE}/esp_bcd/BCD.LOG1" \
    "${STAGE}/esp_bcd/BCD.LOG2"
  cp -f "${STAGE}/esp_bcd/BCD" "${ESP_MNT}/EFI/Microsoft/Boot/BCD"
  rm -f "${ESP_MNT}/EFI/Microsoft/Boot/BCD.LOG" \
        "${ESP_MNT}/EFI/Microsoft/Boot/BCD.LOG1" \
        "${ESP_MNT}/EFI/Microsoft/Boot/BCD.LOG2" 2>/dev/null || true
fi

cp -f "${WOA_CACHE}/BixiWoaLoader.efi" "${ESP_MNT}/EFI/bixi-woa/BixiWoaLoader.efi"
verify_sha "${ESP_MNT}/EFI/bixi-woa/BixiWoaLoader.efi" "${SHA_LOADER}"
sync
umount "${ESP_MNT}"

echo "[4/4] 回放 SYSTEM 事务日志、注入免 OOBE 直进桌面脚本并校验写回..."
"${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/System32/config/SYSTEM > "${STAGE}/SYSTEM"
"${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/System32/config/SYSTEM.LOG1 > "${STAGE}/SYSTEM.LOG1" 2>/dev/null || rm -f "${STAGE}/SYSTEM.LOG1"
"${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/System32/config/SYSTEM.LOG2 > "${STAGE}/SYSTEM.LOG2" 2>/dev/null || rm -f "${STAGE}/SYSTEM.LOG2"

HIVE_RC=0
"${HIVE_BIN}" finish-oobe "${STAGE}/SYSTEM" "${STAGE}/SYSTEM.LOG1" "${STAGE}/SYSTEM.LOG2" || HIVE_RC=$?

if [ "${HIVE_RC}" -eq 0 ]; then
  echo "  [NTFS修复] 正在清理 ${WIN_OS_DEV} 强制断电留下的 \$LogFile 缓存标志 (ntfsfix -d)..."
  "${NTFSFIX_BIN}" -d "${WIN_OS_DEV}" >/dev/null

  "${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/BixiEspFix.sys"      /Windows/System32/drivers/BixiEspFix.sys
  "${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/SetupComplete.cmd"   /Windows/Temp/BixiFirstBoot.cmd
  "${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/BixiFinishOobe.cmd"  /Windows/Temp/BixiFinishOobe.cmd
  "${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${STAGE}/SYSTEM"                  /Windows/System32/config/SYSTEM

  : > "${STAGE}/empty.log"
  "${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${STAGE}/empty.log" /Windows/System32/config/SYSTEM.LOG1 2>/dev/null || true
  "${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${STAGE}/empty.log" /Windows/System32/config/SYSTEM.LOG2 2>/dev/null || true

  WANT_SYS_SHA="$(sha256_of "${STAGE}/SYSTEM")"
  "${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/System32/config/SYSTEM > "${STAGE}/SYSTEM.readback"
  verify_sha "${STAGE}/SYSTEM.readback" "${WANT_SYS_SHA}"

  "${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/Temp/BixiFinishOobe.cmd > "${STAGE}/BixiFinishOobe.readback"
  verify_sha "${STAGE}/BixiFinishOobe.readback" "${SHA_FINOOBE}"

  blockdev --flushbufs "${WIN_OS_DEV}" 2>/dev/null || true
  sync
  echo "=================================================================="
  echo " [快修完成] 免重装 3 秒直进桌面补丁 100% 就绪！"
  echo "   • 外屏防烧屏保护：BixiWoaLoader.efi (${RELEASE_TAG}) 进 Windows 前自动拉低外屏复位脚 GPIO 110 息屏"
  echo "   • BixiRtVarDxe 内存态 UEFI 运行时变量驱动已修复 MEMMAP_DEVICE_PATH 正常加载"
  echo "   • 已注入 BixiFinishOobe.cmd 彻底绕过 msoobe.exe 0x80070015 循环，自动创建并登录本地管理员 bixi"
  echo "   • win_os (${WIN_OS_DEV}) 已完成 HvLE 事务回放 + ntfsfix 清理 + 双文件 SHA-256 读回校验"
  echo ""
  echo " 现在直接重启手机："
  echo "   黑屏瞬间按住「音量上 + 音量下」-> 重启 > UEFI ESP -> [2] Windows 11 ARM64"
  echo " 外屏将自动熄灭，内屏跨过 OOBE 直接进入 Windows 11 桌面（S3910 触控已就绪）！"
  echo "=================================================================="
else
  echo "[ERROR] SYSTEM 离线恢复与推进失败 (状态码=${HIVE_RC})，请改用完整安装命令："
  echo "  curl -fsSL ${GH_BASE}/install_win11_phone.sh -o /data/local/tmp/install_win11_phone.sh && /system/bin/sh /data/local/tmp/install_win11_phone.sh /data/media/0/Download/Win11_Arm64_Official.iso --index 3 --skip-verify"
  exit "${HIVE_RC}"
fi
