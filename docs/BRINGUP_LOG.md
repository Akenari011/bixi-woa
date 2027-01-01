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
    5. **Stage 2B-1 — MIX Flip 2 (`bixi`) Windows 11 ARM64 引导界面实机点亮（`v0.2.4-stage2-winboot`）**：
       - **零电脑、零拓展坞、零 U 盘、零改分区、零刷机**，通过 `/dev/logfs`（4.9 MiB FAT，余 672 KiB）一次实机拉起微软官方签名 ARM64 `bootmgfw.efi (10.0.28000.367)`；
       - 实测日志验证：`SecureBoot=0`、`SetupMode=1`、`EFI_MEMORY_ATTRIBUTE_PROTOCOL=ABSENT`、`Display GOP 1224×2912 (Fmt=1, FB=0xFC800000)`、`LoadImage OK @ 0xCB942000 (Size=0x341000)`；
       - 真机实拍确认满屏纯正微软蓝图形界面清晰渲染（`Recovery / Your PC/Device needs to be repaired / Error code: 0xc000000f`，Segoe 矢量字体与 `en-us` MUI 全程无乱码、无花屏、无偏色），长按电源键 10 秒干净回归 HyperOS，三绿伪回锁完好无损。
    6. **Stage 2B-2 零拓展坞零改分区拉起完整 Windows 11 24H2 (`Build 26100`) ARM64 WinPE（`v0.2.5-stage2-winpe`）**：
       - 经全机只读分区排查锁定现成未挂载的 `rawdump` (`sda25`, 精确 `300.0 MiB`，不在 `fstab`/AVB 校验链内，且本机原厂 UEFI DXE 无 `Raw_Dmp!` 写代码）；
       - 为确保绝对安全，**原封不动保留 `rawdump` 开头 `1 MiB` 原厂 `Raw_Dmp!` 头**，仅在偏移 `+1 MiB` (`299 MiB`) 处通过开源 `tools/mk_virtgpt.c` 构造标准 512B 扇区（128 KiB / 4K 全对齐）虚拟 GPT + `298.75 MiB` FAT32 卷 `BIXI_WINPE`；
       - 手机端由纯开源脚本 `tools/setup_winpe_rawdump.sh` + 静态 `wimlib-imagex` / `mkfs.fat` / `mtools`（纯用户态零 `loop`/`mount` 依赖）从微软官方 CDN 直接拉取 `Build 26100` ARM64 `winpe.wim` (312.65 MiB)，仅剔除 32 条永不加载的离线冗余（x86/arm64 `servicingstack` + CJK 启动字体 + 彩色 `seguiemj.ttf`），3.8 秒无损瘦身至 `282.56 MiB` (`wimverify` 通过)；
       - 同步加固 `Dsdt.asl`（补齐 ACPI 6.4 平台级 `_OSC` 清除 OS-Initiated `_LPI`、新增 `ACPI000C`，并移除 `URS0` 的 `PNP0CA1` 避免 Windows inbox 驱动探测未上电 DWC3 触发蓝屏）；`BixiWoaLoader v0.2.5` 启动时挂接只读虚拟 `EFI_BLOCK_IO_PROTOCOL`（4K 对齐大块读零拷贝透传 UFS 4.0）交由原厂 `PartitionDxe` + `FatDxe` 原生挂载出 `FS[10]` (`VenHw(B1C12610-...)/HD(1,GPT,...)`, 298 MiB) 并优先直启；
       - **真机首次进核 0 蓝屏一次通关**：成功跨过 `ExitBootServicesHandler (Status=0x0)`、点亮 Windows 11 蓝田字徽标、完整启动 `ntoskrnl.exe` (`Build 26100` ARM64) 并进入 WinPE 图形桌面，运行完成 `X:\windows\system32>wpeinit` 回到就绪命令行提示符，长按电源键 10 秒安全回归 HyperOS 且三绿伪回锁丝毫无损。
    7. **Stage 2C 纯洁净室 Synaptics S3910 内屏触控驱动与零 WDK 交叉编译链落地（`v0.2.6-stage2-touch`）**：
       - 完全独立在 Linux 上基于 `clang --target=aarch64-pc-windows-msvc` + `lld-link` + `llvm-dlltool` + `openssl` + `osslsigncode` 建成零 WDK Windows ARM64 内核驱动交叉编译与自签名管线（`drivers/common/bixi_wdm_min.h` 含全量 `_Static_assert` LLP64 ABI 校验、`tools/make_cat.py` 产出规范 SHA-256 Security Catalog v2、测试证书有效期 `2018-01-01..2049-12-31` 免疫离线 RTC 偏差，且自动审计零 `x18` KPCR 误写）；
       - 独立完成 `drivers/bixi-touch-s3910/`（`BixiTouchS3910.sys` 17.7 KB WDM HID Minidriver，匹配 `ACPI\BIXI3910`）：依次实现 `cmd-db` + `APPS RSC DRV2` 开启 `ldob12 (1.8V)`、SM8750 GCC QUPv3_1/SPI2 三页无重叠时钟配置、TLMM `GPIO 112` (AVDD 3.3V) / `GPIO 40..43` (SPI2) / `GPIO 161` (RST) / `GPIO 162` (IRQ)、GENI SPI2 全双工 FIFO 引擎及 Synaptics TouchComm v1（同时支持 `0x11` 标准报告与 `0xC0` 互电容原始矩阵质心解算），以标准 Absolute HID Mouse 接入 `mouhid.sys` 实现 WinPE 指针显形与指哪点哪/拖拽/双指右键；
       - 静态交叉编译零 `iconv` 依赖的 `bixi-hivepatch-arm64-static`（基于开源 `libhivex` LGPL-2.1），支持在手机端原地给微软官方 `BCD` 写入 `testsigning`/`nointegritychecks` 并向 WinPE `SOFTWARE` 离线注入测试根证书，复用缓存 ~15 秒完成热更新。
       - **真机实测迭代 `r1` → `r8` 验证通过（2026-12-31）**：
         - `r1`→`r3`：清除 WinPE 缺失的 `findstr` 与管道依赖；强制产出 ARM64 `.reloc`（修复 `Code 39 / 0xC0000018`）并启用 `NOT_PAGED(ERP/RP/RWP)` 审计，实现 `DrvLoad: Successfully loaded (exit code = 0)` + 屏中央鼠标指针点亮；
         - `r4`→`r6`：修正 SM8750 TLMM 精确物理基址为 `0x0F100000`（原误用 `0x0F000000` 触发 XPU SError），通过 RPMh `cmd-db` + `APPS RSC DRV2 (v3.8)` 一次成功点亮 `ldob12 (1800mV/EN/HPM)` 与 `QUP1 BCM`，同时真机读出生产机 TZ 将 `QUPv3_1 SE2` 硬锁在 `FIFO_IF_DISABLE=1` + `DMA_MODE_EN=1`（强制经 `apps_smmu SID 0xA3` 走 GPI DMA）；
         - `r7`→`r8`：改用 **纯 TLMM `GPIO 40..43 (func=0)` 19.2 MHz `cntvct_el0` 精确定时 ~960 kHz Bit-Bang SPI Mode 0** 彻底绕过 TZ/GPI/SMMU 限制，主动下发标准 128B `SET_TOUCH_REPORT_CONFIG (0x26)` + `SET_DYNAMIC_CONFIG (gesture=0, hold=2)`，并加入 1.8 px 死区去重与 60 Hz 节流消除 WinPE SimpleFB 软光标闪烁；
         - **真机实拍成果**：完整握手 `IDENTIFY ver=1 mode=0x01 part='S3910VA0A0-15.20' build=4522410 wr_chunk=1024`、`APP_INFO max=19583x46591 obj=10 grid=17x40`、`SET_TOUCH_CFG(minimal, len=128) -> OK`、`S3910=ONLINE`，实机流畅精准拖拽 **Windows Task Manager** 并点击打开 **Performance** 标签页，亲眼确认 **8 核 Oryon V2（L1 1.68 MB / L2 24.0 MB）+ 10510 MB RAM（仅占 774 MB / 7%）** 在小米 MIX Flip 2 原生 Windows 11 24H2 ARM64 下满血运行！
    8. **UEFI 纯软件 5V OTG 深度只读审计与板级硬件定案（`v0.2.7-otg-ro-probe` / r2，100% 零写入安全收官）**：
       - 为彻底查明 MIX Flip 2 (`bixi`) 能否在 UEFI 阶段不依赖供电 HUB 直接向无源 U 盘输出 5V VBUS，编写并真机运行 100% 纯只读零写入诊断应用 `BixiOtgProbe.efi`（`r2` 隔离离线 Bus 1，实现 `ObserverAborted=0` 全量只读采集），并联合原厂 `SPMIDxe.efi` 反汇编、真机 Android DT/I2C 清单与插拔 U 盘 `dmesg` 追踪得出最终硬件定案：
         1. **SM8750 SPMI PMIC Arbiter v7 真机基线**：`VERSION (0x0C400000) = 0x70020000 (major=7)`、`FEATURES0 = 0x80060380 (Bus0=896 ch)`、`FEATURES1 = 0x00000080 (Bus1=128 ch)`；全机映射 `749 / 1024` APID（`EE0 APPS=128, EE1 TZ=9, EE2 MPSS=12, EE3 ADSP=60, EE4 AOP=540`）。
         2. **`PMIH0108 (SID=7)` 寄存器全量只读实测**：`SCPQ_PK (0x2200..0x2C00, type=0x02/0xBA..0xC4)`、`HAPTICS (0xF000/0xF100)`、`HAP_BOOST (0xF200, type=0x31/0x01)` 与 `EUSB2 (0xFD00)` 均存在 `EE=0 (APPS)` 写通道；实测确认 `PMIH0108` 已取消老代 `PM8350B` 的 `0x2740 CMD_OTG`（实测 `0x2740 = 0xC4`），UEFI 态 `0x2B44 (TYPEC_MODE_CFG) = 0x02`（`SNK_ONLY`）。
         3. **板级双路升压拓扑与 ADSP 硬锁铁证**：真机 DT 与插拔 U 盘 `dmesg` 证实——无线反充 (`rev_boost_src=0`, 5.5V–9.0V) 复用 `PMIH0108 HAP_BOOST (0xF200)`；**Type-C 有线 5V OTG (`otg_boost_src=2`) 走独立外置 5V Boost + 外置 OTG OVP 管**（插 U 盘时 HyperOS 收到 `recv enable boost notify: 1` 后调用 `enable_ovpgate: 0` 关断双 `sc8541` 主充通道防倒灌）。该外置 5V Boost 与 OTG OVP 由 `vdd_boost_gpio = 0x709` (`PMIH0108 GPIO 10 / 0x9100`) 与 `ovp_en_gpio = 0x70a` (`PMIH0108 GPIO 11 / 0x9200`) 控制，CID 检测脚为 `0x708` (`GPIO 9 / 0x9000`)；而 SPMI v7 实机权限表显示 **`0x9100` (`APID 570 & 729`) 与 `0x9200` (`APID 571 & 730`) 全部写通道均被 TZ/XBL 硬锁在 `EE=3 (ADSP)`，APPS (`EE=0`) 零写权限**，且 ADSP 固件在 Android 启动 `5.1s` 后才由 `qcom_q6v5_pas` 加载（UEFI 阶段离线）。
         4. **工程定案**：严禁盲写高压 `HAP_BOOST (0xF200)` 试探；**MIX Flip 2 (`bixi`) 与红魔 10 Pro (`nx789j`) 等 SM8750 机型一致，UEFI 阶段无法安全纯软件输出 5V VBUS，外接无源 U 盘/键鼠需配合纯 5V 辅助供电 USB 2.0 HUB（非 USB-PD 抢 Host 角色型）**。同时本次只读扫描顺带摸清全机 I2C 电源链（双 `bq27z561` `@3-0055/@4-0055`、`hl7603 @3-0077`、`sc7601 @4-0053`、双 `sc8541 @7-006a/@7-006c`、`sc96281 @7-0033`、`fsa4480 @2-0042`），为下一阶段洁净室电池与电源驱动铺平道路。

---

## 2027-01-01 — Stage 3A：四系统引导契约适配、原生 UFS 4.0 存储与纯手机端零 OTG 直装工具链 (`v0.3.0-stage3a-ufs`)

1. **兼容 BL 锁定（三绿伪回锁）与现网四系统引导总菜单 `BixiBootMenu.efi`**：
   - 全程不触碰任何 PABL / boot / uefi / LUN4 分区，亦绝不改动 `/dev/logfs/EFI/BOOT/BOOTAA64.EFI` 与 `win_esp:\EFI\BOOT\BOOTAA64.EFI`（现网 `BixiBootMenu.efi` 镜像，所有手机端脚本挂载 `win_esp` 前后均强制核验 `BOOTAA64.EFI` SHA-256 一致）；
   - `BixiWoaLoader.efi` (`v0.3.0-stage3a-ufs`) 部署于契约路径 `win_esp:\EFI\bixi-woa\BixiWoaLoader.efi`（单文件纯文本日志写于 `\EFI\bixi-woa\bixi_woa_loader.txt`），优先链式启动 `win_esp:\EFI\Microsoft\Boot\bootmgfw.efi` 引导 `sda38 (win_os, 47.50 GiB)` 中的完整 Windows 11 ARM64，同时支持 3 秒倒计时内按「音量上」切回 `rawdump (+1 MiB)` 救援 WinPE，并在 `StartImage` 前解除 UEFI 5 分钟硬件看门狗。
2. **SM8750 UFS 4.0 原生存储 (`ACPI\QCOM24A5`) 与 HS-Gear5 链路均衡 (`BixiUfsAdapt.sys`)**：
   - 对照真机 `bixi_live.dts` (`ufshc@1d84000`) 升级 `Dsdt.asl` 中 `Device (UFS0)`：`_HID = "QCOM24A5"`（匹配 Windows 11 ARM64 内置 `BOOT_START` `storufs.sys`），合并连续 MMIO BAR `0x01D84000`（长度 `0x00023000`，完整覆盖 `ufs_mem` + `ice` + `mcq_vs` + `mcq_sqd`），`Interrupt = 297`，`_CCA = 1`，子节点 `DEV0._ADR = 0x08`；
   - `BixiWoaLoader` 在 `<4 GiB` XSDT 中安全透传原厂 `MCFG`，**显式剔除原厂 `APIC (GIC_ITS)`、`CSRT` 与 `IORT`**，防止 `ntoskrnl` 重置 `apps_smmu (0x15000000)` 从而完整保留原厂 UEFI 为 UFS (`SID 0x60 -> CB0`) 与 MDSS SimpleFB (`CB2`) 建立的 1:1 DMA 恒等映射；
   - 新增洁净室 BSD-2-Clause `SYSTEM_START` 内核驱动 `drivers/bixi-ufs-adapt/` (`BixiUfsAdapt.sys`)：针对 `bixi` 256 GB UFS 4.0 运行于 **HS-Gear5 Rate-B** 时 `storufs.sys` 未配置 `PA_TxHsAdaptType (0x15D4)` 的问题，在 `UTRLDBR == 0` 空闲窗口通过 `KeIpiGenericCall` 全核屏障执行一次 UniPro `PA_INITIAL_ADAPT (1)` + `DL_AFC0CreditThreshold` 重协商（耗时约 300 µs），避免持续大块读写温升后的链路失锁。
3. **纯手机端、零电脑、零 OTG、零 Termux 全自动构建与部署管线**：
   - 建立 `.github/workflows/build-bixi-woa.yml` 与 `tools/build_phone_tools.sh`，所有二进制资产（`BixiWoaLoader.efi`、`BixiUfsAdapt.sys`、`BixiTouchS3910.sys` 以及静态链接 `libntfs-3g` 的 `wimlib-imagex-ntfs-arm64-static`、`bsdtar-arm64-static`、`mkntfs`/`ntfscp`/`ntfscat`/`ntfsls`、`bixi-wingpt-arm64-static`、`bixi-hivepatch-arm64-static`）统一由 GitHub Actions (`ubuntu-24.04`) 自动交叉编译、PE32+ 审计并签名发布；
   - 提供 `tools/probe_ufs_winpe_phone.sh`（零改动 `win_os` 的 UFS 4.0 WinPE 先行探针）、`tools/install_win11_phone.sh`（手机端直接解包 >4 GiB UDF `.iso` / `install.wim` / `install.esd` 格式化并写入 `sda38 win_os`、离线配置 UEFI GPT `BCD` 与注册表、在 `specialize` 阶段预装 S3910 内屏触控并免联网自动进入桌面）以及 `tools/collect_woa_logs_phone.sh`（单文件 `.txt` 报告导出）。
