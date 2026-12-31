# Stage 2 规划：零切槽动态注入 ACPI、U 盘拉起 WinPE ARM64 与 S3910 内屏触控

在 Stage 1 实机确认 `PABL-FB v3.1.0` → `UEFI ESP` 零切槽链路、`1224×2912` GOP、12 GB RAM 与 6× UFS LUN 全通后，Stage 2 继续保持**零刷机、零切槽、零改 GPT 分区表、零损三绿伪回锁**，分两步推进：

## 1. `BixiWoaLoader.efi` 零切槽 Windows ARM64 引导（Stage 2A / 2B）
- **核心机制**（`uefi/Platforms/Xiaomi/bixiPkg/Applications/BixiWoaLoader/`）：
  1. **原厂 ACPI 一键备份**：首次运行自动导出 PABL-FB 原生 XSDT 全部 10 张 QCOM 表（含 51 KB `CSRT`、`MCFG`、`DBG2`、`APIC`、`DSDT_stock`）至启动卷 `\bixi_stock_acpi\`；
  2. **动态替换干净 SM8750/`bixi` ACPI**：在 `< 4 GiB` `EfiACPIReclaimMemory` 构造 `DSDT/FACP/APIC(708B 无 ITS)/GTDT(LEVEL_LOW)/PPTT/XSDT/RSDP v2.0`，全表校验和自检通过后原子替换 `ACPI 2.0` 并清除 `ACPI 1.0` 与 `FDT`；
  3. **USB-C Host 枚举与链式拉起**：触发高通 `InitUsbControllerGuid` + 递归连接 `PciIo/Usb2Hc/UsbIo/BlockIo`，优先寻找可移动 U 盘上的 `\EFI\Microsoft\Boot\bootmgfw.efi`，支持 `Vol+` 热插拔重扫与 `Vol-` 取消；
  4. **零副作用回退**：未找到 Windows 引导、取消或加载失败返回 PABL-FB 前，完整还原原厂 ACPI/FDT 配置表并释放内存池，绝不影响 HyperOS 启动。
- **Stage 2A 验收（已完成：原厂 10 表转储 + GTDT 校准 + XHCI Host 实测）**：
  - 已在真机实测通过原厂 10 表备份、`<4 GiB` 动态 ACPI 替换/还原、`GTDT flags=0x4` 校准与 `QcomUsbConfigProtocol->StartController(0, 0x08)` XHCI Host 运行态；同时证实小米 SM8750 在 UEFI 阶段 Type-C 硬件锁 `Sink-Only`，无源 U 盘需配合带供电拓展坞。
- **Stage 2B-1 验收（零拓展坞、零改分区在 `/dev/logfs` 首亮 Windows Boot Manager）**：
  1. 在手机 root 终端运行 `tools/fetch_winboot_logfs.sh`，直接从微软官方 CDN 下载并部署 ~3.52 MiB 精简 ARM64 `bootmgfw.efi` + `BCD` + 字体 + `en-us` MUI 至 `/dev/logfs/EFI/Microsoft/Boot/`，同时升级 `BOOTAA64.EFI` 为 `v0.2.4-stage2-winboot`；
  2. `BixiWoaLoader v0.2.4` 命中本地卷后跳过 USB-C 强切，记录 `SecureBoot`、`EFI_MEMORY_ATTRIBUTE_PROTOCOL` 与文件审计后链式拉起 `bootmgfw.efi`，验证 `1224×2912` 内屏完整点亮微软图形化 Windows Boot Manager 界面。
- **Stage 2B-2 验收（完整 WinPE ARM64 启动画面 / 桌面，需供电拓展坞或安全 UFS 分区）**：
  1. 将微软官方 ARM64 `bootmgfw.efi` + `boot.wim` + 测试签名 `BCD` 部署到外接供电 FAT32 U 盘或 UFS FAT32 分区；
  2. `ntoskrnl.exe` 拉起 **8 颗 Oryon V2 逻辑处理器** 与 **~11 GB 可用内存**，进入 WinPE 命令提示符 / 桌面。

## 2. 首颗核心外设驱动：`bixi-touch-s3910`（内屏触控）
- **硬件规格**（实机 `sm8750-xiaomi-bixi.dts` 校验）：
  - 芯片：**Synaptics S3910**（与 OnePlus 13 `dodge` 同款，可直接参考 `Op13SynaTouch` 协议）；
  - 控制器：`QUPv3_1` `SPI2` @ `0x00A88000` (`0x4000`)，最大速率 `15 MHz`，GIC SPI `355` → ACPI GSI `387`；
  - 引脚：`IRQ = TLMM GPIO 162` (Level Low)，`RST = TLMM GPIO 161` (Active Low)。
- **驱动形态**：Linux/WSL 下使用 LLVM/Clang + ARM64 WDK 编译 KMDF/VHF 多点触控驱动（匹配 `BIXI3910`），测试签名后注入 WinPE `boot.wim`，实现脱离外接键鼠的原生内屏触控操作。

## 3. 同步规划的 Stage 3 核心驱动顺序
1. **`bixi-ufs`**：验证 UFS 4.0 读写链路与热态保活（对比 `winufs` / `nxufs`）；
2. **`bixi-gpu-a830`**：Adreno 830 WDDM 2.7 KMD + D3D11/D3D12 (DXVK / vkd3d-proton) + Turnip，**强制内置温度墙降频保护**；
3. **`bixi-wcn7860`**：WCN7860 PCIe Wi-Fi + UART14 (`3.2 Mbps`) 蓝牙；
4. **`bixi-power`**：双 `TI bq27z561` 电量计汇总 + 南芯充电/温控安全策略。
