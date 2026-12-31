# Stage 1 无电脑真机首测安全指引（零分区破坏）

> **适用环境**：Xiaomi MIX Flip 2 (`bixi`) 已部署 **Slot B HyperOS + PABL-FB v3.1.0 + `abl_os3.0.6.0_noavb.img`** 且双槽 `recovery_a/b` 均装有 TWRP。
>
> **铁律**：
> 1. **全程禁止触碰 `boot_b`、`init_boot_b`、`abl_*`、`xbl_*` 及任何分区表（GPT）**；
> 2. **严禁运行 `qbootctl`**；一切切槽与应急回退只通过 **`音量上 + 电源` 进 TWRP → `Reboot` → `Slot A / Slot B`** 完成；
> 3. **严禁在 UEFI 界面接入大功率快充无人看管**（测试时拔掉充电器或仅短时供电）。

---

## 第一步：在 HyperOS (Slot B) 下备份现有 `boot_a`

在手机端 Root Shell（如 Termux `su` / MT 管理器终端）中执行：

```sh
# 1. 确认当前活动槽位必须是 _b
getprop ro.boot.slot_suffix
# 预期输出: _b（如果不是 _b 请立即停止！）

# 2. 完整备份当前 boot_a（用于随时无损还原）
dd if=/dev/block/by-name/boot_a of=/sdcard/bixi_boot_a_backup.img bs=1M
sha256sum /sdcard/bixi_boot_a_backup.img
```

---

## 第二步：校验并写入镜像到 `boot_a`

私有 Release 提供两个同源镜像：
- **`Mu-bixi-release.img`（首推先测）**：标准图形版，点亮后显示 Project Silicium Logo，底部提示 **`[Volume Up] Boot Manager`**；
- **`Mu-bixi-debug.img`（排错专用）**：开启 `FrameBufferSerialPortLib`，会把 SEC/PEI/DXE 每一行调试日志直接实时打印在内屏上（无电脑排错神器）。

下载到 `/sdcard/Download/` 后执行：

```sh
# 1. 核对 SHA-256（与 Release 页面完全一致再继续）
sha256sum /sdcard/Download/Mu-bixi-release.img

# 2. 仅写入 boot_a（绝不碰 boot_b！）
dd if=/sdcard/Download/Mu-bixi-release.img of=/dev/block/by-name/boot_a bs=4M conv=fsync
sync
```

---

## 第三步：通过 TWRP 切到 Slot A 点亮 UEFI

1. 关机或重启，出现重启黑屏瞬间按住 **`音量上 + 电源`** 进入 **TWRP**；
2. 点击 **`Reboot`** → 切换到 **`Slot A`**；
3. 点击 **`System`** 启动，松开按键观察内屏！

---

## 第四步：首测验收项（拍图或记录即可）

1. **是否点亮内屏 (`1224×2912`)** 并看到 Boot Logo 及底部 **`[Volume Up] Boot Manager`** 提示？
2. 看到提示后立即按 **`音量上`**，能否进入 **Boot Manager Menu** 并用音量键/电源键移动选中菜单项（如 `Mass Storage`、`UEFI FrontPage` 等）？（如果不按音量上，当前未装 Windows 时预期出现 `NoBootOS` 图标，同样说明 UEFI 已成功跑完！）
3. 如果 `RELEASE` 版出现黑屏或重启，换刷同 Release 里的 **`Mu-bixi-debug.img`** 到 `boot_a`，手机拍下内屏滚屏日志最后停住的画面发回即可精准定位到具体哪一个 DXE！

---

## 第五步：随时切回 HyperOS (Slot B) 与抓崩溃日志

- **正常退出或遇到黑屏/卡死**：长按电源键 ~10 秒强制重启 → 立即按住 **`音量上 + 电源`** 进 **TWRP** → `Reboot` → 切换回 **`Slot B`** → `System`，10 秒恢复完整 HyperOS。
- **如果发生黑屏/未进菜单**，切回 Slot B 开机后第一时间抓取 `pstore` / `ramoops` 传回来即可精准定位卡在哪个 DXE：
  ```sh
  ls -la /sys/fs/pstore/
  cat /sys/fs/pstore/console-ramoops* > /sdcard/bixi_uefi_pstore.txt 2>/dev/null || true
  ```
- **还原 `boot_a`**：随时在 Slot B Root 下执行 `dd if=/sdcard/bixi_boot_a_backup.img of=/dev/block/by-name/boot_a bs=4M conv=fsync && sync` 即可 100% 复原。
