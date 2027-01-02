# Third-Party Open-Source Notices & Attribution

`bixi-woa` is an open-source Windows 11 ARM64 bring-up project for Xiaomi MIX Flip 2 (`bixi` / `SM8750-AB`).
No proprietary Qualcomm, Xiaomi, or Microsoft firmware/binaries are distributed in this repository; all device firmware
is extracted read-only from the owner's own device during installation.

## Upstream & Reference Projects

- **devnotcc/nx789j-woa** (<https://github.com/devnotcc/nx789j-woa>)
  - SM8750 Windows 11 ARM64 kernel drivers, UEFI PCIe0/GICv2m research, and GPU/Wi-Fi/Bluetooth driver architecture.
  - Original components: MIT License.
  - `drivers/bixi-gpu` (adapted from `drivers/nxgpu`): **GPL-2.0** (register sequences and tables follow Qualcomm's published KGSL Linux driver).
  - User-mode Direct3D / Vulkan / OpenGL patches & bridges (`gpu/`):
    - `gpu/umd` (based on `anonymix007/virtio-d3d11`): **AGPL-3.0-or-later**.
    - Mesa Turnip / Zink patches: **MIT** (with A8xx fixes from UniXNU under BSD-2-Clause-Patent and `nx789j-hakios-ios26` under MPL-2.0).
    - DXVK patch: **zlib**.
    - vkd3d-proton patch: **LGPL-2.1**.
- **TianoCore EDK2 / Project Mu / Mu-Silicium**: BSD-2-Clause-Patent.
- **Linux Kernel** (`arch/arm64/boot/dts/qcom/sm8750*.dts*`, `drivers/bluetooth/btqca.c`, `drivers/net/wireless/ath/ath12k/`, `drivers/gpu/drm/msm/`): GPL-2.0.
- **Microsoft Windows-driver-samples** (`network/wwan/cxwmbclass`, <https://github.com/microsoft/Windows-driver-samples>): MIT License (`MBBCx 1.0` + `NetAdapterCx 2.0` WWAN INF & lifecycle reference).
- **Evsio0n/instantnoodle-woa** (`drivers/modem/op8mdm`) & **MahanYTT/s23-windows-11** (`drivers/s23mbb`): MIT License (WoA `MBBCx` + `MBIMEx 2.0` reference).
- **Akenari011/bixi-ios**: Xiaomi MIX Flip 2 (`bixi`) verified hardware register map (dual-cell BQ27Z561, S3910, WCN7860 9-rail/4-PDC/ELF_TYPE_PATCH, dual-screen DPU isolation, Snapdragon X80 5G + IPA v5.5).
