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
#define MAGI_KMD_VER_PATCH   0u

#define MAGI_VIDPN_SOURCE_ID ((D3DDDI_VIDEO_PRESENT_SOURCE_ID)0u)
#define MAGI_VIDPN_TARGET_ID ((D3DDDI_VIDEO_PRESENT_TARGET_ID)0u)

#define MAGI_DEFAULT_WIDTH   800u
#define MAGI_DEFAULT_HEIGHT  1280u
#define MAGI_DEFAULT_REFRESH 60u

#define MAGI_NUM_GPU_NODES   3u /* JS0=3D/Fragment, JS1=Tiler/Copy, JS2=Compute */
#define MAGI_MAX_AS_SLOTS    8u /* Arm Mali Bifrost AS0..AS7 */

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

typedef struct _MAGI_JM_SLOT_STATE {
    ULONG   LastSubmittedFence;
    ULONG   LastCompletedFence;
    ULONG   LastStatus;
    ULONG   FaultCount;
    BOOLEAN InFlight;
} MAGI_JM_SLOT_STATE;

typedef struct _MAGI_ADAPTER_CTX {
    PDEVICE_OBJECT           Pdo;
    ULONG                    AdapterSlot;
    magi_board_envelope_t    BoardEnv;
    DXGKRNL_INTERFACE        Dxgk;
    LUID                     AdapterLuid;
    BOOLEAN                  Started;
    BOOLEAN                  FullWddmActive;
    BOOLEAN                  PendingDpc;

    /* UEFI GOP post-display handoff (Stage M3) + RK3562 VOP2 hardware flip */
    DXGK_DISPLAY_INFORMATION PostDisplay;
    PVOID                    FramebufferVa;
    SIZE_T                   FramebufferBytes;
    BOOLEAN                  DisplayActive;
    BOOLEAN                  SourceVisible;
    BOOLEAN                  VidPnCommitted;

    PHYSICAL_ADDRESS         VopMmioPhys;
    SIZE_T                   VopMmioBytes;
    volatile ULONG *         VopMmioVa;
    BOOLEAN                  VopHwFlipActive;
    ULONG                    VopWinMstOffset;
    ULONGLONG                ActiveFbPhys;
    BOOLEAN                  VSyncEnabled;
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
    BOOLEAN                  GpuPowered;
    BOOLEAN                  MmuReady;
    mali_gpu_id_info_t       GpuId;
    mali_device_profile_t    Profile;

    PVOID                    KernelAsRootVa;
    PHYSICAL_ADDRESS         KernelAsRootPa;
    PVOID                    KernelAsL1Va;
    PVOID                    KernelAsL2Va;
    PVOID                    KernelAsL3Va;
    ULONGLONG                MmuFaultCount;
    ULONG                    LastMmuFaultStatus;
    ULONGLONG                LastMmuFaultVa;

    MAGI_JM_SLOT_STATE       JmSlots[MAGI_NUM_GPU_NODES];
    ULONGLONG                JmSubmitCount;
    ULONG                    NextEscapeFence;
    ULONG                    NextProcessAsId;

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
DXGKDDI_PRESENTDISPLAYONLY             MagiPresentDisplayOnly;
DXGKDDI_STOP_DEVICE_AND_RELEASE_POST_DISPLAY_OWNERSHIP MagiStopDeviceAndReleasePostDisplayOwnership;
DXGKDDI_SYSTEM_DISPLAY_ENABLE          MagiSystemDisplayEnable;
DXGKDDI_SYSTEM_DISPLAY_WRITE           MagiSystemDisplayWrite;

/* mali_mmio.c */
NTSTATUS MagiProbeMaliMmioReadOnly(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_opt_ PCM_RESOURCE_LIST TranslatedResources);
VOID     MagiUnmapMaliMmio(_Inout_ PMAGI_ADAPTER_CTX Ctx);
VOID     MagiPopulateBaseCaps(_Inout_ PMAGI_ADAPTER_CTX Ctx);

DXGKDDI_QUERYADAPTERINFO               MagiQueryAdapterInfo;
DXGKDDI_ESCAPE                         MagiEscape;

/* mali_power.c */
BOOLEAN  MagiPowerUpMaliCores(_Inout_ PMAGI_ADAPTER_CTX Ctx);
VOID     MagiCleanInvalidateMaliCaches(_Inout_ PMAGI_ADAPTER_CTX Ctx);

/* mali_mmu.c */
NTSTATUS MagiMmuInit(_Inout_ PMAGI_ADAPTER_CTX Ctx);
VOID     MagiMmuCleanup(_Inout_ PMAGI_ADAPTER_CTX Ctx);
VOID     MagiMmuProgramAs(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG AsId, _In_ ULONGLONG RootPageTablePa);
VOID     MagiMmuFlushAs(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG AsId);
NTSTATUS MagiMmuMapSinglePage(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONGLONG GpuVa, _In_ ULONGLONG PhysPa);
BOOLEAN  MagiMmuHandleIrq(_Inout_ PMAGI_ADAPTER_CTX Ctx);

/* mali_jm.c */
VOID     MagiJmInit(_Inout_ PMAGI_ADAPTER_CTX Ctx);
NTSTATUS MagiJmSubmitJobChain(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _In_ ULONG AsId,
    _In_ ULONGLONG JcGpuVa,
    _In_ ULONGLONG AffinityMask,
    _In_ ULONG FenceId);
VOID     MagiJmStopSlot(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Slot, _In_ BOOLEAN HardStop);
NTSTATUS MagiRunGpuHardwareSelftest(_Inout_ PMAGI_ADAPTER_CTX Ctx, _Out_ magi_gpu_selftest_reply_t * Reply);
BOOLEAN  MagiJmHandleIrq(_Inout_ PMAGI_ADAPTER_CTX Ctx);

/* vop_display.c */
VOID     MagiVopProbeLiveWindow(_Inout_ PMAGI_ADAPTER_CTX Ctx);
BOOLEAN  MagiVopFlipAddress(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONGLONG PhysAddr);
VOID     MagiVopSetVSyncEnable(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ BOOLEAN Enable);
BOOLEAN  MagiVopHandleIrq(_Inout_ PMAGI_ADAPTER_CTX Ctx);

/* wddm_full.c */
VOID     MagiBuildFullWddmTable(_Out_ DRIVER_INITIALIZATION_DATA * Data);
