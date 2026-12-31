/** @file
  Xiaomi MIX Flip 2 (bixi) ResetSystemLib.

  Routes OS resets through Qualcomm OEM warm-reset SMC + PSCI SYSTEM_RESET2 so
  ramoops/pstore DRAM (0xA3500000) survives crashes and reboots back into TWRP
  or HyperOS for PC-free diagnostics.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiDxe.h>
#include <IndustryStandard/ArmStdSmc.h>
#include <Library/ArmMonitorLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/ResetSystemLib.h>

RETURN_STATUS
EFIAPI
BixiResetSystemLibConstructor (
  VOID
  )
{
  return EFI_SUCCESS;
}

VOID
EFIAPI
ResetWarm (
  VOID
  )
{
  ARM_MONITOR_ARGS  Args;

  // Disable TZ SDI & arm Qualcomm OEM warm-reset path so PMIC executes warm reset
  // instead of hard reset on PS_HOLD drop, preserving DRAM logs.
  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = 0xC2000109ULL;
  Args.Arg1 = 2;
  Args.Arg2 = 1;
  Args.Arg3 = 0;
  ArmMonitorCall (&Args);

  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = 0xC3000922ULL;
  Args.Arg1 = 0;
  Args.Arg2 = 0;
  Args.Arg3 = 0;
  ArmMonitorCall (&Args);

  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = ARM_SMC_ID_PSCI_SYSTEM_RESET2_AARCH64;
  Args.Arg1 = 0;
  Args.Arg2 = 0;
  ArmMonitorCall (&Args);

  // Fallback to PSCI SYSTEM_RESET if SYSTEM_RESET2 returns
  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = ARM_SMC_ID_PSCI_SYSTEM_RESET;
  ArmMonitorCall (&Args);
}

VOID
EFIAPI
ResetCold (
  VOID
  )
{
  ARM_MONITOR_ARGS  Args;

  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = ARM_SMC_ID_PSCI_SYSTEM_RESET;
  ArmMonitorCall (&Args);
}

VOID
EFIAPI
ResetShutdown (
  VOID
  )
{
  ARM_MONITOR_ARGS  Args;

  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = ARM_SMC_ID_PSCI_SYSTEM_OFF;
  ArmMonitorCall (&Args);
}

VOID
EFIAPI
ResetPlatformSpecific (
  IN UINTN  DataSize,
  IN VOID   *ResetData
  )
{
  ResetWarm ();
}

VOID
EFIAPI
ResetSystem (
  IN EFI_RESET_TYPE  ResetType,
  IN EFI_STATUS      ResetStatus,
  IN UINTN           DataSize,
  IN VOID            *ResetData OPTIONAL
  )
{
  switch (ResetType) {
    case EfiResetWarm:
    case EfiResetPlatformSpecific:
      ResetWarm ();
      break;

    case EfiResetCold:
      ResetCold ();
      break;

    case EfiResetShutdown:
      ResetShutdown ();
      return;

    default:
      ResetWarm ();
      return;
  }
}
