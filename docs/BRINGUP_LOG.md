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

### 3. Stage 1 真机首飞成功（零刷机 · 零切槽 · 零改分区）
- 通过 `PABL-FB v3.1.0`（`svc power reboot pabl` → `重启 > UEFI ESP`）成功单次链式引导 `/dev/logfs/EFI/BOOT/BOOTAA64.EFI`（`BixiStage1Diag.efi`, 12,800 B），内屏亮屏输出诊断并自动持久化 `bixi_stage1_report.txt`（2,315 B）后干净返回 PABL-FB：
  - **CPU & 固件**：`UEFI 2.70`、`EL1`、`MIDR_EL1 = 0x514F0014`（Oryon V2）、`CNTFRQ_EL0 = 19200000 Hz`；
  - **内屏 GOP**：`1224 × 2912`、`Stride = 1224`、`PixelFormat = 1`、`FrameBuffer = 0xFC800000 (13923 KiB)`；
  - **内存**：`Usable RAM = 10510 MiB`、`Reserved = 764 MiB`、`Max RAM End = 0x0B00000000`（完整 12 GB）；
  - **存储**：**UFS 4.0 全部 6 颗 LUN（`LUN0 ~250164 MiB` + `LUN1..5`）、135 个 GPT 分区、10 个 FAT 卷全量原生挂载可读写**，证明 `bixi` 原厂 `UFSDxe` 无需链路唤醒二进制补丁；
  - **ACPI 关键发现**：`EFI_ACPI_TABLE_PROTOCOL = PRESENT`，PABL-FB 原生 XSDT 含 10 张 QCOM 表（含 51 KB `CSRT`、`MCFG`、`DBG2`），但原厂 `APIC` 长 **728 字节**（比无 ITS 的 708 字节多出正好 20 字节的 `GIC_ITS` 子表，会触发 Gunyah 拦截导致 Windows HAL Phase-0 崩溃），且 `FACP` 指向 36 字节空壳 `DSDT`。
- **Stage 2A 实机首测与原厂 ACPI 深度校验（2026-12-31 `v0.2.0-stage2-loader`）**：
  - `BixiWoaLoader.efi` 在 PABL-FB v3.1.0 下成功执行：
    1. 完整备份原厂 10 张 QCOM ACPI 表 + 36B 空壳 `DSDT_stock.bin` 至 `/dev/logfs/bixi_stock_acpi/`；
    2. 成功在 `< 4 GiB` (`0xCBF98000`) 动态替换 `bixi` 5 张 Windows ACPI 表并在退出时零副作用完整还原回 PABL-FB；
    3. 逐字段比对真机原厂 `02_APIC.bin`、`05_GTDT.bin`、`06_MCFG.bin`：
       - **MADT (`02_APIC.bin`, 728 B)**：8 核 Oryon V2 GICR (`0x16080000` 步长 `0x40000`)、`MPIDR` (`0x0..0x500` + `0x10000/0x10100`)、`GICD 0x16000000`、`VGIC=25`、`PMU=23` 与我们自建 `Madt.aslc` 100% 吻合，且实锤原厂多出正好 20 字节的 `GIC_ITS @ 0x16040000`；
       - **GTDT (`05_GTDT.bin`, 156 B)**：实测真机原厂与小米 15 Pro (`haotianPkg`) 一致均为 `flags=0x4` (`ALWAYS_ON_CAPABILITY`)，已立即将 `Gtdt.aslc` 对齐为 `0x4`；
       - **MCFG (`06_MCFG.bin`, 156 B)**：记录 7 段 PCIe ECAM 基址（Seg0 `0x700000000`、Seg1 `0x600000000`、Seg2..6 `0x3c000000..0x30000000`）；
    4. **USB-C 枚举根因定位与修复（`v0.2.1` → `v0.2.3`）**：
       - `v0.2.0` 实测 `PciIo=0 | Usb2Hc=0`，因进入 PABL-FB 时停留在 Fastboot Device 模式；
       - `v0.2.1` 实测通过 `QcomUsbConfigProtocol->StartController(0, 0x08)` **一次成功切换至 XHCI Host（`StartController(0, HOST) -> Success`, `PciIo=1 | Usb2Hc=1`）**；
       - `v0.2.2` 实测发现 `UsbPwrCtrl.SetSrcMaxOutputCurrent` 返回 `Unsupported` 且 `VBUS SrcOK=0`，确认 `UsbPwrCtrlDxe` 对 OTG 落入 `AUTO` 空操作；
       - `v0.2.3` 经 `PciIo` 安全读取 XHCI BAR0 实测确认 **DWC3/XHCI 控制器已完美进入运行态**（`State=1`, `CapLen=0x30`, `HCS1=0x02000340`, `CMD=0x00000001`, `STS=0x00000000`, `PORTSC0=0x000002A0`）；但同时反汇编本机原厂 `PmicDxe.efi` 证实 `PmicSchgProtocol->EnableOtg` (`0x23908`) 被高通编为两行空桩 `mov x0, xzr; ret`，交叉印证小米 SM8750 在 UEFI 阶段（ADSP 未启动）Type-C 硬件锁死 `Sink-Only`，无源 U 盘需配合外接供电拓展坞；
    5. **零拓展坞提前点亮微软官方 ARM64 `bootmgfw.efi`（`v0.2.4-stage2-winboot`）**：
       - 优化 `BixiWoaLoader` 为智能两段式发现：优先扫描本地已挂载 FAT 卷（如 `/dev/logfs`），命中 `\EFI\Microsoft\Boot\bootmgfw.efi` 后直接跳过 USB-C Host 强切保持最纯净 UEFI 状态，仅在未找到时才回退至外接带供电拓展坞枚举；
       - 新增启动前诊断：采集 `SecureBoot`、`SetupMode`、`EFI_MEMORY_ATTRIBUTE_PROTOCOL` (`f4560cf6-40ec-4b4a-a192-bf1d57d0b189`)、GOP 与配套 `BCD`/字体/MUI 体积并刷盘；
       - 提供纯开源部署脚本 `tools/fetch_winboot_logfs.sh`：用户手机端直接从微软官方公开 CDN（Windows ADK `10.1.26100.9457` WinPE Add-on）拉取 3 个官方 `.cab`（~10.3 MB），SHA-256 严格校验后仅部署 3.52 MiB 精简启动集（ARM64 `bootmgfw.efi 10.0.28000.367` + `BCD` + `bootres.dll` + 3 套字体 + `en-us` MUI）至 `/dev/logfs`，不改分区、不刷机、零闭源搬运。
