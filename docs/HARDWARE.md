# Xiaomi MIX Flip 2 (`bixi`, SM8750) 实机硬件档案

> 本档案基于真机（Xiaomi MIX Flip 2，型号 `2505APX7BC`，代号 `bixi` / `O8`，HyperOS `OS4.0.4.0.XOHCNXM` + 主线 Linux `sm8750-xiaomi-bixi.dts`）实测测绘，所有地址、总线、GPIO 与固件名均已在实机验证。

---

## 1. 核心平台（SoC & Memory）

| 项目 | 实机规格 / 参数 | 备注 |
| --- | --- | --- |
| 设备型号 / 代号 | Xiaomi MIX Flip 2 (`2505APX7BC`) / `bixi` (`O8`) | 小折叠双屏形态 |
| SoC | Qualcomm Snapdragon 8 Elite (`SM8750-AB` / `Pakala` / `Sun`) | 8 核 Oryon V2 (`2×4.47 GHz + 6×3.53 GHz`)，`SOC_TYPE=0` |
| RAM | 12 GB LPDDR5X (`0x300000000`) | 实测 `PcdSystemMemoryBase = 0x80000000`，`RamPartitionDxe` 动态探测全量 DDR |
| 存储 | 256 GB UFS 4.0 (`ufs_mem_hc`, reset `TLMM GPIO 215` LOW) | `vcc=L17B 2.5V`, `vccq=L1D 1.2V`, `vdda-phy=L1J 0.91V`, `vdda-pll=L3G 1.2V` |
| Hypervisor | Qualcomm Gunyah (EL2) | 保留原厂 XBL/TZ/HYP，UEFI 作为 Linux/Android boot payload 运行在 EL1 |
| UEFI 栈与关键保留区 | Stack `0xA760D000 (0x40000)`, DXE Heap `0xBD930000 (0x174D0000)` | 见 `uefi/Platforms/Xiaomi/bixiPkg/Library/MemoryMapLib/MemoryMapLib.c` |
| 显存帧缓冲 | `Display Reserved`: `0xFC800000`, Size `0x02B00000` (43 MiB) | `Display Demura`: `0xA3500000 (0x02C80000)` |
| 崩溃/调试内存区 | `ramoops`: `0xA3500000` (Android/Linux)；`Kernel Log`: `0xF3000000 (2 MiB)` | 无电脑调试可落盘到 ESP/LogFS 或 `Kernel Log` 窗口 |

---

## 2. 双屏幕与显示子系统（核心差异项）

| 屏幕 | 面板标识 | 分辨率与刷新率 | 接口模式 | 备注 |
| --- | --- | --- | --- | --- |
| **内屏（主屏）** | `xiaomi,bixi-prim-42-02-0a` (`Panel_O8_42_02_0a_prim_ltpo_dsc_cmd.xml`) | **1224 × 2912**，`24/30/40/60/90/120 Hz` LTPO | `DSI-0` Command Mode + DSC | UEFI 阶段由 ABL 点亮并继承 SimpleFB，前期锁定单内屏 |
| **外屏（副屏）** | `xiaomi,bixi-sec-42-02-0a` (`Panel_O8_42_02_0a_sec_dsc_cmd.xml`) | **1208 × 1392**，`60/120 Hz` | `DSI-1` Command Mode + DSC | 后期阶段再适配双屏与合盖切换 |
| **合盖检测** | ADSP SSC 融合双 IMU (`lsm6dsv_0` + `lsm6dso_1`) + 软霍尔 (`ak0991x_soft_hall_0`) | 非对称迟滞：合盖 ~5° 切外屏，开盖 ~90° 切内屏 | 非单纯 GPIO | `gpio209` 实为无线充 `sc96281` 中断，非霍尔开关 |

---

## 3. GPU / 图形加速

| 项目 | 实机规格 | WoA 适配方向 |
| --- | --- | --- |
| GPU | Qualcomm Adreno 830 (Gen8, `gen80000_zap.mbn`) | WDDM 2.7 KMD + DXVK/VKD3D/Turnip (D3D9/11/12 + Vulkan + OpenGL) |
| 关键参考蓝本 | `devnotcc/nx789j-woa` (`nxgpu`)、`Chengdong-Yu/MSFKXM-SM8750-WoA` (`haotiangpu`)、`AnyLaySys/woa_oneplus_ace5_pro` | 需附带热节流限频保护，防止小折叠机身积热 |

---

## 4. 触控与输入外设

| 子系统 | 芯片型号 | 总线与中断/复位引脚 | WoA 适配方向 |
| --- | --- | --- | --- |
| **内屏触控** | **Synaptics S3910** (`syna,s3910`) | `QUPv3_1` / `SPI2` (`15 MHz`), IRQ `TLMM 162` (Level Low), RST `TLMM 161` (Active Low) | **高优先级！与 OnePlus 13 (`dodge`) 同款芯片**，可直接参考 `Op13SynaTouch` |
| **外屏触控** | **Goodix GT9916** (`goodix,gt9916`) | `QUPv3_1` / `SPI10` (`10 MHz`), IRQ `TLMM 88` (Edge Falling), RST `TLMM 92` (Active Low), X/Y 180° 翻转 | 后期配合外屏驱动适配 |
| **侧边指纹** | **Goodix GF3626** (`goodix,gf3626`) | 电源 `pm_humu_l9` (3.3V) | 后期 Windows Hello WBDI 进阶项 |
| **物理按键** | 电源键 / 音量上 / 音量下 (`gpio-keys`) | PMIC + TLMM | UEFI 选单按键 + Windows `ACPI0011` HID 按钮驱动 |
| **振动马达** | Qualcomm PMIH0108 `qcom-hv-haptics` | SPMI | 后期项 |

---

## 5. 连接性（USB / Wi-Fi / 蓝牙 / 蜂窝）

| 子系统 | 实机规格 | 关键限制 / 适配细节 |
| --- | --- | --- |
| **USB Type-C** | `DWC3` + `usb_hsphy` + `pmih0108_eusb2_repeater` | **仅物理连接 eUSB2 High-Speed (USB 2.0)，无 SuperSpeed QMP PHY，不支持有线 DP Alt Mode 视频输出！** UEFI 阶段通过 `QcomUsbConfigProtocol` (`0x08`) 从 Fastboot Device 切换至 Host (XHCI) 枚举 U 盘/键鼠 |
| **Wi-Fi** | **Qualcomm WCN7860** (`peach_v2`, PCIe0 `17cb:110e`) | `vreg_pmu_pcie_0p9` (LDO8) + `1p8` (LDO9)，实测原厂 `MCFG` Seg0 `0x700000000` / Seg1 `0x600000000` / Seg2..6 `0x3c..0x30M` |
| **蓝牙** | **Qualcomm WCN7860 BT** (`uart14` / `QUP2_SE6`) | 4 线 UART (`GPIO 24/25/26/27`)，**必须 3.2 Mbps**（921600 下载 `gngbtfw20.mbn` 会超时），关闭 IBS 与 deep sleep |
| **NFC** | NXP NCI (`i2c0`) | 后期项 |
| **蜂窝基带** | SM8750 Modem (`modem.mdt`, IPA `ipa_fws.mdt`) | 后期进阶项（前期先保障 Wi-Fi / 蓝牙） |

---

## 6. 电源、电池与音频

| 子系统 | 实机芯片 | 关键风险与适配备注 |
| --- | --- | --- |
| **双电芯电量计** | **2× TI `bq27z561`** (`i2c5` + `i2c6`) | 小折叠上下双电芯架构，需分别读取并汇总电量/温度 |
| **有线/无线充电** | 南芯 `sc7601` (`i2c6`) + 双 `sc8541` (`i2c11`) + 无线充 `sc96281` (`i2c11`) + `pmic-glink` | **高危注意：在电源与温控驱动完善前，严禁在 UEFI/WinPE 下接入高功率快充长时间无人看管** |
| **音频** | **3× Cirrus Logic `cs35l43`** (`i2c_hub_0` `@40/@41/@42`, `B/TF/TB`) + `WCD939x` + ADSP (`adsp.mdt`) | 前期先用蓝牙音频 / USB 声卡过渡，中后期补齐 3 功放音频链 |

---

## 7. 安全与切槽铁律（`bixi` 专属）

1. **绝不触碰不可逆分区**：严禁刷写 `xbl`、`abl`、`tz`、`hyp`、`devcfg` 或任何带防回滚（ARB）的分区。
2. **严禁使用 `qbootctl`**：`linux-msm/qbootctl` 在 SM8750 / 新内核上存在已知严重变砖缺陷；切槽与救援统一通过 **`音量上 + 电源` 进双槽 TWRP** 或 PABL-FB 菜单完成。
3. **Slot B 锁死保护**：开发期间 Slot B（原厂 HyperOS + PABL-FB）作为救生艇锁定不动，Stage 1–2 严禁修改 UFS LUN0 分区表。
