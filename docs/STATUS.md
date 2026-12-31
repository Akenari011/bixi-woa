# Xiaomi MIX Flip 2 (`bixi`) Windows 11 ARM64 移植进度表

> 最后更新：2026-12-31（Stage 0 初始化与首版 UEFI 工程立项）
>
> 图例：✅ 已真机验证通过 · 🔧 开发/已编译待真机测试 · 🟡 部分可用/有限制 · ⏳ 计划中 · ❌ 硬件不支持

---

## 里程碑路线

| 阶段 | 目标 | 分区表风险 | 状态 |
| --- | --- | --- | --- |
| **Stage 0** | 独立建仓、硬件建档、`Mu-Silicium` `bixiPkg` + 初始 SM8750 ACPI 工程与首版 UEFI 编译通过 | **零（仅构建）** | ✅ 已完成 |
| **Stage 1** | 免改分区点亮 `bixi` WOA UEFI：内屏 `1224×2912` 显示、音量/电源键导航、Boot Manager 菜单、UFS 挂载核验 | **零（不改 GPT）** | 🔧 待首轮真机测试 |
| **Stage 2** | 免改分区拉起 `WinPE ARM64` 图形桌面：8 核 CPU + 12 GB 内存识别 + USB 键鼠 + `Synaptics S3910` 内屏触控 | **零（不改 GPT）** | ⏳ 计划中 |
| **Stage 3** | 备份并安全分区安装完整 Win11 ARM64：UFS 全速 → Adreno 830 3D 加速 → WCN7860 Wi-Fi/BT → 电池/充电/温控保护 | ⚠️ 需全备份后操作 | ⏳ 计划中 |
| **Stage 4** | 3× `cs35l43` 音频、休眠唤醒、外屏 (`1208×1392`) 与双屏合盖状态、指纹与进阶打磨 | 低 | ⏳ 计划中 |

---

## 分模块功能矩阵

| 类别 | 组件 / 功能 | 硬件规格 | 当前状态 | 备注 |
| --- | --- | --- | --- | --- |
| **引导** | `Mu-Silicium` `bixiPkg` UEFI | SM8750-AB (`PakalaPkg`) | 🔧 已编出待真机测 | 51 PE 全验证通过，提供 `RELEASE` + `DEBUG` 双版镜像 |
| **引导** | 初始 SM8750 ACPI (`DSDT/FADT/MADT/GTDT/PPTT`) | 8 核 Oryon V2 + GICv3 | 🔧 已编入待真机测 | `iasl` `0 Errors / 0 Warnings`，GTDT 按真机 DTS 修正为 `LEVEL_LOW` |
| **引导** | 暖重启保日志（`BixiResetSystemLib`） | PSCI `SYSTEM_RESET2` + `ramoops` | 🔧 已编入待真机测 | 配合 `DEBUG` 屏显日志实现无电脑排错闭环 |
| **显示** | 内屏基础显示（SimpleFB / GOP） | `1224×2912` LTPO CMD DSC | 🔧 接入中 | 继承 ABL 点亮帧缓冲 `0xFC800000` |
| **显示** | 内屏动态刷新率 / 亮度调节 | `xiaomi,bixi-prim-42-02-0a` | ⏳ 计划中 | Stage 3 配合显卡/显示扩展驱动实现 |
| **显示** | 外屏与合盖切屏 | `1208×1392` + ADSP SSC 软霍尔 | ⏳ 计划中 | Stage 4 进阶项 |
| **显示** | USB-C 有线 DP Alt Mode 视频输出 | 仅硬件接 eUSB2 HS | ❌ 硬件不支持 | 改用无线投屏 / 串流 / DisplayLink |
| **图形** | Adreno 830 硬件 3D 加速 (WDDM + D3D/Vulkan/OpenGL) | `gen80000_zap.mbn` | ⏳ 计划中 | Stage 3（参考 `haotiangpu` / `nxgpu` / `woa_oneplus_ace5_pro`） |
| **存储** | UFS 4.0（UEFI 读 + Windows StorPort） | SM8750 UFS 4.0 | 🔧 UEFI 阶段 | 需核验原厂 `UFSDxe` 补丁及 Windows `winufs` / 链路保活 |
| **输入** | 物理按键（音量 / 电源） | PMIC + TLMM | 🔧 UEFI 阶段 | Stage 1 验证 `ButtonsDxe`，Stage 2 补 `ACPI0011` |
| **输入** | 内屏触控 | **Synaptics S3910** (`spi2`) | ⏳ Stage 2 | 与 OnePlus 13 同款芯片，优先移植 |
| **输入** | 外屏触控 | Goodix GT9916 (`spi10`) | ⏳ Stage 4 | 随外屏一起适配 |
| **USB** | USB 2.0 OTG 键鼠 / U 盘 & 主从切换 | `DWC3` + `eUSB2` | ⏳ Stage 1–2 | 支持接扩展坞/键鼠 |
| **网络** | Wi-Fi (WCN7860 PCIe) | `17cb:110e` | ⏳ Stage 3 | 同小米 15 Pro / 平板 8 Pro |
| **网络** | 蓝牙 (WCN7860 UART14 3.2Mbps) | `QUP2_SE6` | ⏳ Stage 3 | 优先打通蓝牙音频与键鼠 |
| **电源** | 电量读取 + 充电管理 + 温控保护 | 双 `bq27z561` + 南芯 `sc7601/sc8541` | ⏳ Stage 3 | 完善前禁止 UEFI/WinPE 下无人看管快充 |
| **音频** | 扬声器 / 麦克风 | 3× `cs35l43` + `wcd939x` | ⏳ Stage 4 | 前期以蓝牙音频过渡 |
| **安全** | 侧边指纹 / 相机 / 蜂窝基带 | `gf3626` / OVX8000 / Modem | ⏳ Stage 4+ | 远期目标 |
