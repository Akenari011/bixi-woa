# bixi-woa — Xiaomi MIX Flip 2 (`bixi`, SM8750) 原生 Windows 11 ARM64 移植项目

面向 **Xiaomi MIX Flip 2（代号 `bixi` / `O8`，型号 `2505APX7BC`，高通骁龙 8 至尊版 `SM8750-AB`）** 的开源裸机 Windows 11 ARM64 (WoA) 移植工程。

> **免责声明与安全红线**
> - 本项目为实验性底层硬件移植工程，与小米、高通、微软无任何官方关联。
> - **本公开仓库不含任何高通/小米闭源固件、提取的 UEFI DXE 二进制或 Windows 镜像**；构建时请使用 `tools/stage_bixi_firmware.py` 从您本人设备合法提取。
> - **严禁刷写 `xbl` / `abl` / `tz` / `hyp` / `devcfg` 等防回滚（ARB）分区**。
> - **严禁在 SM8750 (`bixi`) 上使用 `qbootctl` 切槽**（存在已知变砖缺陷）；切槽与应急恢复请一律通过双槽 TWRP 或安全引导菜单完成。
> - 在电源与温控驱动完善前，**严禁在 UEFI / WinPE 界面接入高功率快充长时间无人看管**。

---

## 目录结构

```text
bixi-woa/
├── uefi/
│   ├── Platforms/Xiaomi/bixiPkg/   # 基于 Project-Silicium/Mu-Silicium 的 bixi 设备包
│   │   ├── Acpi/                   # SM8750 / bixi Windows ARM64 ACPI 源码 (FADT/GTDT/MADT/PPTT/DSDT)
│   │   ├── Include/                # 纯血 bixi 原厂 DXE 列表与 APRIORI 调度序
│   │   └── Library/                # 真机验证的内存表、配置表与 PSCI 暖重启保日志库
│   └── Resources/Configs/bixi.toml # Android Boot Image v4 打包配置
├── drivers/                        # bixi / SM8750 Windows ARM64 开源驱动（Stage 2+ 陆续补齐）
├── tools/
│   ├── stage_bixi_firmware.py      # 本地暂存与校验用户自行提取的原厂 DXE & DTB
│   └── build_uefi.py               # ACPI iasl 预检 + Mu-Silicium 一键编译与镜像校验
└── docs/
    ├── HARDWARE.md                 # 全机真机硬件测绘档案（寄存器/GPIO/中断/芯片型号）
    ├── STATUS.md                   # 分阶段里程碑与硬件点亮状态矩阵
    └── BRINGUP_LOG.md              # 逐轮开荒与实机排查记录
```

---

## 快速构建（Linux / WSL）

1. 克隆上游 `Project-Silicium/Mu-Silicium` 及其开源子模块到 `.work/Mu-Silicium`（无需拉取闭源 `Binaries` 子模块）：
   ```bash
   git clone --depth=1 https://github.com/Project-Silicium/Mu-Silicium.git .work/Mu-Silicium
   git -C .work/Mu-Silicium submodule update --init --depth=1 --recursive \
     Mu_Basecore Common/Mu Common/Mu_OEM_Sample Silicium-ACPI
   ```
2. 创建 Python 虚拟环境并安装 `Mu-Silicium` 构建依赖：
   ```bash
   python3 -m venv .work/venv
   .work/venv/bin/pip install -r .work/Mu-Silicium/pip-requirements.txt
   ```
3. 从您自己的 Xiaomi MIX Flip 2 提取原厂 `uefi` DXE 与设备树并暂存：
   ```bash
   python3 tools/stage_bixi_firmware.py --source /path/to/extracted/xiaomi-bixi
   ```
4. 编译并校验首版 `Mu-bixi-release.img`：
   ```bash
   python3 tools/build_uefi.py -r RELEASE
   ```

---

## 致谢

- [Project-Silicium/Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) — ARM64 Project Mu UEFI 统一上游底座
- [Chengdong-Yu/MSFKXM-SM8750-WoA-UEFI](https://github.com/Chengdong-Yu/MSFKXM-SM8750-WoA-UEFI) — 小米 15 Pro (`haotian`) SM8750 UEFI 与暖重启保日志思路参考
- [AnyLaySys/uefi_oneplus_ace5_pro](https://github.com/AnyLaySys/uefi_oneplus_ace5_pro) — SM8750 GTDT 定时器极性与 DWC3 时钟门控参考
- [devnotcc/nx789j-woa](https://github.com/devnotcc/nx789j-woa) — SM8750 Adreno 830 / UFS 工程实践参考
- 主线 Linux `bixi` 移植项目（`denial-xiaomi-bixi` / `linux-perpetua`）— 提供全部真机校验硬件寄存器与设备树基线
