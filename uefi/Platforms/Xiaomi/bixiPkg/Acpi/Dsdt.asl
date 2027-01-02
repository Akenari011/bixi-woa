/*
 * Xiaomi MIX Flip 2 (bixi / O8, Qualcomm SM8750-AB) Differentiated System Description Table (DSDT)
 *
 * All MMIO addresses and GIC SPIs (GSIV = SPI + 32) are verified against the live
 * mainline Linux device tree: arch/arm64/boot/dts/qcom/sm8750.dtsi + sm8750-xiaomi-bixi.dts.
 *
 * Note on _HID isolation:
 *   Devices without a signed/clocked Windows inbox driver use BIXI* custom _HIDs so
 *   Windows does not probe unclocked or TZ-protected MMIO registers during early bring-up.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

DefinitionBlock ("DSDT.aml", "DSDT", 2, "XIAOMI", "BIXI8750", 0x20261231)
{
    Scope (\_SB)
    {
        /* =====================================================================
         * ACPI 6.4 Platform-Wide _OSC: confirm Platform-Coordinated _LPI
         * (clear Bit 8 OS-Initiated _LPI) so Windows 11 ARM64 PPM matches our
         * SYSM/CLS0/CLS1 WFI _LPI states cleanly on SM8750.
         * ===================================================================== */
        Method (_OSC, 4, NotSerialized)
        {
            CreateDWordField (Arg3, 0, STS0)
            CreateDWordField (Arg3, 4, CAP0)
            If ((Arg0 == ToUUID ("0811b06e-4a27-44f9-8d60-3cbbc22e7b48")))
            {
                If ((Arg1 != 1))
                {
                    STS0 |= 0x08
                }
                Local0 = (CAP0 & 0xFFFFFEFF)
                If ((Local0 != CAP0))
                {
                    STS0 |= 0x10
                    CAP0 = Local0
                }
                Return (Arg3)
            }
            Else
            {
                STS0 |= 0x04
                Return (Arg3)
            }
        }

        Device (AGR0)
        {
            Name (_HID, "ACPI000C")
            Name (_UID, 0)
            Name (_PUR, Package (0x02) { 1, 0 })
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }

        /* =====================================================================
         * CPU Topology: 8-core Oryon V2 (6x Oryon-M Cluster 0 + 2x Oryon-L Cluster 1)
         * UIDs match Madt.aslc (0..7) and Pptt.aslc (0x200 / 0x100 / 0x101).
         * ===================================================================== */
        Device (SYSM)
        {
            Name (_HID, "ACPI0010")
            Name (_UID, 0x200)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Device (CLS0)
            {
                Name (_HID, "ACPI0010")
                Name (_UID, 0x100)
                Method (_STA, 0, NotSerialized) { Return (0x0F) }

                Name (LPIM, Package ()
                {
                    0,
                    0,
                    1,
                    Package ()
                    {
                        1,
                        1,
                        1,
                        0,
                        0,
                        0,
                        ResourceTemplate () { Register (FFixedHW, 0x20, 0, 0xFFFFFFFF, 3) },
                        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
                        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
                        "OryonM.WFI"
                    }
                })

                Device (C000) { Name (_HID, "ACPI0007") Name (_UID, 0) Method (_STA, 0, NotSerialized) { Return (0x0F) } Method (_LPI, 0, NotSerialized) { Return (LPIM) } }
                Device (C001) { Name (_HID, "ACPI0007") Name (_UID, 1) Method (_STA, 0, NotSerialized) { Return (0x0F) } Method (_LPI, 0, NotSerialized) { Return (LPIM) } }
                Device (C002) { Name (_HID, "ACPI0007") Name (_UID, 2) Method (_STA, 0, NotSerialized) { Return (0x0F) } Method (_LPI, 0, NotSerialized) { Return (LPIM) } }
                Device (C003) { Name (_HID, "ACPI0007") Name (_UID, 3) Method (_STA, 0, NotSerialized) { Return (0x0F) } Method (_LPI, 0, NotSerialized) { Return (LPIM) } }
                Device (C004) { Name (_HID, "ACPI0007") Name (_UID, 4) Method (_STA, 0, NotSerialized) { Return (0x0F) } Method (_LPI, 0, NotSerialized) { Return (LPIM) } }
                Device (C005) { Name (_HID, "ACPI0007") Name (_UID, 5) Method (_STA, 0, NotSerialized) { Return (0x0F) } Method (_LPI, 0, NotSerialized) { Return (LPIM) } }
            }

            Device (CLS1)
            {
                Name (_HID, "ACPI0010")
                Name (_UID, 0x101)
                Method (_STA, 0, NotSerialized) { Return (0x0F) }

                Name (LPIL, Package ()
                {
                    0,
                    0,
                    1,
                    Package ()
                    {
                        1,
                        1,
                        1,
                        0,
                        0,
                        0,
                        ResourceTemplate () { Register (FFixedHW, 0x20, 0, 0xFFFFFFFF, 3) },
                        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
                        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
                        "OryonL.WFI"
                    }
                })

                Device (C006) { Name (_HID, "ACPI0007") Name (_UID, 6) Method (_STA, 0, NotSerialized) { Return (0x0F) } Method (_LPI, 0, NotSerialized) { Return (LPIL) } }
                Device (C007) { Name (_HID, "ACPI0007") Name (_UID, 7) Method (_STA, 0, NotSerialized) { Return (0x0F) } Method (_LPI, 0, NotSerialized) { Return (LPIL) } }
            }
        }

        /* =====================================================================
         * UFS 4.0 Storage Controller (ufshc@1d84000, SPI 265 -> GSI 297)
         * Verified from live bixi_live.dts:
         *   ufs_mem  0x01D84000..0x01D87000
         *   ice      0x01D88000..0x01DA0000
         *   mcq_vs   0x01DA4000..0x01DA4010
         *   mcq_sqd  0x01DA5000..0x01DA7000
         * Exposed as contiguous 0x23000 BAR under QCOM24A5 for Windows inbox
         * storufs.sys (apps_smmu SID 0x60 CB0 1:1 HLOS RAM identity preserved).
         * ===================================================================== */
        Device (UFS0)
        {
            Name (_HID, "QCOM24A5")
            Name (_UID, 0)
            Name (_CCA, 1)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x01D84000, 0x00023000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive, ,, )
                {
                    297
                }
            })

            Device (DEV0)
            {
                Name (_ADR, 0x08)
                Method (_RMV, 0, NotSerialized) { Return (0) }
            }
        }

        /* =====================================================================
         * USB Type-C Controller (DWC3 @ 0x0A600000, SPI 133 -> GSI 165)
         * Hardware note: bixi wires ONLY eUSB2 High-Speed (no SuperSpeed QMP PHY).
         * Kept under custom _HID BIXI0A60 (without inbox PNP0CA1) during Stage 2
         * so Windows inbox urssynopsys does not probe Device-mode/unclocked DWC3.
         * ===================================================================== */
        Device (USB0)
        {
            Name (_HID, "BIXI0A60")
            Name (_UID, Zero)
            Name (_CCA, One)
            Name (_S0W, 3)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x0A600000, 0x00100000)
                Memory32Fixed (ReadWrite, 0x01FC6000, 0x00001000)
                Memory32Fixed (ReadWrite, 0x088E2000, 0x00002000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive, ,, )
                {
                    165, 162
                }
            })
        }

        /* =====================================================================
         * Dynamic PCIe0 / WCN7860 enable flag patched by BixiWoaLoader.efi:
         *   0x10000000 = disabled (PCIe0 link down or skipped)
         *   0x10000001 = enabled  (PCIe0 17CB:110E up + MCFG + MADT GICv2m ready)
         * Using a non-small DWord forces iasl to emit DWordPrefix (0x0C) cleanly.
         * ===================================================================== */
        Name (PCIE, 0x10000000)

        /* =====================================================================
         * PCIe0 Root Bridge (WCN7860 17CB:110E on Bus 1, ECAM 0x40000000)
         * Root port (Bus 0) is kept hidden because Windows pci.sys rejects the
         * DesignWare root port BAR overlap (Code 12); Bus 1 exposes 17CB:110E
         * directly with MSI delivered via MADT GICv2m (DesignWare iMSI-RX).
         * ===================================================================== */
        Device (PCI0)
        {
            Name (_HID, EisaId ("PNP0A08"))
            Name (_CID, EisaId ("PNP0A03"))
            Name (_SEG, 0)
            Name (_BBN, 1)
            Name (_UID, 0)
            Name (_CCA, 1)

            Method (_STA, 0, NotSerialized)
            {
                If ((PCIE == 0x10000001))
                {
                    Return (0x0F)
                }
                Return (0x00)
            }

            Method (_OSC, 4, NotSerialized)
            {
                CreateDWordField (Arg3, 0, CDW1)
                CreateDWordField (Arg3, 8, CDW3)
                If ((Arg0 == ToUUID ("33db4d5b-1ff7-401c-9657-7441c03dd766")))
                {
                    If ((Arg1 != 1))
                    {
                        CDW1 |= 0x08
                    }
                    /* Clear native PCIe HotPlug/PME/AER/LTR so pci.sys uses compat Express */
                    CDW3 &= 0x00000000
                    Return (Arg3)
                }
                Else
                {
                    CDW1 |= 0x04
                    Return (Arg3)
                }
            }

            Name (_CRS, ResourceTemplate ()
            {
                WordBusNumber (ResourceProducer, MinFixed, MaxFixed, PosDecode,
                    0x0000,             // Granularity
                    0x0001,             // Range Minimum (Bus 1)
                    0x0001,             // Range Maximum (Bus 1)
                    0x0000,             // Translation Offset
                    0x0001,             // Length
                    ,, )
                DWordMemory (ResourceProducer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x00000000,         // Granularity
                    0x40300000,         // Range Minimum (pcie@1c00000 MEM window)
                    0x43FFFFFF,         // Range Maximum
                    0x00000000,         // Translation Offset
                    0x03D00000,         // Length (61 MiB)
                    ,, , AddressRangeMemory, TypeStatic)
            })
        }

        /* =====================================================================
         * Virtual WiFiCx Front-End Adapter (pairs with BixiPeach over callback)
         * Active whenever PCIe0 / WCN7860 is brought up by BixiWoaLoader.efi.
         * ===================================================================== */
        Device (WIF0)
        {
            Name (_HID, "BIXI7861")
            Name (_UID, 0)
            Method (_STA, 0, NotSerialized)
            {
                If ((PCIE == 0x10000001))
                {
                    Return (0x0F)
                }
                Return (0x00)
            }
        }

        /* =====================================================================
         * Virtual NetAdapterCx 5G Cellular Adapter (pairs with BixiModem over callback)
         * ===================================================================== */
        Device (CEL0)
        {
            Name (_HID, "BIXI5000")
            Name (_UID, 0)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }

        /* =====================================================================
         * Adreno 830 GPU / Inner Display WDDM Adapter (SM8750 Gen8)
         * _CRS names the 43 MiB boot SimpleFB (0xFC800000..0xFF300000) so
         * dxgkrnl matches BixiDisp.sys directly to the inner OLED display;
         * BixiGpu.sys owns GPUCC/GMU/SMMU/3D core directly as a kernel service.
         * ===================================================================== */
        Device (GPU0)
        {
            Name (_HID, "BIXI0830")
            Name (_CID, "QCOM0830")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CLS, Package (0x03) { 0x03, 0x00, 0x00 })
            Name (_S0W, 3)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Name (_DOD, Package (0x01) { 0x00010100 })
            Device (MON0) { Name (_ADR, 0x00010100) }

            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0xFC800000, 0x02B00000)
            })
        }

        /* =====================================================================
         * Inner Display Touchscreen: Synaptics S3910 on QUPv3_1 SPI2 (0x00A88000)
         * Verified from sm8750-xiaomi-bixi.dts:
         *   SPI2 @ 0x00A88000 (0x4000), SPI 355 -> GSI 387
         *   TLMM IRQ GPIO 162 (Level Low), RST GPIO 161 (Active Low)
         * ===================================================================== */
        Device (TP00)
        {
            Name (_HID, "BIXI3910")
            Name (_UID, 0)
            Name (_S0W, 3)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x00A88000, 0x00004000)
                Memory32Fixed (ReadWrite, 0x0F100000, 0x00102000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive, ,, )
                {
                    387
                }
            })
        }

        /* =====================================================================
         * Outer Cover Touchscreen: Goodix GT9916 on QUPv3_2 SPI10 (0x00888000)
         * Disabled in Stage 1-3 (_STA = 0); reserved for Stage 4 dual-display.
         *   SPI10 @ 0x00888000 (0x4000), SPI 584 -> GSI 616
         *   TLMM IRQ GPIO 88 (Edge Falling), RST GPIO 92 (Active Low)
         * ===================================================================== */
        Device (TP01)
        {
            Name (_HID, "BIXI9916")
            Name (_UID, 1)
            Method (_STA, 0, NotSerialized) { Return (0x00) }

            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x00888000, 0x00004000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive, ,, )
                {
                    616
                }
            })
        }

        /* =====================================================================
         * Bluetooth: Qualcomm WCN7860 on QUPv3_2 UART14 (0x00898000, 3.2 Mbps)
         * Verified from sm8750-xiaomi-bixi.dts: SPI 461 -> GSI 493
         * ===================================================================== */
        Device (BTH0)
        {
            Name (_HID, "BIXI7860")
            Name (_UID, 0)
            Name (_S0W, 3)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x00898000, 0x00004000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive, ,, )
                {
                    493
                }
            })
        }

        /* =====================================================================
         * Dual-Cell TI BQ27Z561 Fuel Gauges (Main 3900 mAh + Sub 1265 mAh)
         * Verified from live bixi_live.dts:
         *   Main cell @ 0x55: QUP1 SE5 (i2c@a94000), TLMM GPIO 52 (SDA) / 53 (SCL)
         *   Sub  cell @ 0x55: QUP1 SE6 (i2c@a98000), TLMM GPIO 56 (SDA) / 57 (SCL)
         * _CRS claims the non-overlapping QUP1 SE5/SE6 BARs (TLMM 0x0F100000 is
         * already claimed by TP00, so BixiBattery maps its 64 KiB TLMM window
         * directly via MmMapIoSpace to avoid a Windows PnP Code 12 conflict).
         * ===================================================================== */
        Device (BAT0)
        {
            Name (_HID, "BIXI2756")
            Name (_UID, 0)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x00A94000, 0x00004000)
                Memory32Fixed (ReadWrite, 0x00A98000, 0x00004000)
            })
        }

        /* =====================================================================
         * SM8750 Thermal Sensors (TSENS0/TSENS1) — reserved for Stage 3 thermal guard
         * ===================================================================== */
        Device (TSEN)
        {
            Name (_HID, "BIXI0C22")
            Name (_UID, 0)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x0C222000, 0x00004000)
                Memory32Fixed (ReadWrite, 0x0C228000, 0x00004000)
            })
        }
    }
}
