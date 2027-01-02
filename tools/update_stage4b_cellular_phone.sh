#!/system/bin/sh
# update_stage4b_cellular_phone.sh — Zero-reinstall Stage 4B 5G Cellular Internet upgrade for Xiaomi MIX Flip 2 (bixi)
#
# Deploys:
#   - BixiWoaLoader.efi v0.8.3 (injects ACPI DSDT Device (CEL0) -> ACPI\BIXI5000 for native PnP enumeration)
#   - BixiModem.sys v0.8.3 (SM8750 MPSS PAS + IPA v5.5 / GSI v5.5 + QMI Dual-Stack + \Callback\BixiModemLink v0x00010002)
#   - BixiCell.sys + BixiCell.inf + BixiCell.cat v0.8.3 (Native Windows 11 MBBCx 1.0 + MBIMEx 2.0 5G Mobile Broadband + Signal Bars)
#   - Direct-to-desktop BixiStage4BCellularSetup.cmd (NO automatic reboot; enters Windows 11 desktop directly!)
#
# Safety guarantees:
#   - Physical UFS EFS partitions (modemst1/modemst2/fsg/fsc) are ONLY read (dd if=...);
#     Windows NEVER writes to physical EFS partitions (100% RAM CoW shadow).
#   - Strictly guards win_esp:\EFI\BOOT\BOOTAA64.EFI (BixiBootMenu.efi) SHA-256 before & after updating BixiWoaLoader.efi.
#   - NEVER touches EFI\bixi-ios\* or SOFTWARE hive; backs up SYSTEM (and NTUSER.DAT if repaired) and verifies SHA-256 readback.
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

RELEASE_TAG="${BIXI_RELEASE_TAG:-v0.8.3-stage4b-native-cellular}"
GH_BASE="${BIXI_GH_BASE:-https://github.com/Akenari011/bixi-woa/releases/download/${RELEASE_TAG}}"

WIN_ESP_LINK="${BIXI_TEST_WIN_ESP_LINK:-/dev/block/by-name/win_esp}"
WIN_OS_LINK="${BIXI_TEST_WIN_OS_LINK:-/dev/block/by-name/win_os}"
WOA_CACHE="${BIXI_WOA_CACHE:-/data/local/tmp/bixi_woa_cache/${RELEASE_TAG}}"
BACKUP_ROOT="/data/local/tmp/bixi_hive_backups"
STAGE="/data/local/tmp/bixi_stage4b_cellular"
FW_STAGE="${STAGE}/modem_fw"
MNT_MFW="${STAGE}/mnt_mfw"
MNT_MODEM="${STAGE}/mnt_modem"
ESP_MNT="${STAGE}/mnt_esp"
ESP_OWN_MOUNT=0

HIVE_BIN="${WOA_CACHE}/bixi-hivepatch-arm64-static"
NTFSFIX_BIN="${WOA_CACHE}/ntfsfix-arm64-static"
NTFSCAT_BIN="${WOA_CACHE}/ntfscat-arm64-static"
NTFSCP_BIN="${WOA_CACHE}/ntfscp-arm64-static"
SHA_MANIFEST_FILE="${WOA_CACHE}/SHA256SUMS.txt"

cleanup() {
  if [ "${ESP_OWN_MOUNT:-0}" = "1" ] && awk -v m="${ESP_MNT}" '$2==m {found=1} END{exit !found}' /proc/mounts 2>/dev/null; then
    umount "${ESP_MNT}" 2>/dev/null || true
  fi
  for mp in "${MNT_MFW}" "${MNT_MODEM}"; do
    if awk -v m="${mp}" '$2==m {found=1} END{exit !found}' /proc/mounts 2>/dev/null; then
      umount "${mp}" 2>/dev/null || true
    fi
  done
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
echo " bixi-woa ${RELEASE_TAG}: Stage 4B 5G 蜂窝数据网络免重装部署"
echo " Snapdragon X80 5G + IPA v5.5 + BixiCell (ACPI\\BIXI5000 双栈上网)"
echo "=================================================================="

if [ ! -e "${WIN_ESP_LINK}" ]; then
  echo "[ERROR] 未找到 ${WIN_ESP_LINK}"
  exit 1
fi
if [ ! -e "${WIN_OS_LINK}" ]; then
  echo "[ERROR] 未找到 ${WIN_OS_LINK}"
  exit 1
fi
WIN_ESP_DEV="$(readlink -f "${WIN_ESP_LINK}")"
WIN_OS_DEV="$(readlink -f "${WIN_OS_LINK}")"

rm -rf "${STAGE}"
mkdir -p "${WOA_CACHE}" "${STAGE}" "${FW_STAGE}/efs" "${FW_STAGE}/rfs" "${MNT_MFW}" "${MNT_MODEM}" "${ESP_MNT}" "${BACKUP_ROOT}"

echo "[1/6] 下载并校验 BixiWoaLoader.efi、BixiModem.sys、BixiCell 5G 网卡包与工具 (${RELEASE_TAG})..."
curl -fsSL "${GH_BASE}/SHA256SUMS.txt" -o "${SHA_MANIFEST_FILE}"

SHA_HIVE="$(manifest_sha bixi-hivepatch-arm64-static)"
SHA_NTFSFIX="$(manifest_sha ntfsfix-arm64-static)"
SHA_NTFSCAT="$(manifest_sha ntfscat-arm64-static)"
SHA_NTFSCP="$(manifest_sha ntfscp-arm64-static)"
SHA_LOADER="$(manifest_sha BixiWoaLoader.efi)"
SHA_MODEM_SYS="$(manifest_sha BixiModem.sys)"
SHA_CELL_PKG="$(manifest_sha bixi-stage4b-cellular.tar.gz)"
SHA_SETUP_CMD="$(manifest_sha BixiStage4BCellularSetup.cmd)"

fetch_cached "${GH_BASE}/bixi-hivepatch-arm64-static"  "${HIVE_BIN}"                                "${SHA_HIVE}"
fetch_cached "${GH_BASE}/ntfsfix-arm64-static"         "${NTFSFIX_BIN}"                             "${SHA_NTFSFIX}"
fetch_cached "${GH_BASE}/ntfscat-arm64-static"         "${NTFSCAT_BIN}"                             "${SHA_NTFSCAT}"
fetch_cached "${GH_BASE}/ntfscp-arm64-static"          "${NTFSCP_BIN}"                              "${SHA_NTFSCP}"
fetch_cached "${GH_BASE}/BixiWoaLoader.efi"            "${WOA_CACHE}/BixiWoaLoader.efi"             "${SHA_LOADER}"
fetch_cached "${GH_BASE}/BixiModem.sys"                "${WOA_CACHE}/BixiModem.sys"                 "${SHA_MODEM_SYS}"
fetch_cached "${GH_BASE}/bixi-stage4b-cellular.tar.gz" "${WOA_CACHE}/bixi-stage4b-cellular.tar.gz"  "${SHA_CELL_PKG}"
fetch_cached "${GH_BASE}/BixiStage4BCellularSetup.cmd" "${WOA_CACHE}/BixiStage4BCellularSetup.cmd"  "${SHA_SETUP_CMD}"
chmod 0755 "${HIVE_BIN}" "${NTFSFIX_BIN}" "${NTFSCAT_BIN}" "${NTFSCP_BIN}"

NEED_FW_TAR=1
NEED_EXTRA_TAR=0
if [ "${BIXI_REFRESH_MODEM_FW:-0}" != "1" ] && \
   "${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /BixiFw/modem/modem.mdt >/dev/null 2>&1 && \
   "${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /BixiFw/modem/modem_dtb.mdt >/dev/null 2>&1 && \
   "${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /BixiFw/modem/efs/modemst1.bin >/dev/null 2>&1; then
  NEED_FW_TAR=0
  if "${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /BixiFw/modem/stage4a_full_image_v2.ok >/dev/null 2>&1 && \
     "${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /BixiFw/modem/ipa_fws.mdt >/dev/null 2>&1; then
    echo "[2/6] 检测到 win_os:/BixiFw/modem/ 完整基带 + IPA v5.5 固件已就绪，秒级复用！"
  else
    NEED_EXTRA_TAR=1
    echo "[2/6] 检测到基础基带固件已存在，补充同步 ipa_fws.mdt 与 DMM/TFTP 动态模块..."
  fi
fi

mount_mfw_dirs() {
  MFW_DIRS=""
  if [ -e /dev/block/by-name/modem_b ]; then
    mount -o ro -t vfat "$(readlink -f /dev/block/by-name/modem_b)" "${MNT_MODEM}" 2>/dev/null || \
    mount -o ro "$(readlink -f /dev/block/by-name/modem_b)" "${MNT_MODEM}" 2>/dev/null || true
    for sub in "${MNT_MODEM}/image" "${MNT_MODEM}"; do
      if [ -d "$sub" ]; then
        MFW_DIRS="${MFW_DIRS} ${sub}"
      fi
    done
  fi
  if [ -e /dev/block/by-name/modemfirmware_b ]; then
    mount -o ro -t vfat "$(readlink -f /dev/block/by-name/modemfirmware_b)" "${MNT_MFW}" 2>/dev/null || \
    mount -o ro "$(readlink -f /dev/block/by-name/modemfirmware_b)" "${MNT_MFW}" 2>/dev/null || true
    for sub in "${MNT_MFW}/image" "${MNT_MFW}"; do
      if [ -d "$sub" ]; then
        MFW_DIRS="${MFW_DIRS} ${sub}"
      fi
    done
  fi
  for d in /vendor/modem_firmware/image /vendor/modem_firmware /vendor/firmware_mnt/image /firmware/image; do
    if [ -d "$d" ]; then
      MFW_DIRS="${MFW_DIRS} $d"
    fi
  done
  return 0
}

copy_fw_glob_to() {
  dst_dir="$1"
  pat="$2"
  copied=0
  for d in ${MFW_DIRS}; do
    for f in "${d}"/${pat}; do
      if [ -f "$f" ]; then
        base="$(basename "$f")"
        if [ ! -f "${dst_dir}/${base}" ]; then
          cp -f "$f" "${dst_dir}/${base}"
          copied=$((copied + 1))
        fi
      fi
    done
  done
  echo "  [FW] ${pat}: 复制 ${copied} 个文件"
}

copy_tftp_extras() {
  dst_dir="$1"
  extra_cnt=0
  for d in ${MFW_DIRS}; do
    if [ -d "${d}/modem_pr" ] && [ ! -d "${dst_dir}/modem_pr" ]; then
      cp -rf "${d}/modem_pr" "${dst_dir}/modem_pr" 2>/dev/null || true
      echo "  [FW] 已同步 modem_pr/ (MCFG 运营商与射频配置)"
    fi
    for ext in so jsn mbn qdb bin elf tlv; do
      for f in "${d}"/*.${ext}; do
        if [ ! -f "$f" ]; then
          continue
        fi
        base="$(basename "$f")"
        case "${base}" in
          adsp*|cdsp*|spss*|soccp*|vpu*|wlan*|bt*|ipa_fws*|modem.b*|modem_dtb.b*) continue ;;
        esac
        if [ ! -f "${dst_dir}/${base}" ]; then
          cp -f "$f" "${dst_dir}/${base}"
          extra_cnt=$((extra_cnt + 1))
        fi
      done
    done
  done
  echo "  [FW] 已同步 MPSS DMM/TFTP 附加模块: ${extra_cnt} 个文件"
  echo "v2" > "${dst_dir}/stage4a_full_image_v2.ok"
  return 0
}

if [ "${NEED_FW_TAR}" -eq 1 ]; then
  echo "[2/6] 从本机 Slot B 只读提取 MPSS / IPA v5.5 固件、DMM 模块、RFS 与 EFS 只读镜像..."
  mount_mfw_dirs

  copy_fw_glob_to "${FW_STAGE}" "modem.mdt"
  copy_fw_glob_to "${FW_STAGE}" "modem.b*"
  copy_fw_glob_to "${FW_STAGE}" "modem_dtb.mdt"
  copy_fw_glob_to "${FW_STAGE}" "modem_dtb.b*"
  copy_fw_glob_to "${FW_STAGE}" "ipa_fws.mdt"
  copy_fw_glob_to "${FW_STAGE}" "ipa_fws.b*"

  if [ ! -f "${FW_STAGE}/modem.mdt" ] || [ ! -f "${FW_STAGE}/modem_dtb.mdt" ] || [ ! -f "${FW_STAGE}/ipa_fws.mdt" ]; then
    echo "[ERROR] 未找到 modem.mdt、modem_dtb.mdt 或 ipa_fws.mdt！扫描目录: ${MFW_DIRS}"
    exit 1
  fi

  copy_tftp_extras "${FW_STAGE}"

  if [ -d /mnt/vendor/persist/rfs/msm/mpss ]; then
    cp -rf /mnt/vendor/persist/rfs/msm/mpss/* "${FW_STAGE}/rfs/" 2>/dev/null || true
    echo "  [RFS] 已只读复制 /mnt/vendor/persist/rfs/msm/mpss/"
  fi

  for p in modemst1 modemst2 fsg fsc; do
    if [ -e "/dev/block/by-name/${p}" ]; then
      dev="$(readlink -f "/dev/block/by-name/${p}")"
      dd if="${dev}" of="${FW_STAGE}/efs/${p}.bin" bs=1048576 2>/dev/null
      sz="$(stat -c %s "${FW_STAGE}/efs/${p}.bin")"
      echo "  [EFS只读] ${p}.bin <- ${dev} (${sz} B, Windows 绝不回写物理分区)"
    else
      echo "  [WARN] 未找到分区 /dev/block/by-name/${p}"
    fi
  done

  FW_TAR="${STAGE}/bixi_modem_fw.tar"
  tar -cf "${FW_TAR}" -C "${FW_STAGE}" .
  FW_TAR_SZ="$(stat -c %s "${FW_TAR}")"
  SHA_FW_TAR="$(sha256_of "${FW_TAR}")"
  echo "  [OK] 本地基带与 IPA 固件包完成: ${FW_TAR_SZ} B (sha256=${SHA_FW_TAR})"
elif [ "${NEED_EXTRA_TAR}" -eq 1 ]; then
  EXTRA_STAGE="${STAGE}/fw_extra"
  mkdir -p "${EXTRA_STAGE}/rfs"
  mount_mfw_dirs
  copy_fw_glob_to "${EXTRA_STAGE}" "ipa_fws.mdt"
  copy_fw_glob_to "${EXTRA_STAGE}" "ipa_fws.b*"
  copy_tftp_extras "${EXTRA_STAGE}"
  if [ -d /mnt/vendor/persist/rfs/msm/mpss ]; then
    cp -rf /mnt/vendor/persist/rfs/msm/mpss/* "${EXTRA_STAGE}/rfs/" 2>/dev/null || true
  fi
  EXTRA_TAR="${STAGE}/bixi_modem_extra.tar"
  tar -cf "${EXTRA_TAR}" -C "${EXTRA_STAGE}" .
  EXTRA_TAR_SZ="$(stat -c %s "${EXTRA_TAR}")"
  SHA_EXTRA_TAR="$(sha256_of "${EXTRA_TAR}")"
  echo "  [OK] 增量 IPA/DMM 模块包完成: ${EXTRA_TAR_SZ} B (sha256=${SHA_EXTRA_TAR})"
fi

echo "[3/6] 升级 win_esp:\\EFI\\bixi-woa\\BixiWoaLoader.efi (注入 ACPI\\BIXI5000 5G 网卡节点) 并守护 BixiBootMenu.efi..."
EXISTING_ESP_MP="$(awk -v d="${WIN_ESP_DEV}" '$1==d {print $2; exit}' /proc/mounts 2>/dev/null || true)"
if [ -n "${EXISTING_ESP_MP}" ] && [ -d "${EXISTING_ESP_MP}" ]; then
  ESP_ACTIVE_MP="${EXISTING_ESP_MP}"
  mount -o remount,rw "${ESP_ACTIVE_MP}" 2>/dev/null || mount -o remount,rw "${WIN_ESP_DEV}" "${ESP_ACTIVE_MP}" 2>/dev/null || true
else
  mount -t vfat -o rw "${WIN_ESP_DEV}" "${ESP_MNT}" 2>/dev/null || mount -o rw "${WIN_ESP_DEV}" "${ESP_MNT}"
  ESP_ACTIVE_MP="${ESP_MNT}"
  ESP_OWN_MOUNT=1
fi
mkdir -p "${ESP_ACTIVE_MP}/EFI/bixi-woa" "${ESP_ACTIVE_MP}/EFI/BOOT"

if [ ! -f "${ESP_ACTIVE_MP}/EFI/BOOT/BOOTAA64.EFI" ] && [ -f "/dev/logfs/EFI/BOOT/BOOTAA64.EFI" ]; then
  cp -f "/dev/logfs/EFI/BOOT/BOOTAA64.EFI" "${ESP_ACTIVE_MP}/EFI/BOOT/BOOTAA64.EFI"
  echo "  [守护恢复] 已从 /dev/logfs 还原 win_esp:\\EFI\\BOOT\\BOOTAA64.EFI"
fi
if [ ! -f "${ESP_ACTIVE_MP}/EFI/BOOT/BOOTAA64.EFI" ]; then
  echo "[ERROR] 未检测到 win_esp:\\EFI\\BOOT\\BOOTAA64.EFI (BixiBootMenu.efi)，已中止！"
  exit 1
fi

MENU_SHA_BEFORE="$(sha256_of "${ESP_ACTIVE_MP}/EFI/BOOT/BOOTAA64.EFI")"
cp -f "${ESP_ACTIVE_MP}/EFI/BOOT/BOOTAA64.EFI" "${ESP_ACTIVE_MP}/EFI/bixi-woa/BixiBootMenu.bak"
rm -f "${ESP_ACTIVE_MP}/EFI/bixi-woa/pcie_in_progress" 2>/dev/null || true
cp -f "${WOA_CACHE}/BixiWoaLoader.efi" "${ESP_ACTIVE_MP}/EFI/bixi-woa/BixiWoaLoader.efi"
sync
verify_sha "${ESP_ACTIVE_MP}/EFI/bixi-woa/BixiWoaLoader.efi" "${SHA_LOADER}"

MENU_SHA_AFTER="$(sha256_of "${ESP_ACTIVE_MP}/EFI/BOOT/BOOTAA64.EFI")"
if [ "${MENU_SHA_BEFORE}" != "${MENU_SHA_AFTER}" ]; then
  echo "[ERROR] BixiBootMenu.efi 校验和意外变化，已中止！"
  exit 1
fi
echo "  [安全通过] BixiWoaLoader.efi 已更新，BixiBootMenu.efi 零改动 (sha256=${MENU_SHA_AFTER})"
sync
if [ "${ESP_OWN_MOUNT}" -eq 1 ]; then
  umount "${ESP_MNT}"
  ESP_OWN_MOUNT=0
fi

echo "[4/6] 备份 SYSTEM 注册表并挂载 Stage 4B 直通桌面安装钩子 (绝不修改 SOFTWARE)..."
BACKUP_DIR="${BACKUP_ROOT}/stage4b_$(date +%Y%m%d_%H%M%S)"
mkdir -p "${BACKUP_DIR}"
"${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/System32/config/SYSTEM > "${STAGE}/SYSTEM"
cp -f "${STAGE}/SYSTEM" "${BACKUP_DIR}/SYSTEM"
"${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/System32/config/SYSTEM.LOG1 > "${STAGE}/SYSTEM.LOG1" 2>/dev/null || rm -f "${STAGE}/SYSTEM.LOG1"
"${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/System32/config/SYSTEM.LOG2 > "${STAGE}/SYSTEM.LOG2" 2>/dev/null || rm -f "${STAGE}/SYSTEM.LOG2"

"${HIVE_BIN}" arm-setup-cmd \
  "${STAGE}/SYSTEM" \
  "cmd.exe /c C:\\Windows\\Temp\\BixiStage4BCellularSetup.cmd" \
  "${STAGE}/SYSTEM.LOG1" \
  "${STAGE}/SYSTEM.LOG2"

NTUSER_REPAIRED=0
if "${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Users/bixi/NTUSER.DAT > "${STAGE}/NTUSER.DAT" 2>/dev/null && [ -s "${STAGE}/NTUSER.DAT" ]; then
  cp -f "${STAGE}/NTUSER.DAT" "${BACKUP_DIR}/NTUSER.DAT"
  NTUSER_SHA_BEFORE="$(sha256_of "${STAGE}/NTUSER.DAT")"
  "${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Users/bixi/NTUSER.DAT.LOG1 > "${STAGE}/NTUSER.DAT.LOG1" 2>/dev/null || rm -f "${STAGE}/NTUSER.DAT.LOG1"
  "${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Users/bixi/NTUSER.DAT.LOG2 > "${STAGE}/NTUSER.DAT.LOG2" 2>/dev/null || rm -f "${STAGE}/NTUSER.DAT.LOG2"
  if "${HIVE_BIN}" recover-repair-hive "${STAGE}/NTUSER.DAT" "${STAGE}/NTUSER.DAT.LOG1" "${STAGE}/NTUSER.DAT.LOG2"; then
    NTUSER_SHA_AFTER="$(sha256_of "${STAGE}/NTUSER.DAT")"
    if [ "${NTUSER_SHA_AFTER}" != "${NTUSER_SHA_BEFORE}" ]; then
      NTUSER_REPAIRED=1
      echo "  [修复] 检测到 /Users/bixi/NTUSER.DAT 存在脏日志/损坏，已离线回放修复并准备写回"
    fi
  else
    echo "  [WARN] /Users/bixi/NTUSER.DAT 离线校验返回非零，保持原文件不动 (已备份到 ${BACKUP_DIR}/NTUSER.DAT)"
  fi
fi

echo "[5/6] 写入 BixiModem.sys、BixiCell 5G 网卡包与 SYSTEM 到 win_os (NTFS) 并做 SHA-256 读回校验..."
"${NTFSFIX_BIN}" -d "${WIN_OS_DEV}" >/dev/null
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/BixiModem.sys"                /Windows/Temp/BixiModem.sys
if "${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/System32/drivers/BixiModem.sys >/dev/null 2>&1; then
  "${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/BixiModem.sys"              /Windows/System32/drivers/BixiModem.sys
  "${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/System32/drivers/BixiModem.sys > "${STAGE}/sys_drv_live.rb"
  verify_sha "${STAGE}/sys_drv_live.rb" "${SHA_MODEM_SYS}"
fi
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/bixi-stage4b-cellular.tar.gz" /Windows/Temp/bixi-stage4b-cellular.tar.gz
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${WOA_CACHE}/BixiStage4BCellularSetup.cmd" /Windows/Temp/BixiStage4BCellularSetup.cmd
if [ "${NEED_FW_TAR}" -eq 1 ]; then
  "${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${FW_TAR}"                               /Windows/Temp/bixi_modem_fw.tar
fi
if [ "${NEED_EXTRA_TAR}" -eq 1 ]; then
  "${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${EXTRA_TAR}"                            /Windows/Temp/bixi_modem_extra.tar
fi
"${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${STAGE}/SYSTEM"                           /Windows/System32/config/SYSTEM
if [ "${NTUSER_REPAIRED}" -eq 1 ]; then
  "${NTFSCP_BIN}" -f "${WIN_OS_DEV}" "${STAGE}/NTUSER.DAT"                     /Users/bixi/NTUSER.DAT
fi

"${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/Temp/BixiModem.sys > "${STAGE}/sys_drv.rb"
verify_sha "${STAGE}/sys_drv.rb" "${SHA_MODEM_SYS}"
"${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/Temp/bixi-stage4b-cellular.tar.gz > "${STAGE}/cell_pkg.rb"
verify_sha "${STAGE}/cell_pkg.rb" "${SHA_CELL_PKG}"
"${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/Temp/BixiStage4BCellularSetup.cmd > "${STAGE}/cmd.rb"
verify_sha "${STAGE}/cmd.rb" "${SHA_SETUP_CMD}"
if [ "${NEED_FW_TAR}" -eq 1 ]; then
  "${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/Temp/bixi_modem_fw.tar > "${STAGE}/fw.rb"
  verify_sha "${STAGE}/fw.rb" "${SHA_FW_TAR}"
fi
if [ "${NEED_EXTRA_TAR}" -eq 1 ]; then
  "${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/Temp/bixi_modem_extra.tar > "${STAGE}/extra.rb"
  verify_sha "${STAGE}/extra.rb" "${SHA_EXTRA_TAR}"
fi
WANT_SYS_SHA="$(sha256_of "${STAGE}/SYSTEM")"
"${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Windows/System32/config/SYSTEM > "${STAGE}/hive.rb"
verify_sha "${STAGE}/hive.rb" "${WANT_SYS_SHA}"
if [ "${NTUSER_REPAIRED}" -eq 1 ]; then
  WANT_NTUSER_SHA="$(sha256_of "${STAGE}/NTUSER.DAT")"
  "${NTFSCAT_BIN}" -f "${WIN_OS_DEV}" /Users/bixi/NTUSER.DAT > "${STAGE}/ntuser.rb"
  verify_sha "${STAGE}/ntuser.rb" "${WANT_NTUSER_SHA}"
  echo "  [OK] /Users/bixi/NTUSER.DAT 修复写回并通过 SHA-256 读回校验！"
fi

echo "[6/6] 刷新块设备缓存..."
blockdev --flushbufs "${WIN_ESP_DEV}" 2>/dev/null || true
blockdev --flushbufs "${WIN_OS_DEV}" 2>/dev/null || true
sync

echo "=================================================================="
echo " [Stage 4B ${RELEASE_TAG} 原生「手机网络」5G 移动宽带部署完成]"
echo "   • UEFI DSDT : BixiWoaLoader.efi (原生枚举 ACPI\\BIXI5000 5G 蜂窝设备)"
echo "   • 基带数据面: BixiModem.sys v0.8.3 (MPSS + IPA v5.5 + 实时 RSRP/SNR 信号推送)"
echo "   • 原生手机网络: BixiCell.sys v0.8.3 (修复 MBBCx 重复 NetAdapterStart 根因 + 干净 PnP 卸载 + 0-5 格实时 5G 信号 + 双卡)"
echo "   • 安全: EFS 100% 内存只读影盘；BixiBootMenu 零改动校验通过；自动修复异常 NTUSER.DAT；不再自动重启！"
echo "   • 备份: ${BACKUP_DIR}"
echo ""
echo " 下一步："
echo "   1. 重启手机 -> 黑屏瞬间按住「音量上 + 音量下」-> UEFI ESP -> [2] Windows 11 ARM64"
echo "   2. 进桌面前命令窗口会在 15 秒内安装 v0.8.3 原生「手机网络」，随后【直接进入 Windows 11 桌面】！"
echo "   3. 进桌面后任务栏、快捷设置面板与「设置 -> 网络和 Internet -> 手机网络」即显示实时信号格数、运营商与 5G 移动数据。"
echo "=================================================================="
