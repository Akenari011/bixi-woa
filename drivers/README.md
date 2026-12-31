# `bixi-woa` Windows ARM64 开源驱动目录

本目录用于存放面向 Xiaomi MIX Flip 2 (`bixi`, SM8750) 的开源 Windows ARM64 驱动源码（将在 Stage 2 及以后按优先级陆续补齐，绝不含闭源二进制或私钥）：

1. **Stage 2 — `bixi-touch-s3910`**（内屏 Synaptics S3910 SPI2 触控驱动）& **`bixi-buttons`**（`ACPI0011` 电源/音量键）
2. **Stage 3 — `bixi-ufs`**（UFS 4.0 链路保活/存储）→ **`bixi-gpu-a830`**（Adreno 830 WDDM 2.7 + D3D11/12 + Turnip）→ **`bixi-wcn7860`**（Wi-Fi PCIe & BT UART14 3.2Mbps）→ **`bixi-power`**（双 `bq27z561` 电量计 + 南芯充电/温控保护）
3. **Stage 4 — `bixi-audio`**（3× `cs35l43` + `wcd939x`）→ **`bixi-fold`**（外屏 `1208×1392` + `Goodix GT9916` + ADSP 软霍尔合盖状态）
