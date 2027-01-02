# Xiaomi MIX Flip 2 (`bixi`) Windows 11 ARM64 移植进度表

> 最后更新：2027-01-02（**Stage 3C `v0.5.2` 真机验证内屏 `1224×2912 120Hz` + 原生亮度滑块 + Adreno 830 GPU + WCN7860 蓝牙 5.4 + `apps_smmu=127` + 原生 Wi-Fi 磁贴全通！** 现已签发 **`v0.5.3-stage3c-wifi-polish`** 修复 `BixiPeach` 硬编码红魔 `amss20.bin` 长度导致 `bhi-file-not-ready (0xc000007b)`、修正 EDID 显示器名为 `MIX Flip 2` (`XMI`, `68×161 mm`)，并向 DXGI 报告 `128 MB` 专用 VRAM 修复设置→关于显卡卡片！）
>
> 图例：✅ 已真机验证通过 · 🔧 开发/已编译待真机测试 · 🟡 部分可用/有限制 · ⏳ 计划中 · ❌ 硬件不支持

---

## 里程碑路线

| 阶段 | 目标 | 分区表风险 | 状态 |
| --- | --- | --- | --- |
| **Stage 0** | 独立建仓、硬件建档、`Mu-Silicium` `bixiPkg` + 初始 SM8750 ACPI 工程与首版 UEFI 编译通过 | **零（仅构建）** | ✅ 已完成 |
| **Stage 1** | 免刷机免切槽跑通 `bixi` UEFI 诊断（`PABL-FB` → `UEFI ESP`）：内屏 GOP、EL1、12 GB RAM、6× UFS LUN 与原厂 ACPI 探明 | **零（不改 GPT）** | ✅ **真机实测通过！** |
| **Stage 2A** | 零切槽备份原厂 10 张 QCOM ACPI 表、校准 GTDT (`flags=0x4`)、`<4 GiB` 动态注入干净 `bixi` ACPI、验证 XHCI Host | **零（不改 GPT）** | ✅ **真机实测通过！** |
| **Stage 2B-1** | 零拓展坞 `/dev/logfs` 实机点亮微软官方 ARM64 `bootmgfw.efi (10.0.28000.367)` 图形界面（验证 GOP/字体/BCD/ACPI/无 MemoryAttr 陷阱） | **零（不改 GPT）** | ✅ **真机验证通过** |
| **Stage 2B-2** | 借用现成 `rawdump (+1 MiB)` 虚拟盘零拓展坞零改分区拉起 `Build 26100` ARM64 WinPE（`ntoskrnl.exe` 8 核 + `wpeinit` 进图形桌面） | **零（不改 GPT）** | ✅ **首次进核 0 蓝屏通关！** |
| **Stage 2C** | 移植并实机验证 `Synaptics S3910` 内屏触控驱动（`BixiTouchS3910.sys r8`）+ 8 核/12G 自检与任务管理器手触交互 | **零（不改 GPT）** | ✅ **真机实测全面通关！** |
| **Stage 3A** | 适配四系统 `win_esp`/`win_os` 引导、原生 UFS 4.0 (`ACPI\QCOM24A5` + `BixiUfsAdapt.sys`)、`BixiEspFix.sys`、内存态 `BixiRtVarDxe`、外屏防烧屏自动息屏 (`GPIO 110`) 与纯手机端零 OTG 完整 Win11 直进桌面 | **零改 GPT（复用已分好 `sda35`/`sda38`）** | ✅ **真机实测全面通关！** |
| **Stage 3B** | 原生 Win11 10 指多点触控 (`BixiTouchS3910.sys` v0.4.5) + 双电芯 TI `BQ27Z561` 原生电池电量计 (`BixiBattery.sys` v0.4.5) + 3 秒免重装升级与 `HvCheckHive` 零损自愈 | **零改 GPT** | ✅ **真机实测全面通关！** |
| **Stage 3C** | **Adreno 830 GPU (✅)** + **内屏 120Hz & 亮度 (✅)** + **WCN7860 蓝牙 5.4 (✅)** + **WCN7860 Wi-Fi (🔧 `v0.5.3`)** + 永久禁更新 (✅) | **零改 GPT** | 🟡 **GPU/120Hz/蓝牙已通关，Wi-Fi 待验** |
| **Stage 4** | 3× `CS35L43` 扬声器音频、休眠唤醒、外屏 (`1208×1392`) 与双屏合盖状态、指纹与进阶打磨 | 低 | ⏳ 计划中 |

---

## 分模块功能矩阵

| 类别 | 组件 / 功能 | 硬件规格 | 当前状态 | 备注 |
| --- | --- | --- | --- | --- |
| **引导** | `PABL-FB` + 四系统总菜单 `BixiBootMenu.efi` 链式引导 | `UEFI 2.70` / `EL1` / `三绿伪回锁兼容` | ✅ 真机通过 | `BixiBootMenu.efi` 链式拉起 `win_esp:\EFI\bixi-woa\BixiWoaLoader.efi` |
| **引导** | `BixiWoaLoader.efi` (`v0.5.3`) 四系统 Windows 加载器 | `<4 GiB` 干净 ACPI + PCIe0 `17CB:110E` + `MCFG`/`GICv2m INTID 178` + 外屏 `GPIO 110` 息屏 + `BixiRtVarDxe` | ✅ **真机通过** | 实测 `cmd-db @ 0x81C60000` 9 路供电 + `Bus1:0.0 ID=0x110E17CB` 一次训链成功 |
| **引导** | `Mu-Silicium` `bixiPkg` 独立 UEFI | SM8750-AB (`PakalaPkg`) | 🔧 已编出 | 53 PE 全验证通过，供非 PABL-FB 解锁设备使用 |
| **引导** | SM8750/`bixi` Windows ACPI (`DSDT/FADT/MADT/GTDT/PPTT/MCFG`) | 8 核 Oryon V2 + GICv3/v2m + `UFS0` + `TSC1` + `BAT0` + `PCI0` + `WIF0` + `GPU0` | ✅ **真机通过** | `PCI0`/`WIF0`/`GPU0`/`BTH0`/`BAT0`/`TSC1`/`UFS0` 全部枚举正常 |
| **显示** | 内屏基础显示（SimpleFB / GOP）+ 外屏防烧屏自动息屏 | 内屏 `1224×2912` (`0xFC800000`) / 外屏 `TLMM GPIO 110` 复位拉低 | ✅ 真机通过 | PixelFormat=1 (BGRX), Stride=1224，外屏进 Win11 自动息屏 |
| **内存** | 12 GB LPDDR5X 全量探测 | `Usable 10510 MiB` (`10.3 GB`) + `Resv 764 MiB` | ✅ 真机通过 | 完整 Win11 26H2 桌面仅占 `3.2 / 10.3 GB (31%)` |
| **存储** | UFS 4.0（Windows 11 原生 `storufs.sys` + HS-Gear5 链路均衡） | `ACPI\QCOM24A5` (`0x01D84000`, `0x23000`, `GSI 297`) + `BixiUfsAdapt.sys` + `BixiEspFix.sys` | ✅ **真机通关** | 原生挂载 `sda38 (win_os)` SSD (UFS)，`BixiUfsAdapt.sys` 完成 `PA_INITIAL_ADAPT (1)` 训练 |
| **输入** | 内屏触控（原生 Win11 10 指多点触摸屏） | **Synaptics S3910** (`S3910VA0A0-15.20`, `ACPI\BIXI3910`, `PID 0x3911`) | ✅ **真机通关 (`v0.4.5`)** | 洁净室零 WDK HID 微驱动 + 全异步 CSQ + `THQA` 认证 + 真实物理尺寸 `67.5×160.6 mm` + 完整手势 |
| **电源** | 双电芯电量计（原生 Win11 任务栏与设置电量） | 双 TI **`BQ27Z561`** (`3900+1265 mAh`, `TLMM GPIO 52/53 & 56/57`, `ACPI\BIXI2756`) | ✅ **真机通关 (`v0.4.5`)** | 纯开漏 GPIO Bit-Bang I2C + `BATTC.SYS` (`SimBatt ClassInitLock`)，实测 `87%` / 预计续航 `9h49m` |
| **图形** | Adreno 830 硬件 3D 加速 (WDDM 2.4 + D3D9/10/11 + Vulkan 1.4 + OpenGL 4.6) | `BixiGpu.sys` (`Stage=12`) + `BixiDisp.sys` (`v2.5.3`) + `nxd3d` / Turnip / Zink | ✅ **真机通关 (`v0.5.3`)** | 3D 曲线 + `35 °C` + `3623/3623` 零丢帧，`v0.5.3` 新增 `128 MB` 专用 VRAM 段修复设置→关于显卡卡片 |
| **网络** | WCN7860 蓝牙 5.4 (`UART14` / `QUP2_SE6`) | `ACPI\BIXI7860` (`BixiBt.sys` -> 原生 `bthmini.sys`) | ✅ **真机通关 (`v0.5.1`)** | `3.2 Mbps` + `gngbtfw20.mbn`/`gngbtnv20.*` + `Tag 17/27`，原生蓝牙搜索正常 |
| **网络** | WCN7860 Wi-Fi (2.4/5 GHz 原生 Win11 WiFiCx) | `PCI\VEN_17CB&DEV_110E` (`BixiPeach.sys` + `BixiWifi.sys`, `ACPI\BIXI7861`) | 🔧 **已修 (`v0.5.3`)** | `v0.5.2` 已验证 `SmmuVerified=1` + 原生 Wi-Fi 磁贴；`v0.5.3` 移除红魔 `amss20.bin` 固定长度与入口硬编码，支持动态 BHIe 分段 |
| **显示** | 内屏 120Hz 刷新率 + 14-bit 亮度调节 + `MIX Flip 2` EDID | `xiaomi,o8_42_02_0a_prim_dsc_cmd` (`BixiDisp.sys` v2.5.3) | ✅ **真机通关 (`v0.5.2`/`v0.5.3`)** | 实测 `1224×2912, 120 Hz` (`beat 8282 us`) + 蓝条亮度滑块；`v0.5.3` 修正 EDID 名称 `MIX Flip 2` (`XMI`, `68×161 mm`) |
| **显示** | 外屏与合盖切屏 | `1208×1392` + ADSP SSC 软霍尔 | ⏳ Stage 4 | 进阶项 |
| **显示** | USB-C 有线 DP Alt Mode 视频输出 | 仅硬件接 eUSB2 HS | ❌ 硬件不支持 | 改用无线投屏 / 串流 / DisplayLink |
| **虚拟化** | EL2 硬件虚拟化 (Hyper-V / WSL2) | BL 锁定零售机 Gunyah 独占 EL2 | ❌ 硬件锁定 | 仅支持 WSL 1 与纯软件模拟，不影响 ARM64/Prism/GPU |
| **输入** | 物理按键（音量 / 电源） | SPMI v7 + TLMM | 🔧 UEFI 阶段 | `BixiBootMenu.efi` 已支持 SPMI v7 物理键，Windows 侧待补 `ACPI0011` |
| **输入** | 外屏触控 | Goodix GT9916 (`spi10`) | ⏳ Stage 4 | 随外屏一起适配 |
| **USB** | USB 2.0 OTG 键鼠 / U 盘 & 主从切换 | `DWC3` + `eUSB2` + `PMIH0108` | 🟡 需外接纯 5V 供电 | `BixiOtgProbe` 实锤 `PMIH0108` OTG 5V Boost 被 SPMI v7 锁 `EE=3`，外接 5V 辅助供电 HUB 可通 XHCI Host |
| **音频** | 扬声器 / 麦克风 | 3× `cs35l43` + `wcd939x` | ⏳ Stage 4 | 可复用 `bixi-ios` 已验证 `CS35L43` 参数 |
| **安全** | 侧边指纹 / 相机 / 蜂窝基带 | `gf3626` / OVX8000 / Modem | ⏳ Stage 4+ | 远期目标 |
