#!/system/bin/sh
# bixi-woa Stage 2 Helper: Fetch Microsoft Official Windows PE ARM64 Boot Manager
# directly from Microsoft CDN (download.microsoft.com) and stage onto /dev/logfs.
#
# Compliance note:
#   - Zero Microsoft proprietary files are hosted in Akenari011/bixi-woa.
#   - This script downloads official Windows ADK 10.1.26100.9457 (Sept 2026) WinPE
#     Add-on CAB archives directly from Microsoft, verifies SHA-256 checksums,
#     and extracts only the minimal ~3.5 MiB ARM64 bootmgfw.efi + BCD + fonts + MUI
#     required to light up Windows Boot Manager on Xiaomi MIX Flip 2 (/dev/logfs).
#
# SPDX-License-Identifier: BSD-2-Clause-Patent

set -eu

RELEASE_TAG="${BIXI_RELEASE_TAG:-v0.2.4-stage2-winboot}"
GH_BASE="https://github.com/Akenari011/bixi-woa/releases/download/${RELEASE_TAG}"
MS_BASE="https://download.microsoft.com/download/a4a79e7a-f085-41c4-aebf-2538fd000790/adkwinpeaddons/Installers"

LOGFS="${BIXI_LOGFS:-/dev/logfs}"
STAGE="/data/local/tmp/bixi_winboot_stage"
CAB_BIN="${STAGE}/cabextract"

CAB_UAP="e4ef343897232361feeab2810591d8ae.cab"
SHA_UAP="b2cda6e142ec4729d07c648e02b764df4163614c1366987e472b774a0b1e7007"

CAB_BCD="13334584cdbf659a8dd105fc34851ea3.cab"
SHA_BCD="9373cdbf85d192437b2b7f8fd003ba5e97c9c4265b568d26ef63a2d94034abfb"

CAB_MUI="e7a23bd4ab45aa717a3e0b2fa877dce9.cab"
SHA_MUI="500032ccd2a12db6da1963e0bcb7d0848cb3465dd32cda014aa5ca6aee0a1a84"

SHA_LOADER_DEFAULT="b100e2d2526a61a96c14086f2783f38377dc4d4e1208da224062a9c2928fc58c"
SHA_CAB_BIN_DEFAULT="d5a7d0e30f073a5a6a534e0fce323f491f09cf2c7482e9f9aa0dcb4e5ba1ef5e"
SHA_BOOTMGFW="fae47d78487e781aa06466775cb461adeb7ff7f887fe2c15295bb2eb4f4954e1"
SHA_BCD_FILE="18582af647e3d089ff560500fa90ac8bf3cd55ba56011ed9707647f73bfa6e6c"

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

echo "=== bixi-woa: Zero-Hub /dev/logfs Windows Boot Manager Setup (${RELEASE_TAG}) ==="

if [ ! -d "${LOGFS}" ] || [ ! -w "${LOGFS}" ]; then
  echo "[ERROR] ${LOGFS} is not writable. Run this script as root on bixi."
  exit 1
fi

rm -rf "${STAGE}"
mkdir -p "${STAGE}/ext"

echo "[1/5] Downloading open-source BixiWoaLoader (${RELEASE_TAG}) & static cabextract..."
curl -fsSL "${GH_BASE}/BOOTAA64.EFI" -o "${STAGE}/BOOTAA64.EFI"
curl -fsSL "${GH_BASE}/cabextract-1.11-arm64-static" -o "${CAB_BIN}"
if [ "${RELEASE_TAG}" = "v0.2.4-stage2-winboot" ]; then
  verify_sha "${STAGE}/BOOTAA64.EFI" "${SHA_LOADER_DEFAULT}"
  verify_sha "${CAB_BIN}" "${SHA_CAB_BIN_DEFAULT}"
fi
chmod 0755 "${CAB_BIN}"

echo "[2/5] Downloading official Microsoft WinPE ARM64 CABs (~10.3 MB) from download.microsoft.com..."
curl -fsSL "${MS_BASE}/${CAB_UAP}" -o "${STAGE}/${CAB_UAP}"
verify_sha "${STAGE}/${CAB_UAP}" "${SHA_UAP}"

curl -fsSL "${MS_BASE}/${CAB_BCD}" -o "${STAGE}/${CAB_BCD}"
verify_sha "${STAGE}/${CAB_BCD}" "${SHA_BCD}"

curl -fsSL "${MS_BASE}/${CAB_MUI}" -o "${STAGE}/${CAB_MUI}"
verify_sha "${STAGE}/${CAB_MUI}" "${SHA_MUI}"

echo "[3/5] Extracting minimal ARM64 bootmgfw.efi + BCD + fonts + en-us MUI..."
"${CAB_BIN}" -q -d "${STAGE}/ext" \
  -F fil64d56a4a9083ab078bf24e6c06c7696d \
  -F fil6f545033b0598fe01669236f240a8cf4 \
  -F fila67e8b3ac98241e38763460d4d0b2e57 \
  -F fila9173a41a7495d17b9282d42983dd3cd \
  -F filcd49672825a00f7eb126b7c4b8cc6211 \
  -F fil0044398d0b4b964d55fd6452f25bf0a3 \
  "${STAGE}/${CAB_UAP}"

"${CAB_BIN}" -q -d "${STAGE}/ext" \
  -F filf6356703147169a9a35ca5b2c66bd584 \
  "${STAGE}/${CAB_BCD}"

"${CAB_BIN}" -q -d "${STAGE}/ext" \
  -F fil4d1e1a24679993351570b3a1a9b1fb1c \
  -F fil723abe3b52b89adca343d1735b9b61a2 \
  "${STAGE}/${CAB_MUI}"

verify_sha "${STAGE}/ext/fil64d56a4a9083ab078bf24e6c06c7696d" "${SHA_BOOTMGFW}"
verify_sha "${STAGE}/ext/filf6356703147169a9a35ca5b2c66bd584" "${SHA_BCD_FILE}"

echo "[4/5] Installing onto ${LOGFS}..."
mkdir -p "${LOGFS}/EFI/BOOT" \
         "${LOGFS}/EFI/Microsoft/Boot/Fonts" \
         "${LOGFS}/EFI/Microsoft/Boot/Resources" \
         "${LOGFS}/EFI/Microsoft/Boot/en-us"

cp -f "${STAGE}/BOOTAA64.EFI"                             "${LOGFS}/EFI/BOOT/BOOTAA64.EFI"
cp -f "${STAGE}/ext/fil64d56a4a9083ab078bf24e6c06c7696d"  "${LOGFS}/EFI/Microsoft/Boot/bootmgfw.efi"
cp -f "${STAGE}/ext/filf6356703147169a9a35ca5b2c66bd584"  "${LOGFS}/EFI/Microsoft/Boot/BCD"
cp -f "${STAGE}/ext/fil6f545033b0598fe01669236f240a8cf4"  "${LOGFS}/EFI/Microsoft/Boot/boot.stl"
cp -f "${STAGE}/ext/fila67e8b3ac98241e38763460d4d0b2e57"  "${LOGFS}/EFI/Microsoft/Boot/Resources/bootres.dll"
cp -f "${STAGE}/ext/fila9173a41a7495d17b9282d42983dd3cd"  "${LOGFS}/EFI/Microsoft/Boot/Fonts/segoe_slboot.ttf"
cp -f "${STAGE}/ext/filcd49672825a00f7eb126b7c4b8cc6211"  "${LOGFS}/EFI/Microsoft/Boot/Fonts/segmono_boot.ttf"
cp -f "${STAGE}/ext/fil0044398d0b4b964d55fd6452f25bf0a3"  "${LOGFS}/EFI/Microsoft/Boot/Fonts/wgl4_boot.ttf"
cp -f "${STAGE}/ext/fil4d1e1a24679993351570b3a1a9b1fb1c"  "${LOGFS}/EFI/Microsoft/Boot/en-us/bootmgfw.efi.mui"
cp -f "${STAGE}/ext/fil723abe3b52b89adca343d1735b9b61a2"  "${LOGFS}/EFI/Microsoft/Boot/en-us/bootmgr.efi.mui"

sync

echo "[5/5] Verifying staged files & remaining space on ${LOGFS}..."
rm -rf "${STAGE}"
df -h "${LOGFS}"
ls -lh "${LOGFS}/EFI/BOOT/BOOTAA64.EFI" \
       "${LOGFS}/EFI/Microsoft/Boot/bootmgfw.efi" \
       "${LOGFS}/EFI/Microsoft/Boot/BCD" \
       "${LOGFS}/EFI/Microsoft/Boot/Resources/bootres.dll" \
       "${LOGFS}/EFI/Microsoft/Boot/Fonts/" \
       "${LOGFS}/EFI/Microsoft/Boot/en-us/"
echo "=== DONE! Run: svc power reboot pabl -> Reboot > UEFI ESP ==="
