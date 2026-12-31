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
         * UFS 4.0 Storage Controller (ufs_mem_hc @ 0x01D84000, SPI 265 -> GSI 297)
         * ===================================================================== */
        Device (UFS0)
        {
            Name (_HID, "BIXI8750")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_S0W, 3)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x01D84000, 0x00003000)
                Memory32Fixed (ReadWrite, 0x01DA0000, 0x00015000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive, ,, )
                {
                    297
                }
            })

            Device (DEV0)
            {
                Name (_ADR, 0)
                Name (_RMV, 0)
            }
        }

        /* =====================================================================
         * USB Type-C Controller (DWC3 @ 0x0A600000, SPI 133 -> GSI 165)
         * Hardware note: bixi wires ONLY eUSB2 High-Speed (no SuperSpeed QMP PHY).
         * _STA guards against unclocked DWC3 MMIO via GCC USB30_PRIM registers.
         * ===================================================================== */
        Device (URS0)
        {
            Name (_HID, "BIXI0A60")
            Name (_CID, "PNP0CA1")
            Name (_UID, Zero)
            Name (_CCA, One)
            Name (_S0W, 3)

            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x0A600000, 0x0000D93C)
                Memory32Fixed (ReadWrite, 0x0A6F8810, 0x00000004)
            })

            OperationRegion (UCLK, SystemMemory, 0x00139000, 0x90)
            Field (UCLK, DWordAcc, NoLock, Preserve)
            {
                Offset (0x08),
                , 16,
                PWUP, 1,
                Offset (0x18),
                , 31,
                CHLT, 1,
                Offset (0x8C),
                , 31,
                AHLT, 1
            }

            Method (_STA, 0, NotSerialized)
            {
                If (PWUP && !CHLT && !AHLT)
                {
                    Return (0x0F)
                }
                Return (Zero)
            }

            Name (UIRQ, ResourceTemplate ()
            {
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive, ,, )
                {
                    165
                }
            })

            Device (USB0)
            {
                Name (_ADR, Zero)
                Method (_CRS, 0, NotSerialized) { Return (UIRQ) }
            }

            Device (UFN0)
            {
                Name (_ADR, One)
                Method (_CRS, 0, NotSerialized) { Return (UIRQ) }
                Name (_UPC, Package () { 0xFF, 0x08, Zero, Zero })
                Name (_PLD, Package () { Buffer (0x14) { 0x82, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x49, 0x01 } })
            }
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
                Memory32Fixed (ReadWrite, 0x0F000000, 0x00202000)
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
