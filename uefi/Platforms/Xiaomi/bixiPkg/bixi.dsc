##
#  Copyright (c) 2011 - 2022, ARM Limited. All rights reserved.
#  Copyright (c) 2014, Linaro Limited. All rights reserved.
#  Copyright (c) 2015 - 2020, Intel Corporation. All rights reserved.
#  Copyright (c) 2018, Bingxing Wang. All rights reserved.
#  Copyright (c) Microsoft Corporation.
#  Copyright (c) 2026, Akenari011 / bixi-woa Project. All rights reserved.
#
#  SPDX-License-Identifier: BSD-2-Clause-Patent
##

[Defines]
  PLATFORM_NAME                  = bixi
  PLATFORM_GUID                  = B1C18750-2505-4F12-9B1C-5849414F4D49
  PLATFORM_VERSION               = 0.1
  DSC_SPECIFICATION              = 0x00010005
  OUTPUT_DIRECTORY               = Build/bixiPkg
  SUPPORTED_ARCHITECTURES        = AARCH64
  BUILD_TARGETS                  = RELEASE|DEBUG
  SKUID_IDENTIFIER               = DEFAULT
  FLASH_DEFINITION               = bixiPkg/bixi.fdf
  USE_CUSTOM_DISPLAY_DRIVER      = 0

  #
  # Xiaomi MIX Flip 2 (bixi / 2505APX7BC): Qualcomm SM8750-AB (8-core Oryon V2)
  # 0 = SM8750-AB
  # 1 = SM8750-3-AB
  # 2 = SM8750-AC
  #
  SOC_TYPE                       = 0

!include PakalaPkg/PakalaPkg.dsc.inc

[PcdsFixedAtBuild]
  #
  # DDR Memory
  #
  gArmTokenSpaceGuid.PcdSystemMemoryBase|0x80000000

  #
  # UEFI Stack (verified on live Xiaomi MIX Flip 2)
  #
  gArmPlatformTokenSpaceGuid.PcdCPUCoresStackBase|0xA760D000
  gArmPlatformTokenSpaceGuid.PcdCPUCorePrimaryStackSize|0x40000

  #
  # SMBIOS
  #
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemManufacturer|"Xiaomi"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemModel|"Xiaomi MIX Flip 2"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailModel|"bixi"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailSku|"2505APX7BC"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemBoardModel|"O8"

  #
  # Simple Frame Buffer — Primary Inner Display (1224x2912 LTPO CMD-Mode OLED)
  #
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferWidth|1224
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferHeight|2912
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferColorDepth|32

  #
  # Platform PEI
  #
  gQcomPkgTokenSpaceGuid.PcdPlatformType|"LA"

[LibraryClasses]
  #
  # Memory Map (verified on live bixi OS4.0.4.0)
  #
  MemoryMapLib|bixiPkg/Library/MemoryMapLib/MemoryMapLib.inf

  #
  # Warm Reset (PSCI SYSTEM_RESET2 to preserve ramoops DRAM across reboots)
  #
  HwResetSystemLib|bixiPkg/Library/BixiResetSystemLib/BixiResetSystemLib.inf
  ResetSystemLib|bixiPkg/Library/BixiResetSystemLib/BixiResetSystemLib.inf

  #
  # QCOM Configuration Map
  #
  ConfigurationMapLib|bixiPkg/Library/ConfigurationMapLib/ConfigurationMapLib.inf

[Components]
  #
  # Core Print2 Protocol (referenced by QCOM DXEs)
  #
  MdeModulePkg/Universal/PrintDxe/PrintDxe.inf

  #
  # SM8750 / bixi Windows ACPI Tables
  #
  bixiPkg/AcpiTables.inf

  #
  # Stage 1 PC-Free Diagnostic & Hand-off Verifier (standalone BOOTAA64.EFI)
  #
  bixiPkg/Applications/BixiStage1Diag/BixiStage1Diag.inf

  #
  # Stage 2 Zero-Flash Windows ARM64 Chainloader (dynamic ACPI + USB/bootmgfw.efi)
  #
  bixiPkg/Applications/BixiWoaLoader/BixiWoaLoader.inf

  #
  # Read-Only SPMI v7 / PMIH0108 OTG Ownership & Register Probe
  #
  bixiPkg/Applications/BixiOtgProbe/BixiOtgProbe.inf
