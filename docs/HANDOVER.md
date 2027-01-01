# Xiaomi MIX Flip 2 (`bixi`) Windows 11 ARM64 移植项目交接文档

> **交接日期**：2027-01-01  
> **目标设备**：Xiaomi MIX Flip 2（代号 `bixi` / `O8`，型号 `2505APX7BC`，SoC `SM8750-AB` / 骁龙 8 至尊版，12 GB LPDDR5X，256 GB UFS 4.0，HyperOS `OS4.0.4.0.XOHCNXM`，KernelSU root，三绿伪回锁，双槽 TWRP，`PABL-FB v3.1.0`）  
> **主仓库（公开）**：`https://github.com/Akenari011/bixi-woa`  
> **私有产物仓**：`https://github.com/Akenari011/bixi-woa-builds`（仅存放含原厂 DXE 闭源二进制的镜像，严禁推公开仓）  
> **跨会话私有协作枢纽**：`https://github.com/Akenari011/bixi-collab`（`private: true` —— 与 `bixi-ios` 会话双向互通硬件情报、共享真机原厂 `bixi_live.dts` / 10 张 QCOM ACPI 表 / OTG 探针日志、维护 `win_esp` 共享契约及 `inbox/` 异步留言板，**开工前先 pull，有突破写入 `inbox/woa-to-ios/` 并 push**）  
> **姊妹工程参考**：
> - `https://github.com/Akenari011/bixi-ios`（同机 iOS 26.6.2 移植，已完成四系统分区切分、`BixiBootMenu.efi` 总菜单，并实机跑通双电芯电量计、3× CS35L43 功放、WCN7860 蓝牙/电源轨、S3910 触控与 120 Hz DPU，硬件寄存器可直接横向复用）
> - 主线 Linux 参考树：`denial-xiaomi-bixi` / `linux-perpetua`（`sm8750-xiaomi-bixi.dts`）

---

## 一、绝对红线与用户偏好（接手必读）

1. **严禁使用 `qbootctl` 或手动改写 UFS Boot LUN4 / GPT 切槽属性**
   - `linux-msm/qbootctl` 在 SM8650/SM8750 上存在已知严重变砖缺陷（Issue #4），会导致卡死 Fastboot/9008。
   - 无电脑切槽与应急救援一律通过 **`音量上 + 电源` 进双槽 TWRP → `Reboot` → 切换 `Slot A / Slot B`** 完成；当前 Slot B（HyperOS + PABL-FB）作为救生艇保持原样。
2. **严禁刷写不可逆防回滚（ARB）分区**
   - 严禁触碰 `xbl` / `abl` / `tz` / `hyp` / `devcfg` / `boot_a` / `boot_b`。所有 UEFI 引导统一经由 `PABL-FB` → `UEFI ESP` 零切槽链式启动，保持三绿伪回锁不受损。
3. **四系统分区保护红线**
   - 真机已完成无损在线四系统分区（详见第二节）。Windows 仅允许读写 **`sda35 (win_esp)`**（中仅限于 `\EFI\bixi-woa\`、`\EFI\Microsoft\` 等 Windows 路径，**不可覆盖 `\EFI\BOOT\BOOTAA64.EFI` 四系统总菜单或 `\EFI\bixi-ios\`**）与 **`sda38 (win_os)`**。
   - **严禁触碰** `sda34 (userdata)`、`sda36 (darwin)`、`sda37 (darwin_var)`、`sda39 (macos)`、`sda40 (darwin_nvram)`。
4. **硬件安全与防烧机红线**
   - **严禁盲写 `PMIH0108 HAP_BOOST (0xF200)`**（无线反充 5.5V–9.0V 高压升压块）试探 Type-C OTG。
   - 在电池电量、双电荷泵（`sc8541`）与温控降频保护驱动完备前，**严禁在 UEFI / Windows 界面接入高功率快充长时间无人看管**。
5. **合规与凭证安全**
   - 公开仓 `Akenari011/bixi-woa` 与公开 Release **绝对不可包含任何闭源固件、提取的原厂 DXE、Windows 镜像或签名私钥**；推送前必跑 `python3 tools/verify_public_tree.py`。
   - GitHub 操作优先使用用户已同步至 `~/.git-credentials` 的 `Akenari011` 凭证，严禁打印、回显或落盘任何凭据明文。
6. **沟通与产出偏好**
   - 全部沟通、思考、代码注释与文档使用**纯简体中文**；文案务实克制，**禁止写“全球首个”等夸张措辞**。
   - 手机端导出日志一律输出**单个纯 `.txt` 文件**（不要打包 `.tar.gz`）；尽量优先提供**纯手机端（免电脑、免 Termux）**的部署与测试脚本。

---

## 二、真机最新现状（关键更新：四系统分区与总引导菜单已就位）

`docs/STATUS.md` 记录于 2026-12-31（当时真机尚未分区，只能借 `rawdump (+1 MiB)` 298 MiB 虚拟盘跑 WinPE）。**2027-01-01 已完成真机无损四系统分区与 `BixiBootMenu.efi` 统一引导部署**，Windows 现已拥有专属真分区，不再受限于 `rawdump` 298 MiB 空间。

### 2.1 UFS LUN0 (`/dev/block/sda`) 实机四系统分区表（`quad-136` 预设，4 KiB 逻辑扇区）

| 分区节点 | 分区名 | 类型 GUID | 容量 | 用途与权限 |
| --- | --- | --- | --- | --- |
| `/dev/block/sda34` | `userdata` | 原厂 F2FS | `~96.45 GiB` | Android HyperOS（含用户 30 GiB 数据），**只读勿动** |
| `/dev/block/sda35` | **`win_esp`** | `EFI System` (`C12A7328-...`) | **`512 MiB`** | **4 KiB 扇区 FAT32 (`BIXI_ESP`)，四系统共用 ESP** |
| `/dev/block/sda36` | `darwin` | APFS | `16.00 GiB` | iOS 26.6.2 系统镜像，**严禁改动** |
| `/dev/block/sda37` | `darwin_var` | APFS | `~27.97 GiB` | iOS 26.6.2 用户数据分区，**严禁改动** |
| `/dev/block/sda38` | **`win_os`** | `Microsoft Basic Data` | **`47.50 GiB`** | **Windows 11 ARM64 专属系统分区（目前未格式化，待建 NTFS 安装完整系统）** |
| `/dev/block/sda39` | `macos` | APFS | `~44.00 GiB` | macOS 预留分区，**严禁改动** |
| `/dev/block/sda40` | `darwin_nvram` | NVRAM | `32 MiB` | iOS NVRAM + `+24 MiB` `BIXILOG1` 黑匣子，**严禁改动** |

> 另注：`sda25 (rawdump, 300 MiB)` 此前曾在偏移 `+1 MiB` 写入了 `BIXI_WINPE` 298.75 MiB 虚拟盘（保留开头 1 MiB 原厂 `Raw_Dmp!` 头），后续迁移到 `win_esp (sda35)` + `win_os (sda38)` 后可继续保留作只读救援盘或按需停用。

### 2.2 统一四系统引导链路（`BixiBootMenu.efi`）

```text
HyperOS / 关机 -> PABL-FB v3.1.0 (UEFI ESP)
  -> /dev/logfs/EFI/BOOT/BOOTAA64.EFI (与 win_esp:\EFI\BOOT\BOOTAA64.EFI 镜像一致，均是 BixiBootMenu.efi)
     ├── [1] iOS 26.6.2       -> \EFI\bixi-ios\loader-bixi.efi (附 LoadOptions "direct")
     ├── [2] Windows 11 ARM64 -> 优先 \EFI\bixi-woa\BixiWoaLoader.efi
     │                           回退 \EFI\Microsoft\Boot\bootmgfw.efi
     ├── [3] macOS ARM64      -> \EFI\bixi-macos\loader-macos.efi
     └── [4] Reboot to Android -> 冷重启回 HyperOS (零切槽)
```

- **Windows 引导落盘约定**：更新 Windows 引导器时，请部署到 **`win_esp:\EFI\bixi-woa\BixiWoaLoader.efi`**（而非覆盖 `\EFI\BOOT\BOOTAA64.EFI`），Windows 原生引导文件放 **`win_esp:\EFI\Microsoft\Boot\`**。
- `BixiBootMenu.efi` 源码位于 `Akenari011/bixi-ios` 仓库的 `tools/bixi_boot_menu.c`，通过 UEFI `ConIn` + SM8750 SPMI v7 音量键/电源键选单，切勿覆盖。

---

## 三、已完成里程碑（Stage 0 → Stage 2C + OTG 硬件定案）

全部代码均已合入 `Akenari011/bixi-woa`（`HEAD = 6ece5a1`）并发布至 `v0.2.7-otg-ro-probe`：

| 阶段 / Release | 已实机验证成果 | 关键源码位置 |
| --- | --- | --- |
| **Stage 0** (`v0.1.0-stage1`) | 搭建 `Mu-Silicium` `bixiPkg` + SM8750/`bixi` ACPI（`FADT/GTDT/MADT/PPTT/DSDT`）一键构建链，编出 `Mu-bixi-release.img` / `Mu-bixi-debug.img`（53 PE 全验通，存私有仓） | `uefi/Platforms/Xiaomi/bixiPkg/`, `tools/build_uefi.py` |
| **Stage 1** (`v0.1.0-stage1-diag`) | 免刷机零切槽经 `PABL-FB` 跑通 `BixiStage1Diag.efi`：探明 `UEFI 2.70 / EL1 / MIDR 0x514F0014`、`1224×2912 GOP (0xFC800000)`、`10510 MiB Usable RAM`、6× UFS LUN 原生挂载、`SecureBoot=0`、`MemoryAttributeProto=ABSENT` | `uefi/.../Applications/BixiStage1Diag/` |
| **Stage 2A** (`v0.2.0`–`v0.2.3`) | 备份真机原厂 10 张 QCOM ACPI 表；实锤原厂 `APIC (728B)` 多 20B `GIC_ITS` 会触发 Gunyah 拦截；校准 `GTDT flags=0x4`；实现 `<4 GiB` 原子替换 5 张干净 ACPI 表 + 零副作用还原；验证 `QcomUsbConfigProtocol->StartController(0, 0x08)` 成功切入 XHCI Host 运行态 | `uefi/.../Applications/BixiWoaLoader/`, `tools/gen_acpi_blobs.py` |
| **Stage 2B-1/2** (`v0.2.4`–`v0.2.5`) | 零电脑/零拓展坞点亮微软官方 ARM64 `bootmgfw.efi`，并借助 `rawdump (+1MiB)` 虚拟盘**首次进核 0 蓝屏跑通 Windows 11 24H2 (`Build 26100`) ARM64 WinPE 桌面**（8 核 Oryon V2 + `10510 MB` 可用内存，`wpeinit` 完跑） | `tools/setup_winpe_rawdump.sh`, `tools/mk_virtgpt.c`, `uefi/.../Acpi/Dsdt.asl` |
| **Stage 2C** (`v0.2.6` r1–r8) | 建成 **Linux 零 WDK Windows ARM64 WDM 驱动交叉编译 + 自签名 + `.cat` 管线**；独立洁净室开发 **Synaptics S3910 内屏触控驱动 `BixiTouchS3910.sys (r8)`**，绕过生产机 TZ 对 `SPI2` 的 `FIFO_IF_DISABLE=1` 硬锁，实现 `19583×46591` 精准点触/拖拽/60Hz 防闪烁，实机流畅操作任务管理器 | `drivers/bixi-touch-s3910/`, `drivers/common/`, `tools/build_win_driver.py`, `tools/make_cat.py`, `tools/bixi_hivepatch.c` |
| **OTG 定案** (`v0.2.7-otg-ro-probe` r2) | 100% 零写入只读测绘 SM8750 SPMI v7（`749/1024 APID`）与 `PMIH0108 (SID=7)`；**实锤 `bixi` Type-C 5V OTG (`otg_boost_src=2`) 由外置 5V Boost + OTG OVP 控管，其使能脚 `PMIH0108 GPIO 10/11 (0x9100/0x9200)` 被 TZ/XBL 硬锁在 `EE=3 (ADSP)`**，UEFI 阶段 ADSP 未启动故无法纯软件出 5V；**结论：外接无源键鼠/U 盘需配纯 5V 辅助供电 USB 2.0 HUB（非 PD 抢角色），用户正在等扩展坞到货** | `uefi/.../Applications/BixiOtgProbe/`, `docs/BRINGUP_LOG.md`, `docs/HARDWARE.md` |

---

## 四、已沉淀的可直接复用硬件资料（跨 `bixi-woa` + `bixi-ios` + Linux 实机验证）

新会话开发 Windows 驱动时，**无需再盲猜寄存器或从头测绘**，以下子系统已全部在 `bixi` 真机跑通并验证到逐位寄存器：

1. **内屏显示与触控（已通）**
   - 内屏：`1224×2912`，GOP SimpleFB @ `0xFC800000` (`Stride=1224`, BGRX, `43 MiB` 保留区 `0xFC800000..0xFF300000`)；注意外屏 `1208×1392` 的 splash 位于 `0xFD598C00..0xFDC00400`，DPU 双屏切图时勿踩外屏管道 `VIG2/VIG3`（内屏为 `CTL0 / INTF1 / VIG0+VIG1`）。
   - 内屏触控 **Synaptics S3910**：已在 WinPE 实机通关（`BixiTouchS3910.sys r8`），`RPMh ldob12=1.8V`，`TLMM base=0x0F100000`，`AVDD=GPIO112`，`SPI2=GPIO40..43` 定时 Bit-Bang Mode 0（~960 kHz，绕过 TZ `FIFO_IF_DISABLE=1`），`RST=GPIO161`，`IRQ=GPIO162`。
2. **双电芯电池与安全充电（已在 `bixi-ios` 实机跑通，适合优先做 Windows 电池驱动）**
   - 无需依赖 ADSP/GLink，可通过 I2C（或 TLMM Bit-Bang I2C）直接读取两颗 TI **`BQ27Z561`**（地址均为 `0x55`）：
     - **主电芯（3900 mAh）**：`QUP1 SE5 (i2c@a94000)`，`SDA=GPIO52`、`SCL=GPIO53`（TLMM `0x0F134000`）
     - **副电芯（1265 mAh）**：`QUP1 SE6 (i2c@a98000)`，`SDA=GPIO56`、`SCL=GPIO57`（TLMM `0x0F138000`）
     - **合并设计容量**：`5165 mAh`；标准 SMBus/I2C 命令读 SOC/电压/电流/温度/剩余容量/满充容量。
   - **快充与电源链（高危注意）**：`hl7603 @3-0077`（VSYS Boost）、`sc7601 @4-0053`（loadsw）、双 `sc8541 @7-006a/006c`（电荷泵 + OVPGATE）、无线充 `sc96281 @7-0033`；实机 DT 10 段 `mca_buckchg_jeita` 安全上限为 `5940 mA / FV<=4500 mV / iterm=248 mA`（`48..55°C` 降 `2475 mA / 4060 mV`，`>=55°C` 停充）。
   - 参考实现：`Akenari011/bixi-ios` 的 `tools/apply_bixi_overlay.py`（`bixi-dual-cell-bq27z561` 与 `bixi-jeita-charger-table`）。
3. **Adreno 830 GPU（WDDM 驱动关键信息）**
   - 本机固件位于 Android `/odm/firmware/gen80000_zap.mbn`（GPU ZAP）、`/vendor/firmware/gen80000_{sqe,aqe}.fw`、`/vendor/firmware/gen80000_gmu.bin`，VPU `/odm/firmware/vpu35_4v.mbn`。
   - SM8750 WoA 社区参考：`Chengdong-Yu/MSFKXM-SM8750-WoA`（`haotiangpu`）、`devnotcc/nx789j-woa`（`nxgpu`）、`AnyLaySys/woa_oneplus_ace5_pro`。小折叠散热空间极紧，务必带热节流限频保护。
4. **WCN7860 Wi-Fi 7 & 蓝牙 5.4（已在 `bixi-ios` 实机跑通蓝牙，Wi-Fi 7 全链路已定型）**
   - **Wi-Fi 7**：PCIe0 `17cb:110e`（`peach_v2`），实测原厂 `MCFG` Seg0 `0x700000000`；9 轨供电（`ldof1/ldog3/ldof3/ldof2/ldok6/smpf5/smpd4/smpg3/smpi7`，**无 `smpd1`**）+ 4 条 `s5f` AOP PDC 初始化表；`WINDOW_REG=0x3278`、`GCC_PCIE_HOT_RST=0x1e65304`、`BHIEOFF=0x224`、`amss20.bin` 为双 ELF（前 512 KiB SBL + 后段 AMSS），需下发 `qdss_trace_config_v2.cfg` 与 `aux_ucode20.elf`。
   - **蓝牙 5.4**：`UART14 (QUP2_SE6, GPIO24..27)`，必须跑 **`3.2 Mbps`**（GPLL7 `500 MHz`），使用 `/vendor/bt_firmware/image/gngbtfw20.mbn` + `gngbtnv20.bin`，支持 WCN7860 `Peri 0x31` 切波特率与跳过 `0x34` 回包，关闭 IBS (`bt_no_ibs=1`)。
5. **音频（3× Cirrus Logic `CS35L43`，已在 `bixi-ios` 实机响声通关）**
   - 位于 `hub_i2c0 (GPIO64/65)`，电源 `ldob15 (1.8V)`；三颗功放分别为 `B (0x40, RST=GPIO83, R)`、`TF (0x41, RST=GPIO107, L)`、`TB (0x42, RST=GPIO118, L)`，48 kHz 32-bit I2S，PLL `3.072 MHz`。完整裸机初始化序列可直接复用 `Akenari011/bixi-ios` 的 `tools/bixi_cs35l43_amp.c`。
6. **USB Type-C 硬件边界**
   - 仅硬件连接 `eUSB2 HS`（USB 2.0），无 SuperSpeed QMP PHY，**硬件不支持有线 DP Alt Mode 视频输出**。
   - 外接键鼠/U 盘需用**纯 5V 辅助供电 USB 2.0 HUB**（或等待 Windows 内启用 ADSP/USB 角色切换后再研究供电）；注意 `Dsdt.asl` 中不要暴露未上电的 USB3 QMP PHY 或盲启 `PNP0CA1`。

### 4.2 前序项目留下的可直接复用资产地图（直接克隆/下载即可，无需重复造轮子）

用户此前围绕同一台 `bixi` 完成了主线 Linux 移植、PABL-FB 引导、iOS 26 裸机移植与 WoA Stage 0–2C，以下全部资产均在 `Akenari011` 名下，**按需用第六节的 `~/.git-credentials` 方式克隆或拉取 Release 即可**：

| 来源仓库 / Release | 可见性 | 现成可复用资产与 WoA 复用场景 |
| --- | --- | --- |
| **`Akenari011/bixi-woa`** (`v0.2.5` & `v0.2.6` Releases) | Public | **纯手机零依赖静态 ARM64 工具包**：`wimlib-imagex-arm64-static`、`bixi-hivepatch-arm64-static`（离线打 `BCD` testsigning 与注 `SOFTWARE` 测试根证书）、`mkfs.fat-4.2-arm64-static`、`mtools-4.0.44-noiconv-arm64-static`、`cabextract-1.11-arm64-static`、`bixi-mkvirtgpt-arm64-static`；以及已实机通关的 **`BixiTouchS3910_r8.sys` / `.inf` / `.cat` + 测试证书**。往 `sda38 win_os` 纯手机装完整 Win11 时可直接复用。 |
| **`Akenari011/linux-perpetua`** (`perpetua/v7.4`) | Public | **最权威的 `bixi` 真机主线硬件档案**：`arch/arm64/boot/dts/qcom/sm8750-xiaomi-bixi.dts`（全机精确内存/总线/GPIO/中断/电源轨/双屏参数），以及真机跑通的内外屏面板驱动（`xiaomi,bixi-prim/sec-42-02-0a`）、WCN7860 `ath12k`、Goodix GT9916 外屏触控等源码。 |
| **`Akenari011/denial-xiaomi-bixi`** (`record.md`, `survey/`, `scripts/`, `bixi-k110-v7.4-mi67w`, `bixi-power-opt-v1`) | Public | **全机硬件开荒记录与充电/电源脚本**：含双 `bq27z561`、`sc8541` 双电荷泵、`sc7601` 负载开关、`xiaomi_mca_chg`、`bixi-fold-power-guard` 折叠屏热/电保护、3× `cs35l43` 音频、`tee-fp` 指纹（`GF3626`）、三摄（OVX8000/OV50D/OV32B）与各固件提取清单。 |
| **`Akenari011/phonewave`** (`devices/bixi/`, `steinerd`) | Public | **折叠屏合盖检测方案**：`steinerd` 桥接 ADSP `hinge_angle` / `flip_status` 到 `SW_LID` 的非对称迟滞逻辑（合盖 ~5° 切外屏、开盖 ~90° 切内屏），后续做 Windows 双屏/合盖驱动必看。 |
| **`Akenari011/bixi-ios`** (`tools/`) | Public | **极简裸机 C 驱动（直接可翻译为 Windows 洁净室 WDM 驱动）**：`tools/bixi_cs35l43_amp.c`（3× CS35L43 I2C 功放，实机已响）、`tools/apply_bixi_overlay.py`（双 `bq27z561` 电池合并 + 10 段 JEITA 表、双屏 DPU 隔离、PMIH010X 170 Hz 马达、WCN7860 9 轨供电/PDC/蓝牙 3.2 Mbps/Wi-Fi 7 双 ELF+QDSS）、`tools/bixi_boot_menu.c`（四系统总菜单）、`tools/bixi_gpt_carve.c`（已跑通的 `quad-136` 分区器）。 |
| **`Akenari011/bixi-woa-builds`** (`v0.1.0-stage1`) | **Private** | 含本机提取原厂 DXE 编译验证的独立 `Mu-bixi-release.img` / `Mu-bixi-debug.img`（供排查或后续非 PABL-FB 路线用；**严禁外泄到公开仓**）。 |
| **`Akenari011/bixi-pabl-private`** + `Akenari011/post-abl-fastboot` | **Private** / Public | `bixi` 的 `PABL-FB v3.1.0` 适配源码与私有救援资产（`abl_os4.0.4.0_stock.img`、`uefi_bixi_nosb_v4.img`、`pabl_ota_bridge_v3.1.0.zip`）。 |
| **`Akenari011/openwrt-ksu`** & `Akenari011/hyperos-wifi7-hotspot` | Public | 5G-A Modem QMI / `AF_QIPCRTR` 实测资料与 WCN7860 Wi-Fi 7 160 MHz 射频参数参考。 |
| **真机本地现成文件** | 本机 `/dev/logfs`, `/odm`, `/vendor` | `/dev/logfs/bixi_stock_acpi/`（实机原厂 10 张 QCOM ACPI 表备份）；`/odm/firmware/{gen80000_zap,vpu35_4v}.mbn`（GPU/VPU 固件）；`/vendor/firmware_mnt/image/peach/`（WCN7860 Wi-Fi 7 固件）；`/vendor/bt_firmware/image/gngbtfw20.mbn` + `gngbtnv20.bin`（蓝牙固件）。 |

---

## 五、下一阶段工作路线图（Stage 3 → Stage 4，建议按顺序推进）

### 第一优先级（Stage 3A）：从 `rawdump` 虚拟盘升级到真分区完整 Windows 11 ARM64 (`sda35 win_esp` + `sda38 win_os`)
1. **升级 `BixiWoaLoader.efi` 适配 `BixiBootMenu.efi` 与真分区 `win_esp` / `win_os`**：
   - 将 `BixiWoaLoader.efi` 部署至 `win_esp:\EFI\bixi-woa\BixiWoaLoader.efi`，确认由 `BixiBootMenu.efi` 选中第 2 项无缝链式启动；
   - 扫描顺序改为：优先检测 `win_esp (sda35)` 上的 `\EFI\Microsoft\Boot\bootmgfw.efi`（完整 Windows 11），其次检测外接供电 USB 盘（若用户扩展坞已到货），最后兼容回退 `rawdump (+1MiB)` WinPE 救援盘；
   - 保持 `<4 GiB` 动态注入干净 SM8750/`bixi` ACPI（无 `GIC_ITS`、保留原厂 `MCFG/CSRT/DBG2` 按需融合、校验和自检）与零副作用退出还原。
2. **打通 Windows 11 ARM64 原生 UFS 4.0 存储驱动（`sda38 win_os` 47.5 GiB）**：
   - 补齐 `Dsdt.asl` 中 SM8750 UFS 4.0 (`UFSHC`) ACPI 节点（对照 `haotianPkg` / `nx789j-woa` / `woa_oneplus_ace5_pro` 与 `bixi` 真机 `sm8750-xiaomi-bixi.dts`）；
   - 验证 Windows 11 ARM64 收件箱 `ufshci` 或高通/社区 SM8750 UFS 驱动（`winufs` / `nxufs`）能否在 `WinPE` 中直接识别 `LUN0` 并挂载 `47.5 GiB` NTFS 的 `win_os (sda38)`，无 `INACCESSIBLE_BOOT_DEVICE` 蓝屏。
3. **纯手机端（或借助供电拓展坞）向 `sda38 (win_os)` 部署完整 Windows 11 24H2 ARM64**：
   - 格式化 `sda38` 为 NTFS（**务必校验设备名严格为 `/dev/block/by-name/win_os`，严禁误写其他分区**）；
   - 用 `wimlib-imagex apply` 部署精简/标准 Win11 24H2 ARM64 镜像至 `win_os`，通过 `win_esp:\EFI\Microsoft\Boot\BCD` 引导，预注入已验证的 `BixiTouchS3910.sys (r8)` 驱动与测试签名证书（`bixi-hivepatch-arm64-static`），实机进入完整 Windows 11 ARM64 OOBE / 桌面。

### 第二优先级（Stage 3B）：核心硬件点亮（按用户此前关注点排序）
1. **双电芯电池与基础温控保护（最高安全优先级）**：
   - 复用第四节已验证的双 `BQ27Z561` (`GPIO52/53` + `GPIO56/57`) 寄存器与 `bixi` 10 段 JEITA 安全策略，编写洁净室 Windows 电池类驱动（`BixiBattery.sys`，ACPI `PNP0C0A`），让 Windows 状态栏准确显示 5165 mAh 双电芯电量、充放电电流与电池温度。
2. **USB 扩展坞 & 外设（待用户扩展坞到货后实测）**：
   - 在带纯 5V 辅助供电的拓展坞上验证 `BixiWoaLoader` XHCI Host 外接键鼠/U 盘，以及进入 Windows 后 `Dsdt.asl` 中 DWC3/eUSB2 (`URS0` / `USB0`) 驱动工作状态（解决无供电与防蓝屏问题）。
3. **Adreno 830 硬件 GPU 加速（WDDM）**：
   - 参考 `haotiangpu` / `nxgpu` / `woa_oneplus_ace5_pro` 补齐 `Dsdt.asl` GPU/GMU/SMMU ACPI 定义与本机 `gen80000_zap.mbn` 加载链，实现内屏 120 Hz / 硬件 D3D11/12/Vulkan 加速，**并加入热墙保护**。
4. **WCN7860 Wi-Fi 7 & 蓝牙 5.4**：
   - 结合本机原厂 `MCFG` PCIe0 (`0x700000000`) 与第四节已验证的 9 轨供电 / PDC / `UART14 3.2 Mbps` 参数，对接 SM8750 WCN7860 Windows 驱动。

### 第三优先级（Stage 4）：折叠屏特色与进阶体验
- **外屏 (`1208×1392`, `DSI-1`) + Goodix GT9916 (`SPI10`) 外屏触控 + 合盖切屏**；
- **3× `CS35L43` 扬声器音频**（可参考 `Akenari011/bixi-ios` 的 `tools/bixi_cs35l43_amp.c`）、侧边指纹 `GF3626`、休眠唤醒与物理按键 (`ACPI0011`)。

---

## 六、开发与验证速查命令

### 1. 构建与校验工具链（Linux / WSL）
```bash
# 克隆公开总仓（若新会话环境未预置）
git clone https://github.com/Akenari011/bixi-woa.git
cd bixi-woa

# 1) 推送前强制合规与 ACPI iasl 0E/0W 校验
python3 tools/verify_public_tree.py

# 2) 重新生成 BixiWoaLoader 内嵌 ACPI 二进制头 (BixiAcpiBlobs.h)
python3 tools/gen_acpi_blobs.py

# 3) 交叉编译并测试签名零 WDK Windows ARM64 驱动 (例: S3910 触控)
python3 tools/build_win_driver.py --driver bixi-touch-s3910

# 4) 编译完整 Mu-Silicium UEFI / BixiWoaLoader.efi（需已初始化 .work/Mu-Silicium 与 .work/venv）
python3 tools/build_uefi.py -r RELEASE
```

### 2. 仓库内核心参考文档清单（新会话先读这 4 份）
- `docs/STATUS.md`：Stage 0–2C 里程碑与全硬件矩阵
- `docs/HARDWARE.md`：SM8750/`bixi` 真机内存图、双屏、SPMI v7、I2C 电源链与安全红线
- `docs/BRINGUP_LOG.md`：每一轮实机踩坑与定案证据（含 `APIC` 去 ITS、`GTDT 0x4`、`S3910` `FIFO_IF_DISABLE=1` 绕过、`PMIH0108` OTG 锁死 `EE=3`）
- `drivers/README.md`：零 WDK Windows ARM64 驱动开发、ABI 校验与测试签名规范

### 3. 使用服务器同步的 GitHub 凭证（`~/.git-credentials`）
新会话不要因未绑定 Project 权限而被阻断，统一使用服务器已同步到 `~/.git-credentials` 的 `Akenari011` 凭证操作仓库（公开仓 `Akenari011/bixi-woa`、私有产物仓 `Akenari011/bixi-woa-builds`）、Release 与 Actions API：

1. **Git 克隆 / 推送标准写法**（覆盖默认 helper，显式指定 `store`）：
   ```bash
   # 克隆（支持私有仓）
   git -c credential.https://github.com.helper= -c credential.helper=store \
     clone https://github.com/Akenari011/bixi-woa.git

   # 推送
   git -C <dir> -c credential.https://github.com.helper= -c credential.helper=store \
     push https://github.com/Akenari011/<repo>.git <branch>
   ```
2. **调用 GitHub REST API（建仓 / 发 Release / 查 CI / 下载 Artifacts）**：
   - 仅在 Python 进程内存中解析 `~/.git-credentials`（用 `urllib.parse.urlparse` 匹配 `hostname == "github.com"` 且 `username == "Akenari011"`），直接放入 `Authorization: Bearer <token>` 请求头：
     ```python
     import pathlib, urllib.parse

     def get_github_token() -> str:
         for line in pathlib.Path.home().joinpath(".git-credentials").read_text().splitlines():
             u = urllib.parse.urlparse(line.strip())
             if u.hostname == "github.com" and u.username == "Akenari011" and u.password:
                 return urllib.parse.unquote(u.password)
         raise RuntimeError("Akenari011 token not found in ~/.git-credentials")
     ```
   - **下载 GitHub Actions Artifacts 避坑**：`/actions/artifacts/{id}/zip` 会返回 `302` 跳转到签名存储 URL，若直接让 `urllib` 自动跟跳会把 `Authorization` 头转发给存储后端导致 `HTTP 401`；必须用 `NoRedirect` 取 `Location` 后再**不带 `Authorization` 头**下载。
3. **绝对安全底线**：
   - **严禁** `cat ~/.git-credentials`、严禁在任何日志/终端输出/提交/文档中打印、回显或写入凭据明文；
   - 含闭源固件/原厂 DXE/Windows 镜像的产物**只允许**放进 `private: true` 私有仓库（如 `Akenari011/bixi-woa-builds`），推送公开仓前必跑 `python3 tools/verify_public_tree.py`。

