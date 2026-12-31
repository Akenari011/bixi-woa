##
#  Xiaomi MIX Flip 2 (bixi / O8, SM8750-AB) APRIORI DXE Dispatch Order.
#  Derived from live bixi OS4.0.4.0 stock UEFI & post-ABL bring-up validation.
#
#  SPDX-License-Identifier: BSD-2-Clause-Patent
##

APRIORI DXE {
  INF MdeModulePkg/Core/Dxe/DxeMain.inf
  INF MdeModulePkg/Universal/PCD/Dxe/Pcd.inf
  INF Binaries/bixi/QcomPkg/Drivers/EnvDxe/EnvDxe.inf

  INF MdeModulePkg/Universal/ReportStatusCodeRouter/RuntimeDxe/ReportStatusCodeRouterRuntimeDxe.inf
  INF MdeModulePkg/Universal/StatusCodeHandler/RuntimeDxe/StatusCodeHandlerRuntimeDxe.inf
  INF MdeModulePkg/Core/RuntimeDxe/RuntimeDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/QcomWDogDxe/QcomWDogDxe.inf
  INF ArmPkg/Drivers/CpuDxe/CpuDxe.inf
  INF ArmPkg/Drivers/ArmGicDxe/ArmGicDxe.inf
  INF EmbeddedPkg/MetronomeDxe/MetronomeDxe.inf
  INF ArmPkg/Drivers/TimerDxe/TimerDxe.inf

  INF Binaries/bixi/QcomPkg/Drivers/SmemDxe/SmemDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/DALSYSDxe/DALSYSDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/HWIODxe/HWIODxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/ChipInfoDxe/ChipInfoDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/PlatformInfoDxe/PlatformInfoDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/HALIOMMUDxe/HALIOMMUDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/ULogDxe/ULogDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/IPCCDxe/IPCCDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/CmdDbDxe/CmdDbDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/PwrUtilsDxe/PwrUtilsDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/NpaDxe/NpaDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/RpmhDxe/RpmhDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/MailboxDxe/MailboxDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/QcomScmiDxe/QcomScmiDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/VcsDxe/VcsDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/ClockDxe/ClockDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/ICBDxe/ICBDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/ShmBridgeDxeLA/ShmBridgeDxeLA.inf
  INF Binaries/bixi/QcomPkg/Drivers/ScmDxeCompat/ScmDxeCompat.inf
  INF Binaries/bixi/QcomPkg/Drivers/TLMMDxe/TLMMDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/QupDxe/QupDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/I2CDxe/I2CDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/EXFG/EXFG.inf
  INF Binaries/bixi/QcomPkg/Drivers/SPMIDxe/SPMIDxe.inf

  INF MdeModulePkg/Universal/ResetSystemRuntimeDxe/ResetSystemRuntimeDxe.inf

  INF Binaries/bixi/QcomPkg/Drivers/PmicDxe/PmicDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/DiskIoDxe/DiskIoDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/PartitionDxe/PartitionDxe.inf
  INF MdeModulePkg/Universal/Disk/UnicodeCollation/EnglishDxe/EnglishDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/SdccDxe/SdccDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/UFSDxe/UFSDxe.inf
  INF FatPkg/EnhancedFatDxe/Fat.inf

  INF Binaries/bixi/QcomPkg/Drivers/TzDxeLA/TzDxeLA.inf
  INF MdeModulePkg/Universal/Variable/RuntimeDxe/VariableRuntimeDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/DDRInfoDxe/DDRInfoDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/TsensDxe/TsensDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/FvUtilsDxe/FvDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/PILProxyDxe/PILProxyDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/PILDxe/PILDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/SPSSDxe/SPSSDxe.inf

  # GLinkDxe and QRKSDxe intentionally omitted post-ABL ExitBootServices.
  INF MdeModulePkg/Universal/WatchdogTimerDxe/WatchdogTimer.inf
  INF MdeModulePkg/Universal/SecurityStubDxe/SecurityStubDxe.inf
  INF EmbeddedPkg/EmbeddedMonotonicCounter/EmbeddedMonotonicCounter.inf
  INF EmbeddedPkg/RealTimeClockRuntimeDxe/RealTimeClockRuntimeDxe.inf
  INF MdeModulePkg/Universal/PrintDxe/PrintDxe.inf
  INF MdeModulePkg/Universal/DevicePathDxe/DevicePathDxe.inf
  INF MdeModulePkg/Universal/CapsuleRuntimeDxe/CapsuleRuntimeDxe.inf
  INF MdeModulePkg/Universal/HiiDatabaseDxe/HiiDatabaseDxe.inf
  INF MdeModulePkg/Universal/BdsDxe/BdsDxe.inf

  INF Binaries/bixi/QcomPkg/Drivers/SPIDxe/SPIDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/HSUartDxe/HSUartDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/PmicGlinkDxe/PmicGlinkDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/UsbPwrCtrlDxe/UsbPwrCtrlDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/QcomChargerDxeLA/QcomChargerDxeLA.inf
  INF Binaries/bixi/QcomPkg/Drivers/ChargerExDxe/ChargerExDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/UsbfnDwc3Dxe/UsbfnDwc3Dxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/XhciPciEmulationDxe/XhciPciEmulationDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/XhciDxe/XhciDxe.inf

  INF MdeModulePkg/Bus/Usb/UsbBusDxe/UsbBusDxe.inf
  INF MdeModulePkg/Bus/Usb/UsbKbDxe/UsbKbDxe.inf
  INF MdeModulePkg/Bus/Usb/UsbMassStorageDxe/UsbMassStorageDxe.inf

  INF Binaries/bixi/QcomPkg/Drivers/UsbMsdDxe/UsbMsdDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/UsbDeviceDxe/UsbDeviceDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/UsbConfigDxe/UsbConfigDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/UsbInitDxe/UsbInitDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/ButtonsDxe/ButtonsDxe.inf

  INF SiliciumPkg/Drivers/SimpleFbDxe/SimpleFbDxe.inf

  INF Binaries/bixi/QcomPkg/Drivers/UCDxe/UCDxe.inf
  INF Binaries/bixi/QcomPkg/Drivers/RNGDxe/RngDxe.inf

  INF EmbeddedPkg/SimpleTextInOutSerial/SimpleTextInOutSerial.inf
  INF MdeModulePkg/Universal/Console/ConPlatformDxe/ConPlatformDxe.inf
  INF MdeModulePkg/Universal/Console/ConSplitterDxe/ConSplitterDxe.inf
  INF MdeModulePkg/Universal/Console/GraphicsConsoleDxe/GraphicsConsoleDxe.inf
}
