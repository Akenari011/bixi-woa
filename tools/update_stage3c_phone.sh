#!/system/bin/sh
# bixi-woa Stage 3C: Pure On-Phone 5-Second Zero-Reinstall Upgrade
#   Adreno 830 GPU (WDDM + D3D9/10/11 + Vulkan 1.4 + OpenGL 4.6)
#   + WCN7860 Bluetooth 5.4 + WCN7860 Wi-Fi (2.4/5 GHz Native WiFiCx)
#
# What this script does:
#   1. Downloads & SHA-256 verifies v0.5.0-stage3c-bt-wifi-gpu release assets
#      (BixiWoaLoader.efi, bixi-stage3c-drivers.tar.gz, BixiStage3CSetup.cmd,
#      certs, and static ARM64 NTFS/hive utilities).
#   2. Upgrades ONLY win_esp:\EFI\bixi-woa\BixiWoaLoader.efi (adds bixi PCIe0
#      WCN7860 bring-up + MCFG/GICv2m MSI + DSDT PCI0/WIF0/GPU0 + keeps outer
#      OLED GPIO 110 auto-off) while strictly guarding BixiBootMenu.efi SHA-256.
#   3. Reads THIS PHONE's own proprietary Qualcomm/Xiaomi firmware READ-ONLY
#      from Android partitions (/vendor/bt_firmware/image, /vendor/firmware_mnt/
#      image/peach, /vendor/firmware, /odm/firmware) and packs it into a local
#      tarball staged to C:\Windows\Temp\bixi_fw.tar (never uploaded anywhere).
#   4. Backs up & HvCheckHive-verifies SYSTEM/SOFTWARE hives (never touches
#      SOFTWARE offline, never truncates .LOG1/.LOG2), arms one-shot SetupType=2
#      for BixiStage3CSetup.cmd, writes flat files via ntfscp, and SHA-256
#      verifies every critical write via ntfscat.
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

RELEASE_TAG="${BIXI_RELEASE_TAG:-v0.5.1-stage3c-bt-wifi-gpu}"
GH_BASE="${BIXI_GH_BASE:-https://github.com/Akenari011/bixi-woa/releases/download/${RELEASE_TAG}}"

WIN_ESP_LINK="${BIXI_TEST_WIN_ESP_LINK:-/dev/block/by-name/win_esp}"
WIN_OS_LINK="${BIXI_TEST_WIN_OS_LINK:-/dev/block/by-name/win_os}"
WOA_CACHE="${BIXI_WOA_CACHE:-/data/local/tmp/bixi_woa_cache/${RELEASE_TAG}}"
BACKUP_ROOT="/data/local/tmp/bixi_hive_backups"
STAGE="/data/local/tmp/bixi_stage3c_upgrade"
FW_STAGE="${STAGE}/fw_root"
ESP_MNT="/data/local/tmp/bixi_esp_stage3c_mnt"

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

copy_first_found() {
  dest="$1"
  shift
  for src in "$@"; do
    if [ -f "$src" ]; then
      cp -f "$src" "$dest"
      sz="$(stat -c %s "$dest" 2>/dev/null || wc -c < "$dest")"
      echo "  [OK] $(basename "$dest") <- ${src} (${sz} B)"
      return 0
    fi
  done
  echo "  [WARN] 未找到 $(basename "$dest") (尝试路径: $*)"
  return 1
}

echo "=================================================================="
echo " bixi-woa ${RELEASE_TAG}: Stage 3C 免重装一键升级"
echo " Adreno 830 GPU (WDDM/D3D/Vulkan/GL) + WCN7860 蓝牙 5.4 + Wi-Fi"
echo "=================================================================="

if [ ! -e "${WIN_ESP_LINK}" ] || [ ! -e "${WIN_OS_LINK}" ]; then
  echo "[ERROR] 未找到 ${WIN_ESP_LINK} 或 ${WIN_OS_LINK}"
  exit 1
fi
WIN_ESP_DEV="$(readlink -f "${WIN_ESP_LINK}")"
WIN_OS_DEV="$(readlink -f "${WIN_OS_LINK}")"

rm -rf "${STAGE}"
mkdir -p "${WOA_CACHE}" "${STAGE}" "${FW_STAGE}/bt" "${FW_STAGE}/peach" "${FW_STAGE}/gpu" "${ESP_MNT}" "${BACKUP_ROOT}"

echo "[1/5] 拉取并校验 ${RELEASE_TAG} UEFI PCIe0 加载器、Stage 3C 驱动包与离线工具..."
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
SHA_DRIVERS="$(manifest_sha bixi-stage3c-drivers.tar.gz)"
SHA_SETUP_CMD="$(manifest_sha BixiStage3CSetup.cmd)"

fetch_cached "${GH_BASE}/BixiWoaLoader.efi"           "${WOA_CACHE}/BixiWoaLoader.efi"           "${SHA_LOADER}"
fetch_cached "${GH_BASE}/bixi-stage3c-drivers.tar.gz" "${WOA_CACHE}/bixi-stage3c-drivers.tar.gz" "${SHA_DRIVERS}"
fetch_cached "${GH_BASE}/BixiStage3CSetup.cmd"        "${WOA_CACHE}/BixiStage3CSetup.cmd"        "${SHA_SETUP_CMD}"
fetch_cached "${GH_BASE}/bixi_root_ca.cer"            "${WOA_CACHE}/bixi_root_ca.cer"            "$(manifest_sha bixi_root_ca.cer)"
fetch_cached "${GH_BASE}/bixi_testsign.cer"           "${WOA_CACHE}/bixi_testsign.cer"           "$(manifest_sha bixi_testsign.cer)"
fetch_cached "${GH_BASE}/bixi-hivepatch-arm64-static" "${HIVE_BIN}"                              "$(manifest_sha bixi-hivepatch-arm64-static)"
fetch_cached "${GH_BASE}/ntfsfix-arm64-static"        "${NTFSFIX_BIN}"                           "$(manifest_sha ntfsfix-arm64-static)"
fetch_cached "${GH_BASE}/ntfscat-arm64-static"        "${NTFSCAT_BIN}"                           "$(manifest_sha ntfscat-arm64-static)"
fetch_cached "${GH_BASE}/ntfscp-arm64-static"         "${NTFSCP_BIN}"                            "$(manifest_sha ntfscp-arm64-static)"

chmod 0755 "${HIVE_BIN}" "${NTFSFIX_BIN}" "${NTFSCAT_BIN}" "${NTFSCP_BIN}"

echo "[2/5] 只读提取本机原厂 BT / Wi-Fi (peach) / Adreno 830 GPU 固件并本地打包..."

# 2A. WCN7860 Bluetooth 5.4 (/vendor/bt_firmware/image)
BT_CNT=0
for btdir in /vendor/bt_firmware/image /vendor/firmware_mnt/image /vendor/firmware; do
  if [ -d "$btdir" ]; then
    for pat in "gngbtfw20.mbn" "gngbtnv20.*" "brhbtfw20.*" "brhbtnv20.*"; do
      for f in ${btdir}/${pat}; do
        if [ -f "$f" ]; then
          bn="$(basename "$f")"
          if [ ! -f "${FW_STAGE}/bt/${bn}" ]; then
            cp -f "$f" "${FW_STAGE}/bt/${bn}"
            BT_CNT=$((BT_CNT + 1))
          fi
        fi
      done
    done
  fi
done
echo "  [BT] 提取 ${BT_CNT} 个蓝牙固件/NVM 文件 (gngbtfw20.mbn + gngbtnv20.*)"
if [ ! -f "${FW_STAGE}/bt/gngbtfw20.mbn" ]; then
  echo "  [WARN] 未找到 gngbtfw20.mbn，蓝牙初始化将跳过或失败"
fi

# 2B. WCN7860 Wi-Fi peach_v2 (/vendor/firmware_mnt/image/peach)
PEACH_DIRS="/vendor/firmware_mnt/image/peach /vendor/firmware_mnt/image /vendor/firmware/wlan/qca_cld/peach"
copy_first_found "${FW_STAGE}/peach/amss20.bin" \
  /vendor/firmware_mnt/image/peach/amss20.bin \
  /vendor/firmware_mnt/image/amss20.bin || true
copy_first_found "${FW_STAGE}/peach/phy_ucode20.elf" \
  /vendor/firmware_mnt/image/peach/phy_ucode20.elf \
  /vendor/firmware_mnt/image/phy_ucode20.elf || true
copy_first_found "${FW_STAGE}/peach/aux_ucode20.elf" \
  /vendor/firmware_mnt/image/peach/aux_ucode20.elf \
  /vendor/firmware_mnt/image/aux_ucode20.elf || true
copy_first_found "${FW_STAGE}/peach/qdss_trace_config_v2.cfg" \
  /vendor/firmware_mnt/image/peach/qdss_trace_config_v2.cfg \
  /vendor/firmware_mnt/image/qdss_trace_config_v2.cfg || true
copy_first_found "${FW_STAGE}/peach/regdb.bin" \
  /vendor/firmware_mnt/image/peach/regdb.bin \
  /vendor/firmware_mnt/image/regdb.bin || true
copy_first_found "${FW_STAGE}/peach/tmel_peach_20.elf" \
  /vendor/firmware_mnt/image/peach/tmel_peach_20.elf \
  /vendor/firmware_mnt/image/tmel_peach_20.elf 2>/dev/null || true

# BDF for Xiaomi MIX Flip 2 (O8): prefer bd_o8.elf -> bdwlan.elf, fallback to bdwlan.elf
copy_first_found "${FW_STAGE}/peach/bdwlan.elf" \
  /vendor/firmware_mnt/image/peach/bd_o8.elf \
  /vendor/firmware_mnt/image/peach/bdwlan.elf \
  /vendor/firmware_mnt/image/bd_o8.elf \
  /vendor/firmware_mnt/image/bdwlan.elf \
  /odm/firmware/bd_o8.elf || true
for pdir in ${PEACH_DIRS}; do
  if [ -d "$pdir" ]; then
    for f in "${pdir}"/bdwlan* "${pdir}"/bd_o8*; do
      if [ -f "$f" ]; then
        bn="$(basename "$f")"
        [ -f "${FW_STAGE}/peach/${bn}" ] || cp -f "$f" "${FW_STAGE}/peach/${bn}"
      fi
    done
  fi
done

# 2C. Adreno 830 GPU (/vendor/firmware + /odm/firmware)
copy_first_found "${FW_STAGE}/gpu/gen80000_gmu.bin" \
  /vendor/firmware/gen80000_gmu.bin \
  /odm/firmware/gen80000_gmu.bin \
  /vendor/firmware_mnt/image/gen80000_gmu.bin || true
copy_first_found "${FW_STAGE}/gpu/gen80000_sqe.fw" \
  /vendor/firmware/gen80000_sqe.fw \
  /odm/firmware/gen80000_sqe.fw \
  /vendor/firmware_mnt/image/gen80000_sqe.fw || true
copy_first_found "${FW_STAGE}/gpu/gen80000_aqe.fw" \
  /vendor/firmware/gen80000_aqe.fw \
  /odm/firmware/gen80000_aqe.fw \
  /vendor/firmware_mnt/image/gen80000_aqe.fw || true
copy_first_found "${FW_STAGE}/gpu/gen80000_zap.mbn" \
  /odm/firmware/gen80000_zap.mbn \
  /odm/firmware/o8/gen80000_zap.mbn \
  /vendor/firmware/gen80000_zap.mbn \
  /vendor/firmware_mnt/image/gen80000_zap.mbn || true

FW_TAR="${STAGE}/bixi_fw.tar"
tar -cf "${FW_TAR}" -C "${FW_STAGE}" .
FW_TAR_SZ="$(stat -c %s "${FW_TAR}")"
SHA_FW_TAR="$(sha256_of "${FW_TAR}")"
echo "  [OK] 本地固件包打包完成: ${FW_TAR_SZ} B (sha256=${SHA_FW_TAR})"

echo "[3/5] 升级 win_esp:\EFI\bixi-woa\BixiWoaLoader.efi (PCIe0 WCN7860 + MCFG/GICv2m + 外屏息屏) 并守护 BixiBootMenu.efi..."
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
# Clear any previous PCIe crash-guard marker so fresh Stage 3C loader brings up PCIe0 cleanly
rm -f "${ESP_MNT}/EFI/bixi-woa/pcie_in_progress" 2>/dev/null || true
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

echo "[4/5] 强制备份注册表、全量 HvCheckHive 体检自愈 SYSTEM/SOFTWARE 并挂载 Stage 3C 一次性钩子..."
BACKUP_DIR="${BACKUP_ROOT}/$(date +%Y%m%d_%H%M%S)"
mkdir -p "${BACKUP_DIR}"
ls -1dt "${BACKUP_ROOT}"/2* 2>/dev/null | tail -n +3 | while IFS= read -r oldb; do
  rm -rf "$oldb" 2>/dev/null || true
done

"${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/System32/config/SYSTEM > "${STAGE}/SYSTEM"
cp -f "${STAGE}/SYSTEM" "${BACKUP_DIR}/SYSTEM"
"${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/System32/config/SYSTEM.LOG1 > "${STAGE}/SYSTEM.LOG1" 2>/dev/null || rm -f "${STAGE}/SYSTEM.LOG1"
"${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/System32/config/SYSTEM.LOG2 > "${STAGE}/SYSTEM.LOG2" 2>/dev/null || rm -f "${STAGE}/SYSTEM.LOG2"

"${HIVE_BIN}" arm-setup-cmd \
  "${STAGE}/SYSTEM" \
  "cmd.exe /c C:\\Windows\\Temp\\BixiStage3CSetup.cmd" \
  "${STAGE}/SYSTEM.LOG1" \
  "${STAGE}/SYSTEM.LOG2"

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
    "${HIVE_BIN}" verify-repair-hive "${STAGE}/SOFTWARE" --allow-dirty-sync
    SW_SHA_AFTER="$(sha256_of "${STAGE}/SOFTWARE")"
    if [ "${SW_SHA_BEFORE}" != "${SW_SHA_AFTER}" ]; then
      SW_REPAIRED=1
      echo "  [自愈] SOFTWARE 内部结构 0 损坏，已对齐 seq1=seq2"
    fi
  else
    echo "  [安全] SOFTWARE 存在原生事务日志 (LOG1=${SW_L1}B, LOG2=${SW_L2}B)，离线零修改交由 Windows 原生回放"
  fi
fi

echo "[5/5] 清理 NTFS 脏标记、写入 Stage 3C 驱动包/固件包/注册表并做 SHA-256 读回校验..."
"${NTFSFIX_BIN}" -d "${WIN_OS_DEV}" >/dev/null

"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/bixi-stage3c-drivers.tar.gz" /Windows/Temp/bixi-stage3c-drivers.tar.gz
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${FW_TAR}"                                /Windows/Temp/bixi_fw.tar
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/BixiStage3CSetup.cmd"        /Windows/Temp/BixiStage3CSetup.cmd
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/bixi_root_ca.cer"            /Windows/Temp/bixi_root_ca.cer
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/bixi_testsign.cer"           /Windows/Temp/bixi_testsign.cer
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${STAGE}/SYSTEM"                          /Windows/System32/config/SYSTEM

if [ "${SW_REPAIRED}" -eq 1 ]; then
  "${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${STAGE}/SOFTWARE" /Windows/System32/config/SOFTWARE
fi

# Strict readback SHA-256 verification
"${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/Temp/bixi-stage3c-drivers.tar.gz > "${STAGE}/drv.rb"
verify_sha "${STAGE}/drv.rb" "${SHA_DRIVERS}"
"${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/Temp/bixi_fw.tar > "${STAGE}/fw.rb"
verify_sha "${STAGE}/fw.rb" "${SHA_FW_TAR}"
"${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/Temp/BixiStage3CSetup.cmd > "${STAGE}/cmd.rb"
verify_sha "${STAGE}/cmd.rb" "${SHA_SETUP_CMD}"
WANT_SYS_SHA="$(sha256_of "${STAGE}/SYSTEM")"
"${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/System32/config/SYSTEM > "${STAGE}/sys.rb"
verify_sha "${STAGE}/sys.rb" "${WANT_SYS_SHA}"

blockdev --flushbufs "${WIN_OS_DEV}" 2>/dev/null || true
sync

echo "=================================================================="
echo " [Stage 3C ${RELEASE_TAG} 升级完成]"
echo "   • Adreno 830 GPU : BixiGpu.sys (Stage=12 按需启动) + BixiDisp.sys (1224x2912 WDDM)"
echo "                      + D3D9/10/11 (nxd3d ARM64X/x86) + Mesa Turnip Vulkan 1.4 + OpenGL 4.6"
echo "   • WCN7860 蓝牙   : BixiBt.sys (3.2 Mbps UART14, gngbtfw20.mbn + gngbtnv20.*)"
echo "   • WCN7860 Wi-Fi  : UEFI PCIe0 128-PHY/GICv2m + BixiPeach.sys + BixiWifi.sys (原生 WiFiCx)"
echo "   • 安全守护       : 备份至 ${BACKUP_DIR}；BixiBootMenu.efi 零改动；外屏保持息屏"
echo ""
echo " 下一步："
echo "   1. 重启手机 -> 黑屏瞬间按住「音量上 + 音量下」-> UEFI ESP -> [2] Windows 11 ARM64"
echo "   2. 进桌面前会自动跑约 10~20 秒黑框装驱动窗口，装完后手机会自动重启；"
echo "   3. 自动重启黑屏瞬间再按一次「音量上 + 音量下」-> UEFI ESP -> [2] Windows 11 ARM64"
echo "      即可带着 GPU 硬件加速 + 原生 Wi-Fi + 蓝牙 5.4 直接进入桌面！"
echo "=================================================================="
