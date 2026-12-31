# Stage 1 无电脑真机首测安全指引（零刷机 · 零切槽 · 零改分区）

> **适用环境**：Xiaomi MIX Flip 2 (`bixi`) 已部署 **Slot B HyperOS + PABL-FB v3.1.0 + 伪回锁（`slot=_b`, `vb=green`, `lock=locked`）**，单系统满血 `userdata`。
>
> **铁律**：
> 1. **全程不动 `boot_a`、`boot_b`、`init_boot_b`、`abl_*`、`xbl_*`、`recovery_*` 及任何 GPT 分区表**；
> 2. **全程不切槽，严禁运行 `qbootctl`**；
> 3. **严禁在 UEFI 界面长时间接入高功率快充无人看管**。

---

## 方案原理（0% 变砖风险）

`boot_b` 尾部常驻的 **PABL-FB v3.1.0** 原生支持开机按 **`音量上 + 音量下`** 进入图形菜单 → 选择 **`重启 > UEFI ESP`**，单次链式引导（One-shot chainload）外接 USB-C U 盘或内置 FAT 分区（`logfs`）中的 `\EFI\BOOT\BOOTAA64.EFI`。

- 运行结束（按任意键或 15 秒自动返回）后直接回到 PABL-FB，下次开机默认正常进入 HyperOS；
- 就算中途异常重启，也不影响活动槽位与伪回锁状态，无电脑亦 100% 可自恢复。

---

## 第一步：确认 `logfs` 分区（或外接 FAT32 U 盘）可用

在手机 HyperOS Root 终端执行：

```sh
mkdir -p /data/local/tmp/m_logfs
mount -t vfat -o ro /dev/block/by-name/logfs /data/local/tmp/m_logfs
df -h /data/local/tmp/m_logfs
ls -la /data/local/tmp/m_logfs
umount /data/local/tmp/m_logfs
```

确认挂载成功且可用空间 ≥ 1 MiB 后继续下一步。

---

## 第二步：将 `BOOTAA64.EFI` 放入 `logfs:\EFI\BOOT\`

从 Release 下载 `BOOTAA64.EFI`（纯开源 `BixiStage1Diag.efi`，体积仅 ~30–60 KB）到 `/sdcard/Download/BOOTAA64.EFI`，核对 SHA-256 后执行：

```sh
sha256sum /sdcard/Download/BOOTAA64.EFI

mkdir -p /data/local/tmp/m_logfs
mount -t vfat /dev/block/by-name/logfs /data/local/tmp/m_logfs
mkdir -p /data/local/tmp/m_logfs/EFI/BOOT
cp /sdcard/Download/BOOTAA64.EFI /data/local/tmp/m_logfs/EFI/BOOT/BOOTAA64.EFI
sync
ls -la /data/local/tmp/m_logfs/EFI/BOOT/
umount /data/local/tmp/m_logfs
```

---

## 第三步：开机进 PABL-FB 菜单单次点亮

1. 重启手机，黑屏瞬间**同时按住 `音量上 + 音量下`** 进入 **PABL-FB 菜单**；
2. 音量键移动选中 **`重启 > UEFI ESP`**，按电源键确认；
3. 观察内屏打印 **`bixi-woa Stage 1 PC-Free UEFI Diagnostic`** 完整诊断输出（可拍照留底）；
4. 按任意音量/电源键（或等待 15 秒自动返回）回到 PABL-FB，再选 **Android** 回到 HyperOS。

---

## 第四步：在 HyperOS 中回读落盘诊断报告

`BOOTAA64.EFI` 会自动把全部硬件/ACPI/GOP/MemoryMap/UFS 探测结果写入 `logfs` 根目录的 `\bixi_stage1_report.txt`：

```sh
mkdir -p /data/local/tmp/m_logfs
mount -t vfat -o ro /dev/block/by-name/logfs /data/local/tmp/m_logfs
cat /data/local/tmp/m_logfs/bixi_stage1_report.txt
umount /data/local/tmp/m_logfs
```

将该输出发回，即可确认 PABL-FB 协议栈、ACPI 状态与 UFS LUN 挂载实况，立即推进 Stage 2（注入 SM8750 Windows ACPI + 拉起 WinPE ARM64 图形桌面）！

---

## 附：清理测试文件

测试完毕如需从 `logfs` 清除测试文件：

```sh
mkdir -p /data/local/tmp/m_logfs
mount -t vfat /dev/block/by-name/logfs /data/local/tmp/m_logfs
rm -rf /data/local/tmp/m_logfs/EFI /data/local/tmp/m_logfs/bixi_stage1_report.txt
sync
umount /data/local/tmp/m_logfs
```
