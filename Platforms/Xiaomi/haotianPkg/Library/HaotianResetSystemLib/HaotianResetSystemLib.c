/** @file
  Haotian ResetSystemLib: routes OS resets through PSCI SYSTEM_RESET2 (warm reset)
  so ramoops DRAM (0xA3500000) survives Windows BSOD reboots into Recovery.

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
HaotianResetSystemLibConstructor (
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

  // Disable TZ SDI & arm QCOM OEM_POWER warm reset (0xC2000109, 0xC3000922)
  // so PMK8550 executes WARM_RESET instead of HARD_RESET on PS_HOLD drop.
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

  // Fallback to PSCI SYSTEM_RESET only if SYSTEM_RESET2 returned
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
