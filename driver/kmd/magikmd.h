/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#pragma once

#include <ntddk.h>
#include <dispmprt.h>
#include <d3dkmddi.h>

#include "../contract/magi_caps.h"
#include "../contract/magi_escape.h"
#include "mali_gpu_id.h"
#include "mali_profile.h"
#include "mali_regs.generated.h"

#define MAGI_POOL_TAG       ((ULONG)'IGAM')
#define MAGI_KMD_VER_MAJOR  0u
#define MAGI_KMD_VER_MINOR  1u
#define MAGI_KMD_VER_PATCH  0u

#define MAGI_VIDPN_SOURCE_ID ((D3DDDI_VIDEO_PRESENT_SOURCE_ID)0u)
#define MAGI_VIDPN_TARGET_ID ((D3DDDI_VIDEO_PRESENT_TARGET_ID)0u)

#define MAGI_DEFAULT_WIDTH   800u
#define MAGI_DEFAULT_HEIGHT  1280u
#define MAGI_DEFAULT_REFRESH 60u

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

typedef struct _MAGI_ADAPTER_CTX {
    PDEVICE_OBJECT           Pdo;
    DXGKRNL_INTERFACE        Dxgk;
    LUID                     AdapterLuid;
    BOOLEAN                  Started;

    /* UEFI GOP post-display handoff (Stage M3) */
    DXGK_DISPLAY_INFORMATION PostDisplay;
    PVOID                    FramebufferVa;
    SIZE_T                   FramebufferBytes;
    BOOLEAN                  DisplayActive;
    BOOLEAN                  SourceVisible;
    BOOLEAN                  VidPnCommitted;

    /* Read-only Mali-G52 MMIO positive control (Stage M4) */
    PHYSICAL_ADDRESS         MaliMmioPhys;
    SIZE_T                   MaliMmioBytes;
    volatile ULONG *         MaliMmioVa;
    BOOLEAN                  MaliProbed;
    mali_gpu_id_info_t       GpuId;
    mali_device_profile_t    Profile;

    /* Versioned capability contract returned via KMTQAITYPE_UMDRIVERPRIVATE */
    magi_adapter_caps_v1_t   Caps;

    /* Read-only telemetry counters */
    ULONGLONG                PresentCount;
    ULONGLONG                EscapeCount;
    ULONGLONG                MmIoReadCount;
} MAGI_ADAPTER_CTX, *PMAGI_ADAPTER_CTX;

extern const char g_MagiFlavourMarker[];
#ifdef MAGI_WDDM_LAB_FLAVOUR
extern const char g_MagiLabEscMarker[];
#endif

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
