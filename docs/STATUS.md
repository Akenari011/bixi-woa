# Xiaomi MIX Flip 2 (`bixi`) Windows 11 ARM64 移植进度表

> 最后更新：2027-01-01（**Stage 3A 原生 UFS 4.0 存储与纯手机端零 OTG 直装工具链就绪 (`v0.3.0-stage3a-ufs`)**：适配现网四系统菜单 `BixiBootMenu.efi` (`win_esp:\EFI\bixi-woa\BixiWoaLoader.efi`)，打通 SM8750 UFS 4.0 Windows 11 原生驱动 `ACPI\QCOM24A5` (`storufs.sys`) + 洁净室 HS-Gear5 链路均衡驱动 `BixiUfsAdapt.sys`，并接入 GitHub Actions 全自动构建纯手机端零 OTG 直装完整 Windows 11 ARM64 工具链）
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
| **Stage 3A** | 适配四系统 `win_esp`/`win_os` 引导、打通原生 UFS 4.0 (`ACPI\QCOM24A5` + `BixiUfsAdapt.sys`) 与纯手机端零 OTG 完整 Win11 直装 | **零改 GPT（复用已分好 `sda35`/`sda38`）** | 🔧 **已构建待真机测试** |
| **Stage 3B+** | 双电芯 `bq27z561` 电量读取/温控保护 → WCN7860 Wi-Fi/BT → Adreno 830 硬件加速 | 低 | ⏳ 计划中 |
| **Stage 4** | 3× `cs35l43` 音频、休眠唤醒、外屏 (`1208×1392`) 与双屏合盖状态、指纹与进阶打磨 | 低 | ⏳ 计划中 |

---

## 分模块功能矩阵

| 类别 | 组件 / 功能 | 硬件规格 | 当前状态 | 备注 |
| --- | --- | --- | --- | --- |
| **引导** | `PABL-FB` + 四系统总菜单 `BixiBootMenu.efi` 链式引导 | `UEFI 2.70` / `EL1` / `三绿伪回锁兼容` | ✅ 真机通过 | `BixiBootMenu.efi` 链式拉起 `win_esp:\EFI\bixi-woa\BixiWoaLoader.efi` |
| **引导** | `BixiWoaLoader.efi` (`v0.3.0-stage3a-ufs`) 四系统 Windows 加载器 | `<4 GiB` 干净 ACPI + 优先引导 `win_esp`/`win_os` 完整 Win11 + `[Vol+]` 切救援 WinPE | 🔧 已构建待实测 | 透传 `MCFG`，剔除原厂 `APIC GIC_ITS` / `CSRT` / `IORT` 保护 `apps_smmu` 1:1 DMA |
| **引导** | `Mu-Silicium` `bixiPkg` 独立 UEFI | SM8750-AB (`PakalaPkg`) | 🔧 已编出 | 53 PE 全验证通过，供非 PABL-FB 解锁设备使用 |
| **引导** | SM8750/`bixi` Windows ACPI (`DSDT/FADT/MADT/GTDT/PPTT`) | 8 核 Oryon V2 + GICv3 + `UFS0 (QCOM24A5)` + `TSC1 (BIXI3910)` | ✅ 进核通过 / 🔧 UFS 升级 | 任务管理器实测 8 Cores / L1 1.68 MB / L2 24.0 MB / 10510 MB RAM |
| **显示** | 内屏基础显示（SimpleFB / GOP） | `1224×2912` (`0xFC800000`, `13923 KiB`) | ✅ 真机通过 | PixelFormat=1 (BGRX), Stride=1224 |
| **内存** | 12 GB LPDDR5X 全量探测 | `Usable 10510 MiB` + `Resv 764 MiB` | ✅ 真机通过 | Win11 26100 实测 Total 10510 MB（WinPE 仅占 774 MB / 7%） |
| **存储** | UFS 4.0（UEFI 阶段 6× LUN 全挂载） | `LUN0 ~250 GB` + `LUN1..5`, 135 分区 | ✅ 真机通过 | 10 个 FAT 卷原生读写正常，无需 `UFSDxe` 唤醒补丁 |
| **显示** | 内屏动态刷新率 / 亮度调节 | `xiaomi,bixi-prim-42-02-0a` | ⏳ 计划中 | Stage 3B+ 配合显卡/显示扩展驱动实现 |
| **显示** | 外屏与合盖切屏 | `1208×1392` + ADSP SSC 软霍尔 | ⏳ 计划中 | Stage 4 进阶项 |
| **显示** | USB-C 有线 DP Alt Mode 视频输出 | 仅硬件接 eUSB2 HS | ❌ 硬件不支持 | 改用无线投屏 / 串流 / DisplayLink |
| **图形** | Adreno 830 硬件 3D 加速 (WDDM + D3D/Vulkan/OpenGL) | `gen80000_zap.mbn` | ⏳ 计划中 | Stage 3B+ |
| **存储** | UFS 4.0（Windows 11 原生 `storufs.sys` + HS-Gear5 链路均衡） | `ACPI\QCOM24A5` (`0x01D84000`, `0x23000`, `GSI 297`) + `BixiUfsAdapt.sys` | 🔧 **Stage 3A 待实测** | `storufs.sys` 原生挂载 `sda38 (win_os)`；`BixiUfsAdapt.sys` 训练 `PA_INITIAL_ADAPT (1)` 防高温失锁 |
| **输入** | 物理按键（音量 / 电源） | SPMI v7 + TLMM | 🔧 UEFI 阶段 | `BixiBootMenu.efi` 已支持 SPMI v7 物理键，Windows 侧待补 `ACPI0011` |
| **输入** | 内屏触控 | **Synaptics S3910** (`S3910VA0A0-15.20`, `ACPI\BIXI3910`) | ✅ **真机精准通关 (`r8`)** | 洁净室零 WDK 驱动 + RPMh `ldob12` + 19.2 MHz 定时 TLMM GPIO-SPI + `specialize` 阶段预装实现零 OTG 进桌面 |
| **输入** | 外屏触控 | Goodix GT9916 (`spi10`) | ⏳ Stage 4 | 随外屏一起适配 |
| **USB** | USB 2.0 OTG 键鼠 / U 盘 & 主从切换 | `DWC3` + `eUSB2` + `PMIH0108` | 🟡 需外接纯 5V 供电 | `BixiOtgProbe (v0.2.7-r2)` 实锤：`otg_boost_src=2` 外置 5V Boost & OTG OVP 使能脚 (`PMIH0108 0x9100/0x9200`) 被 SPMI v7 硬锁 `EE=3 (ADSP)`，UEFI 阶段无法纯软件出 5V，实测 XHCI Host 已通，需配纯 5V 辅助供电 HUB（非 PD 抢角色） |
| **网络** | Wi-Fi (WCN7860 PCIe) | `17cb:110e` | ⏳ Stage 3 | 同小米 15 Pro / 平板 8 Pro |
| **网络** | 蓝牙 (WCN7860 UART14 3.2Mbps) | `QUP2_SE6` | ⏳ Stage 3 | 优先打通蓝牙音频与键鼠 |
| **电源** | 电量读取 + 充电管理 + 温控保护 | 双 `bq27z561` (`3/4-0055`) + `hl7603` + `sc7601` + 双 `sc8541` | ⏳ Stage 3 | 已摸清全机 I2C 电源链与 SPMI v7 权限；双 `bq27z561` 可零 ADSP 直读电量，完善前禁止 UEFI/WinPE 下无人看管快充 |
| **音频** | 扬声器 / 麦克风 | 3× `cs35l43` + `wcd939x` | ⏳ Stage 4 | 前期以蓝牙音频过渡 |
| **安全** | 侧边指纹 / 相机 / 蜂窝基带 | `gf3626` / OVX8000 / Modem | ⏳ Stage 4+ | 远期目标 |
