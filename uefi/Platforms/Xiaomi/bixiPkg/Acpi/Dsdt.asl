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
         * Adreno 830 GPU (SM8750 Gen8, gen80000_zap.mbn)
         * _DOD / MON0 prepared for WDDM 2.7 display + 3D bring-up in Stage 3.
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
                Memory32Fixed (ReadWrite, 0x03D00000, 0x000A0000)
                Memory32Fixed (ReadWrite, 0x03DA0000, 0x00040000)
                Memory32Fixed (ReadWrite, 0x00171000, 0x00001000)
                Memory32Fixed (ReadWrite, 0x221C8000, 0x00001000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive, ,, )
                {
                    332, 336, 337, 706
                }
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
