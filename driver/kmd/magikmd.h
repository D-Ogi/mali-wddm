/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#pragma once

#include <ntddk.h>
#include <dispmprt.h>
#include <d3dkmddi.h>

#include "../contract/magi_caps.h"
#include "../contract/magi_escape.h"
#include "../common/board/board_identity.h"
#include "adapter_owner.h"
#include "mali_gpu_id.h"
#include "mali_profile.h"
#include "mali_regs.generated.h"

#define MAGI_POOL_TAG        ((ULONG)'IGAM')
#define MAGI_KMD_VER_MAJOR   0u
#define MAGI_KMD_VER_MINOR   2u
#define MAGI_KMD_VER_PATCH   2u

#define MAGI_VIDPN_SOURCE_ID ((D3DDDI_VIDEO_PRESENT_SOURCE_ID)0u)
#define MAGI_VIDPN_TARGET_ID ((D3DDDI_VIDEO_PRESENT_TARGET_ID)0u)

#define MAGI_DEFAULT_WIDTH   800u
#define MAGI_DEFAULT_HEIGHT  1280u
#define MAGI_DEFAULT_REFRESH 60u

#define MAGI_NUM_GPU_NODES   3u /* JS0=3D/Fragment, JS1=Tiler/Copy, JS2=Compute */
#define MAGI_MAX_AS_SLOTS    8u /* Arm Mali Bifrost AS0..AS7 */
#define MAGI_MAX_USER_BOS    256u
#define MAGI_MAX_LPAE_PT_PAGES 136u /* Covers full 252 MiB user arena + selftest + headroom */

typedef struct _MAGI_USER_BO {
    BOOLEAN   InUse;
    BOOLEAN   IsReadOnly;
    BOOLEAN   IsGpuOnly;
    ULONG     Handle;
    HANDLE    OwnerProcessId;
    PMDL      Mdl;
    PVOID     SysVa;
    ULONGLONG GpuVa;
    ULONG     PageCount;
} MAGI_USER_BO;

#ifdef MAGI_WDDM_LAB_FLAVOUR
#define MAGI_FLAVOUR_MARKER  "MAGI_KMD_FLAVOUR=LAB"
#define MAGI_LAB_ESC_MARKER  "MAGI_LAB_MMIO_ESCAPE"
#else
#define MAGI_FLAVOUR_MARKER  "MAGI_KMD_FLAVOUR=RELEASE"
#endif

typedef struct _MAGI_ESCAPE_STATS_REPLY {
    ULONGLONG PresentCount;
    ULONGLONG EscapeCount;
    ULONGLONG MmIoReadCount;
    ULONG     DisplayActive;
    ULONG     MaliProbed;
} MAGI_ESCAPE_STATS_REPLY;

#ifdef MAGI_WDDM_LAB_FLAVOUR
typedef struct _MAGI_LAB_MMIO_READ_REQ {
    ULONG Offset;
    ULONG Value;
} MAGI_LAB_MMIO_READ_REQ;
#endif

/* RK3562 VOP2 VP0 interrupt registers (0x00A0/0x00A4/0x00A8; 0x0040..0x0048 are Writeback DMA!). */
#define RK3562_VOP2_VP0_INTR_EN        0x00A0u
#define RK3562_VOP2_VP0_INTR_CLEAR     0x00A4u
#define RK3562_VOP2_VP0_INTR_STATUS    0x00A8u
#define RK3562_VOP2_VP0_FS_INTR_BIT    (1u << 0)

#define MAGI_JM_PENDING_INIT_CAP  256u
#define MAGI_JM_PENDING_MAX_CAP   4096u
#define MAGI_JM_FAILED_ESCAPE_CAP 8u

typedef struct _MAGI_JM_PENDING_ITEM {
    ULONGLONG JcGpuVa;
    ULONGLONG AffinityMask;
    ULONGLONG ProcessSeq;
    ULONG     AsId;
    ULONG     AsGeneration;
    ULONG     FenceId;
    BOOLEAN   IsSwRetire;
} MAGI_JM_PENDING_ITEM;

typedef struct _MAGI_JM_SLOT_STATE {
    ULONG                  LastSubmittedWddmFence;
    ULONG                  LastSubmittedEscapeFence;
    ULONG                  LastCompletedFence;
    ULONG                  LastCompletedEscapeFence;
    ULONG                  FailedEscapeFences[MAGI_JM_FAILED_ESCAPE_CAP];
    ULONG                  FailedEscapeStatus[MAGI_JM_FAILED_ESCAPE_CAP];
    ULONG                  FailedEscapeHead;
    ULONG                  LastStatus;
    ULONG                  FaultCount;
    ULONG                  BoundAsId;
    ULONGLONG              BoundProcessSeq;
    BOOLEAN                InFlight;
    BOOLEAN                IsWddmSubmission;
    BOOLEAN                Stopping;
    BOOLEAN                OverflowLatched;
    BOOLEAN                PreemptRequested;
    BOOLEAN                PreemptEscalated;
    ULONG                  PreemptFenceId;
    ULONG                  PreemptGeneration;
    ULONG                  StopToken;
    MAGI_JM_PENDING_ITEM * Pending;
    ULONG                  PendingCap;
    ULONG                  PendingHead;
    ULONG                  PendingTail;
    ULONG                  PendingCount;
} MAGI_JM_SLOT_STATE;

struct _MAGI_ADAPTER_CTX;

typedef struct _MAGI_PREEMPT_DPC_CTX {
    struct _MAGI_ADAPTER_CTX * Adapter;
    ULONG                      Slot;
    ULONG                      ExpectedGeneration;
} MAGI_PREEMPT_DPC_CTX;

typedef struct _MAGI_ADAPTER_CTX {
    PDEVICE_OBJECT           Pdo;
    ULONG                    AdapterSlot;
    magi_board_envelope_t    BoardEnv;
    DXGKRNL_INTERFACE        Dxgk;
    LUID                     AdapterLuid;
    BOOLEAN                  Started;
    BOOLEAN                  IrqsArmed;
    BOOLEAN                  TimersArmed;
    BOOLEAN                  IsMessageSignaled;
    BOOLEAN                  FullWddmActive;
    volatile LONG            PendingDpc;
    volatile LONG            PendingMmuUnlockMask;
    volatile LONG            PendingDeferredAsBind;
    volatile LONG            AsFaultedMask;
    ULONG                    InterruptCount;
    KSPIN_LOCK               AsLock;
    KSPIN_LOCK               PreemptTimerLock;
    KSPIN_LOCK               IrqFallbackLock;
    ULONG                    UsedAsMask;
    PVOID                    AsSlotOwner[MAGI_MAX_AS_SLOTS];
    ULONGLONG                AsSlotRootPa[MAGI_MAX_AS_SLOTS];
    ULONG                    AsGeneration[MAGI_MAX_AS_SLOTS];
    volatile LONG            AsActiveCount[MAGI_MAX_AS_SLOTS];
    ULONG                    NextEvictAs;
    volatile LONG64          NextProcessSeq;
    LIST_ENTRY               ProcessList;
    HANDLE                   ActiveEscapeOwnerPid;
    /* Global lock order: g_MagiRegistryLock -> JmLock -> DisplayLock -> ScmiLock -> MmuLock -> AsLock -> PreemptTimerLock -> IrqFallbackLock -> DIRQL ISR. */
    FAST_MUTEX               MmuLock;
    FAST_MUTEX               JmLock;
    FAST_MUTEX               DisplayLock;
    FAST_MUTEX               ScmiLock;

    /* UEFI GOP post-display handoff (Stage M3) + RK3562 VOP2 hardware flip */
    DXGK_DISPLAY_INFORMATION PostDisplay;
    PVOID                    FramebufferVa;
    SIZE_T                   FramebufferBytes;
    BOOLEAN                  FramebufferNonCached;
    BOOLEAN                  DisplayActive;
    BOOLEAN                  SourceVisible;
    BOOLEAN                  VidPnCommitted;
    volatile LONG            LoggedVis;
    volatile LONG            LoggedCommit;
    volatile LONG            LoggedChildRel;
    volatile LONG            LoggedMonModes;
    volatile LONG            LoggedIsSupVidPn;
    volatile LONG            LoggedEnumCofunc;
    volatile LONG            LoggedPresentSkip;

    PHYSICAL_ADDRESS         VopMmioPhys;
    SIZE_T                   VopMmioBytes;
    volatile ULONG *         VopMmioVa;
    BOOLEAN                  VopHwFlipActive;
    ULONG                    VopWinMstOffset;
    ULONGLONG                ActiveFbPhys;
    BOOLEAN                  VSyncEnabled;
    BOOLEAN                  SwVSyncEnabled;
    KTIMER                   SwVSyncTimer;
    KDPC                     SwVSyncDpc;
    ULONG                    VSyncCount;
    ULONGLONG                FlipCount;

    /* RK3562 PMU pd_gpu@8 (0xFF258000) */
    PHYSICAL_ADDRESS         PmuMmioPhys;
    SIZE_T                   PmuMmioBytes;
    volatile ULONG *         PmuMmioVa;

    /* Mali-G52 Bifrost MMIO (0xFF320000), LPAE MMU, and 3-engine JM scheduler */
    PHYSICAL_ADDRESS         MaliMmioPhys;
    SIZE_T                   MaliMmioBytes;
    volatile ULONG *         MaliMmioVa;
    BOOLEAN                  MaliProbed;
    BOOLEAN                  PmuDomainPowered;
    BOOLEAN                  GpuPowered;
    BOOLEAN                  GpuResetInProgress;
    BOOLEAN                  GpuHwResetActive;
    BOOLEAN                  MmuReady;
    mali_gpu_id_info_t       GpuId;
    mali_device_profile_t    Profile;

    PVOID                    KernelAsRootVa;
    PHYSICAL_ADDRESS         KernelAsRootPa;
    PVOID                    PtPoolVa[MAGI_MAX_LPAE_PT_PAGES];
    PHYSICAL_ADDRESS         PtPoolPa[MAGI_MAX_LPAE_PT_PAGES];
    ULONG                    PtPoolCount;
    MAGI_USER_BO             UserBos[MAGI_MAX_USER_BOS];
    ULONG                    NextUserBoHandle;
    ULONGLONG                MmuFaultCount;
    ULONG                    LastMmuFaultStatus;
    ULONGLONG                LastMmuFaultVa;
    ULONGLONG                GpuFaultCount;
    ULONG                    LastGpuFaultStatus;

    MAGI_JM_SLOT_STATE       JmSlots[MAGI_NUM_GPU_NODES];
    KEVENT                   JmFenceEvent[MAGI_NUM_GPU_NODES];
    KTIMER                   PreemptTimer[MAGI_NUM_GPU_NODES];
    KDPC                     PreemptDpc[MAGI_NUM_GPU_NODES];
    MAGI_PREEMPT_DPC_CTX     PreemptDpcCtx[MAGI_NUM_GPU_NODES];
    ULONGLONG                JmSubmitCount;
    ULONG                    NextEscapeFence;

    /* Versioned capability contract returned via KMTQAITYPE_UMDRIVERPRIVATE */
    magi_adapter_caps_v1_t   Caps;

    /* Telemetry counters */
    ULONGLONG                PresentCount;
    ULONGLONG                EscapeCount;
    ULONGLONG                MmIoReadCount;
} MAGI_ADAPTER_CTX, *PMAGI_ADAPTER_CTX;

extern const char g_MagiFlavourMarker[];
#ifdef MAGI_WDDM_LAB_FLAVOUR
extern const char g_MagiLabEscMarker[];
#endif
extern BOOLEAN g_MagiEnableFullWddm;
extern BOOLEAN g_MagiProcessNotifyOn;

static __inline BOOLEAN MagiIsAdmittedHwUnpowered(_In_opt_ const MAGI_ADAPTER_CTX * Ctx)
{
    return (Ctx && Ctx->MaliMmioVa && Ctx->MaliProbed &&
            Ctx->BoardEnv.pmu_allowed && !Ctx->GpuPowered)
               ? TRUE
               : FALSE;
}

/* entry.c shared callbacks */
DXGKDDI_ADD_DEVICE              MagiAddDevice;
DXGKDDI_START_DEVICE            MagiStartDevice;
DXGKDDI_STOP_DEVICE             MagiStopDevice;
DXGKDDI_REMOVE_DEVICE           MagiRemoveDevice;
DXGKDDI_DISPATCH_IO_REQUEST     MagiDispatchIoRequest;
DXGKDDI_INTERRUPT_ROUTINE       MagiInterruptRoutine;
DXGKDDI_DPC_ROUTINE             MagiDpcRoutine;
DXGKDDI_SET_POWER_STATE         MagiSetPowerState;
DXGKDDI_NOTIFY_ACPI_EVENT       MagiNotifyAcpiEvent;
DXGKDDI_RESET_DEVICE            MagiResetDevice;
DXGKDDI_UNLOAD                  MagiUnload;
DXGKDDI_QUERY_INTERFACE         MagiQueryInterface;
DXGKDDI_CONTROL_ETW_LOGGING     MagiControlEtwLogging;
DXGKDDI_COLLECTDBGINFO          MagiCollectDbgInfo;

/* display_gop.c */
NTSTATUS MagiAcquireAndMapPostDisplay(_Inout_ PMAGI_ADAPTER_CTX Ctx);
VOID     MagiUnmapPostDisplay(_Inout_ PMAGI_ADAPTER_CTX Ctx);

DXGKDDI_QUERY_CHILD_RELATIONS          MagiQueryChildRelations;
DXGKDDI_QUERY_CHILD_STATUS             MagiQueryChildStatus;
DXGKDDI_QUERY_DEVICE_DESCRIPTOR        MagiQueryDeviceDescriptor;
DXGKDDI_SETPALETTE                     MagiSetPalette;
DXGKDDI_SETPOINTERPOSITION             MagiSetPointerPosition;
DXGKDDI_SETPOINTERSHAPE                MagiSetPointerShape;
DXGKDDI_ISSUPPORTEDVIDPN               MagiIsSupportedVidPn;
DXGKDDI_RECOMMENDFUNCTIONALVIDPN       MagiRecommendFunctionalVidPn;
DXGKDDI_ENUMVIDPNCOFUNCMODALITY        MagiEnumVidPnCofuncModality;
DXGKDDI_SETVIDPNSOURCEVISIBILITY       MagiSetVidPnSourceVisibility;
DXGKDDI_COMMITVIDPN                    MagiCommitVidPn;
DXGKDDI_UPDATEACTIVEVIDPNPRESENTPATH   MagiUpdateActiveVidPnPresentPath;
DXGKDDI_RECOMMENDMONITORMODES          MagiRecommendMonitorModes;
DXGKDDI_QUERYVIDPNHWCAPABILITY         MagiQueryVidPnHWCapability;
DXGKDDI_PRESENTDISPLAYONLY             MagiPresentDisplayOnly;
DXGKDDI_STOP_DEVICE_AND_RELEASE_POST_DISPLAY_OWNERSHIP MagiStopDeviceAndReleasePostDisplayOwnership;
DXGKDDI_SYSTEM_DISPLAY_ENABLE          MagiSystemDisplayEnable;
DXGKDDI_SYSTEM_DISPLAY_WRITE           MagiSystemDisplayWrite;

/* mali_mmio.c */
NTSTATUS MagiMapResourcesAndPmu(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_opt_ PCM_RESOURCE_LIST TranslatedResources);
NTSTATUS MagiProbeMaliMmioReadOnly(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_opt_ PCM_RESOURCE_LIST TranslatedResources);
VOID     MagiUnmapMaliMmio(_Inout_ PMAGI_ADAPTER_CTX Ctx);
VOID     MagiPopulateBaseCaps(_Inout_ PMAGI_ADAPTER_CTX Ctx);
VOID     MagiKmdRamoopsInit(VOID);
VOID     MagiKmdRamoopsWriteBytes(_In_ PMAGI_ADAPTER_CTX Ctx, _In_reads_(Len) const UCHAR * Data, _In_ ULONG Len);
VOID     MagiKmdRamoopsLog(_In_ PMAGI_ADAPTER_CTX Ctx, _In_z_ const char * Msg);
ULONG    MagiJmIrqMessage(_In_ PMAGI_ADAPTER_CTX Ctx);
ULONG    MagiMmuIrqMessage(_In_ PMAGI_ADAPTER_CTX Ctx);
VOID     MagiSyncIrqMsg(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG MessageNumber, _In_ PKSYNCHRONIZE_ROUTINE Routine, _In_opt_ PVOID Arg);
VOID     MagiTeardownAdapterHardware(_Inout_ PMAGI_ADAPTER_CTX Ctx);

DXGKDDI_QUERYADAPTERINFO               MagiQueryAdapterInfo;
DXGKDDI_ESCAPE                         MagiEscape;

/* mali_power.c */
BOOLEAN  MagiPowerOnRk3562PmuGpuDomain(_Inout_ PMAGI_ADAPTER_CTX Ctx);
BOOLEAN  MagiPowerUpMaliCores(_Inout_ PMAGI_ADAPTER_CTX Ctx);
VOID     MagiPowerUnmaskGpuIrq(_Inout_ PMAGI_ADAPTER_CTX Ctx);
BOOLEAN  MagiGpuHandleIrq(_Inout_ PMAGI_ADAPTER_CTX Ctx);

/* mali_mmu.c */
NTSTATUS MagiMmuInit(_Inout_ PMAGI_ADAPTER_CTX Ctx);
VOID     MagiMmuCleanup(_Inout_ PMAGI_ADAPTER_CTX Ctx);
VOID     MagiMmuProgramAs(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG AsId, _In_ ULONGLONG RootPageTablePa);
VOID     MagiMmuFlushAs(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG AsId);
VOID     MagiMmuFlushAsForce(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG AsId);
VOID     MagiMmuRestoreAllAs(_Inout_ PMAGI_ADAPTER_CTX Ctx);
NTSTATUS MagiMmuMapSinglePage(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONGLONG GpuVa, _In_ ULONGLONG PhysPa);
VOID     MagiMmuUnmapSinglePage(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONGLONG GpuVa);
VOID     MagiMmuFlushUserBosForGpu(_Inout_ PMAGI_ADAPTER_CTX Ctx);
VOID     MagiMmuInvalidateUserBosForCpu(_Inout_ PMAGI_ADAPTER_CTX Ctx);
VOID     MagiMmuCleanupProcessBos(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ HANDLE ProcessId);
BOOLEAN  MagiMmuValidateOwnerGpuVa(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONGLONG GpuVa, _In_ HANDLE ProcessId);
NTSTATUS MagiMmuMapUserBuffer(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONGLONG UserVa,
    _In_ ULONGLONG SizeBytes,
    _In_ ULONG Flags,
    _Out_ PULONG OutHandle,
    _Out_ PULONGLONG OutGpuVa);
NTSTATUS MagiMmuUnmapUserBuffer(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Handle);
VOID     MagiMmuProcessPendingFaultsDpc(_Inout_ PMAGI_ADAPTER_CTX Ctx);
BOOLEAN  MagiMmuHandleIrq(_Inout_ PMAGI_ADAPTER_CTX Ctx);

/* Shared ARM64 cache-maintenance helpers using dynamic CTR_EL0.DminLine (never hardcoded 64 B). */
static __inline VOID MagiArm64DsbSy(VOID)
{
#if (defined(__aarch64__) || defined(_M_ARM64)) && (defined(__clang__) || defined(__GNUC__))
    __asm__ __volatile__("dsb sy" ::: "memory");
#elif defined(_M_ARM64)
    __dsb(_ARM64_BARRIER_SY);
#else
    KeMemoryBarrier();
#endif
}

static __inline ULONG_PTR MagiArm64DcacheLineSize(VOID)
{
#if (defined(__aarch64__) || defined(_M_ARM64)) && (defined(__clang__) || defined(__GNUC__))
    ULONGLONG ctr = 0ULL;
    ULONG     logWords;
    ULONG_PTR line;
    __asm__ __volatile__("mrs %0, ctr_el0" : "=r"(ctr));
    logWords = (ULONG)((ctr >> 16) & 0xFu);
    if (logWords > 6u) {
        return 64u;
    }
    line = (ULONG_PTR)4u << logWords;
    return line;
#elif defined(_M_ARM64)
    ULONGLONG ctr = (ULONGLONG)_ReadStatusReg(ARM64_CTR_EL0);
    ULONG     logWords = (ULONG)((ctr >> 16) & 0xFu);
    if (logWords > 6u) {
        return 64u;
    }
    return (ULONG_PTR)4u << logWords;
#else
    return 64u;
#endif
}

static __inline VOID MagiArm64CleanDcacheRange(_In_opt_ const VOID * Va, _In_ SIZE_T Bytes)
{
#if (defined(__aarch64__) || defined(_M_ARM64)) && (defined(__clang__) || defined(__GNUC__))
    if (Va && Bytes > 0u) {
        ULONG_PTR base = (ULONG_PTR)Va;
        ULONG_PTR line = MagiArm64DcacheLineSize();
        ULONG_PTR p;
        ULONG_PTR end;
        if ((ULONG_PTR)Bytes > ((~(ULONG_PTR)0u) - base)) {
            return;
        }
        p   = base & ~(line - 1u);
        end = base + (ULONG_PTR)Bytes;
        for (;;) {
            __asm__ __volatile__("dc cvac, %0" :: "r"(p) : "memory");
            if ((end - p) <= line) {
                break;
            }
            p += line;
        }
        MagiArm64DsbSy();
    }
#elif defined(_M_ARM64)
#error "MSVC ARM64 requires explicit dc cvac implementation for non-coherent DMA"
#else
    UNREFERENCED_PARAMETER(Va);
    UNREFERENCED_PARAMETER(Bytes);
    MagiArm64DsbSy();
#endif
}

static __inline VOID MagiArm64CleanInvDcacheRange(_In_opt_ const VOID * Va, _In_ SIZE_T Bytes)
{
#if (defined(__aarch64__) || defined(_M_ARM64)) && (defined(__clang__) || defined(__GNUC__))
    if (Va && Bytes > 0u) {
        ULONG_PTR base = (ULONG_PTR)Va;
        ULONG_PTR line = MagiArm64DcacheLineSize();
        ULONG_PTR p;
        ULONG_PTR end;
        if ((ULONG_PTR)Bytes > ((~(ULONG_PTR)0u) - base)) {
            return;
        }
        p   = base & ~(line - 1u);
        end = base + (ULONG_PTR)Bytes;
        for (;;) {
            __asm__ __volatile__("dc civac, %0" :: "r"(p) : "memory");
            if ((end - p) <= line) {
                break;
            }
            p += line;
        }
        MagiArm64DsbSy();
    }
#elif defined(_M_ARM64)
#error "MSVC ARM64 requires explicit dc civac implementation for non-coherent DMA"
#else
    UNREFERENCED_PARAMETER(Va);
    UNREFERENCED_PARAMETER(Bytes);
    MagiArm64DsbSy();
#endif
}

/* mali_jm.c */
NTSTATUS MagiJmAllocPendingRings(_Inout_ PMAGI_ADAPTER_CTX Ctx);
VOID     MagiJmFreePendingRings(_Inout_ PMAGI_ADAPTER_CTX Ctx);
VOID     MagiJmInit(_Inout_ PMAGI_ADAPTER_CTX Ctx);
VOID     MagiJmInitPreemptTimers(_Inout_ PMAGI_ADAPTER_CTX Ctx);
VOID     MagiJmCancelPreemptTimers(_Inout_ PMAGI_ADAPTER_CTX Ctx);
VOID     MagiJmStopAllSlotsNoReset(_Inout_ PMAGI_ADAPTER_CTX Ctx);
VOID     MagiJmResetAfterTimeout(_Inout_ PMAGI_ADAPTER_CTX Ctx);
VOID     MagiJmResetForDeviceReset(_Inout_ PMAGI_ADAPTER_CTX Ctx);
ULONG    MagiJmGetInFlightAsMask(_Inout_ PMAGI_ADAPTER_CTX Ctx);
NTSTATUS MagiJmSubmitJobChainEx(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _In_ ULONG AsId,
    _In_ ULONGLONG JcGpuVa,
    _In_ ULONGLONG AffinityMask,
    _In_ ULONG FenceId,
    _In_ BOOLEAN IsWddmSubmission,
    _In_ BOOLEAN SkipCpuFlush);

NTSTATUS MagiJmSubmitJobChain(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _In_ ULONG AsId,
    _In_ ULONGLONG JcGpuVa,
    _In_ ULONGLONG AffinityMask,
    _In_ ULONG FenceId,
    _In_ BOOLEAN IsWddmSubmission);
VOID     MagiJmSubmitWddmFifo(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _In_ ULONG AsId,
    _In_ ULONG AsGeneration,
    _In_ ULONGLONG ProcessSeq,
    _In_ ULONGLONG JcGpuVa,
    _In_ ULONG FenceId,
    _In_ BOOLEAN IsSwRetire);
BOOLEAN  MagiJmPeekDeferredJob(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _Out_ PULONGLONG OutProcessSeq,
    _Out_ PULONG OutFenceId);
VOID     MagiJmAttachDeferredAs(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _In_ ULONGLONG ProcessSeq,
    _In_ ULONG FenceId,
    _In_ ULONG AsId,
    _In_ ULONG AsGeneration,
    _In_ BOOLEAN ConvertToSwRetire);
VOID     MagiJmKickDrain(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Slot);
BOOLEAN  MagiJmTryClaimIdleAs(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG AsId);
VOID     MagiJmPublishAsRootPa(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG AsId,
    _In_ ULONGLONG RootPa,
    _In_ BOOLEAN BumpGeneration);

NTSTATUS MagiJmWaitFenceEx(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _In_ ULONG TargetFence,
    _In_ ULONG TimeoutMs,
    _In_ BOOLEAN SkipCpuInval,
    _Out_ PULONG OutCompletedFence);

NTSTATUS MagiJmWaitFence(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _In_ ULONG TargetFence,
    _In_ ULONG TimeoutMs,
    _Out_ PULONG OutCompletedFence);
NTSTATUS MagiJmStopSlot(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _In_ BOOLEAN HardStop,
    _Out_ PULONG OutAbortedFence);
VOID     MagiJmPreemptSlot(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Slot, _In_ ULONG PreemptionFenceId);
ULONG    MagiJmReadCompletedWddmFence(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Slot);
BOOLEAN  MagiJmStopAs0Jobs(_Inout_ PMAGI_ADAPTER_CTX Ctx);
BOOLEAN  MagiJmStopJobsForProcess(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONGLONG ProcessSeq, _In_ ULONG AsId);
NTSTATUS MagiRunGpuHardwareSelftest(_Inout_ PMAGI_ADAPTER_CTX Ctx, _Out_ magi_gpu_selftest_reply_t * Reply);
BOOLEAN  MagiJmHandleIrq(_Inout_ PMAGI_ADAPTER_CTX Ctx);

/* vop_display.c */
BOOLEAN  MagiVopFindLiveWindowOffset(_In_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG TargetPhys, _Out_ PULONG OutMstOffset);
VOID     MagiVopProbeLiveWindow(_Inout_ PMAGI_ADAPTER_CTX Ctx);
VOID     MagiVopQuiesceAtDirql(_Inout_ PMAGI_ADAPTER_CTX Ctx);
BOOLEAN  MagiVopFlipAddress(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONGLONG PhysAddr);
BOOLEAN  MagiVopFlipAddressDirectNoSync(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONGLONG PhysAddr);
VOID     MagiVopInitSwVSyncTimer(_Inout_ PMAGI_ADAPTER_CTX Ctx);
VOID     MagiVopCancelSwVSyncTimer(_Inout_ PMAGI_ADAPTER_CTX Ctx);
VOID     MagiVopSetVSyncEnable(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ BOOLEAN Enable);
BOOLEAN  MagiVopHandleIrq(_Inout_ PMAGI_ADAPTER_CTX Ctx);

/* wddm_full.c */
VOID     MagiBuildFullWddmTable(_Out_ DRIVER_INITIALIZATION_DATA * Data);
VOID     MagiWddmProcessDeferredJobsDpc(_Inout_ PMAGI_ADAPTER_CTX Ctx);
