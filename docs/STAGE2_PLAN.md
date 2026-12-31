# Stage 2 规划：免改分区拉起 WinPE ARM64 图形桌面与 S3910 内屏触控

在 Stage 1 实机确认 `Mu-bixi-release.img` 亮屏、`12 GB` RAM 与 `UFSDxe` 状态后，Stage 2 继续保持**零 GPT 分区修改**，聚焦两个硬核目标：

## 1. 无电脑免分区拉起 WinPE ARM64 图形桌面
- **引导路径**：在云端/手机端准备精简版 `WinPE ARM64`（`boot.wim` + `BCD` 开启 `testsigning on` 与 `nointegritychecks on`），通过外接 USB-C U 盘（FAT32 ESP，走 `XhciDxe` + `UsbMassStorageDxe`）或内存盘启动应用（`RamDiskDxe`）加载 `\EFI\BOOT\BOOTAA64.EFI`。
- **首轮验收目标**：
  1. Windows Boot Manager 正常接管 `1224×2912` GOP 帧缓冲并绘制启动圆圈；
  2. `ntoskrnl.exe` 通过 SM8750 `MADT` / `GTDT` (`LEVEL_LOW`) / `PPTT` / `DSDT` 成功拉起 **8 颗 Oryon V2 逻辑处理器** 与 **~11.4 GB 可用内存**；
  3. 顺利进入 WinPE 命令提示符 / 图形桌面，支持 USB-C OTG 键鼠交互。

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
