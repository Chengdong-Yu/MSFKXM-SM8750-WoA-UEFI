/**
  SM8750 (Pakala / Qualcomm Oryon) Windows Boot & Kernel Errata Patcher.

  Patches EL1-trapped system register accesses (ACTLR_EL1, AMCNTENSET0_EL0)
  in bootmgfw.efi / winload.efi and provides the TransferToKernel shellcode
  payload for ntoskrnl.exe (ACTLR_EL1, AMCNTENSET0_EL0, and 6+2 Oryon MPIDR
  ICC_SGI1R_EL1 IRM broadcast emulation).

  SPDX-License-Identifier: MIT
**/

#include <Library/DebugLib.h>
#include <Library/ErrataPatchesLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/AssemblyUtilsLib.h>

#include "ShellCode.h"

#define ARM64_SYSREG_MASK            (~0x1FU)
#define ARM64_MRS_ACTLR_EL1          0xD5381020U
#define ARM64_MSR_ACTLR_EL1          0xD5181020U
#define ARM64_MRS_AMCNTENSET0_EL0    0xD53BD2A0U
#define ARM64_MOV_X_ZERO_BASE        0xD2800000U
#define ARM64_NOP_INSTRUCTION        0xD503201FU

/**
  Scans [Base, End) for EL1-trapped ACTLR_EL1 and AMCNTENSET0_EL0 instructions
  and replaces reads with `mov xRt, #0` and writes with `nop`.
**/
VOID
ApplyPlatformErrataPatches (
  IN EFI_PHYSICAL_ADDRESS  Base,
  IN EFI_PHYSICAL_ADDRESS  End
  )
{
  EFI_PHYSICAL_ADDRESS  Current;
  UINT32                Instruction;
  UINT32                Masked;
  UINT32                Replacement;

  for (Current = Base; Current + ARM64_INSTRUCTION_LENGTH <= End; Current += ARM64_INSTRUCTION_LENGTH) {
    Instruction = ARM64_INSTRUCTION (Current);
    Masked      = Instruction & ARM64_SYSREG_MASK;

    if ((Masked == ARM64_MRS_ACTLR_EL1) || (Masked == ARM64_MRS_AMCNTENSET0_EL0)) {
      Replacement = ARM64_MOV_X_ZERO_BASE | (Instruction & 0x1FU);
    } else if (Masked == ARM64_MSR_ACTLR_EL1) {
      Replacement = ARM64_NOP_INSTRUCTION;
    } else {
      continue;
    }

    ARM64_INSTRUCTION (Current) = Replacement;
    WriteBackInvalidateDataCacheRange ((VOID *)(UINTN)Current, ARM64_INSTRUCTION_LENGTH);
    InvalidateInstructionCacheRange   ((VOID *)(UINTN)Current, ARM64_INSTRUCTION_LENGTH);
    DEBUG ((EFI_D_WARN, "[KEP] Patched trapped sysreg 0x%08x at 0x%p\n", Instruction, Current));
  }
}

VOID
GetPlatformShellCode (
  OUT UINT8  **ShellCode,
  OUT UINTN  *ShellCodeSize
  )
{
  *ShellCode     = TransferToKernelShellCode;
  *ShellCodeSize = sizeof (TransferToKernelShellCode);
}
