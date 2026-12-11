// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// SM8750 (Xiaomi 15 Pro / haotian) PCIe0 Root Complex & Peach v2 (17cb:110e)
// Early Hardware Bring-Up DXE Driver (v2 - IRQ-safe, complete NOC clocks,
// HPG/0251 reset ordering, bounds-checked SMMU handoff, and dynamic ACPI).
//
// Sequence verified against haotian live_fdt.dts, gcc-sun.ko, tcsrcc-sun.ko,
// live cmd-db, and Project-SunUEFI SM8750 patches 0100/0213/0251/0303.

#include <Uefi.h>
#include <Guid/EventGroup.h>
#include <IndustryStandard/Acpi63.h>
#include <Library/ArmLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/PrintLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/AcpiTable.h>
#include <Protocol/Cpu.h>
#include <Protocol/DebugSupport.h>
#include <Protocol/SimpleFileSystem.h>

#include "HaotianPcie0PhySeq.h"
#include "HaotianPcieSsdt.h"

// Hardware MMIO bases (all mapped in MemoryMapLib.c)
#define GCC_BASE                 0x00100000ULL
#define IPCC_MPROC_BASE          0x00406000ULL
#define PCIE0_PARF_BASE          0x01C00000ULL
#define PCIE0_PHY_BASE           0x01C06000ULL
#define AOSS_QMP_BASE            0x0C300000ULL
#define TLMM_BASE                0x0F000000ULL
#define TCSR_PCIE0_CLKREF_REG    0x0F204008ULL
#define APPS_SMMU_BASE           0x15000000ULL
#define APPS_SMMU_SIZE           0x00100000ULL
#define APPS_RSC_DRV2_BASE       0x16520000ULL
#define PCIE0_DBI_BASE           0x40000000ULL
#define PCIE0_ELBI_BASE          0x40000F20ULL
#define PCIE0_ATU_BASE           0x40001000ULL
#define PCIE0_CFG0_BASE          0x40100000ULL
#define PCIE0_MEM_BASE           0x40300000ULL
#define PCIE0_MEM_LIMIT          0x43FFFFFFULL
#define PCIE0_WLAN_BAR0          0x40400000U

// Visual UEFI diagnostic strip & ramoops breadcrumb (already mapped in MemoryMapLib.c)
#define HAOTIAN_FB_BASE          0xFC800000ULL
#define HAOTIAN_FB_WIDTH         1440U
#define HAOTIAN_RAMOOPS_BASE     0xA3500000ULL
#define HAOTIAN_RAMOOPS_PCIE_OFF 0x0003FE00ULL

// TLMM (SM8750 tile offset 0x100000, pin stride 0x1000)
#define TLMM_PIN_CTL(n)          (TLMM_BASE + 0x100000ULL + (UINT64)(n) * 0x1000ULL)
#define TLMM_PIN_IO(n)           (TLMM_BASE + 0x100000ULL + (UINT64)(n) * 0x1000ULL + 4ULL)
#define TLMM_PULL_NONE           (0U << 0)
#define TLMM_PULL_DOWN           (1U << 0)
#define TLMM_PULL_UP             (3U << 0)
#define TLMM_FUNC(f)             (((UINT32)(f) & 0xFU) << 2)
#define TLMM_DRV_2MA             (0U << 6)
#define TLMM_DRV_4MA             (1U << 6)
#define TLMM_DRV_16MA            (7U << 6)
#define TLMM_OE                  (1U << 9)
#define TLMM_IO_OUT              (1U << 1)

// GPIOs verified from haotian live_fdt.dts
#define GPIO_WLAN_EN             16U
#define GPIO_WCN_SW_CTRL         18U
#define GPIO_WCN_SW              19U
#define GPIO_PCIE0_PERST         102U
#define GPIO_PCIE0_CLKREQ        103U
#define GPIO_PCIE0_WAKE          104U
#define GPIO_WLAN_HOST_SOL       202U

// APPS RSC DRV2 Active TCS 3 (matches working haotiantouch.c)
#define RSC_DRV_IRQ_ENABLE       0x0D00U
#define RSC_DRV_IRQ_STATUS       0x0D04U
#define RSC_DRV_IRQ_CLEAR        0x0D08U
#define RSC_TCS_DISTANCE         0x02A0U
#define RSC_ACTIVE_TCS_ID        3U
#define RSC_TCS_WAIT_CMPL(t)     (0x0D20U + (t) * RSC_TCS_DISTANCE)
#define RSC_TCS_CONTROL(t)       (0x0D24U + (t) * RSC_TCS_DISTANCE)
#define RSC_TCS_STATUS(t)        (0x0D28U + (t) * RSC_TCS_DISTANCE)
#define RSC_TCS_CMD_ENABLE(t)    (0x0D2CU + (t) * RSC_TCS_DISTANCE)
#define RSC_TCS_CMD_MSGID(t, c)  (0x0D34U + (t) * RSC_TCS_DISTANCE + (c) * 0x18U)
#define RSC_TCS_CMD_ADDR(t, c)   (0x0D38U + (t) * RSC_TCS_DISTANCE + (c) * 0x18U)
#define RSC_TCS_CMD_DATA(t, c)   (0x0D3CU + (t) * RSC_TCS_DISTANCE + (c) * 0x18U)
#define RSC_CTL_AMC_MODE_EN      (1U << 16)
#define RSC_CTL_AMC_MODE_TRIG    (1U << 24)
#define RSC_MSGID_WRITE_RESP_8B  0x00010108U

// Live cmd-db VRM base addresses (+0=mV, +4=enable, +8=mode)
#define VRM_SMPD4                0x40400U // Peach AON 0.9V
#define VRM_SMPG3                0x40500U // Peach RFA1 1.9V
#define VRM_SMPI7                0x40600U // Peach RFA2 1.3V
#define VRM_LDOF3                0x40D00U // Peach IO 1.8V
#define VRM_LDOK6                0x40E00U // Peach ant-share 1.8V
#define VRM_LDOF2                0x42600U // Peach IO12 1.2V
#define VRM_LDOF1                0x43200U // PCIe0 PHY 0.88V
#define VRM_SMPF5                0x43900U // Peach DIG 0.9V
#define VRM_LDOG3                0x44000U // PCIe0 PLL 1.2V

// AOSS QMP & IPCC offsets
#define QMP_DESC_MAGIC                 0x00U
#define QMP_DESC_VERSION               0x04U
#define QMP_DESC_UCORE_LINK_STATE      0x0CU
#define QMP_DESC_UCORE_LINK_STATE_ACK  0x10U
#define QMP_DESC_UCORE_CH_STATE        0x14U
#define QMP_DESC_UCORE_CH_STATE_ACK    0x18U
#define QMP_DESC_MCORE_LINK_STATE      0x24U
#define QMP_DESC_MCORE_LINK_STATE_ACK  0x28U
#define QMP_DESC_MCORE_CH_STATE        0x2CU
#define QMP_DESC_MCORE_CH_STATE_ACK    0x30U
#define QMP_DESC_MCORE_MBOX_SIZE       0x34U
#define QMP_DESC_MCORE_MBOX_OFFSET     0x38U
#define QMP_MAGIC                      0x4D41494CU
#define QMP_STATE_UP                   0x0000FFFFU
#define IPCC_REG_SEND_ID               0x0CU
#define IPCC_REG_RECV_ID               0x10U

// GCC PCIe0 offsets (100% binary-verified from haotian gcc-sun.ko)
#define GCC_VOTE_0                     0x52000U
#define GCC_VOTE_2                     0x52008U
#define GCC_GDSC_VOTE                  0x5214CU
#define GCC_CFG_NOC_PCIE_ANOC_AHB_CBCR 0x10050U // VOTE_0 BIT20
#define GCC_CNOC_PCIE_SF_AXI_CBCR      0x10058U // VOTE_2 BIT6
#define GCC_AGGRE_NOC_PCIE_AXI_CBCR    0x10068U // VOTE_0 BIT12
#define GCC_DDRSS_PCIE_SF_QTB_CBCR     0x1007CU // VOTE_0 BIT19
#define GCC_PCIE_0_BCR                 0x6B000U
#define GCC_PCIE_0_GDSCR               0x6B004U
#define GCC_PCIE_0_CFG_GDSCR           0x6B008U
#define GCC_QMIP_PCIE_AHB_CBCR         0x6B018U // VOTE_0 BIT11
#define GCC_PCIE_0_SLV_Q2A_CBCR        0x6B01CU // VOTE_2 BIT5
#define GCC_PCIE_0_SLV_AXI_CBCR        0x6B020U // VOTE_2 BIT0
#define GCC_PCIE_0_MSTR_AXI_CBCR       0x6B030U // VOTE_2 BIT1
#define GCC_PCIE_0_CFG_AHB_CBCR        0x6B040U // VOTE_2 BIT2
#define GCC_PCIE_0_AUX_CBCR            0x6B044U // VOTE_2 BIT3
#define GCC_PCIE_0_PIPE_CBCR           0x6B054U // VOTE_2 BIT4
#define GCC_PCIE_0_PHY_RCHNG_CBCR      0x6B064U // VOTE_0 BIT22
#define GCC_PCIE_0_PHY_RCHNG_CMD_RCGR  0x6B068U
#define GCC_PCIE_0_PIPE_CLK_SRC        0x6B080U // 2=BI_TCXO safe parent, 0=PHY pipe
#define GCC_PCIE_0_AUX_CMD_RCGR        0x6B084U
#define GCC_PCIE_0_PHY_GDSCR           0x6C000U
#define GCC_PCIE_0_PHY_CFG_GDSCR       0x6C004U
#define GCC_PCIE_0_LINK_DOWN_BCR       0x6C014U
#define GCC_PCIE_0_PHY_BCR             0x6C01CU
#define GCC_PCIE_0_NOCSR_COM_PHY_BCR   0x6C020U
#define GCC_PCIE_0_PHY_NOCSR_BCR       0x6C028U

// PARF offsets (Qcom PCIe 2.7.0 / SM8750)
#define PARF_SYS_CTRL                  0x0000U
#define PARF_PM_CTRL                   0x0020U
#define PARF_PHY_CTRL                  0x0040U
#define PARF_MHI_CLOCK_RESET_CTRL      0x0174U
#define PARF_AXI_MSTR_WR_ADDR_HALT_V2  0x01A8U
#define PARF_LTSSM                     0x01B0U
#define PARF_DBI_BASE_ADDR_V2          0x0350U
#define PARF_SLV_ADDR_SPACE_SIZE_V2    0x0358U
#define PARF_SLV_ADDR_SPACE_SIZE_V2_HI 0x035CU
#define PARF_NO_SNOOP_OVERRIDE         0x03D4U
#define PARF_ATU_BASE_ADDR             0x0634U
#define PARF_DEVICE_TYPE               0x1000U
#define PARF_BDF_TO_SID_TABLE_N        0x2000U
#define PARF_BDF_TO_SID_CFG            0x2C00U
#define PARF_CESTA_CONFIG              0x2C48U

// ELBI / DBI / iATU unroll registers
#define ELBI_SYS_STTS                  0x0008U
#define DBI_LINK_CTRL_STATUS           0x0080U
#define DBI_MISC_CONTROL_1_OFF         0x08BCU
#define ATU_REGION_STRIDE              0x0200U
#define ATU_OUTBOUND_CTRL1             0x0000U
#define ATU_OUTBOUND_CTRL2             0x0004U
#define ATU_OUTBOUND_LWR_BASE          0x0008U
#define ATU_OUTBOUND_UPR_BASE          0x000CU
#define ATU_OUTBOUND_LIMIT             0x0010U
#define ATU_OUTBOUND_LWR_TARGET        0x0014U
#define ATU_OUTBOUND_UPR_TARGET        0x0018U
#define ATU_TYPE_MEM                   0x00000000U
#define ATU_TYPE_CFG0                  0x00000004U
#define ATU_ENABLE                     (1U << 31)
#define ATU_CFG_SHIFT_MODE             (1U << 28)

// ARM SMMUv2 (apps_smmu, qcom,qsmmu-v500)
#define SMMU_GR0_CR0                   0x0000U
#define SMMU_GR0_IDR0                  0x0020U
#define SMMU_GR0_IDR1                  0x0024U
#define SMMU_GR0_SMR(n)                (0x0800U + (UINT32)(n) * 4U)
#define SMMU_GR0_S2CR(n)               (0x0C00U + (UINT32)(n) * 4U)
#define SMMU_GR1_CBAR(n)               (0x0000U + (UINT32)(n) * 4U)
#define SMMU_GR1_CBA2R(n)              (0x0800U + (UINT32)(n) * 4U)
#define SMMU_CB_SCTLR                  0x0000U
#define SMMU_CB_TCR2                   0x0010U
#define SMMU_CB_TTBR0_LO               0x0020U
#define SMMU_CB_TTBR0_HI               0x0024U
#define SMMU_CB_TTBR1_LO               0x0028U
#define SMMU_CB_TTBR1_HI               0x002CU
#define SMMU_CB_TCR                    0x0030U
#define SMMU_CB_FSR                    0x0058U
#define SMMU_CB_S1_TLBIALL             0x0618U
#define SMMU_CB_TLBSYNC                0x07F0U
#define SMMU_CB_TLBSTATUS              0x07F4U
#define SMMU_SMR_VALID                 (1U << 31)
#define SMMU_S2CR_TYPE_SHIFT           16U
#define SMMU_S2CR_TYPE_TRANS           0U
#define SMMU_S2CR_TYPE_BYPASS          1U
#define SMMU_S2CR_TYPE_FAULT           2U
// Matches HALIOMMUDxe.efi (0x1a70) and PianoSmmuNativeIndependent.c:
// TYPE=1 (S1_TRANS_S2_BYPASS) | MEMATTR=0xF (Normal WB-RWA) | BPSHCFG=0 (OSH) | VMID=0 (owned).
#define SMMU_CBAR_HAL_S1_BYPASS        0x0001F000U
#define SMMU_CBA2R_VA64                (1U << 0)
#define SMMU_CB_FSR_FAULT_MASK         0xC00001FEU

#define HAOTIAN_PCIE_DIAG_GUID \
  { 0x6C3A91D4, 0x4E8B, 0x49A2, { 0x91, 0xF0, 0x2D, 0x8C, 0x7B, 0x4E, 0x6A, 0x11 } }

STATIC EFI_GUID mHaotianPcieDiagGuid = HAOTIAN_PCIE_DIAG_GUID;

typedef struct {
  UINT32 Magic;
  UINT32 Version;
  UINT32 Stage;
  UINT32 Flags;
  UINT32 VrmErrMask;
  UINT32 QmpErrMask;
  UINT32 CoreGdscCfg;
  UINT32 PhyGdscCfg;
  UINT32 CbcrFailMask;
  UINT32 PhyStatus;
  UINT32 LtssmState;
  UINT32 RcVenDev;
  UINT32 EpVenDev;
  UINT32 EpBar0;
  UINT32 EpCmd;
  UINT32 EpMhiVer;
  UINT32 SmmuIdr0;
  UINT32 SmmuIdr1;
  UINT32 SmmuBypassCb;
  UINT32 SmmuSlot0;
  UINT32 SmmuSlot1;
  UINT32 SmmuEmulated;
  UINT32 SmmuFaultStep;
  UINT32 SmmuFaultEsr;
  UINT64 SmmuFaultFar;
  UINT32 AcpiInstalled;
  UINT32 Reserved;
} HAOTIAN_PCIE_DIAG;

STATIC_ASSERT (sizeof (HAOTIAN_PCIE_DIAG) <= 0x200U, "HAOTIAN_PCIE_DIAG exceeds ramoops slot");

STATIC HAOTIAN_PCIE_DIAG mSavedPcieDiag;
STATIC BOOLEAN           mEspDiagWritten = FALSE;

// Guarded AArch64 MMIO exception catcher (temporary during Stage 9 only).
// Catches both synchronous Data Aborts and async SErrors so an EL2-rejected
// MMIO access records ESR/FAR and degrades cleanly instead of hanging UEFI.
STATIC EFI_CPU_ARCH_PROTOCOL *mGuardCpu              = NULL;
STATIC BOOLEAN                mGuardSyncRegistered   = FALSE;
STATIC BOOLEAN                mGuardSerrorRegistered = FALSE;
STATIC volatile BOOLEAN       mGuardArmed            = FALSE;
STATIC volatile BOOLEAN       mGuardFaulted          = FALSE;
STATIC volatile UINTN         mGuardFaultPc          = 0;
STATIC volatile UINTN         mGuardResumePc         = 0;
STATIC volatile UINTN         mGuardEndPc            = 0;
STATIC volatile UINT64        mGuardAddr             = 0;
STATIC volatile UINT64        mGuardEsr              = 0;
STATIC volatile UINT64        mGuardFar              = 0;

STATIC
VOID
EFIAPI
HaotianExceptionHandler (
  IN     EFI_EXCEPTION_TYPE  InterruptType,
  IN OUT EFI_SYSTEM_CONTEXT  SystemContext
  )
{
  EFI_SYSTEM_CONTEXT_AARCH64 *Ctx = SystemContext.SystemContextAArch64;

  if (mGuardArmed && Ctx != NULL) {
    UINTN Elr = (UINTN)Ctx->ELR;
    if (InterruptType == EXCEPT_AARCH64_SYNCHRONOUS_EXCEPTIONS &&
        Elr == mGuardFaultPc) {
      mGuardFaulted = TRUE;
      mGuardEsr     = Ctx->ESR;
      mGuardFar     = (Ctx->FAR != 0ULL) ? Ctx->FAR : mGuardAddr;
      Ctx->ELR      = (UINT64)mGuardResumePc;
      return;
    }
    if (InterruptType == EXCEPT_AARCH64_SERROR &&
        Elr >= mGuardFaultPc && Elr <= mGuardEndPc) {
      mGuardFaulted = TRUE;
      mGuardEsr     = Ctx->ESR;
      mGuardFar     = (Ctx->FAR != 0ULL) ? Ctx->FAR : mGuardAddr;
      Ctx->ELR      = (UINT64)mGuardEndPc;
      return;
    }
  }

  // Unexpected exception outside guarded instruction: halt safely.
  CpuDeadLoop ();
}

STATIC
VOID
GuardMmioBegin (
  VOID
  )
{
  EFI_STATUS St;

  mGuardCpu              = NULL;
  mGuardSyncRegistered   = FALSE;
  mGuardSerrorRegistered = FALSE;
  mGuardArmed            = FALSE;
  mGuardFaulted          = FALSE;

  St = gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&mGuardCpu);
  if (EFI_ERROR (St) || mGuardCpu == NULL || mGuardCpu->RegisterInterruptHandler == NULL) {
    mGuardCpu = NULL;
    return;
  }

  St = mGuardCpu->RegisterInterruptHandler (
                    mGuardCpu,
                    EXCEPT_AARCH64_SYNCHRONOUS_EXCEPTIONS,
                    HaotianExceptionHandler
                    );
  if (!EFI_ERROR (St)) {
    mGuardSyncRegistered = TRUE;
  }

  St = mGuardCpu->RegisterInterruptHandler (
                    mGuardCpu,
                    EXCEPT_AARCH64_SERROR,
                    HaotianExceptionHandler
                    );
  if (!EFI_ERROR (St)) {
    mGuardSerrorRegistered = TRUE;
  }
}

STATIC
VOID
GuardMmioEnd (
  VOID
  )
{
  mGuardArmed = FALSE;
  if (mGuardCpu != NULL && mGuardCpu->RegisterInterruptHandler != NULL) {
    if (mGuardSerrorRegistered) {
      mGuardCpu->RegisterInterruptHandler (
                   mGuardCpu,
                   EXCEPT_AARCH64_SERROR,
                   NULL
                   );
    }
    if (mGuardSyncRegistered) {
      mGuardCpu->RegisterInterruptHandler (
                   mGuardCpu,
                   EXCEPT_AARCH64_SYNCHRONOUS_EXCEPTIONS,
                   NULL
                   );
    }
  }
  mGuardSerrorRegistered = FALSE;
  mGuardSyncRegistered   = FALSE;
  mGuardCpu              = NULL;
}

STATIC
BOOLEAN
GuardedMmioRead32 (
  IN  UINT64  Addr,
  OUT UINT32  *OutVal
  )
{
  UINT32 Val = 0;

#if defined (__aarch64__)
  if (mGuardSyncRegistered) {
    UINT64 Daif = 0;
    UINT64 Isr  = 0;
    __asm__ __volatile__ ("mrs %0, isr_el1" : "=r" (Isr));
    // Only unmask DAIF.A when we own SError AND no pre-existing SError is pending.
    UINT64 UnmaskSerror = (mGuardSerrorRegistered && ((Isr & BIT8) == 0ULL)) ? 1ULL : 0ULL;

    mGuardFaulted = FALSE;
    mGuardAddr    = Addr;
    mGuardEsr     = 0;
    mGuardFar     = 0;
    mGuardArmed   = TRUE;
    __asm__ __volatile__ (
      "mrs %0, daif\n"
      "msr daifset, #3\n"
      "adr x9, 1f\n"
      "str x9, [%2]\n"
      "adr x9, 2f\n"
      "str x9, [%3]\n"
      "adr x9, 3f\n"
      "str x9, [%4]\n"
      "dsb sy\n"
      "isb\n"
      "cbz %5, 1f\n"
      "msr daifclr, #4\n"
      "isb\n"
      "1: ldr %w1, [%6]\n"
      "2: dsb sy\n"
      "isb\n"
      "3: msr daif, %0\n"
      "isb\n"
      : "=&r" (Daif), "+&r" (Val)
      : "r" (&mGuardFaultPc), "r" (&mGuardResumePc), "r" (&mGuardEndPc),
        "r" (UnmaskSerror), "r" ((UINTN)Addr)
      : "x9", "memory"
      );
    mGuardArmed = FALSE;
    if (mGuardFaulted) {
      *OutVal = 0xFFFFFFFFU;
      return FALSE;
    }
    *OutVal = Val;
    return TRUE;
  }
#endif

  Val     = MmioRead32 ((UINTN)Addr);
  *OutVal = Val;
  return TRUE;
}

STATIC
BOOLEAN
GuardedMmioWrite32 (
  IN UINT64 Addr,
  IN UINT32 Val
  )
{
#if defined (__aarch64__)
  if (mGuardSyncRegistered) {
    UINT64 Daif = 0;
    UINT64 Isr  = 0;
    __asm__ __volatile__ ("mrs %0, isr_el1" : "=r" (Isr));
    UINT64 UnmaskSerror = (mGuardSerrorRegistered && ((Isr & BIT8) == 0ULL)) ? 1ULL : 0ULL;

    mGuardFaulted = FALSE;
    mGuardAddr    = Addr;
    mGuardEsr     = 0;
    mGuardFar     = 0;
    mGuardArmed   = TRUE;
    __asm__ __volatile__ (
      "mrs %0, daif\n"
      "msr daifset, #3\n"
      "adr x9, 1f\n"
      "str x9, [%1]\n"
      "adr x9, 2f\n"
      "str x9, [%2]\n"
      "adr x9, 3f\n"
      "str x9, [%3]\n"
      "dsb sy\n"
      "isb\n"
      "cbz %4, 1f\n"
      "msr daifclr, #4\n"
      "isb\n"
      "1: str %w5, [%6]\n"
      "2: dsb sy\n"
      "isb\n"
      "3: msr daif, %0\n"
      "isb\n"
      : "=&r" (Daif)
      : "r" (&mGuardFaultPc), "r" (&mGuardResumePc), "r" (&mGuardEndPc),
        "r" (UnmaskSerror), "r" (Val), "r" ((UINTN)Addr)
      : "x9", "memory"
      );
    mGuardArmed = FALSE;
    return !mGuardFaulted;
  }
#endif

  MmioWrite32 ((UINTN)Addr, Val);
  return TRUE;
}

STATIC
VOID
RecordSmmuFault (
  IN OUT HAOTIAN_PCIE_DIAG *Diag,
  IN     UINT32             Step
  )
{
  if (Diag->SmmuFaultStep == 0U) {
    Diag->SmmuFaultStep = Step;
    Diag->SmmuFaultEsr  = (UINT32)mGuardEsr;
    Diag->SmmuFaultFar  = mGuardFar;
  }
}

STATIC
VOID
RecordSmmuMismatch (
  IN OUT HAOTIAN_PCIE_DIAG *Diag,
  IN     UINT32             Step,
  IN     UINT32             EsrFallback,
  IN     UINT64             FarFallback
  )
{
  if (Diag->SmmuFaultStep == 0U) {
    Diag->SmmuFaultStep = Step;
    Diag->SmmuFaultEsr  = mGuardFaulted ? (UINT32)mGuardEsr : EsrFallback;
    Diag->SmmuFaultFar  = mGuardFaulted ? mGuardFar : FarFallback;
  }
}

// Persist HAOTIAN_PCIE_DIAG to \EFI\Haotian\pciediag.txt on the FAT32 ESP
// at ReadyToBoot so diagnostics survive cold resets out of OS boot failures.
STATIC
VOID
EFIAPI
WritePcieDiagToEspCallback (
  IN EFI_EVENT Event,
  IN VOID      *Context
  )
{
  EFI_STATUS                       Status;
  EFI_HANDLE                       *Handles = NULL;
  UINTN                            HandleCount = 0;
  CHAR8                            Buf[768];
  UINTN                            BufLen;

  (VOID)Event;
  (VOID)Context;

  if (mEspDiagWritten) {
    return;
  }

  BufLen = AsciiSPrint (
             Buf,
             sizeof (Buf),
             "HaotianPcieInitDxe v4\r\n"
             "Stage=%u Flags=0x%08x AcpiInstalled=%u\r\n"
             "QmpErrMask=0x%08x VrmErrMask=0x%08x\r\n"
             "CoreGdscCfg=0x%08x PhyGdscCfg=0x%08x CbcrFailMask=0x%08x\r\n"
             "PhyStatus=0x%08x LtssmState=0x%08x\r\n"
             "RcVenDev=0x%08x EpVenDev=0x%08x EpBar0=0x%08x EpCmd=0x%08x EpMhiVer=0x%08x\r\n"
             "SmmuIdr0=0x%08x SmmuIdr1=0x%08x SmmuEmulated=%u SmmuBypassCb=%u\r\n"
             "SmmuSlot0=0x%x SmmuSlot1=0x%x SmmuFaultStep=%u SmmuFaultEsr=0x%08x SmmuFaultFar=0x%016lx\r\n",
             mSavedPcieDiag.Stage,
             mSavedPcieDiag.Flags,
             mSavedPcieDiag.AcpiInstalled,
             mSavedPcieDiag.QmpErrMask,
             mSavedPcieDiag.VrmErrMask,
             mSavedPcieDiag.CoreGdscCfg,
             mSavedPcieDiag.PhyGdscCfg,
             mSavedPcieDiag.CbcrFailMask,
             mSavedPcieDiag.PhyStatus,
             mSavedPcieDiag.LtssmState,
             mSavedPcieDiag.RcVenDev,
             mSavedPcieDiag.EpVenDev,
             mSavedPcieDiag.EpBar0,
             mSavedPcieDiag.EpCmd,
             mSavedPcieDiag.EpMhiVer,
             mSavedPcieDiag.SmmuIdr0,
             mSavedPcieDiag.SmmuIdr1,
             mSavedPcieDiag.SmmuEmulated,
             mSavedPcieDiag.SmmuBypassCb,
             mSavedPcieDiag.SmmuSlot0,
             mSavedPcieDiag.SmmuSlot1,
             mSavedPcieDiag.SmmuFaultStep,
             mSavedPcieDiag.SmmuFaultEsr,
             mSavedPcieDiag.SmmuFaultFar
             );

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiSimpleFileSystemProtocolGuid,
                  NULL,
                  &HandleCount,
                  &Handles
                  );
  if (EFI_ERROR (Status) || Handles == NULL) {
    return;
  }

  for (UINTN i = 0; i < HandleCount; i++) {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *Fs   = NULL;
    EFI_FILE_PROTOCOL               *Root = NULL;
    EFI_FILE_PROTOCOL               *Probe = NULL;
    EFI_FILE_PROTOCOL               *Dir  = NULL;
    EFI_FILE_PROTOCOL               *File = NULL;

    Status = gBS->HandleProtocol (Handles[i], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);
    if (EFI_ERROR (Status) || Fs == NULL) {
      continue;
    }
    if (EFI_ERROR (Fs->OpenVolume (Fs, &Root)) || Root == NULL) {
      continue;
    }

    // Target the Windows ESP volume containing bootmgfw.efi
    Status = Root->Open (Root, &Probe, L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi", EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR (Status) || Probe == NULL) {
      Root->Close (Root);
      continue;
    }
    Probe->Close (Probe);

    Status = Root->Open (
                     Root,
                     &Dir,
                     L"\\EFI\\Haotian",
                     EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                     EFI_FILE_DIRECTORY
                     );
    if (!EFI_ERROR (Status) && Dir != NULL) {
      if (!EFI_ERROR (Dir->Open (Dir, &File, L"pciediag.txt", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0)) && File != NULL) {
        File->Delete (File);
        File = NULL;
      }
      Status = Dir->Open (
                      Dir,
                      &File,
                      L"pciediag.txt",
                      EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                      0
                      );
      if (!EFI_ERROR (Status) && File != NULL) {
        UINTN WriteSz = BufLen;
        File->Write (File, &WriteSz, Buf);
        File->Flush (File);
        File->Close (File);
        mEspDiagWritten = TRUE;
      }
      Dir->Close (Dir);
    }

    Root->Close (Root);
    if (mEspDiagWritten) {
      break;
    }
  }

  gBS->FreePool (Handles);
}

// Draw a 16x16 colored stage progress square at top-left of the UEFI GOP framebuffer
// (BGRX32) and flush ramoops diagnostic struct so any hang/fault is immediately visible.
STATIC
VOID
MarkStageBox (
  IN CONST HAOTIAN_PCIE_DIAG *Diag,
  IN UINT32                   X0,
  IN UINT32                   Y0,
  IN UINT32                   Size,
  IN UINT32                   ColorBgrx
  )
{
  UINT32 *Fb = (UINT32 *)(UINTN)HAOTIAN_FB_BASE;

  for (UINT32 dy = 0; dy < Size; dy++) {
    UINT32 *Row = Fb + (UINTN)(Y0 + dy) * HAOTIAN_FB_WIDTH + X0;
    for (UINT32 dx = 0; dx < Size; dx++) {
      Row[dx] = ColorBgrx;
    }
  }
  WriteBackDataCacheRange (Fb + (UINTN)Y0 * HAOTIAN_FB_WIDTH, (UINTN)Size * HAOTIAN_FB_WIDTH * 4U);

  VOID *Dst = (VOID *)(UINTN)(HAOTIAN_RAMOOPS_BASE + HAOTIAN_RAMOOPS_PCIE_OFF);
  CopyMem (Dst, Diag, sizeof (*Diag));
  WriteBackInvalidateDataCacheRange (Dst, sizeof (*Diag));
}

STATIC
VOID
MarkStage (
  IN CONST HAOTIAN_PCIE_DIAG *Diag,
  IN UINT32                   StageIdx,
  IN UINT32                   ColorBgrx
  )
{
  MarkStageBox (Diag, 60U + StageIdx * 28U, 120U, 20U, ColorBgrx);
}

STATIC
VOID
MarkSubStage (
  IN CONST HAOTIAN_PCIE_DIAG *Diag,
  IN UINT32                   SubIdx,
  IN UINT32                   ColorBgrx
  )
{
  MarkStageBox (Diag, 60U + SubIdx * 20U, 148U, 14U, ColorBgrx);
}

STATIC
VOID
TlmmConfigPin (
  IN UINT32  Pin,
  IN UINT32  CtlCfg,
  IN BOOLEAN SetOutput,
  IN BOOLEAN OutHigh
  )
{
  UINT32 Val;

  if (SetOutput) {
    MmioWrite32 (TLMM_PIN_IO (Pin), OutHigh ? TLMM_IO_OUT : 0U);
  }
  Val = MmioRead32 (TLMM_PIN_CTL (Pin));
  if ((Val & (1U << 11)) != 0U) {
    Val |= (1U << 12);
  }
  Val = (Val & ~0x03FFU) | (CtlCfg & 0x03FFU);
  MmioWrite32 (TLMM_PIN_CTL (Pin), Val);
  if (SetOutput) {
    MmioWrite32 (TLMM_PIN_IO (Pin), OutHigh ? TLMM_IO_OUT : 0U);
  }
}

// IRQ-safe APPS RSC DRV2 TCS 3 write: masks TCS 3 IRQ enable & disables CPU IRQs
// across the ~20us poll so UEFI's live RpmhDxe ISR is never triggered unexpectedly.
STATIC
BOOLEAN
RpmhWriteSingle (
  IN UINT32 Addr,
  IN UINT32 Data
  )
{
  UINT32  Tcs = RSC_ACTIVE_TCS_ID;
  UINT32  Timeout;
  BOOLEAN IrqWasOn;
  UINT32  SavedIrqEn;
  BOOLEAN Ok = FALSE;

  IrqWasOn = ArmGetInterruptState ();
  ArmDisableInterrupts ();

  for (Timeout = 0; Timeout < 2000U; Timeout++) {
    if ((MmioRead32 (APPS_RSC_DRV2_BASE + RSC_TCS_STATUS (Tcs)) & 1U) != 0U) {
      break;
    }
    MicroSecondDelay (2);
  }
  if (Timeout >= 2000U) {
    goto OutRestoreIrq;
  }

  SavedIrqEn = MmioRead32 (APPS_RSC_DRV2_BASE + RSC_DRV_IRQ_ENABLE);
  MmioWrite32 (APPS_RSC_DRV2_BASE + RSC_DRV_IRQ_ENABLE, SavedIrqEn & ~(1U << Tcs));
  MmioWrite32 (APPS_RSC_DRV2_BASE + RSC_DRV_IRQ_CLEAR,  (1U << Tcs));

  MmioWrite32 (APPS_RSC_DRV2_BASE + RSC_TCS_CMD_ENABLE (Tcs), 0U);
  MmioWrite32 (APPS_RSC_DRV2_BASE + RSC_TCS_CONTROL (Tcs),    RSC_CTL_AMC_MODE_EN);
  MmioWrite32 (APPS_RSC_DRV2_BASE + RSC_TCS_WAIT_CMPL (Tcs),  1U);
  MmioWrite32 (APPS_RSC_DRV2_BASE + RSC_TCS_CMD_MSGID (Tcs, 0), RSC_MSGID_WRITE_RESP_8B);
  MmioWrite32 (APPS_RSC_DRV2_BASE + RSC_TCS_CMD_ADDR (Tcs, 0),  Addr);
  MmioWrite32 (APPS_RSC_DRV2_BASE + RSC_TCS_CMD_DATA (Tcs, 0),  Data);
  MmioWrite32 (APPS_RSC_DRV2_BASE + RSC_TCS_CMD_ENABLE (Tcs),   1U);

  MmioWrite32 (APPS_RSC_DRV2_BASE + RSC_TCS_CONTROL (Tcs), RSC_CTL_AMC_MODE_EN);
  MmioWrite32 (APPS_RSC_DRV2_BASE + RSC_TCS_CONTROL (Tcs), RSC_CTL_AMC_MODE_EN | RSC_CTL_AMC_MODE_TRIG);

  for (Timeout = 0; Timeout < 5000U; Timeout++) {
    if ((MmioRead32 (APPS_RSC_DRV2_BASE + RSC_TCS_STATUS (Tcs)) & 1U) != 0U) {
      Ok = TRUE;
      break;
    }
    MicroSecondDelay (2);
  }

  MmioWrite32 (APPS_RSC_DRV2_BASE + RSC_DRV_IRQ_CLEAR,  (1U << Tcs));
  MmioWrite32 (APPS_RSC_DRV2_BASE + RSC_DRV_IRQ_ENABLE, SavedIrqEn);

OutRestoreIrq:
  if (IrqWasOn) {
    ArmEnableInterrupts ();
  }
  return Ok;
}

STATIC
BOOLEAN
RpmhEnableRail (
  IN UINT32  VrmBase,
  IN UINT32  MilliVolts,
  IN BOOLEAN SetLdoHpm
  )
{
  BOOLEAN Ok = TRUE;
  if (!RpmhWriteSingle (VrmBase + 0U, MilliVolts)) {
    Ok = FALSE;
  }
  if (SetLdoHpm) {
    if (!RpmhWriteSingle (VrmBase + 8U, 7U)) {
      Ok = FALSE;
    }
  }
  if (!RpmhWriteSingle (VrmBase + 4U, 1U)) {
    Ok = FALSE;
  }
  return Ok;
}

STATIC
VOID
AossQmpKick (
  VOID
  )
{
  MmioWrite32 (IPCC_MPROC_BASE + IPCC_REG_SEND_ID, 0U);
}

STATIC
BOOLEAN
AossQmpSendString (
  IN UINT32       MboxOff,
  IN UINT32       MboxSize,
  IN CONST CHAR8 *Msg
  )
{
  UINT8  Buf[64];
  UINTN  Len;
  UINT32 PadLen;
  UINT32 i;
  UINT32 Timeout;

  Len = AsciiStrLen (Msg);
  if (Len == 0 || Len >= sizeof (Buf) || MboxSize < 64U) {
    return FALSE;
  }
  ZeroMem (Buf, sizeof (Buf));
  CopyMem (Buf, Msg, Len);
  PadLen = (UINT32)((Len + 1U + 3U) & ~3U);
  if (PadLen > 64U) {
    PadLen = 64U;
  }

  for (Timeout = 0; Timeout < 200U; Timeout++) {
    if (MmioRead32 (AOSS_QMP_BASE + MboxOff) == 0U) {
      break;
    }
    MicroSecondDelay (50);
  }
  if (Timeout >= 200U) {
    return FALSE;
  }

  for (i = 0; i < PadLen; i += 4U) {
    UINT32 Word = (UINT32)Buf[i] |
                  ((UINT32)Buf[i + 1U] << 8) |
                  ((UINT32)Buf[i + 2U] << 16) |
                  ((UINT32)Buf[i + 3U] << 24);
    MmioWrite32 (AOSS_QMP_BASE + MboxOff + 4U + i, Word);
  }
  MemoryFence ();
  MmioWrite32 (AOSS_QMP_BASE + MboxOff, PadLen);
  MemoryFence ();
  AossQmpKick ();

  for (Timeout = 0; Timeout < 200U; Timeout++) {
    if (MmioRead32 (AOSS_QMP_BASE + MboxOff) == 0U) {
      return TRUE;
    }
    MicroSecondDelay (50);
  }
  return FALSE;
}

STATIC
UINT32
AossQmpInitWlanPdc (
  VOID
  )
{
  STATIC CONST CHAR8 *CONST kPdcMsgs[] = {
    "{class: wlan_pdc, ss: rf, res: s5f.m, enable: 1}",
    "{class: wlan_pdc, ss: rf, res: s5f.v, enable: 1}",
    "{class: wlan_pdc, ss: rf, res: s5f.v, upval: 876}",
    "{class: wlan_pdc, ss: rf, res: s5f.v, dwnval: 876}"
  };

  BOOLEAN IrqWasOn = ArmGetInterruptState ();
  UINT32  ErrMask  = 0U;

  ArmDisableInterrupts ();

  UINT32 Magic = MmioRead32 (AOSS_QMP_BASE + QMP_DESC_MAGIC);
  UINT32 Ver   = MmioRead32 (AOSS_QMP_BASE + QMP_DESC_VERSION);
  if (Magic != QMP_MAGIC || Ver != 1U) {
    ErrMask = BIT0;
    goto Out;
  }

  UINT32 MboxOff  = MmioRead32 (AOSS_QMP_BASE + QMP_DESC_MCORE_MBOX_OFFSET);
  UINT32 MboxSize = MmioRead32 (AOSS_QMP_BASE + QMP_DESC_MCORE_MBOX_SIZE);
  if (MboxSize < 64U || MboxOff + MboxSize > 0x400U) {
    ErrMask = BIT1;
    goto Out;
  }

  if (MmioRead32 (AOSS_QMP_BASE + QMP_DESC_MCORE_CH_STATE_ACK) != QMP_STATE_UP ||
      MmioRead32 (AOSS_QMP_BASE + QMP_DESC_UCORE_CH_STATE) != QMP_STATE_UP) {
    UINT32 Timeout;
    UINT32 ULink = MmioRead32 (AOSS_QMP_BASE + QMP_DESC_UCORE_LINK_STATE);
    MmioWrite32 (AOSS_QMP_BASE + QMP_DESC_UCORE_LINK_STATE_ACK, ULink);
    MmioWrite32 (AOSS_QMP_BASE + QMP_DESC_MCORE_LINK_STATE, QMP_STATE_UP);
    AossQmpKick ();

    for (Timeout = 0; Timeout < 200U; Timeout++) {
      if (MmioRead32 (AOSS_QMP_BASE + QMP_DESC_MCORE_LINK_STATE_ACK) == QMP_STATE_UP) {
        break;
      }
      MicroSecondDelay (50);
    }
    if (Timeout >= 200U) {
      ErrMask = BIT2;
      goto Out;
    }

    MmioWrite32 (AOSS_QMP_BASE + QMP_DESC_MCORE_CH_STATE, QMP_STATE_UP);
    AossQmpKick ();

    for (Timeout = 0; Timeout < 200U; Timeout++) {
      if (MmioRead32 (AOSS_QMP_BASE + QMP_DESC_MCORE_CH_STATE_ACK) == QMP_STATE_UP &&
          MmioRead32 (AOSS_QMP_BASE + QMP_DESC_UCORE_CH_STATE) == QMP_STATE_UP) {
        break;
      }
      MicroSecondDelay (50);
    }
    if (Timeout >= 200U) {
      ErrMask = BIT3;
      goto Out;
    }

    MmioWrite32 (AOSS_QMP_BASE + QMP_DESC_UCORE_CH_STATE_ACK, QMP_STATE_UP);
    AossQmpKick ();
  }

  for (UINTN i = 0; i < ARRAY_SIZE (kPdcMsgs); i++) {
    if (!AossQmpSendString (MboxOff, MboxSize, kPdcMsgs[i])) {
      ErrMask |= (1U << (4U + i));
    }
  }

Out:
  // Drain any pending AOP IPCC recv signal so IPCCDxe's ISR does not see a stray event
  (VOID)MmioRead32 (IPCC_MPROC_BASE + IPCC_REG_RECV_ID);
  if (IrqWasOn) {
    ArmEnableInterrupts ();
  }
  return ErrMask;
}

STATIC
VOID
GccUpdateRcg (
  IN UINT32 CmdRcgrOff,
  IN UINT32 CfgVal
  )
{
  UINT32 Timeout;
  MmioWrite32 (GCC_BASE + CmdRcgrOff + 4U, CfgVal);
  MmioOr32 (GCC_BASE + CmdRcgrOff, BIT0);
  for (Timeout = 0; Timeout < 500U; Timeout++) {
    if ((MmioRead32 (GCC_BASE + CmdRcgrOff) & BIT0) == 0U) {
      break;
    }
    MicroSecondDelay (10);
  }
}

STATIC
BOOLEAN
GccEnableGdsc (
  IN UINT32  VoteBit,
  IN UINT32  CfgGdscrOff,
  OUT UINT32 *OutCfg
  )
{
  UINT32 Timeout;
  MmioAnd32 (GCC_BASE + GCC_GDSC_VOTE, ~VoteBit);
  for (Timeout = 0; Timeout < 1000U; Timeout++) {
    UINT32 Val = MmioRead32 (GCC_BASE + CfgGdscrOff);
    if ((Val & BIT16) != 0U) {
      *OutCfg = Val;
      return TRUE;
    }
    MicroSecondDelay (20);
  }
  *OutCfg = MmioRead32 (GCC_BASE + CfgGdscrOff);
  return FALSE;
}

STATIC
BOOLEAN
GccWaitCbcrOn (
  IN UINT32 CbcrOff
  )
{
  UINT32 Val = MmioRead32 (GCC_BASE + CbcrOff);

  // Match Linux drivers/clk/qcom/clk-branch.c (clk_branch2_in_hwcg_mode):
  // HW_CTL (BIT1) means hardware dynamically gates CLK_OFF based on bus traffic.
  if ((Val & BIT1) != 0U) {
    MicroSecondDelay (10);
    return TRUE;
  }

  for (UINT32 Timeout = 0; Timeout < 500U; Timeout++) {
    if ((MmioRead32 (GCC_BASE + CbcrOff) & BIT31) == 0U) {
      return TRUE;
    }
    MicroSecondDelay (10);
  }
  return FALSE;
}

// Matches stock SM8750 pci-msm-drv.ko (init_module+0x188: crc8_populate_msb(tbl, 0x07),
// msm_pcie_enable_link+0xb200: crc8(tbl, &cpu_to_be16(bdf), 2, 0)) and upstream pcie-qcom.c.
STATIC
UINT8
QcomPcieCrc8 (
  IN UINT16 Bdf
  )
{
  UINT8 Bytes[2] = { (UINT8)(Bdf >> 8), (UINT8)(Bdf & 0xFFU) };
  UINT8 Crc = 0x00U;
  for (UINTN i = 0; i < 2U; i++) {
    Crc ^= Bytes[i];
    for (UINTN b = 0; b < 8U; b++) {
      if ((Crc & 0x80U) != 0U) {
        Crc = (UINT8)((Crc << 1) ^ 0x07U);
      } else {
        Crc <<= 1;
      }
    }
  }
  return Crc;
}

STATIC
VOID
ProgramAtuOutbound (
  IN UINT32 RegionIdx,
  IN UINT32 Ctrl1,
  IN UINT32 Ctrl2,
  IN UINT64 CpuBase,
  IN UINT64 CpuLimit,
  IN UINT64 PciTarget
  )
{
  UINT64 Base = PCIE0_ATU_BASE + (UINT64)RegionIdx * ATU_REGION_STRIDE;

  // Match SM8750 stock pci-msm-drv.ko msm_pcie_cfg_bdf: disable CTRL2 first,
  // flush each write via readback, then enable CTRL2.
  MmioWrite32 (Base + ATU_OUTBOUND_CTRL2,      0U);
  (VOID)MmioRead32 (Base + ATU_OUTBOUND_CTRL2);
  MmioWrite32 (Base + ATU_OUTBOUND_CTRL1,      Ctrl1);
  (VOID)MmioRead32 (Base + ATU_OUTBOUND_CTRL1);
  MmioWrite32 (Base + ATU_OUTBOUND_LWR_BASE,   (UINT32)(CpuBase & 0xFFFFFFFFULL));
  (VOID)MmioRead32 (Base + ATU_OUTBOUND_LWR_BASE);
  MmioWrite32 (Base + ATU_OUTBOUND_UPR_BASE,   (UINT32)(CpuBase >> 32));
  (VOID)MmioRead32 (Base + ATU_OUTBOUND_UPR_BASE);
  MmioWrite32 (Base + ATU_OUTBOUND_LIMIT,      (UINT32)(CpuLimit & 0xFFFFFFFFULL));
  (VOID)MmioRead32 (Base + ATU_OUTBOUND_LIMIT);
  MmioWrite32 (Base + ATU_OUTBOUND_LWR_TARGET, (UINT32)(PciTarget & 0xFFFFFFFFULL));
  (VOID)MmioRead32 (Base + ATU_OUTBOUND_LWR_TARGET);
  MmioWrite32 (Base + ATU_OUTBOUND_UPR_TARGET, (UINT32)(PciTarget >> 32));
  (VOID)MmioRead32 (Base + ATU_OUTBOUND_UPR_TARGET);
  MmioWrite32 (Base + ATU_OUTBOUND_CTRL2,      Ctrl2);
  MemoryFence ();

  for (UINT32 t = 0; t < 200U; t++) {
    if ((MmioRead32 (Base + ATU_OUTBOUND_CTRL2) & ATU_ENABLE) != 0U) {
      break;
    }
    MicroSecondDelay (10);
  }
}

// Check whether a context bank is free per HALIOMMUDxe.efi (0x1974..0x1998)
// and ArmSmmuDetachLib (CBAR TYPE==0/2, or TYPE==1 with VMID==0xFF).
STATIC
BOOLEAN
IsSmmuCbarFreeForHal (
  IN UINT32 Cbar
  )
{
  UINT32 Type = (Cbar >> 16) & 3U;
  if (Type == 0U || Type == 2U) {
    return TRUE;
  }
  if (Type == 1U && (Cbar & 0xFFU) == 0xFFU) {
    return TRUE;
  }
  return FALSE;
}

// Bounds-checked, exception-guarded ARM SMMU-500 emulated bypass setup for SM8750
// (qcom,qsmmu-v500). Never writes S2CR_TYPE_BYPASS|0xFF (rejected by Gunyah/QHEE EL2);
// instead claims a free Stage-1 CB using the exact register encodings proven by
// HALIOMMUDxe.efi (CBAR=0x0001F000, CBA2R=VA64, SCTLR=0, S2CR=cb, SMR=BIT31|sid).
STATIC
VOID
ConfigureAppsSmmuPcieBypass (
  IN OUT HAOTIAN_PCIE_DIAG *Diag
  )
{
  UINT32 Idr0 = 0U;
  UINT32 Idr1 = 0U;
  UINT32 Cr0  = 0U;

  // Sub 3: Read SMMU geometry & snapshot all SMR/S2CR rows (read-only)
  MarkSubStage (Diag, 3U, 0x00FFFF00U);
  if (!GuardedMmioRead32 (APPS_SMMU_BASE + SMMU_GR0_IDR0, &Idr0) ||
      !GuardedMmioRead32 (APPS_SMMU_BASE + SMMU_GR0_IDR1, &Idr1) ||
      !GuardedMmioRead32 (APPS_SMMU_BASE + SMMU_GR0_CR0,  &Cr0)) {
    RecordSmmuFault (Diag, 3U);
    MarkSubStage (Diag, 3U, 0x00FF8000U);
    return;
  }
  Diag->SmmuIdr0 = Idr0;
  Diag->SmmuIdr1 = Idr1;

  UINT32  NumSmr    = Idr0 & 0xFFU;
  UINT32  NumCb     = Idr1 & 0xFFU;
  UINT32  NumS2     = (Idr1 >> 16) & 0xFFU;
  UINT32  PageShift = ((Idr1 & BIT31) != 0U) ? 16U : 12U;
  UINT32  NumPages  = 1U << (((Idr1 >> 28) & 0x7U) + 1U);
  BOOLEAN ExIds     = ((Idr0 & BIT8) != 0U) && ((Cr0 & BIT3) != 0U);
  UINT64  Gr1Base   = APPS_SMMU_BASE + (1ULL << PageShift);
  UINT64  CbBase    = APPS_SMMU_BASE + ((UINT64)NumPages << PageShift);
  UINT64  SmmuEnd   = APPS_SMMU_BASE + APPS_SMMU_SIZE;

  if (NumSmr == 0U || NumSmr > 128U || NumCb == 0U || NumCb > 128U ||
      NumS2 >= NumCb || ExIds || CbBase >= SmmuEnd) {
    MarkSubStage (Diag, 3U, 0x00FF8000U);
    return;
  }

  UINT32 Smr[128];
  UINT32 S2cr[128];
  INT32  Slot0 = -1;
  INT32  Slot1 = -1;
  for (UINT32 i = 0; i < NumSmr; i++) {
    if (!GuardedMmioRead32 (APPS_SMMU_BASE + SMMU_GR0_SMR (i),  &Smr[i]) ||
        !GuardedMmioRead32 (APPS_SMMU_BASE + SMMU_GR0_S2CR (i), &S2cr[i])) {
      RecordSmmuFault (Diag, 3U);
      MarkSubStage (Diag, 3U, 0x00FF8000U);
      return;
    }
    if ((Smr[i] & SMMU_SMR_VALID) != 0U) {
      UINT32 Sid  = Smr[i] & 0x7FFFU;
      UINT32 Mask = (Smr[i] >> 16) & 0x7FFFU;
      if (Mask == 0U && Sid == 0x1400U) {
        Slot0 = (INT32)i;
      } else if (Mask == 0U && Sid == 0x1401U) {
        Slot1 = (INT32)i;
      }
    }
  }
  MarkSubStage (Diag, 3U, 0x0000FF00U);

  // Sub 4: Discover a free Stage-1 context bank top-down (read-only).
  // Require IsSmmuCbarFreeForHal(Cbar) BEFORE touching BankAddr so we never
  // read or claim a TZ/hypervisor-owned context bank.
  MarkSubStage (Diag, 4U, 0x00FFFF00U);
  Diag->SmmuEmulated = 1U;
  INT32  BypassCb = -1;
  UINT32 OrigCbar = 0U;
  for (UINT32 Pass = 0; Pass < 2U && BypassCb < 0; Pass++) {
    for (INT32 cb = (INT32)NumCb - 1; cb >= (INT32)NumS2; cb--) {
      UINT64 BankAddr = CbBase + ((UINT64)cb << PageShift);
      if (BankAddr + 0x1000ULL > SmmuEnd) {
        continue;
      }
      BOOLEAN Ref = FALSE;
      for (UINT32 i = 0; i < NumSmr; i++) {
        if ((Smr[i] & SMMU_SMR_VALID) != 0U &&
            ((S2cr[i] >> SMMU_S2CR_TYPE_SHIFT) & 3U) == SMMU_S2CR_TYPE_TRANS &&
            (S2cr[i] & 0xFFU) == (UINT32)cb) {
          Ref = TRUE;
          break;
        }
      }
      if (Ref) {
        continue;
      }
      UINT32 Cbar  = 0U;
      UINT32 Sctlr = 0U;
      UINT32 Fsr   = 0U;
      if (!GuardedMmioRead32 (Gr1Base + SMMU_GR1_CBAR (cb), &Cbar)) {
        RecordSmmuFault (Diag, 4U);
        continue;
      }
      if (!IsSmmuCbarFreeForHal (Cbar)) {
        continue;
      }
      if (!GuardedMmioRead32 (BankAddr + SMMU_CB_SCTLR, &Sctlr) ||
          !GuardedMmioRead32 (BankAddr + SMMU_CB_FSR,   &Fsr)) {
        RecordSmmuFault (Diag, 4U);
        continue;
      }
      if ((Sctlr & 1U) != 0U) {
        continue;
      }
      if (Pass == 0U && (Fsr & SMMU_CB_FSR_FAULT_MASK) != 0U) {
        continue;
      }
      BypassCb = cb;
      OrigCbar = Cbar;
      break;
    }
  }
  if (BypassCb < 0) {
    MarkSubStage (Diag, 4U, 0x00FF8000U);
    return;
  }
  Diag->SmmuBypassCb = (UINT32)BypassCb;
  MarkSubStage (Diag, 4U, 0x0000FF00U);

  // Sub 5: Program owned disabled Stage-1 bypass CB in exact architectural and
  // HALIOMMUDxe.efi (0x1a60..0x1b18) order:
  //   1) SCTLR = 0
  //   2) GR1_CBAR  = (OrigCbar & ~0x3F0FF) | 0x1F000 (preserves IRPTNDX/upper bits)
  //   3) GR1_CBA2R = OrigCba2r | VA64 (switches CB to AArch64 Stage-1 format)
  //   4) Clear AArch64 CB registers (TCR2, TCR, TTBR0/1, SCTLR) and sticky FSR
  MarkSubStage (Diag, 5U, 0x00FFFF00U);
  UINT64 BankAddr  = CbBase + ((UINT64)BypassCb << PageShift);
  UINT32 OrigCba2r = 0U;
  UINT32 FsrVal    = 0U;
  if (!GuardedMmioRead32 (Gr1Base + SMMU_GR1_CBA2R (BypassCb), &OrigCba2r)) {
    RecordSmmuFault (Diag, 5U);
    MarkSubStage (Diag, 5U, 0x00FF8000U);
    return;
  }
  UINT32 NewCbar  = (OrigCbar & ~0x0003F0FFU) | SMMU_CBAR_HAL_S1_BYPASS;
  UINT32 NewCba2r = OrigCba2r | SMMU_CBA2R_VA64;
  if (!GuardedMmioWrite32 (BankAddr + SMMU_CB_SCTLR,            0U) ||
      !GuardedMmioWrite32 (Gr1Base + SMMU_GR1_CBAR (BypassCb),  NewCbar) ||
      !GuardedMmioWrite32 (Gr1Base + SMMU_GR1_CBA2R (BypassCb), NewCba2r)) {
    RecordSmmuFault (Diag, 5U);
    MarkSubStage (Diag, 5U, 0x00FF8000U);
    return;
  }
  MemoryFence ();

  if (!GuardedMmioWrite32 (BankAddr + SMMU_CB_TCR2,     0U) ||
      !GuardedMmioWrite32 (BankAddr + SMMU_CB_TCR,      0U) ||
      !GuardedMmioWrite32 (BankAddr + SMMU_CB_TTBR0_LO, 0U) ||
      !GuardedMmioWrite32 (BankAddr + SMMU_CB_TTBR0_HI, 0U) ||
      !GuardedMmioWrite32 (BankAddr + SMMU_CB_TTBR1_LO, 0U) ||
      !GuardedMmioWrite32 (BankAddr + SMMU_CB_TTBR1_HI, 0U) ||
      !GuardedMmioWrite32 (BankAddr + SMMU_CB_SCTLR,    0U)) {
    RecordSmmuFault (Diag, 5U);
    MarkSubStage (Diag, 5U, 0x00FF8000U);
    return;
  }
  if (GuardedMmioRead32 (BankAddr + SMMU_CB_FSR, &FsrVal) &&
      (FsrVal & SMMU_CB_FSR_FAULT_MASK) != 0U) {
    (VOID)GuardedMmioWrite32 (BankAddr + SMMU_CB_FSR, FsrVal & SMMU_CB_FSR_FAULT_MASK);
  }
  MemoryFence ();

  UINT32 RdSctlr = 1U;
  UINT32 RdCba2r = 0U;
  UINT32 RdCbar  = 0U;
  UINT32 RdFsr   = SMMU_CB_FSR_FAULT_MASK;
  if (!GuardedMmioRead32 (BankAddr + SMMU_CB_SCTLR,            &RdSctlr) ||
      !GuardedMmioRead32 (Gr1Base + SMMU_GR1_CBA2R (BypassCb), &RdCba2r) ||
      !GuardedMmioRead32 (Gr1Base + SMMU_GR1_CBAR (BypassCb),  &RdCbar) ||
      !GuardedMmioRead32 (BankAddr + SMMU_CB_FSR,              &RdFsr) ||
      (RdSctlr & 1U) != 0U ||
      (RdCba2r & SMMU_CBA2R_VA64) == 0U ||
      (RdCbar & 0x0003F0FFU) != SMMU_CBAR_HAL_S1_BYPASS ||
      (RdFsr & SMMU_CB_FSR_FAULT_MASK) != 0U) {
    RecordSmmuMismatch (
      Diag,
      5U,
      RdCbar,
      ((UINT64)RdFsr << 32) | ((UINT64)(RdCba2r & 0xFFFFU) << 16) | (RdSctlr & 0xFFFFU)
      );
    MarkSubStage (Diag, 5U, 0x00FF8000U);
    return;
  }
  MarkSubStage (Diag, 5U, 0x0000FF00U);

  // Sub 6: Bounded context-bank TLB invalidate & sync (matches HALIOMMUDxe 0x2430..0x2484)
  MarkSubStage (Diag, 6U, 0x00FFFF00U);
  if (!GuardedMmioWrite32 (BankAddr + SMMU_CB_S1_TLBIALL, 0U) ||
      !GuardedMmioWrite32 (BankAddr + SMMU_CB_TLBSYNC,    0U)) {
    RecordSmmuFault (Diag, 6U);
    MarkSubStage (Diag, 6U, 0x00FF8000U);
    return;
  }
  BOOLEAN TlbSynced = FALSE;
  for (UINT32 t = 0; t < 2000U; t++) {
    UINT32 St = 1U;
    if (!GuardedMmioRead32 (BankAddr + SMMU_CB_TLBSTATUS, &St)) {
      RecordSmmuFault (Diag, 6U);
      break;
    }
    if ((St & 1U) == 0U) {
      TlbSynced = TRUE;
      break;
    }
    MicroSecondDelay (5);
  }
  MarkSubStage (Diag, 6U, TlbSynced ? 0x0000FF00U : 0x00FF8000U);

  // Sub 7: Install SMR + S2CR routes for PCIe0 RC (0x1400) and Peach v2 EP (0x1401).
  // Scan top-down from NumSmr - 2 (staying away from HALIOMMUDxe's bottom-up scan
  // and skipping the last slot per HALIOMMUDxe 0x1b98), preferring completely zero rows.
  MarkSubStage (Diag, 7U, 0x00FFFF00U);
  UINT32  TargetS2cr    = (SMMU_S2CR_TYPE_TRANS << SMMU_S2CR_TYPE_SHIFT) | ((UINT32)BypassCb & 0xFFU);
  UINT32  TargetSids[2] = { 0x1400U, 0x1401U };
  INT32  *Slots[2]      = { &Slot0, &Slot1 };
  INT32   MaxScanSlot   = (NumSmr > 1U) ? ((INT32)NumSmr - 2) : 0;
  BOOLEAN AllRoutesOk   = TRUE;

  for (UINTN k = 0; k < 2U; k++) {
    INT32 s = *Slots[k];
    if (s < 0) {
      for (UINT32 Pass = 0; Pass < 2U && s < 0; Pass++) {
        for (INT32 i = MaxScanSlot; i >= 0; i--) {
          if ((Smr[i] & SMMU_SMR_VALID) != 0U) {
            continue;
          }
          if (Pass == 0U && (Smr[i] != 0U || S2cr[i] != 0U)) {
            continue;
          }
          s = i;
          break;
        }
      }
    }
    if (s < 0) {
      AllRoutesOk = FALSE;
      continue;
    }

    UINT32 NewSmr = SMMU_SMR_VALID | TargetSids[k];
    if (!GuardedMmioWrite32 (APPS_SMMU_BASE + SMMU_GR0_S2CR (s), TargetS2cr)) {
      RecordSmmuFault (Diag, 7U);
      AllRoutesOk = FALSE;
      continue;
    }
    MemoryFence ();
    if (!GuardedMmioWrite32 (APPS_SMMU_BASE + SMMU_GR0_SMR (s), NewSmr)) {
      RecordSmmuFault (Diag, 7U);
      AllRoutesOk = FALSE;
      continue;
    }
    MemoryFence ();

    UINT32 RdSmr  = 0U;
    UINT32 RdS2cr = 0U;
    if (!GuardedMmioRead32 (APPS_SMMU_BASE + SMMU_GR0_SMR (s),  &RdSmr) ||
        !GuardedMmioRead32 (APPS_SMMU_BASE + SMMU_GR0_S2CR (s), &RdS2cr) ||
        RdSmr != NewSmr ||
        (RdS2cr & 0x000300FFU) != TargetS2cr) {
      RecordSmmuMismatch (Diag, 7U, RdS2cr, ((UINT64)RdSmr << 32) | (UINT64)(UINT32)s);
      AllRoutesOk = FALSE;
      continue;
    }
    Smr[s]    = RdSmr;
    S2cr[s]   = RdS2cr;
    *Slots[k] = s;
  }

  Diag->SmmuSlot0 = (UINT32)Slot0;
  Diag->SmmuSlot1 = (UINT32)Slot1;
  MarkSubStage (Diag, 7U, AllRoutesOk ? 0x0000FF00U : 0x00FF8000U);
}

STATIC
BOOLEAN
InstallDynamicPcieAcpi (
  VOID
  )
{
  EFI_ACPI_TABLE_PROTOCOL *AcpiTable = NULL;
  EFI_STATUS               St;
  UINTN                    SsdtKey = 0;

  St = gBS->LocateProtocol (&gEfiAcpiTableProtocolGuid, NULL, (VOID **)&AcpiTable);
  if (EFI_ERROR (St) || AcpiTable == NULL) {
    return FALSE;
  }

  // Install ONLY the WCN0 (ACPI\HTN110E) SSDT -- never expose non-ECAM DWC
  // Bus 0 (0x40008000..0x400FFFFF) via MCFG without a PARF ECAM blocker.
  St = AcpiTable->InstallAcpiTable (
                    AcpiTable,
                    (VOID *)mHaotianPcieSsdtAml,
                    sizeof (mHaotianPcieSsdtAml),
                    &SsdtKey
                    );
  return !EFI_ERROR (St);
}

EFI_STATUS
EFIAPI
HaotianPcieInitEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE *SystemTable
  )
{
  HAOTIAN_PCIE_DIAG Diag;
  ZeroMem (&Diag, sizeof (Diag));
  Diag.Magic        = SIGNATURE_32 ('H', 'T', 'P', 'C');
  Diag.Version      = 4U;
  Diag.SmmuBypassCb = 0xFFFFFFFFU;
  Diag.SmmuSlot0    = 0xFFFFFFFFU;
  Diag.SmmuSlot1    = 0xFFFFFFFFU;

  // Stage 0: DXE entered
  MarkStage (&Diag, 0U, 0x0000FF00U);

  // Stage 1: AOSS QMP WLAN PDC (IRQ-safe, bounded 10ms polls)
  Diag.Stage = 1U;
  MarkStage (&Diag, 1U, 0x00FFFF00U);
  Diag.QmpErrMask = AossQmpInitWlanPdc ();
  MarkStage (&Diag, 1U, (Diag.QmpErrMask == 0U) ? 0x0000FF00U : 0x00FF8000U);

  // Stage 2: PCIe0 PHY + Peach v2 PMIC rails via IRQ-safe APPS RSC DRV2 TCS 3
  Diag.Stage = 2U;
  MarkStage (&Diag, 2U, 0x00FFFF00U);
  if (!RpmhEnableRail (VRM_LDOF1, 880U,  TRUE))  Diag.VrmErrMask |= BIT0;
  if (!RpmhEnableRail (VRM_LDOG3, 1200U, TRUE))  Diag.VrmErrMask |= BIT1;
  if (!RpmhEnableRail (VRM_LDOF3, 1800U, TRUE))  Diag.VrmErrMask |= BIT2;
  if (!RpmhEnableRail (VRM_LDOF2, 1200U, TRUE))  Diag.VrmErrMask |= BIT3;
  if (!RpmhEnableRail (VRM_SMPD4, 950U,  FALSE)) Diag.VrmErrMask |= BIT4;
  if (!RpmhEnableRail (VRM_SMPF5, 876U,  FALSE)) Diag.VrmErrMask |= BIT5;
  if (!RpmhEnableRail (VRM_SMPI7, 1312U, FALSE)) Diag.VrmErrMask |= BIT6;
  if (!RpmhEnableRail (VRM_SMPG3, 1860U, FALSE)) Diag.VrmErrMask |= BIT7;
  if (!RpmhEnableRail (VRM_LDOK6, 1800U, TRUE))  Diag.VrmErrMask |= BIT8;
  MicroSecondDelay (5000);
  MarkStage (&Diag, 2U, (Diag.VrmErrMask == 0U) ? 0x0000FF00U : 0x00FF8000U);

  // Stage 3: TLMM GPIOs (hold PERST# LOW, route CLKREQ/SW_CTRL, assert WLAN_EN HIGH)
  Diag.Stage = 3U;
  MarkStage (&Diag, 3U, 0x00FFFF00U);
  TlmmConfigPin (GPIO_PCIE0_PERST,   TLMM_FUNC (0) | TLMM_DRV_2MA | TLMM_PULL_DOWN | TLMM_OE, TRUE,  FALSE);
  TlmmConfigPin (GPIO_PCIE0_CLKREQ,  TLMM_FUNC (1) | TLMM_DRV_2MA | TLMM_PULL_UP,             FALSE, FALSE);
  TlmmConfigPin (GPIO_PCIE0_WAKE,    TLMM_FUNC (0) | TLMM_DRV_2MA | TLMM_PULL_UP,             FALSE, FALSE);
  TlmmConfigPin (GPIO_WCN_SW_CTRL,   TLMM_FUNC (1) | TLMM_DRV_2MA | TLMM_PULL_NONE,           FALSE, FALSE);
  TlmmConfigPin (GPIO_WCN_SW,        TLMM_FUNC (1) | TLMM_DRV_2MA | TLMM_PULL_NONE,           FALSE, FALSE);
  TlmmConfigPin (GPIO_WLAN_HOST_SOL, TLMM_FUNC (0) | TLMM_DRV_4MA | TLMM_PULL_DOWN,           FALSE, FALSE);
  TlmmConfigPin (GPIO_WLAN_EN,       TLMM_FUNC (0) | TLMM_DRV_16MA | TLMM_PULL_UP | TLMM_OE,  TRUE,  TRUE);
  MicroSecondDelay (50000); // Peach pwup_delay_ms = 50 ms
  MarkStage (&Diag, 3U, 0x0000FF00U);

  // Stage 4: PCIe0 GDSCs, TCSR REFCLK, and ALL GCC/NOC clocks (verified vs gcc-sun.ko)
  Diag.Stage = 4U;
  MarkStage (&Diag, 4U, 0x00FFFF00U);
  BOOLEAN CoreGdscOk = GccEnableGdsc (BIT0, GCC_PCIE_0_CFG_GDSCR,     &Diag.CoreGdscCfg);
  BOOLEAN PhyGdscOk  = GccEnableGdsc (BIT2, GCC_PCIE_0_PHY_CFG_GDSCR, &Diag.PhyGdscCfg);
  if (!CoreGdscOk || !PhyGdscOk) {
    Diag.Flags |= BIT0;
    MarkStage (&Diag, 4U, 0x00FF0000U);
    goto Done;
  }

  MmioOr32 (TCSR_PCIE0_CLKREF_REG, BIT0);
  GccUpdateRcg (GCC_PCIE_0_AUX_CMD_RCGR,       0x00000000U); // BI_TCXO 19.2 MHz
  GccUpdateRcg (GCC_PCIE_0_PHY_RCHNG_CMD_RCGR, 0x0000010BU); // GPLL0 / 6 = 100 MHz
  // Use BI_TCXO (2) as safe PIPE parent during reset & PHY init (per Qualcomm HPG 0102)
  MmioWrite32 (GCC_BASE + GCC_PCIE_0_PIPE_CLK_SRC, 2U);

  // Vote ALL 5 PCIe0/NOC clocks in GCC_VOTE_0 (including qmip_pcie_ahb & cfg_noc_pcie_anoc_ahb)
  MmioOr32 (GCC_BASE + GCC_VOTE_0, BIT11 | BIT12 | BIT19 | BIT20 | BIT22);
  // Vote all 7 controller/NOC/pipe clocks in GCC_VOTE_2 (pipe_clk runs on BI_TCXO until PHY starts)
  MmioOr32 (GCC_BASE + GCC_VOTE_2, BIT0 | BIT1 | BIT2 | BIT3 | BIT4 | BIT5 | BIT6);
  MicroSecondDelay (200);

  STATIC CONST UINT32 kCbcrs[] = {
    GCC_CFG_NOC_PCIE_ANOC_AHB_CBCR,
    GCC_CNOC_PCIE_SF_AXI_CBCR,
    GCC_AGGRE_NOC_PCIE_AXI_CBCR,
    GCC_DDRSS_PCIE_SF_QTB_CBCR,
    GCC_QMIP_PCIE_AHB_CBCR,
    GCC_PCIE_0_SLV_Q2A_CBCR,
    GCC_PCIE_0_SLV_AXI_CBCR,
    GCC_PCIE_0_MSTR_AXI_CBCR,
    GCC_PCIE_0_CFG_AHB_CBCR,
    GCC_PCIE_0_AUX_CBCR,
    GCC_PCIE_0_PHY_RCHNG_CBCR
  };
  // Bits 0, 2, 4 (ANOC/QMIP NOC clocks) use HWCG (BIT1) and stay CLK_OFF while bus is idle;
  // record raw CLK_OFF state for telemetry in CbcrFailMask, but only fail Stage 4 if any
  // required core controller/PHY/SF clock (bits 1, 3, 5..10 = 0x7EA) fails to unhalt.
  UINT32 CoreFailMask = 0U;
  for (UINT32 i = 0; i < ARRAY_SIZE (kCbcrs); i++) {
    if (!GccWaitCbcrOn (kCbcrs[i])) {
      Diag.CbcrFailMask |= (1U << i);
      if (((1U << i) & 0x7EAU) != 0U) {
        CoreFailMask |= (1U << i);
      }
    }
  }
  if (CoreFailMask != 0U) {
    Diag.Flags |= BIT3;
    MarkStage (&Diag, 4U, 0x00FF0000U);
    goto Done;
  }
  MarkStage (&Diag, 4U, 0x0000FF00U);

  // Stage 5: HPG/0251 Controller + PHY Reset Sequence, GDSC re-check, PARF RC & CLKREQ
  Diag.Stage = 5U;
  MarkStage (&Diag, 5U, 0x00FFFF00U);
  MmioWrite32 (GCC_BASE + GCC_PCIE_0_BCR, 1U);
  MmioWrite32 (GCC_BASE + GCC_PCIE_0_PHY_BCR, 1U);
  MmioWrite32 (GCC_BASE + GCC_PCIE_0_NOCSR_COM_PHY_BCR, 1U);
  MmioWrite32 (GCC_BASE + GCC_PCIE_0_PHY_NOCSR_BCR, 1U);
  MicroSecondDelay (300);
  MmioWrite32 (GCC_BASE + GCC_PCIE_0_PHY_BCR, 0U);
  MmioWrite32 (GCC_BASE + GCC_PCIE_0_NOCSR_COM_PHY_BCR, 0U);
  MmioWrite32 (GCC_BASE + GCC_PCIE_0_PHY_NOCSR_BCR, 0U);
  MicroSecondDelay (1500);
  MmioWrite32 (GCC_BASE + GCC_PCIE_0_BCR, 0U);
  MicroSecondDelay (1500);

  Diag.CoreGdscCfg = MmioRead32 (GCC_BASE + GCC_PCIE_0_CFG_GDSCR);
  Diag.PhyGdscCfg  = MmioRead32 (GCC_BASE + GCC_PCIE_0_PHY_CFG_GDSCR);
  if ((Diag.CoreGdscCfg & BIT16) == 0U || (Diag.PhyGdscCfg & BIT16) == 0U) {
    Diag.Flags |= BIT4;
    MarkStage (&Diag, 5U, 0x00FF0000U);
    goto Done;
  }

  MmioWrite32 (PCIE0_PARF_BASE + PARF_DEVICE_TYPE, 4U); // RC mode
  MmioAnd32 (PCIE0_PARF_BASE + PARF_CESTA_CONFIG, ~BIT0); // Route CLKREQ# to SW
  MarkStage (&Diag, 5U, 0x0000FF00U);

  // Stage 6: Program SM8750 QMP Gen3x2 PHY sequence, switch PIPE clk, wait for lock
  Diag.Stage = 6U;
  MarkStage (&Diag, 6U, 0x00FFFF00U);
  for (UINTN i = 0; i < ARRAY_SIZE (mPcie0PhySeq); i++) {
    MmioWrite32 (PCIE0_PHY_BASE + mPcie0PhySeq[i].Offset, mPcie0PhySeq[i].Value);
    if (mPcie0PhySeq[i].DelayUs != 0U) {
      MicroSecondDelay (mPcie0PhySeq[i].DelayUs);
    }
  }
  MemoryFence ();
  MmioWrite32 (GCC_BASE + GCC_PCIE_0_PIPE_CLK_SRC, 0U); // Switch PIPE mux from BI_TCXO to PHY
  MicroSecondDelay (200);

  BOOLEAN PhyReady = FALSE;
  for (UINT32 t = 0; t < 250U; t++) {
    Diag.PhyStatus = MmioRead32 (PCIE0_PHY_BASE + 0x414U);
    if ((Diag.PhyStatus & BIT6) == 0U) {
      PhyReady = TRUE;
      break;
    }
    MicroSecondDelay (200);
  }
  if (!PhyReady) {
    Diag.Flags |= BIT1;
    MarkStage (&Diag, 6U, 0x00FF0000U);
    goto Done;
  }
  MarkStage (&Diag, 6U, 0x0000FF00U);

  // Stage 7: PARF post-init, BDF->SID mapping, DBI Root Complex setup
  // Verified against stock Xiaomi 15 Pro (SM8750) pci-msm-drv.ko disassembly:
  //   PARF+0x350/0x354 = DBI_BASE (0x40000000 / 0)
  //   PARF+0x634/0x638 = ATU_BASE (0x40001000 / 0)
  //   PARF+0x358       = 0x00000000
  //   PARF+0x35C       = 0x80000000 (SLV_ADDR_SPACE_SIZE_V2_HI / 2GB aperture)
  Diag.Stage = 7U;
  MarkStage (&Diag, 7U, 0x00FFFF00U);
  MmioAnd32 (PCIE0_PARF_BASE + PARF_PHY_CTRL, ~BIT0);
  MmioWrite32 (PCIE0_PARF_BASE + PARF_DBI_BASE_ADDR_V2,          (UINT32)PCIE0_DBI_BASE);
  MmioWrite32 (PCIE0_PARF_BASE + PARF_DBI_BASE_ADDR_V2 + 4U,     0U);
  MmioWrite32 (PCIE0_PARF_BASE + PARF_ATU_BASE_ADDR,             (UINT32)PCIE0_ATU_BASE);
  MmioWrite32 (PCIE0_PARF_BASE + PARF_ATU_BASE_ADDR + 4U,        0U);
  MmioWrite32 (PCIE0_PARF_BASE + PARF_SLV_ADDR_SPACE_SIZE_V2,    0U);
  MmioWrite32 (PCIE0_PARF_BASE + PARF_SLV_ADDR_SPACE_SIZE_V2_HI, 0x80000000U);
  (VOID)MmioRead32 (PCIE0_PARF_BASE + PARF_SLV_ADDR_SPACE_SIZE_V2_HI);
  MmioAnd32 (PCIE0_PARF_BASE + PARF_SYS_CTRL, ~BIT20);
  MmioOr32  (PCIE0_PARF_BASE + PARF_MHI_CLOCK_RESET_CTRL, BIT4);
  MmioAnd32 (PCIE0_PARF_BASE + PARF_PM_CTRL, ~BIT5);
  MmioOr32  (PCIE0_PARF_BASE + PARF_AXI_MSTR_WR_ADDR_HALT_V2, BIT31);
  MmioWrite32 (PCIE0_PARF_BASE + PARF_NO_SNOOP_OVERRIDE, BIT3 | BIT1);

  // Zero full 256-entry PARF BDF->SID hash table and populate (BDF<<16 | sid_off<<8)
  // matching stock pci-msm-drv.ko (0xb108..0xb2bc) and upstream pcie-qcom.c (0009).
  MmioAnd32 (PCIE0_PARF_BASE + PARF_BDF_TO_SID_CFG, ~BIT0);
  (VOID)MmioRead32 (PCIE0_PARF_BASE + PARF_BDF_TO_SID_CFG);
  for (UINT32 i = 0; i < 256U; i++) {
    MmioWrite32 (PCIE0_PARF_BASE + PARF_BDF_TO_SID_TABLE_N + i * 4U, 0U);
  }
  UINT32 RcSidOff = (UINT32)QcomPcieCrc8 (0x0000U) * 4U;
  UINT32 EpSidOff = (UINT32)QcomPcieCrc8 (0x0100U) * 4U;
  MmioWrite32 (PCIE0_PARF_BASE + PARF_BDF_TO_SID_TABLE_N + RcSidOff, (0x0000U << 16) | (0U << 8));
  (VOID)MmioRead32 (PCIE0_PARF_BASE + PARF_BDF_TO_SID_TABLE_N + RcSidOff);
  MmioWrite32 (PCIE0_PARF_BASE + PARF_BDF_TO_SID_TABLE_N + EpSidOff, (0x0100U << 16) | (1U << 8));
  (VOID)MmioRead32 (PCIE0_PARF_BASE + PARF_BDF_TO_SID_TABLE_N + EpSidOff);

  Diag.RcVenDev = MmioRead32 (PCIE0_DBI_BASE + 0x00U);
  if (Diag.RcVenDev == 0U || Diag.RcVenDev == 0xFFFFFFFFU) {
    Diag.Flags |= BIT5;
    MarkStage (&Diag, 7U, 0x00FF0000U);
    goto Done;
  }

  MmioOr32 (PCIE0_DBI_BASE + DBI_MISC_CONTROL_1_OFF, BIT0);
  UINT32 ClassRev = MmioRead32 (PCIE0_DBI_BASE + 0x08U);
  MmioWrite32 (PCIE0_DBI_BASE + 0x08U, 0x06040000U | (ClassRev & 0xFFU));
  // Ensure single-function Type-1 bridge (HeaderType=0x01, bit7=0) so OS never probes 00:00.1 (iATU)
  UINT32 HdrBist = MmioRead32 (PCIE0_DBI_BASE + 0x0CU);
  MmioWrite32 (PCIE0_DBI_BASE + 0x0CU, (HdrBist & 0xFF00FFFFU) | 0x00010000U);
  MmioWrite32 (PCIE0_DBI_BASE + 0x10U, 0U);
  MmioWrite32 (PCIE0_DBI_BASE + 0x14U, 0U);
  MmioWrite32 (PCIE0_DBI_BASE + 0x18U, 0x00010100U); // Primary=0, Secondary=1, Subordinate=1
  MmioWrite32 (PCIE0_DBI_BASE + 0x20U, 0x43F04030U); // Mem 0x40300000..0x43FFFFFF
  MmioWrite32 (PCIE0_DBI_BASE + 0x24U, 0x0000FFF0U); // Prefetch disabled
  MmioWrite32 (PCIE0_DBI_BASE + 0x28U, 0U);
  MmioWrite32 (PCIE0_DBI_BASE + 0x2CU, 0U);
  MmioOr32    (PCIE0_DBI_BASE + 0x04U, 0x00000007U); // IO + MEM + BusMaster
  MmioAnd32   (PCIE0_DBI_BASE + DBI_MISC_CONTROL_1_OFF, ~BIT0);
  MarkStage (&Diag, 7U, 0x0000FF00U);

  // Stage 8: Deassert PERST#, start LTSSM, wait for L0 (0x11) + DLLLA (DBI+0x80 BIT29)
  Diag.Stage = 8U;
  MarkStage (&Diag, 8U, 0x00FFFF00U);
  TlmmConfigPin (GPIO_PCIE0_PERST, TLMM_FUNC (0) | TLMM_DRV_2MA | TLMM_PULL_DOWN | TLMM_OE, TRUE, TRUE);
  MicroSecondDelay (20000);

  MmioOr32 (PCIE0_PARF_BASE + PARF_LTSSM, BIT8);
  BOOLEAN LinkUp = FALSE;
  for (UINT32 t = 0; t < 300U; t++) {
    Diag.LtssmState = MmioRead32 (PCIE0_PARF_BASE + PARF_LTSSM);
    UINT32 LnkSta   = MmioRead32 (PCIE0_DBI_BASE + DBI_LINK_CTRL_STATUS);
    UINT32 ElbiStts = MmioRead32 (PCIE0_ELBI_BASE + ELBI_SYS_STTS);
    if ((Diag.LtssmState & 0x3FU) == 0x11U &&
        (LnkSta & BIT29) != 0U &&
        (ElbiStts & BIT10) != 0U) {
      LinkUp = TRUE;
      break;
    }
    MicroSecondDelay (1000);
  }
  if (!LinkUp) {
    Diag.Flags |= BIT2;
    MarkStage (&Diag, 8U, 0x00FF0000U);
    goto Done;
  }
  // Respect haotian.dtb qcom,ep-latency = 10 ms after DLLLA before CFG0 access.
  MicroSecondDelay (10000);
  MarkStage (&Diag, 8U, 0x0000FF00U);

  // Stage 9: Program iATU (post-link, matching msm_pcie_cfg_bdf), probe Peach v2
  // (17cb:110e), assign BAR0, and configure SMMU bypass (guarded against EL1 sync aborts).
  Diag.Stage = 9U;
  MarkStage (&Diag, 9U, 0x00FFFF00U);
  GuardMmioBegin ();

  // Sub 0: Verify DLLLA is still active and program iATU Region 0 (CFG0 for 01:00.0)
  // without ATU_CFG_SHIFT_MODE (exact match to stock pci-msm-drv.ko msm_pcie_cfg_bdf)
  // plus Region 1 (1:1 outbound MEM window 0x40300000..0x43FFFFFF).
  MarkSubStage (&Diag, 0U, 0x00FFFF00U);
  if ((MmioRead32 (PCIE0_DBI_BASE + DBI_LINK_CTRL_STATUS) & BIT29) == 0U) {
    MarkSubStage (&Diag, 0U, 0x00FF0000U);
    MarkStage (&Diag, 9U, 0x00FF0000U);
    goto Done;
  }
  ProgramAtuOutbound (
    0U,
    ATU_TYPE_CFG0,
    ATU_ENABLE,
    PCIE0_CFG0_BASE,
    PCIE0_CFG0_BASE + 0x00000FFFULL,
    0x01000000ULL
  );
  ProgramAtuOutbound (
    1U,
    ATU_TYPE_MEM,
    ATU_ENABLE,
    PCIE0_MEM_BASE,
    PCIE0_MEM_LIMIT,
    PCIE0_MEM_BASE
  );
  MarkSubStage (&Diag, 0U, 0x0000FF00U);

  // Sub 1: Poll EP Vendor/Device ID over CFG0 (matching msm_pcie_enable_link 0xb4dc)
  MarkSubStage (&Diag, 1U, 0x00FFFF00U);
  Diag.EpVenDev = 0xFFFFFFFFU;
  for (UINT32 t = 0; t < 50U; t++) {
    UINT32 Vd = 0xFFFFFFFFU;
    if (GuardedMmioRead32 (PCIE0_CFG0_BASE + 0x00U, &Vd)) {
      Diag.EpVenDev = Vd;
      if (Diag.EpVenDev != 0xFFFFFFFFU && Diag.EpVenDev != 0U) {
        break;
      }
    }
    MicroSecondDelay (1000);
  }
  if (Diag.EpVenDev != 0xFFFFFFFFU && Diag.EpVenDev != 0U) {
    MarkSubStage (&Diag, 1U, 0x0000FF00U);

    // Sub 2: Assign BAR0 (0x40400000), enable MEM + BusMaster + INTx Disable,
    // and perform a guarded read of MHI_VER (BAR0 + 0x08) to verify Region 1 MEM.
    MarkSubStage (&Diag, 2U, 0x00FFFF00U);
    UINT32 OrigBar0 = 0U;
    UINT32 OrigCmd  = 0U;
    (VOID)GuardedMmioRead32 (PCIE0_CFG0_BASE + 0x10U, &OrigBar0);
    (VOID)GuardedMmioWrite32 (PCIE0_CFG0_BASE + 0x10U, PCIE0_WLAN_BAR0);
    if ((OrigBar0 & 0x06U) == 0x04U) {
      (VOID)GuardedMmioWrite32 (PCIE0_CFG0_BASE + 0x14U, 0U);
    }
    (VOID)GuardedMmioRead32 (PCIE0_CFG0_BASE + 0x04U, &OrigCmd);
    (VOID)GuardedMmioWrite32 (PCIE0_CFG0_BASE + 0x04U, OrigCmd | BIT10 | 0x06U);
    (VOID)GuardedMmioRead32 (PCIE0_CFG0_BASE + 0x10U, &Diag.EpBar0);
    (VOID)GuardedMmioRead32 (PCIE0_CFG0_BASE + 0x04U, &Diag.EpCmd);
    (VOID)GuardedMmioRead32 ((UINT64)PCIE0_WLAN_BAR0 + 0x08ULL, &Diag.EpMhiVer);
    Diag.Flags |= BIT31;
    MarkSubStage (&Diag, 2U, 0x0000FF00U);

    // Sub 3..7: Configure APPS SMMU emulated bypass for SIDs 0x1400 & 0x1401
    ConfigureAppsSmmuPcieBypass (&Diag);
    GuardMmioEnd ();
    MarkStage (&Diag, 9U, (Diag.SmmuSlot0 != 0xFFFFFFFFU && Diag.SmmuSlot1 != 0xFFFFFFFFU) ? 0x0000FF00U : 0x00FF8000U);
  } else {
    GuardMmioEnd ();
    MarkSubStage (&Diag, 1U, 0x00FF0000U);
    MarkStage (&Diag, 9U, 0x00FF0000U);
    goto Done;
  }

  // Stage 10: Dynamically install WCN0 (ACPI\HTN110E) SSDT ONLY when PCIe0,
  // Peach v2 EP, AND apps_smmu SID 0x1400/0x1401 bypass routes are all live.
  Diag.Stage = 10U;
  MarkStage (&Diag, 10U, 0x00FFFF00U);
  if (Diag.SmmuSlot0 != 0xFFFFFFFFU && Diag.SmmuSlot1 != 0xFFFFFFFFU &&
      InstallDynamicPcieAcpi ()) {
    Diag.AcpiInstalled = 1U;
    MarkStage (&Diag, 10U, 0x0000FF00U);
  } else {
    MarkStage (&Diag, 10U, 0x00FF8000U);
  }

Done:
  GuardMmioEnd ();
  CopyMem (&mSavedPcieDiag, &Diag, sizeof (Diag));

  DEBUG ((
    DEBUG_WARN,
    "HaotianPcieInitDxe v4: Stage=%u Flags=0x%x EP=0x%x MhiVer=0x%x SmmuCb=%u Slot0=0x%x Slot1=0x%x FltStep=%u FltEsr=0x%x Acpi=%u\n",
    Diag.Stage, Diag.Flags, Diag.EpVenDev, Diag.EpMhiVer, Diag.SmmuBypassCb,
    Diag.SmmuSlot0, Diag.SmmuSlot1, Diag.SmmuFaultStep, Diag.SmmuFaultEsr, Diag.AcpiInstalled
  ));

  gRT->SetVariable (
         L"HaotianPcieDiag",
         &mHaotianPcieDiagGuid,
         EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
         sizeof (Diag),
         &Diag
         );

  EFI_EVENT ReadyToBootEvent = NULL;
  gBS->CreateEventEx (
         EVT_NOTIFY_SIGNAL,
         TPL_CALLBACK,
         WritePcieDiagToEspCallback,
         NULL,
         &gEfiEventReadyToBootGuid,
         &ReadyToBootEvent
         );

  // Final cyan indicator box at slot 11 confirms HaotianPcieInitDxe returned cleanly
  MarkStage (&Diag, 11U, 0x0000FFFFU);
  return EFI_SUCCESS;
}
