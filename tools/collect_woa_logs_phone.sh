#!/system/bin/sh
# bixi-woa Stage 3A: Pure On-Phone Single-File Plain-Text Log Collector
#
# Mounts win_esp (sda35) read-only and merges all Stage 3A UEFI loader, WinPE UFS 4.0 probe,
# and Windows 11 first-boot logs into a SINGLE plain .txt file:
#   /sdcard/Download/bixi_woa_stage3a_report.txt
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

WIN_ESP_LINK="${BIXI_TEST_WIN_ESP_LINK:-/dev/block/by-name/win_esp}"
WIN_OS_LINK="${BIXI_TEST_WIN_OS_LINK:-/dev/block/by-name/win_os}"
ESP_MNT="/data/local/tmp/bixi_esp_ro_mnt"
OUT_TXT="${1:-/sdcard/Download/bixi_woa_stage3a_report.txt}"

NTFSCAT_BIN=""
for cand in /data/local/tmp/bixi_woa_cache/*/ntfscat-arm64-static; do
  if [ -x "$cand" ]; then
    NTFSCAT_BIN="$cand"
  fi
done

ESP_OWN_MOUNT=0
cleanup() {
  if [ "${ESP_OWN_MOUNT:-0}" = "1" ] && awk -v m="${ESP_MNT}" '$2==m {found=1} END{exit !found}' /proc/mounts 2>/dev/null; then
    umount "${ESP_MNT}" 2>/dev/null || true
  fi
  rmdir "${ESP_MNT}" 2>/dev/null || true
}
trap cleanup EXIT INT TERM

if [ ! -e "${WIN_ESP_LINK}" ]; then
  echo "[ERROR] 未找到 ${WIN_ESP_LINK}"
  exit 1
fi
WIN_ESP_DEV="$(readlink -f "${WIN_ESP_LINK}")"
WIN_OS_DEV=""
if [ -e "${WIN_OS_LINK}" ]; then
  WIN_OS_DEV="$(readlink -f "${WIN_OS_LINK}")"
fi
mkdir -p "${ESP_MNT}" "$(dirname "${OUT_TXT}")"
EXISTING_ESP_MP="$(awk -v d="${WIN_ESP_DEV}" '$1==d {print $2; exit}' /proc/mounts 2>/dev/null || true)"
if [ -n "${EXISTING_ESP_MP}" ] && [ -d "${EXISTING_ESP_MP}" ]; then
  ESP_ACTIVE_MP="${EXISTING_ESP_MP}"
else
  mount -t vfat -o ro "${WIN_ESP_DEV}" "${ESP_MNT}"
  ESP_ACTIVE_MP="${ESP_MNT}"
  ESP_OWN_MOUNT=1
fi

{
  echo "===================================================================="
  echo " bixi-woa Combined Diagnostic Report (Single .txt Export)"
  echo " Generated: $(date '+%Y-%m-%d %H:%M:%S %z')"
  echo " Device   : $(getprop ro.product.device 2>/dev/null || echo bixi) / $(getprop ro.product.model 2>/dev/null || echo 2505APX7BC)"
  echo "===================================================================="
  echo ""
  echo "=== [1] win_esp & /dev/logfs Boot Chain Integrity ==="
  ls -la "${ESP_ACTIVE_MP}/EFI" "${ESP_ACTIVE_MP}/EFI/BOOT" "${ESP_ACTIVE_MP}/EFI/bixi-woa" /dev/logfs/EFI /dev/logfs/EFI/BOOT 2>&1 || true
  if [ -f "/dev/logfs/EFI/BOOT/BOOTAA64.EFI" ]; then
    echo "logfs BOOTAA64.EFI sha256=$(sha256sum "/dev/logfs/EFI/BOOT/BOOTAA64.EFI" | awk '{print $1}')"
  fi
  if [ -f "${ESP_ACTIVE_MP}/EFI/BOOT/BOOTAA64.EFI" ]; then
    echo "win_esp BOOTAA64.EFI sha256=$(sha256sum "${ESP_ACTIVE_MP}/EFI/BOOT/BOOTAA64.EFI" | awk '{print $1}')"
  fi
  if [ -f "${ESP_ACTIVE_MP}/EFI/bixi-woa/BixiWoaLoader.efi" ]; then
    echo "BixiWoaLoader.efi sha256=$(sha256sum "${ESP_ACTIVE_MP}/EFI/bixi-woa/BixiWoaLoader.efi" | awk '{print $1}')"
  fi
  if [ -f "${ESP_ACTIVE_MP}/EFI/Microsoft/Boot/bootmgfw.efi" ]; then
    echo "Microsoft bootmgfw.efi present: $(stat -c %s "${ESP_ACTIVE_MP}/EFI/Microsoft/Boot/bootmgfw.efi") bytes"
  fi

  for f in \
    "${ESP_ACTIVE_MP}/EFI/bixi-woa/bixi_woa_loader.txt" \
    "${ESP_ACTIVE_MP}/EFI/bixi-woa/bixi_stage4b_cellular_report.txt" \
    "${ESP_ACTIVE_MP}/EFI/bixi-woa/bixi_modem.log" \
    "${ESP_ACTIVE_MP}/EFI/bixi-woa/bixi_stage3c_report.txt" \
    "${ESP_ACTIVE_MP}/EFI/bixi-woa/bixi_stage3b_report.txt" \
    "${ESP_ACTIVE_MP}/EFI/bixi-woa/bixi_win11_boot_report.txt" \
    "${ESP_ACTIVE_MP}/EFI/bixi-woa/bixi_ufs_winpe_report.txt"
  do
    echo ""
    echo "===================================================================="
    echo " FILE: ${f}"
    echo "===================================================================="
    if [ -f "$f" ]; then
      tr -d '\r' < "$f"
    else
      echo "(not present)"
    fi
  done

  if [ -n "${WIN_OS_DEV}" ] && [ -n "${NTFSCAT_BIN}" ]; then
    for nf in \
      "/Windows/Temp/bixi_stage4b_cellular_report.txt" \
      "/Windows/Temp/bixi_pnp_cell.log" \
      "/BixiLogs/bixi_modem.log" \
      "/Windows/Temp/bixi_stage3c_report.txt" \
      "/Windows/Temp/nxdisp.log" \
      "/Windows/Temp/bixi_pnp_bt.log" \
      "/Windows/Temp/bixi_pnp_peach.log" \
      "/Windows/Temp/bixi_pnp_wifi.log" \
      "/Windows/Temp/bixi_pnp_disp.log" \
      "/Windows/Temp/bixi_stage3b_report.txt" \
      "/Windows/Temp/bixi_pnp_touch.log" \
      "/Windows/Temp/bixi_pnp_bat.log" \
      "/Windows/Temp/bixi_battery.log" \
      "/Windows/Temp/bixi_touch.log" \
      "/Windows/Temp/bixi_win11_boot_report.txt" \
      "/Windows/Temp/bixi_ufs_adapt.txt" \
      "/Windows/Inf/setupapi.dev.log" \
      "/Windows/Panther/setuperr.log" \
      "/Windows/Panther/UnattendGC/setuperr.log" \
      "/Windows/Panther/UnattendGC/setupact.log" \
      "/Windows/Panther/setupact.log"
    do
      echo ""
      echo "===================================================================="
      echo " NTFS (win_os ${WIN_OS_DEV} RO): ${nf}"
      echo "===================================================================="
      if "${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" "${nf}" > /data/local/tmp/.bixi_ntfscat_tmp 2>/dev/null; then
        tr -d '\r\000' < /data/local/tmp/.bixi_ntfscat_tmp | tail -n 220
      else
        echo "(not present)"
      fi
      rm -f /data/local/tmp/.bixi_ntfscat_tmp 2>/dev/null || true
    done
  fi
} > "${OUT_TXT}"

if [ "${ESP_OWN_MOUNT}" -eq 1 ]; then
  umount "${ESP_MNT}"
  ESP_OWN_MOUNT=0
fi
echo "[OK] 已合并导出单文件纯文本报告: ${OUT_TXT} ($(stat -c %s "${OUT_TXT}") 字节)"
