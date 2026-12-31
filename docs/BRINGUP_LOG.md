# Xiaomi MIX Flip 2 (`bixi`) Windows 11 ARM64 开荒实录

## 2026-12-31 — Day 0：独立建仓与 Stage 0 首版 UEFI + ACPI 落地

### 1. 仓库与架构确立
- 建立双仓架构：
  - 公开总仓：`Akenari011/bixi-woa`（零闭源固件，含 `Mu-Silicium` `bixiPkg` 叠加层、SM8750/bixi ACPI、驱动源码、构建校验脚本与硬件档案）；
  - 私有产物仓：`Akenari011/bixi-woa-builds`（仅用于存放含用户本机原厂 DXE 编出的个人实测镜像与调试包）。
- 选定 **`Project-Silicium/Mu-Silicium`**（`PakalaPkg`）作为长期统一 UEFI 底座。

### 2. 真机硬件核对关键修正（避免照搬他机踩坑）
对照本地真机验证的 `sm8750.dtsi` + `sm8750-xiaomi-bixi.dts` 与 `bixi` 实机 `MemoryMap`，修正了 5 处极易导致蓝屏/死机的差异点：
1. **GTDT 定时器中断极性**：实机 `arm,armv8-timer` 为 `IRQ_TYPE_LEVEL_LOW`（PPI 13/14/11/10 → GSIV 29/30/27/26），`Gtdt.aslc` 显式置位 `EFI_ACPI_6_4_GTDT_TIMER_FLAG_TIMER_INTERRUPT_POLARITY | ALWAYS_ON_CAPABILITY`。
2. **DXE Heap 边界保护**：`bixi` 的 `HWFence_Shmem` 位于 `0xD4E00000` (`0x300000`)，因此 `DXE_Heap` 严格限制在 `0xBD930000` + `0x174D0000`（不沿用 `annibale` 的 `0x1A6D0000`）。
3. **USB Type-C 硬件约束**：`bixi` 仅硬件接通 `eUSB2 HS`（USB 2.0，无 SuperSpeed QMP PHY），`Dsdt.asl` 中 `URS0` 加入 `GCC_USB30_PRIM (0x00139000)` 时钟门控 `_STA` 保护，且不映射未上电的 USB3 QMP PHY。
4. **内/外屏触控精确总线**：内屏 `Synaptics S3910` 位于 `SPI2 (0x00A88000, GSI 387, IRQ GPIO 162, RST GPIO 161)`；外屏 `Goodix GT9916` 位于 `SPI10 (0x00888000, GSI 616)` 且前期 `_STA=0` 隔离。
5. **Post-ABL DXE 避坑**：沿用 `bixi` 实机验证结论，省略 `GLinkDxe` 与 `QRKSDxe`，保留 `QcomWDogDxe` 看门狗，并引入 `BixiResetSystemLib`（高通 OEM SMC + `PSCI SYSTEM_RESET2` 暖重启保 `ramoops` 内存，便于无电脑采集重启日志）。

### 3. 下一步（Stage 1 真机点亮）
- 完成首版 `Mu-bixi-release.img` 全量编译与镜像格式校验；
- 推送至私有产物仓 `Akenari011/bixi-woa-builds`，由用户采用「**Slot B 锁死不动 + 先备份 `boot_a` + 仅刷 `boot_a` + TWRP 切 Slot A**」无电脑零分区破坏方案开展首轮真机点亮验证。
