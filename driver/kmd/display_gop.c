/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Stage M3 Display-Only KMDOD callbacks: UEFI GOP framebuffer handoff (with ADR-0021
 * RK3562 VOP2 live-scanout fallback), single-output VidPN validation & negotiation,
 * DisplayLock-synchronized ARM64 device-safe PresentDisplayOnly blitter, and bugcheck
 * system display.
 */

#include "magikmd.h"

#define MAGI_RK3562_GOP_FB_PHYS     0xF9E00000ULL
#define MAGI_MAX_POST_PITCH         65536u
#define MAGI_MAX_POST_FB_BYTES      (128ULL * 1024ULL * 1024ULL)

static BOOLEAN MagiIsSupportedPixelFormat(_In_ D3DDDIFORMAT Fmt)
{
    return (Fmt == D3DDDIFMT_A8R8G8B8 || Fmt == D3DDDIFMT_X8R8G8B8) ? TRUE : FALSE;
}

static ULONG MagiFormatBpp(_In_ D3DDDIFORMAT Fmt)
{
    return MagiIsSupportedPixelFormat(Fmt) ? 4u : 0u;
}

static BOOLEAN MagiIsAllowedScaling(_In_ D3DKMDT_VIDPN_PRESENT_PATH_SCALING Scaling, _In_ BOOLEAN AllowUnpinned)
{
    if (Scaling == D3DKMDT_VPPS_IDENTITY ||
        Scaling == D3DKMDT_VPPS_NOTSPECIFIED) {
        return TRUE;
    }
    return (AllowUnpinned &&
            (Scaling == D3DKMDT_VPPS_UNPINNED || Scaling == D3DKMDT_VPPS_UNINITIALIZED))
               ? TRUE
               : FALSE;
}

static BOOLEAN MagiIsAllowedRotation(_In_ D3DKMDT_VIDPN_PRESENT_PATH_ROTATION Rotation, _In_ BOOLEAN AllowUnpinned)
{
    if (Rotation == D3DKMDT_VPPR_IDENTITY ||
        Rotation == D3DKMDT_VPPR_NOTSPECIFIED) {
        return TRUE;
    }
    return (AllowUnpinned &&
            (Rotation == D3DKMDT_VPPR_UNPINNED || Rotation == D3DKMDT_VPPR_UNINITIALIZED))
               ? TRUE
               : FALSE;
}

static VOID MagiSetHeadlessFallbackDisplayLocked(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    /* Publish DisplayActive = FALSE with release barrier BEFORE clearing PostDisplay / Framebuffer* for HIGH_LEVEL bugcheck safety. */
    WriteBooleanRelease(&Ctx->DisplayActive, FALSE);
    KeMemoryBarrier();
    Ctx->SourceVisible        = FALSE;
    Ctx->FramebufferVa        = NULL;
    Ctx->FramebufferBytes     = 0u;
    Ctx->FramebufferNonCached = FALSE;
    RtlZeroMemory(&Ctx->PostDisplay, sizeof(Ctx->PostDisplay));
    Ctx->PostDisplay.Width       = MAGI_DEFAULT_WIDTH;
    Ctx->PostDisplay.Height      = MAGI_DEFAULT_HEIGHT;
    Ctx->PostDisplay.Pitch       = MAGI_DEFAULT_WIDTH * 4u;
    Ctx->PostDisplay.ColorFormat = D3DDDIFMT_A8R8G8B8;
    Ctx->PostDisplay.TargetId    = MAGI_VIDPN_TARGET_ID;
    KeMemoryBarrier();
}

static BOOLEAN MagiTryVop2FallbackPostDisplay(
    _In_ PMAGI_ADAPTER_CTX Ctx,
    _Out_ PDXGK_DISPLAY_INFORMATION OutDisplay)
{
    ULONG mstOff = 0u;

    /* ADR-0021 fail-closed: only DOOGEE U10 (RK3562) has verified 800x1280 BGRA scanout at 0xF9E00000. */
    if (!Ctx || !OutDisplay ||
        Ctx->BoardEnv.board_id != MAGI_BOARD_RK3562_DOOGEE_U10 ||
        !Ctx->BoardEnv.vop_flip_allowed) {
        return FALSE;
    }

    /* Confirm an enabled RK3562 VOP2 primary window is actively scanning out 0xF9E00000 right now. */
    if (!MagiVopFindLiveWindowOffset(Ctx, (ULONG)MAGI_RK3562_GOP_FB_PHYS, &mstOff)) {
        return FALSE;
    }

    RtlZeroMemory(OutDisplay, sizeof(*OutDisplay));
    OutDisplay->PhysicAddress.QuadPart = (LONGLONG)MAGI_RK3562_GOP_FB_PHYS;
    OutDisplay->Width                  = MAGI_DEFAULT_WIDTH;
    OutDisplay->Height                 = MAGI_DEFAULT_HEIGHT;
    OutDisplay->Pitch                  = MAGI_DEFAULT_WIDTH * 4u;
    OutDisplay->ColorFormat            = D3DDDIFMT_A8R8G8B8;
    OutDisplay->TargetId               = MAGI_VIDPN_TARGET_ID;
    return TRUE;
}

NTSTATUS MagiAcquireAndMapPostDisplay(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    DXGK_DISPLAY_INFORMATION localPost;
    NTSTATUS                 status;
    SIZE_T                   fbBytes = 0u;
    PVOID                    fbVa = NULL;
    BOOLEAN                  nonCached = FALSE;
    BOOLEAN                  postValid = FALSE;
    BOOLEAN                  usedVopFallback = FALSE;
    BOOLEAN                  allowVopFallback = FALSE;
    PVOID                    oldVa = NULL;
    SIZE_T                   oldBytes = 0u;

    if (!Ctx || !Ctx->Dxgk.DxgkCbAcquirePostDisplayOwnership) {
        return STATUS_INVALID_PARAMETER;
    }

    /* Release any prior framebuffer mapping safely before acquiring new ownership. */
    MagiUnmapPostDisplay(Ctx);

    RtlZeroMemory(&localPost, sizeof(localPost));
    status = Ctx->Dxgk.DxgkCbAcquirePostDisplayOwnership(
        Ctx->Dxgk.DeviceHandle,
        &localPost);

    if (!NT_SUCCESS(status) || localPost.PhysicAddress.QuadPart == 0) {
        allowVopFallback = TRUE;
    }

    if (NT_SUCCESS(status) &&
        localPost.Width > 0u && localPost.Width <= 16384u &&
        localPost.Height > 0u && localPost.Height <= 16384u &&
        localPost.PhysicAddress.QuadPart > 0) {
        BOOLEAN fmtOk = TRUE;

        if (!MagiIsSupportedPixelFormat(localPost.ColorFormat)) {
            /* Default ONLY when UEFI/dxgkrnl left both ColorFormat and Pitch unspecified. */
            if (localPost.ColorFormat == D3DDDIFMT_UNKNOWN && localPost.Pitch == 0u) {
                localPost.ColorFormat = D3DDDIFMT_A8R8G8B8;
            } else {
                fmtOk = FALSE;
            }
        }
        if (fmtOk && localPost.Pitch == 0u) {
            ULONGLONG pitch64 = (ULONGLONG)localPost.Width * 4ULL;
            if (pitch64 == 0ULL || pitch64 > (ULONGLONG)MAGI_MAX_POST_PITCH) {
                fmtOk = FALSE;
            } else {
                localPost.Pitch = (UINT)pitch64;
            }
        }
        if (fmtOk &&
            (localPost.Pitch & 3u) == 0u &&
            localPost.Pitch <= MAGI_MAX_POST_PITCH &&
            (ULONGLONG)localPost.Pitch >= (ULONGLONG)localPost.Width * 4ULL) {
            ULONGLONG fbBytes64 = (ULONGLONG)localPost.Pitch * (ULONGLONG)localPost.Height;
            ULONGLONG phys64    = (ULONGLONG)localPost.PhysicAddress.QuadPart;
            if (fbBytes64 > 0ULL &&
                fbBytes64 <= MAGI_MAX_POST_FB_BYTES &&
                fbBytes64 / (ULONGLONG)localPost.Pitch == (ULONGLONG)localPost.Height &&
                phys64 <= ((ULONGLONG)MAXLONGLONG - fbBytes64)) {
                fbBytes   = (SIZE_T)fbBytes64;
                postValid = TRUE;
            }
        }
    }

    if (!postValid) {
        if (allowVopFallback && MagiTryVop2FallbackPostDisplay(Ctx, &localPost)) {
            usedVopFallback = TRUE;
            fbBytes         = (SIZE_T)localPost.Pitch * (SIZE_T)localPost.Height;
        } else {
            /* Fallback defaults allow headless/early bring-up without crashing StartDevice. */
            ExAcquireFastMutex(&Ctx->DisplayLock);
            MagiSetHeadlessFallbackDisplayLocked(Ctx);
            ExReleaseFastMutex(&Ctx->DisplayLock);
            MagiKmdRamoopsLog(Ctx, "MAGIKMD: PostDisplay headless fallback\n");
            return STATUS_SUCCESS;
        }
    }

    fbVa = MmMapIoSpaceEx(
        localPost.PhysicAddress,
        fbBytes,
        PAGE_READWRITE | PAGE_WRITECOMBINE);
    if (!fbVa) {
        fbVa = MmMapIoSpaceEx(
            localPost.PhysicAddress,
            fbBytes,
            PAGE_READWRITE | PAGE_NOCACHE);
        if (fbVa) {
            nonCached = TRUE;
        }
    }
    if (!fbVa) {
        ExAcquireFastMutex(&Ctx->DisplayLock);
        MagiSetHeadlessFallbackDisplayLocked(Ctx);
        ExReleaseFastMutex(&Ctx->DisplayLock);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    localPost.TargetId = MAGI_VIDPN_TARGET_ID;

    /* Commit geometry, cache mode, and VA with release barrier BEFORE publishing DisplayActive = TRUE.
     * Clear DisplayActive first in case a concurrent entry left a live mapping so HIGH_LEVEL bugchecks never see torn state. */
    ExAcquireFastMutex(&Ctx->DisplayLock);
    WriteBooleanRelease(&Ctx->DisplayActive, FALSE);
    KeMemoryBarrier();
    oldVa                     = Ctx->FramebufferVa;
    oldBytes                  = Ctx->FramebufferBytes;
    Ctx->PostDisplay          = localPost;
    Ctx->FramebufferNonCached = nonCached;
    Ctx->FramebufferBytes     = fbBytes;
    Ctx->FramebufferVa        = fbVa;
    Ctx->SourceVisible        = TRUE;
    KeMemoryBarrier();
    WriteBooleanRelease(&Ctx->DisplayActive, TRUE);
    ExReleaseFastMutex(&Ctx->DisplayLock);

    if (oldVa && oldBytes > 0u) {
        MmUnmapIoSpace(oldVa, oldBytes);
    }

    MagiKmdRamoopsLog(
        Ctx,
        usedVopFallback ? "MAGIKMD: PostDisplay via VOP2 fallback\n" : "MAGIKMD: PostDisplay via GOP OK\n");
    return STATUS_SUCCESS;
}

VOID MagiUnmapPostDisplay(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    PVOID  va;
    SIZE_T bytes;

    if (!Ctx) {
        return;
    }

    /* Synchronize with PresentDisplayOnly / SetVidPnSourceVisibility; publish DisplayActive = FALSE
     * with a barrier BEFORE clearing FramebufferNonCached / FramebufferVa so HIGH_LEVEL bugchecks
     * can never observe DisplayActive == TRUE with stale NonCached == FALSE. */
    ExAcquireFastMutex(&Ctx->DisplayLock);
    va    = Ctx->FramebufferVa;
    bytes = Ctx->FramebufferBytes;
    WriteBooleanRelease(&Ctx->DisplayActive, FALSE);
    KeMemoryBarrier();
    Ctx->SourceVisible        = FALSE;
    Ctx->FramebufferVa        = NULL;
    Ctx->FramebufferBytes     = 0u;
    Ctx->FramebufferNonCached = FALSE;
    KeMemoryBarrier();
    ExReleaseFastMutex(&Ctx->DisplayLock);

    if (va && bytes > 0u) {
        MmUnmapIoSpace(va, bytes);
    }
}

NTSTATUS APIENTRY MagiQueryChildRelations(
    _In_ PVOID MiniportDeviceContext,
    _Out_writes_bytes_(ChildRelationsSize) PDXGK_CHILD_DESCRIPTOR ChildRelations,
    _In_ ULONG ChildRelationsSize)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)MiniportDeviceContext;

    if (!ChildRelations || ChildRelationsSize < 2u * sizeof(DXGK_CHILD_DESCRIPTOR)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    RtlZeroMemory(ChildRelations, ChildRelationsSize);

    /* Child 0: integrated MIPI-DSI / UEFI GOP display output (VOT_OTHER avoids ACPI child UID mismatch). */
    ChildRelations[0].ChildDeviceType = TypeVideoOutput;
    ChildRelations[0].ChildCapabilities.Type.VideoOutput.InterfaceTechnology = D3DKMDT_VOT_OTHER;
    ChildRelations[0].ChildCapabilities.Type.VideoOutput.MonitorOrientationAwareness =
        D3DKMDT_MOA_NONE;
    ChildRelations[0].ChildCapabilities.Type.VideoOutput.SupportsSdtvModes = FALSE;
    ChildRelations[0].ChildCapabilities.HpdAwareness = HpdAwarenessAlwaysConnected;
    ChildRelations[0].AcpiUid  = 0u;
    ChildRelations[0].ChildUid = MAGI_VIDPN_TARGET_ID;

    if (ctx && InterlockedExchange(&ctx->LoggedChildRel, 1) == 0) {
        MagiKmdRamoopsLog(ctx, "MAGIKMD: QueryChildRel OK\n");
    }

    /* Final entry remains zeroed (TypeUninitialized terminator). */
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MagiQueryChildStatus(
    _In_ PVOID MiniportDeviceContext,
    _Inout_ PDXGK_CHILD_STATUS ChildStatus,
    _In_ BOOLEAN NonDestructiveOnly)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)MiniportDeviceContext;

    UNREFERENCED_PARAMETER(NonDestructiveOnly);
    if (!ctx || !ChildStatus || ChildStatus->ChildUid != MAGI_VIDPN_TARGET_ID) {
        return STATUS_INVALID_PARAMETER;
    }

    switch (ChildStatus->Type) {
        case StatusConnection:
            ChildStatus->HotPlug.Connected = TRUE;
            return STATUS_SUCCESS;
        case StatusRotation:
            ChildStatus->Rotation.Angle = 0u;
            return STATUS_SUCCESS;
        default:
            return STATUS_NOT_SUPPORTED;
    }
}

NTSTATUS APIENTRY MagiQueryDeviceDescriptor(
    _In_ PVOID MiniportDeviceContext,
    _In_ ULONG ChildUid,
    _Inout_ PDXGK_DEVICE_DESCRIPTOR DeviceDescriptor)
{
    if (!MiniportDeviceContext || !DeviceDescriptor) {
        return STATUS_INVALID_PARAMETER;
    }
    if (ChildUid != MAGI_VIDPN_TARGET_ID) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
    }
    return STATUS_MONITOR_NO_MORE_DESCRIPTOR_DATA;
}

NTSTATUS APIENTRY MagiSetPalette(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_SETPALETTE * pSetPalette)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pSetPalette);
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS APIENTRY MagiSetPointerPosition(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_SETPOINTERPOSITION * pSetPointerPosition)
{
    if (!hAdapter || !pSetPointerPosition) {
        return STATUS_INVALID_PARAMETER;
    }
    if (pSetPointerPosition->VidPnSourceId != MAGI_VIDPN_SOURCE_ID) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE;
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MagiSetPointerShape(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_SETPOINTERSHAPE * pSetPointerShape)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pSetPointerShape);
    return STATUS_NOT_SUPPORTED;
}

/* Validate VidPN topology, identity/unspecified scaling & rotation, and any pinned source/target modes. */
static NTSTATUS MagiValidateVidPn(
    _In_ PMAGI_ADAPTER_CTX Ctx,
    _In_ D3DKMDT_HVIDPN hVidPn,
    _In_ BOOLEAN RequirePinnedModes,
    _Out_ PBOOLEAN OutSupported,
    _Out_opt_ PBOOLEAN OutHasActivePath)
{
    CONST DXGK_VIDPN_INTERFACE *         vidPnIf = NULL;
    D3DKMDT_HVIDPNTOPOLOGY               hTopo   = 0;
    CONST DXGK_VIDPNTOPOLOGY_INTERFACE * topoIf  = NULL;
    CONST D3DKMDT_VIDPN_PRESENT_PATH *   path    = NULL;
    SIZE_T                               totalPaths = 0u;
    NTSTATUS                             status;

    *OutSupported = FALSE;
    if (OutHasActivePath) {
        *OutHasActivePath = FALSE;
    }
    if (hVidPn == 0) {
        *OutSupported = TRUE;
        return STATUS_SUCCESS;
    }

    status = Ctx->Dxgk.DxgkCbQueryVidPnInterface(
        hVidPn,
        DXGK_VIDPN_INTERFACE_VERSION_V1,
        &vidPnIf);
    if (!NT_SUCCESS(status) || !vidPnIf) {
        return status;
    }

    status = vidPnIf->pfnGetTopology(hVidPn, &hTopo, &topoIf);
    if (!NT_SUCCESS(status) || !topoIf) {
        return status;
    }

    status = topoIf->pfnGetNumPaths(hTopo, &totalPaths);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (totalPaths == 0u) {
        *OutSupported = TRUE;
        return STATUS_SUCCESS;
    }
    if (totalPaths > 1u) {
        *OutSupported = FALSE;
        return STATUS_SUCCESS;
    }

    status = topoIf->pfnAcquireFirstPathInfo(hTopo, &path);
    if (status == STATUS_GRAPHICS_DATASET_IS_EMPTY) {
        *OutSupported = TRUE;
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(status) || !path) {
        return status;
    }

    if (path->VidPnSourceId != MAGI_VIDPN_SOURCE_ID ||
        path->VidPnTargetId != MAGI_VIDPN_TARGET_ID) {
        topoIf->pfnReleasePathInfo(hTopo, path);
        *OutSupported = FALSE;
        return STATUS_SUCCESS;
    }

    if (!MagiIsAllowedScaling(path->ContentTransformation.Scaling, !RequirePinnedModes) ||
        !MagiIsAllowedRotation(path->ContentTransformation.Rotation, !RequirePinnedModes)) {
        topoIf->pfnReleasePathInfo(hTopo, path);
        *OutSupported = FALSE;
        return STATUS_SUCCESS;
    }

    /* Validate pinned source mode if present (or required during CommitVidPn). */
    {
        D3DKMDT_HVIDPNSOURCEMODESET               hSrcSet = 0;
        CONST DXGK_VIDPNSOURCEMODESET_INTERFACE * srcIf   = NULL;
        CONST D3DKMDT_VIDPN_SOURCE_MODE *         srcMode = NULL;
        BOOLEAN                                   ok      = TRUE;

        status = vidPnIf->pfnAcquireSourceModeSet(hVidPn, MAGI_VIDPN_SOURCE_ID, &hSrcSet, &srcIf);
        if (NT_SUCCESS(status) && srcIf) {
            NTSTATUS pinSt = srcIf->pfnAcquirePinnedModeInfo(hSrcSet, &srcMode);
            if (NT_SUCCESS(pinSt) && srcMode) {
                ULONGLONG minStride = (ULONGLONG)Ctx->PostDisplay.Width * 4ULL;
                if (srcMode->Type != D3DKMDT_RMT_GRAPHICS ||
                    srcMode->Format.Graphics.PrimSurfSize.cx != Ctx->PostDisplay.Width ||
                    srcMode->Format.Graphics.PrimSurfSize.cy != Ctx->PostDisplay.Height ||
                    srcMode->Format.Graphics.VisibleRegionSize.cx != Ctx->PostDisplay.Width ||
                    srcMode->Format.Graphics.VisibleRegionSize.cy != Ctx->PostDisplay.Height ||
                    srcMode->Format.Graphics.PixelValueAccessMode != D3DKMDT_PVAM_DIRECT ||
                    (srcMode->Format.Graphics.Stride & 3u) != 0u ||
                    srcMode->Format.Graphics.Stride > MAGI_MAX_POST_PITCH ||
                    (ULONGLONG)srcMode->Format.Graphics.Stride < minStride ||
                    !MagiIsSupportedPixelFormat(srcMode->Format.Graphics.PixelFormat)) {
                    ok = FALSE;
                }
                srcIf->pfnReleaseModeInfo(hSrcSet, srcMode);
            } else if (RequirePinnedModes) {
                ok = FALSE;
            }
            vidPnIf->pfnReleaseSourceModeSet(hVidPn, hSrcSet);
        } else if (RequirePinnedModes) {
            ok = FALSE;
        }
        if (!ok) {
            topoIf->pfnReleasePathInfo(hTopo, path);
            *OutSupported = FALSE;
            return STATUS_SUCCESS;
        }
    }

    /* Validate pinned target mode if present (or required during CommitVidPn). */
    {
        D3DKMDT_HVIDPNTARGETMODESET               hTgtSet = 0;
        CONST DXGK_VIDPNTARGETMODESET_INTERFACE * tgtIf   = NULL;
        CONST D3DKMDT_VIDPN_TARGET_MODE *         tgtMode = NULL;
        BOOLEAN                                   ok      = TRUE;

        status = vidPnIf->pfnAcquireTargetModeSet(hVidPn, MAGI_VIDPN_TARGET_ID, &hTgtSet, &tgtIf);
        if (NT_SUCCESS(status) && tgtIf) {
            NTSTATUS pinSt = tgtIf->pfnAcquirePinnedModeInfo(hTgtSet, &tgtMode);
            if (NT_SUCCESS(pinSt) && tgtMode) {
                if (tgtMode->VideoSignalInfo.ActiveSize.cx != Ctx->PostDisplay.Width ||
                    tgtMode->VideoSignalInfo.ActiveSize.cy != Ctx->PostDisplay.Height) {
                    ok = FALSE;
                }
                tgtIf->pfnReleaseModeInfo(hTgtSet, tgtMode);
            } else if (RequirePinnedModes) {
                ok = FALSE;
            }
            vidPnIf->pfnReleaseTargetModeSet(hVidPn, hTgtSet);
        } else if (RequirePinnedModes) {
            ok = FALSE;
        }
        if (!ok) {
            topoIf->pfnReleasePathInfo(hTopo, path);
            *OutSupported = FALSE;
            return STATUS_SUCCESS;
        }
    }

    topoIf->pfnReleasePathInfo(hTopo, path);
    if (OutHasActivePath) {
        *OutHasActivePath = TRUE;
    }
    *OutSupported = TRUE;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MagiIsSupportedVidPn(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_ISSUPPORTEDVIDPN * pIsSupportedVidPn)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)hAdapter;
    BOOLEAN           supported = FALSE;
    NTSTATUS          status;

    if (!ctx || !pIsSupportedVidPn) {
        return STATUS_INVALID_PARAMETER;
    }

    if (InterlockedExchange(&ctx->LoggedIsSupVidPn, 1) == 0) {
        MagiKmdRamoopsLog(ctx, "MAGIKMD: IsSupportedVidPn OK\n");
    }

    pIsSupportedVidPn->IsVidPnSupported = FALSE;
    status = MagiValidateVidPn(ctx, pIsSupportedVidPn->hDesiredVidPn, FALSE, &supported, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    pIsSupportedVidPn->IsVidPnSupported = supported;
    return STATUS_SUCCESS;
}

static NTSTATUS MagiPopulateNativeSourceModeSet(
    _In_ PMAGI_ADAPTER_CTX Ctx,
    _In_ D3DKMDT_HVIDPN hVidPn,
    _In_ CONST DXGK_VIDPN_INTERFACE * VidPnIf)
{
    D3DKMDT_HVIDPNSOURCEMODESET                 hSrcSet = 0;
    CONST DXGK_VIDPNSOURCEMODESET_INTERFACE *   srcIf = NULL;
    D3DKMDT_VIDPN_SOURCE_MODE *                 srcMode = NULL;
    D3DDDIFORMAT                                fmts[2];
    ULONG                                       fmtCount = 2u;
    ULONG                                       f;
    NTSTATUS                                    status;
    UINT                                        w = Ctx->PostDisplay.Width;
    UINT                                        h = Ctx->PostDisplay.Height;

    /* Advertise exclusively 32-bit RGB modes (A8R8G8B8 preferred, X8R8G8B8 fallback) matching PresentDisplayOnly 4 Bpp. */
    fmts[0] = D3DDDIFMT_A8R8G8B8;
    fmts[1] = D3DDDIFMT_X8R8G8B8;

    status = VidPnIf->pfnCreateNewSourceModeSet(hVidPn, MAGI_VIDPN_SOURCE_ID, &hSrcSet, &srcIf);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    for (f = 0u; f < fmtCount; f++) {
        srcMode = NULL;
        status = srcIf->pfnCreateNewModeInfo(hSrcSet, &srcMode);
        if (!NT_SUCCESS(status)) {
            VidPnIf->pfnReleaseSourceModeSet(hVidPn, hSrcSet);
            return status;
        }

        srcMode->Type = D3DKMDT_RMT_GRAPHICS;
        srcMode->Format.Graphics.PrimSurfSize.cx      = w;
        srcMode->Format.Graphics.PrimSurfSize.cy      = h;
        srcMode->Format.Graphics.VisibleRegionSize    = srcMode->Format.Graphics.PrimSurfSize;
        srcMode->Format.Graphics.Stride               = Ctx->PostDisplay.Pitch;
        srcMode->Format.Graphics.PixelFormat          = fmts[f];
        srcMode->Format.Graphics.ColorBasis           = D3DKMDT_CB_SCRGB;
        srcMode->Format.Graphics.PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;

        status = srcIf->pfnAddMode(hSrcSet, srcMode);
        if (!NT_SUCCESS(status)) {
            srcIf->pfnReleaseModeInfo(hSrcSet, srcMode);
            VidPnIf->pfnReleaseSourceModeSet(hVidPn, hSrcSet);
            return status;
        }
    }

    status = VidPnIf->pfnAssignSourceModeSet(hVidPn, MAGI_VIDPN_SOURCE_ID, hSrcSet);
    if (!NT_SUCCESS(status)) {
        VidPnIf->pfnReleaseSourceModeSet(hVidPn, hSrcSet);
        return status;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS MagiPopulateNativeTargetModeSet(
    _In_ PMAGI_ADAPTER_CTX Ctx,
    _In_ D3DKMDT_HVIDPN hVidPn,
    _In_ CONST DXGK_VIDPN_INTERFACE * VidPnIf)
{
    D3DKMDT_HVIDPNTARGETMODESET                 hTgtSet = 0;
    CONST DXGK_VIDPNTARGETMODESET_INTERFACE *   tgtIf = NULL;
    D3DKMDT_VIDPN_TARGET_MODE *                 tgtMode = NULL;
    NTSTATUS                                    status;
    UINT                                        w = Ctx->PostDisplay.Width;
    UINT                                        h = Ctx->PostDisplay.Height;

    status = VidPnIf->pfnCreateNewTargetModeSet(hVidPn, MAGI_VIDPN_TARGET_ID, &hTgtSet, &tgtIf);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = tgtIf->pfnCreateNewModeInfo(hTgtSet, &tgtMode);
    if (!NT_SUCCESS(status)) {
        VidPnIf->pfnReleaseTargetModeSet(hVidPn, hTgtSet);
        return status;
    }

    tgtMode->VideoSignalInfo.VideoStandard           = D3DKMDT_VSS_OTHER;
    tgtMode->VideoSignalInfo.TotalSize.cx            = w;
    tgtMode->VideoSignalInfo.TotalSize.cy            = h;
    tgtMode->VideoSignalInfo.ActiveSize.cx           = w;
    tgtMode->VideoSignalInfo.ActiveSize.cy           = h;
    if (Ctx->FullWddmActive) {
        tgtMode->VideoSignalInfo.VSyncFreq.Numerator     = MAGI_DEFAULT_REFRESH;
        tgtMode->VideoSignalInfo.VSyncFreq.Denominator   = 1u;
        tgtMode->VideoSignalInfo.HSyncFreq.Numerator     = h * MAGI_DEFAULT_REFRESH;
        tgtMode->VideoSignalInfo.HSyncFreq.Denominator   = 1u;
        tgtMode->VideoSignalInfo.PixelRate               = (SIZE_T)w * (SIZE_T)h * MAGI_DEFAULT_REFRESH;
    } else {
        /* KMDOD omits DxgkDdiControlInterrupt/GetScanLine; WDK requires NOTSPECIFIED timings. */
        tgtMode->VideoSignalInfo.VSyncFreq.Numerator     = D3DKMDT_FREQUENCY_NOTSPECIFIED;
        tgtMode->VideoSignalInfo.VSyncFreq.Denominator   = D3DKMDT_FREQUENCY_NOTSPECIFIED;
        tgtMode->VideoSignalInfo.HSyncFreq.Numerator     = D3DKMDT_FREQUENCY_NOTSPECIFIED;
        tgtMode->VideoSignalInfo.HSyncFreq.Denominator   = D3DKMDT_FREQUENCY_NOTSPECIFIED;
        tgtMode->VideoSignalInfo.PixelRate               = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    }
    tgtMode->VideoSignalInfo.ScanLineOrdering        = D3DDDI_VSSLO_PROGRESSIVE;
    tgtMode->Preference                              = D3DKMDT_MP_PREFERRED;

    status = tgtIf->pfnAddMode(hTgtSet, tgtMode);
    if (!NT_SUCCESS(status)) {
        tgtIf->pfnReleaseModeInfo(hTgtSet, tgtMode);
        VidPnIf->pfnReleaseTargetModeSet(hVidPn, hTgtSet);
        return status;
    }

    status = VidPnIf->pfnAssignTargetModeSet(hVidPn, MAGI_VIDPN_TARGET_ID, hTgtSet);
    if (!NT_SUCCESS(status)) {
        VidPnIf->pfnReleaseTargetModeSet(hVidPn, hTgtSet);
        return status;
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MagiRecommendFunctionalVidPn(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_RECOMMENDFUNCTIONALVIDPN * CONST pRecommendFunctionalVidPn)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)hAdapter;

    if (!ctx || !pRecommendFunctionalVidPn) {
        return STATUS_INVALID_PARAMETER;
    }

    /* Let dxgkrnl build the functional VidPN via IsSupportedVidPn + EnumVidPnCofuncModality + RecommendMonitorModes. */
    return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
}

NTSTATUS APIENTRY MagiEnumVidPnCofuncModality(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_ENUMVIDPNCOFUNCMODALITY * CONST pEnumCofuncModality)
{
    PMAGI_ADAPTER_CTX                    ctx      = (PMAGI_ADAPTER_CTX)hAdapter;
    D3DKMDT_HVIDPN                       hVidPn;
    CONST DXGK_VIDPN_INTERFACE *         vidPnIf  = NULL;
    D3DKMDT_HVIDPNTOPOLOGY               hTopo    = 0;
    CONST DXGK_VIDPNTOPOLOGY_INTERFACE * topoIf   = NULL;
    CONST D3DKMDT_VIDPN_PRESENT_PATH *   path     = NULL;
    NTSTATUS                             status;

    if (!ctx || !pEnumCofuncModality) {
        return STATUS_INVALID_PARAMETER;
    }

    if (InterlockedExchange(&ctx->LoggedEnumCofunc, 1) == 0) {
        MagiKmdRamoopsLog(ctx, "MAGIKMD: EnumCofunc OK\n");
    }

    hVidPn = pEnumCofuncModality->hConstrainingVidPn;
    status = ctx->Dxgk.DxgkCbQueryVidPnInterface(hVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1, &vidPnIf);
    if (!NT_SUCCESS(status) || !vidPnIf) {
        return status;
    }

    status = vidPnIf->pfnGetTopology(hVidPn, &hTopo, &topoIf);
    if (!NT_SUCCESS(status) || !topoIf) {
        return status;
    }

    status = topoIf->pfnAcquireFirstPathInfo(hTopo, &path);
    if (status == STATUS_GRAPHICS_DATASET_IS_EMPTY) {
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(status)) {
        return status;
    }

    while (path) {
        CONST D3DKMDT_VIDPN_PRESENT_PATH * nextPath = NULL;
        BOOLEAN validPath = (path->VidPnSourceId == MAGI_VIDPN_SOURCE_ID &&
                             path->VidPnTargetId == MAGI_VIDPN_TARGET_ID &&
                             MagiIsAllowedScaling(path->ContentTransformation.Scaling, TRUE) &&
                             MagiIsAllowedRotation(path->ContentTransformation.Rotation, TRUE));
        BOOLEAN isScalePivot = (pEnumCofuncModality->EnumPivotType == D3DKMDT_EPT_SCALING &&
                                pEnumCofuncModality->EnumPivot.VidPnSourceId == path->VidPnSourceId &&
                                pEnumCofuncModality->EnumPivot.VidPnTargetId == path->VidPnTargetId);
        BOOLEAN isRotPivot   = (pEnumCofuncModality->EnumPivotType == D3DKMDT_EPT_ROTATION &&
                                pEnumCofuncModality->EnumPivot.VidPnSourceId == path->VidPnSourceId &&
                                pEnumCofuncModality->EnumPivot.VidPnTargetId == path->VidPnTargetId);
        BOOLEAN needSrc = validPath &&
                          !(pEnumCofuncModality->EnumPivotType == D3DKMDT_EPT_VIDPNSOURCE &&
                            pEnumCofuncModality->EnumPivot.VidPnSourceId == path->VidPnSourceId);
        BOOLEAN needTgt = validPath &&
                          !(pEnumCofuncModality->EnumPivotType == D3DKMDT_EPT_VIDPNTARGET &&
                            pEnumCofuncModality->EnumPivot.VidPnTargetId == path->VidPnTargetId);
        BOOLEAN updScale = validPath && !isScalePivot &&
                           (path->ContentTransformation.Scaling == D3DKMDT_VPPS_UNPINNED ||
                            path->ContentTransformation.Scaling == D3DKMDT_VPPS_NOTSPECIFIED ||
                            path->ContentTransformation.Scaling == D3DKMDT_VPPS_UNINITIALIZED);
        BOOLEAN updRot   = validPath && !isRotPivot &&
                           (path->ContentTransformation.Rotation == D3DKMDT_VPPR_UNPINNED ||
                            path->ContentTransformation.Rotation == D3DKMDT_VPPR_NOTSPECIFIED ||
                            path->ContentTransformation.Rotation == D3DKMDT_VPPR_UNINITIALIZED);

        if (needSrc) {
            D3DKMDT_HVIDPNSOURCEMODESET hCurSrc = 0;
            CONST DXGK_VIDPNSOURCEMODESET_INTERFACE * curSrcIf = NULL;
            if (NT_SUCCESS(vidPnIf->pfnAcquireSourceModeSet(hVidPn, path->VidPnSourceId, &hCurSrc, &curSrcIf))) {
                CONST D3DKMDT_VIDPN_SOURCE_MODE * pinnedSrc = NULL;
                if (curSrcIf && NT_SUCCESS(curSrcIf->pfnAcquirePinnedModeInfo(hCurSrc, &pinnedSrc)) && pinnedSrc) {
                    curSrcIf->pfnReleaseModeInfo(hCurSrc, pinnedSrc);
                    needSrc = FALSE;
                }
                vidPnIf->pfnReleaseSourceModeSet(hVidPn, hCurSrc);
            }
            if (needSrc) {
                status = MagiPopulateNativeSourceModeSet(ctx, hVidPn, vidPnIf);
                if (!NT_SUCCESS(status)) {
                    topoIf->pfnReleasePathInfo(hTopo, path);
                    return status;
                }
            }
        }

        if (needTgt) {
            D3DKMDT_HVIDPNTARGETMODESET hCurTgt = 0;
            CONST DXGK_VIDPNTARGETMODESET_INTERFACE * curTgtIf = NULL;
            if (NT_SUCCESS(vidPnIf->pfnAcquireTargetModeSet(hVidPn, path->VidPnTargetId, &hCurTgt, &curTgtIf))) {
                CONST D3DKMDT_VIDPN_TARGET_MODE * pinnedTgt = NULL;
                if (curTgtIf && NT_SUCCESS(curTgtIf->pfnAcquirePinnedModeInfo(hCurTgt, &pinnedTgt)) && pinnedTgt) {
                    curTgtIf->pfnReleaseModeInfo(hCurTgt, pinnedTgt);
                    needTgt = FALSE;
                }
                vidPnIf->pfnReleaseTargetModeSet(hVidPn, hCurTgt);
            }
            if (needTgt) {
                status = MagiPopulateNativeTargetModeSet(ctx, hVidPn, vidPnIf);
                if (!NT_SUCCESS(status)) {
                    topoIf->pfnReleasePathInfo(hTopo, path);
                    return status;
                }
            }
        }

        if (updScale || updRot) {
            D3DKMDT_VIDPN_PRESENT_PATH upd = *path;
            /* Never overwrite the enumeration pivot's support mask per WDK EnumVidPnCofuncModality rules. */
            if (updScale) {
                RtlZeroMemory(&upd.ContentTransformation.ScalingSupport, sizeof(upd.ContentTransformation.ScalingSupport));
                upd.ContentTransformation.ScalingSupport.Identity = 1u;
            }
            if (updRot) {
                RtlZeroMemory(&upd.ContentTransformation.RotationSupport, sizeof(upd.ContentTransformation.RotationSupport));
                upd.ContentTransformation.RotationSupport.Identity = 1u;
            }
            status = topoIf->pfnUpdatePathSupportInfo(hTopo, &upd);
            if (!NT_SUCCESS(status)) {
                topoIf->pfnReleasePathInfo(hTopo, path);
                return status;
            }
        }

        status = topoIf->pfnAcquireNextPathInfo(hTopo, path, &nextPath);
        topoIf->pfnReleasePathInfo(hTopo, path);
        if (status == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET) {
            break;
        }
        if (!NT_SUCCESS(status)) {
            return status;
        }
        path = nextPath;
    }

    return STATUS_SUCCESS;
}

/* ARM64 device-memory-safe framebuffer zeroing: never uses RtlZeroMemory (dc zva) on MmMapIoSpaceEx mappings. */
static VOID MagiZeroFramebufferBuffer(
    _In_ UCHAR * FbBase,
    _In_ SIZE_T FbBytes,
    _In_ BOOLEAN NonCached)
{
    SIZE_T off = 0u;

    if (!FbBase || FbBytes == 0u) {
        return;
    }

    if (NonCached) {
        while (off < FbBytes && ((((ULONG_PTR)(FbBase + off)) & 3u) != 0u)) {
            WRITE_REGISTER_UCHAR((volatile UCHAR *)(FbBase + off), 0u);
            off++;
        }
        while (off + sizeof(ULONG) <= FbBytes) {
            WRITE_REGISTER_ULONG((volatile ULONG *)(FbBase + off), 0u);
            off += sizeof(ULONG);
        }
        while (off < FbBytes) {
            WRITE_REGISTER_UCHAR((volatile UCHAR *)(FbBase + off), 0u);
            off++;
        }
    } else {
        while (off < FbBytes && ((((ULONG_PTR)(FbBase + off)) & 7u) != 0u)) {
            *(volatile UCHAR *)(FbBase + off) = 0u;
            off++;
        }
        while (off + sizeof(ULONGLONG) <= FbBytes) {
            *(volatile ULONGLONG *)(FbBase + off) = 0ULL;
            off += sizeof(ULONGLONG);
        }
        while (off + sizeof(ULONG) <= FbBytes) {
            *(volatile ULONG *)(FbBase + off) = 0u;
            off += sizeof(ULONG);
        }
        while (off < FbBytes) {
            *(volatile UCHAR *)(FbBase + off) = 0u;
            off++;
        }
    }
    MagiArm64DsbSy();
}

/* ARM64 device-memory-safe framebuffer copy: strictly naturally aligned stores (no unaligned wide stores). */
static VOID MagiCopyToFramebufferBuffer(
    _In_ UCHAR * FbBase,
    _In_ BOOLEAN NonCached,
    _In_ SIZE_T DstOff,
    _In_ const UCHAR * Src,
    _In_ SIZE_T Len)
{
    UCHAR * dst = FbBase + DstOff;
    SIZE_T  off = 0u;

    if (NonCached) {
        while (off < Len && ((((ULONG_PTR)(dst + off)) & 3u) != 0u)) {
            WRITE_REGISTER_UCHAR((volatile UCHAR *)(dst + off), Src[off]);
            off++;
        }
        while (off + sizeof(ULONG) <= Len) {
            ULONG val;
            RtlCopyMemory(&val, Src + off, sizeof(ULONG));
            WRITE_REGISTER_ULONG((volatile ULONG *)(dst + off), val);
            off += sizeof(ULONG);
        }
        while (off < Len) {
            WRITE_REGISTER_UCHAR((volatile UCHAR *)(dst + off), Src[off]);
            off++;
        }
    } else {
        while (off < Len && ((((ULONG_PTR)(dst + off)) & 7u) != 0u)) {
            *(volatile UCHAR *)(dst + off) = Src[off];
            off++;
        }
        while (off + sizeof(ULONGLONG) <= Len) {
            ULONGLONG val64;
            RtlCopyMemory(&val64, Src + off, sizeof(ULONGLONG));
            *(volatile ULONGLONG *)(dst + off) = val64;
            off += sizeof(ULONGLONG);
        }
        while (off + sizeof(ULONG) <= Len) {
            ULONG val32;
            RtlCopyMemory(&val32, Src + off, sizeof(ULONG));
            *(volatile ULONG *)(dst + off) = val32;
            off += sizeof(ULONG);
        }
        while (off < Len) {
            *(volatile UCHAR *)(dst + off) = Src[off];
            off++;
        }
    }
}

NTSTATUS APIENTRY MagiSetVidPnSourceVisibility(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_SETVIDPNSOURCEVISIBILITY * pSetVidPnSourceVisibility)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)hAdapter;
    BOOLEAN           vis;

    if (!ctx || !pSetVidPnSourceVisibility) {
        return STATUS_INVALID_PARAMETER;
    }
    if (pSetVidPnSourceVisibility->VidPnSourceId != MAGI_VIDPN_SOURCE_ID) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE;
    }

    vis = pSetVidPnSourceVisibility->Visible;

    /* Serialize visibility + blanking against PresentDisplayOnly and MagiUnmapPostDisplay. */
    ExAcquireFastMutex(&ctx->DisplayLock);
    ctx->SourceVisible = vis;
    /* Preserve UEFI GOP framebuffer until first PresentDisplayOnly arrives. */
    if (!vis && ctx->DisplayActive && ctx->PresentCount > 0ULL &&
        ctx->FramebufferVa && ctx->FramebufferBytes > 0u) {
        MagiZeroFramebufferBuffer(
            (UCHAR *)ctx->FramebufferVa,
            ctx->FramebufferBytes,
            ctx->FramebufferNonCached);
    }
    ExReleaseFastMutex(&ctx->DisplayLock);

    if (InterlockedExchange(&ctx->LoggedVis, 1) == 0) {
        MagiKmdRamoopsLog(ctx, vis ? "MAGIKMD: Vis=1\n" : "MAGIKMD: Vis=0\n");
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MagiCommitVidPn(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_COMMITVIDPN * CONST pCommitVidPn)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)hAdapter;
    BOOLEAN           supported = FALSE;
    BOOLEAN           hasActivePath = FALSE;
    NTSTATUS          status;

    if (!ctx || !pCommitVidPn) {
        return STATUS_INVALID_PARAMETER;
    }
    if (pCommitVidPn->AffectedVidPnSourceId != D3DDDI_ID_ALL &&
        pCommitVidPn->AffectedVidPnSourceId != MAGI_VIDPN_SOURCE_ID) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE;
    }

    status = MagiValidateVidPn(ctx, pCommitVidPn->hFunctionalVidPn, TRUE, &supported, &hasActivePath);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (!supported) {
        return STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED;
    }

    {
        BOOLEAN committed = (pCommitVidPn->hFunctionalVidPn != 0 && hasActivePath) ? TRUE : FALSE;
        ExAcquireFastMutex(&ctx->DisplayLock);
        ctx->VidPnCommitted = committed;
        ExReleaseFastMutex(&ctx->DisplayLock);
        if (committed && InterlockedExchange(&ctx->LoggedCommit, 1) == 0) {
            MagiKmdRamoopsLog(ctx, "MAGIKMD: CommitVidPn OK\n");
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MagiUpdateActiveVidPnPresentPath(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH * CONST pUpdateActiveVidPnPresentPath)
{
    CONST D3DKMDT_VIDPN_PRESENT_PATH * path;

    if (!hAdapter || !pUpdateActiveVidPnPresentPath) {
        return STATUS_INVALID_PARAMETER;
    }

    path = &pUpdateActiveVidPnPresentPath->VidPnPresentPathInfo;
    if (path->VidPnSourceId != MAGI_VIDPN_SOURCE_ID ||
        path->VidPnTargetId != MAGI_VIDPN_TARGET_ID) {
        return STATUS_GRAPHICS_INVALID_VIDPN_TOPOLOGY;
    }
    if (!MagiIsAllowedScaling(path->ContentTransformation.Scaling, FALSE) ||
        !MagiIsAllowedRotation(path->ContentTransformation.Rotation, FALSE)) {
        return STATUS_GRAPHICS_PATH_CONTENT_GEOMETRY_TRANSFORMATION_NOT_SUPPORTED;
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MagiRecommendMonitorModes(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_RECOMMENDMONITORMODES * CONST pRecommendMonitorModes)
{
    PMAGI_ADAPTER_CTX                    ctx = (PMAGI_ADAPTER_CTX)hAdapter;
    D3DKMDT_MONITOR_SOURCE_MODE *        mode = NULL;
    NTSTATUS                             status;
    UINT                                 w;
    UINT                                 h;

    if (!ctx || !pRecommendMonitorModes || !pRecommendMonitorModes->pMonitorSourceModeSetInterface) {
        return STATUS_INVALID_PARAMETER;
    }
    if (pRecommendMonitorModes->VideoPresentTargetId != MAGI_VIDPN_TARGET_ID) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
    }

    w = ctx->PostDisplay.Width;
    h = ctx->PostDisplay.Height;

    status = pRecommendMonitorModes->pMonitorSourceModeSetInterface->pfnCreateNewModeInfo(
        pRecommendMonitorModes->hMonitorSourceModeSet,
        &mode);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    mode->VideoSignalInfo.VideoStandard         = D3DKMDT_VSS_OTHER;
    mode->VideoSignalInfo.TotalSize.cx          = w;
    mode->VideoSignalInfo.TotalSize.cy          = h;
    mode->VideoSignalInfo.ActiveSize.cx         = w;
    mode->VideoSignalInfo.ActiveSize.cy         = h;
    if (ctx->FullWddmActive) {
        mode->VideoSignalInfo.VSyncFreq.Numerator   = MAGI_DEFAULT_REFRESH;
        mode->VideoSignalInfo.VSyncFreq.Denominator = 1u;
        mode->VideoSignalInfo.HSyncFreq.Numerator   = h * MAGI_DEFAULT_REFRESH;
        mode->VideoSignalInfo.HSyncFreq.Denominator = 1u;
        mode->VideoSignalInfo.PixelRate             = (SIZE_T)w * (SIZE_T)h * MAGI_DEFAULT_REFRESH;
    } else {
        mode->VideoSignalInfo.VSyncFreq.Numerator   = D3DKMDT_FREQUENCY_NOTSPECIFIED;
        mode->VideoSignalInfo.VSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
        mode->VideoSignalInfo.HSyncFreq.Numerator   = D3DKMDT_FREQUENCY_NOTSPECIFIED;
        mode->VideoSignalInfo.HSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
        mode->VideoSignalInfo.PixelRate             = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    }
    mode->VideoSignalInfo.ScanLineOrdering      = D3DDDI_VSSLO_PROGRESSIVE;
    mode->ColorBasis                            = D3DKMDT_CB_SRGB;
    mode->ColorCoeffDynamicRanges.FirstChannel  = 8u;
    mode->ColorCoeffDynamicRanges.SecondChannel = 8u;
    mode->ColorCoeffDynamicRanges.ThirdChannel  = 8u;
    mode->ColorCoeffDynamicRanges.FourthChannel = 0u;
    mode->Origin                                = D3DKMDT_MCO_DRIVER;
    mode->Preference                            = D3DKMDT_MP_PREFERRED;

    status = pRecommendMonitorModes->pMonitorSourceModeSetInterface->pfnAddMode(
        pRecommendMonitorModes->hMonitorSourceModeSet,
        mode);
    if (!NT_SUCCESS(status)) {
        pRecommendMonitorModes->pMonitorSourceModeSetInterface->pfnReleaseModeInfo(
            pRecommendMonitorModes->hMonitorSourceModeSet,
            mode);
        if (status != STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET) {
            return status;
        }
    }

    if (InterlockedExchange(&ctx->LoggedMonModes, 1) == 0) {
        MagiKmdRamoopsLog(ctx, "MAGIKMD: RecommendMonModes OK\n");
    }

    return STATUS_SUCCESS;
}

static VOID MagiBlitRectChecked(
    _In_ UCHAR * FbBase,
    _In_ SIZE_T FbBytes,
    _In_ BOOLEAN NonCached,
    _In_ UINT Width,
    _In_ UINT Height,
    _In_ SIZE_T DstPitch,
    _In_ const UCHAR * SrcBase,
    _In_ LONG SrcPitch,
    _In_ ULONG Bpp,
    _In_ const RECT * R)
{
    LONG    left;
    LONG    top;
    LONG    right;
    LONG    bottom;
    LONG    y;
    SIZE_T  rowBytes;

    if (!FbBase || !SrcBase || SrcPitch <= 0 || Bpp != 4u) {
        return;
    }

    left   = (R->left   < 0) ? 0 : R->left;
    top    = (R->top    < 0) ? 0 : R->top;
    right  = (R->right  > (LONG)Width)  ? (LONG)Width  : R->right;
    bottom = (R->bottom > (LONG)Height) ? (LONG)Height : R->bottom;
    /* Check left < right BEFORE casting right to SIZE_T so negative R->right never wraps around. */
    if (left >= right || top >= bottom) {
        return;
    }
    if ((SIZE_T)right * (SIZE_T)Bpp > (SIZE_T)SrcPitch) {
        right = (LONG)((SIZE_T)SrcPitch / (SIZE_T)Bpp);
        if (left >= right) {
            return;
        }
    }

    rowBytes = (SIZE_T)(right - left) * (SIZE_T)Bpp;
    for (y = top; y < bottom; y++) {
        SIZE_T dstOff = (SIZE_T)y * DstPitch + (SIZE_T)left * (SIZE_T)Bpp;
        SIZE_T srcOff = (SIZE_T)y * (SIZE_T)SrcPitch + (SIZE_T)left * (SIZE_T)Bpp;
        if (dstOff + rowBytes > FbBytes) {
            break;
        }
        MagiCopyToFramebufferBuffer(FbBase, NonCached, dstOff, SrcBase + srcOff, rowBytes);
    }
}

NTSTATUS APIENTRY MagiPresentDisplayOnly(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_PRESENT_DISPLAYONLY * pPresentDisplayOnly)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)hAdapter;
    ULONG             i;
    BOOLEAN           didBlit = FALSE;
    BOOLEAN           firstPresent = FALSE;

    if (!ctx || !pPresentDisplayOnly) {
        return STATUS_INVALID_PARAMETER;
    }
    if (pPresentDisplayOnly->VidPnSourceId != MAGI_VIDPN_SOURCE_ID) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE;
    }
    if (pPresentDisplayOnly->Flags.Rotate) {
        return STATUS_NOT_SUPPORTED;
    }
    if (pPresentDisplayOnly->BytesPerPixel != 4u || pPresentDisplayOnly->Pitch <= 0) {
        return STATUS_INVALID_PARAMETER;
    }
    if ((pPresentDisplayOnly->NumMoves > 0u && !pPresentDisplayOnly->pMoves) ||
        (pPresentDisplayOnly->NumDirtyRects > 0u && !pPresentDisplayOnly->pDirtyRect)) {
        return STATUS_INVALID_PARAMETER;
    }

    /* Hold DisplayLock across the entire framebuffer blit so MagiUnmapPostDisplay cannot unmap VA mid-copy.
     * Per WDK KMDOD (BDD::PresentDisplayOnly), do NOT skip when SourceVisible == FALSE because dxgkrnl
     * submits the initial/wake full frame before SetVidPnSourceVisibility(TRUE) and sends only incremental
     * dirty/move deltas afterward. */
    ExAcquireFastMutex(&ctx->DisplayLock);
    if (ctx->DisplayActive && ctx->FramebufferVa &&
        ctx->FramebufferBytes > 0u && pPresentDisplayOnly->pSource) {
        UCHAR * fbBase    = (UCHAR *)ctx->FramebufferVa;
        SIZE_T  fbBytes   = ctx->FramebufferBytes;
        BOOLEAN nonCached = ctx->FramebufferNonCached;
        UINT    w         = ctx->PostDisplay.Width;
        UINT    h         = ctx->PostDisplay.Height;
        SIZE_T  dstPitch  = (SIZE_T)ctx->PostDisplay.Pitch;
        BOOLEAN hasMoves  = (pPresentDisplayOnly->NumMoves > 0u);
        BOOLEAN hasDirty  = (pPresentDisplayOnly->NumDirtyRects > 0u);

        if (hasMoves || hasDirty) {
            /* Per WDK DXGKDDI_PRESENTDISPLAYONLY, process all Move dest rects before Dirty rects;
             * pSource already holds the fully composited post-move image in cached system memory. */
            if (hasMoves) {
                for (i = 0u; i < pPresentDisplayOnly->NumMoves; i++) {
                    MagiBlitRectChecked(
                        fbBase, fbBytes, nonCached, w, h, dstPitch,
                        (const UCHAR *)pPresentDisplayOnly->pSource,
                        pPresentDisplayOnly->Pitch,
                        pPresentDisplayOnly->BytesPerPixel,
                        &pPresentDisplayOnly->pMoves[i].DestRect);
                }
            }
            if (hasDirty) {
                for (i = 0u; i < pPresentDisplayOnly->NumDirtyRects; i++) {
                    MagiBlitRectChecked(
                        fbBase, fbBytes, nonCached, w, h, dstPitch,
                        (const UCHAR *)pPresentDisplayOnly->pSource,
                        pPresentDisplayOnly->Pitch,
                        pPresentDisplayOnly->BytesPerPixel,
                        &pPresentDisplayOnly->pDirtyRect[i]);
                }
            }
        } else {
            RECT full;
            full.left   = 0;
            full.top    = 0;
            full.right  = (LONG)w;
            full.bottom = (LONG)h;
            MagiBlitRectChecked(
                fbBase, fbBytes, nonCached, w, h, dstPitch,
                (const UCHAR *)pPresentDisplayOnly->pSource,
                pPresentDisplayOnly->Pitch,
                pPresentDisplayOnly->BytesPerPixel,
                &full);
        }

        /* Drain ARM64 Normal Non-Cacheable / WC store buffer to DRAM so VOP2 DMA sees fresh pixels. */
        MagiArm64DsbSy();
        didBlit = TRUE;
        if (InterlockedIncrement64((volatile LONG64 *)&ctx->PresentCount) == 1LL) {
            firstPresent = TRUE;
        }
    }
    ExReleaseFastMutex(&ctx->DisplayLock);

    if (!didBlit) {
        if (InterlockedExchange(&ctx->LoggedPresentSkip, 1) == 0) {
            MagiKmdRamoopsLog(ctx, "MAGIKMD: PresentSkip (inactive/null)\n");
        }
    } else if (firstPresent) {
        MagiKmdRamoopsLog(ctx, "MAGIKMD: FirstPresent OK\n");
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MagiQueryVidPnHWCapability(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_QUERYVIDPNHWCAPABILITY * pVidPnHWCaps)
{
    if (!hAdapter || !pVidPnHWCaps) {
        return STATUS_INVALID_PARAMETER;
    }
    if (pVidPnHWCaps->SourceId != MAGI_VIDPN_SOURCE_ID) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE;
    }
    if (pVidPnHWCaps->TargetId != MAGI_VIDPN_TARGET_ID) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
    }
    RtlZeroMemory(&pVidPnHWCaps->VidPnHWCaps, sizeof(pVidPnHWCaps->VidPnHWCaps));
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MagiStopDeviceAndReleasePostDisplayOwnership(
    _In_ PVOID MiniportDeviceContext,
    _In_ D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
    _Out_ PDXGK_DISPLAY_INFORMATION DisplayInfo)
{
    PMAGI_ADAPTER_CTX        ctx = (PMAGI_ADAPTER_CTX)MiniportDeviceContext;
    DXGK_DISPLAY_INFORMATION savedPost;
    BOOLEAN                  active = FALSE;

    if (!ctx || !DisplayInfo) {
        return STATUS_INVALID_PARAMETER;
    }
    if (TargetId != MAGI_VIDPN_TARGET_ID && TargetId != D3DDDI_ID_UNINITIALIZED) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
    }

    ExAcquireFastMutex(&ctx->DisplayLock);
    active    = ctx->DisplayActive;
    savedPost = ctx->PostDisplay;
    ExReleaseFastMutex(&ctx->DisplayLock);

    if (active) {
        /* Unconditionally restore VOP2 scanout to PostDisplay.PhysicAddress (idempotent) before release. */
        if (ReadBooleanAcquire(&ctx->VopHwFlipActive) && savedPost.PhysicAddress.QuadPart > 0) {
            (VOID)MagiVopFlipAddress(ctx, (ULONGLONG)savedPost.PhysicAddress.QuadPart);
        }
        *DisplayInfo = savedPost;
    } else {
        RtlZeroMemory(DisplayInfo, sizeof(*DisplayInfo));
    }
    DisplayInfo->TargetId = (TargetId == D3DDDI_ID_UNINITIALIZED) ? MAGI_VIDPN_TARGET_ID : TargetId;
    DisplayInfo->AcpiId   = 0u;
    MagiTeardownAdapterHardware(ctx);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MagiSystemDisplayEnable(
    _In_ PVOID MiniportDeviceContext,
    _In_ D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
    _In_ PDXGKARG_SYSTEM_DISPLAY_ENABLE_FLAGS Flags,
    _Out_ UINT * Width,
    _Out_ UINT * Height,
    _Out_ D3DDDIFORMAT * ColorFormat)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)MiniportDeviceContext;
    PVOID             fbVa;
    SIZE_T            fbBytes;
    ULONGLONG         physAddr;

    UNREFERENCED_PARAMETER(Flags);
    if (!ctx || !Width || !Height || !ColorFormat) {
        return STATUS_INVALID_PARAMETER;
    }
    if (TargetId != MAGI_VIDPN_TARGET_ID && TargetId != D3DDDI_ID_UNINITIALIZED) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
    }
    if (!ReadBooleanAcquire(&ctx->DisplayActive)) {
        return STATUS_UNSUCCESSFUL;
    }
    KeMemoryBarrier();
    fbVa     = ctx->FramebufferVa;
    fbBytes  = ctx->FramebufferBytes;
    physAddr = (ctx->PostDisplay.PhysicAddress.QuadPart > 0)
                   ? (ULONGLONG)ctx->PostDisplay.PhysicAddress.QuadPart
                   : 0ULL;
    if (!fbVa || fbBytes == 0u) {
        return STATUS_UNSUCCESSFUL;
    }

    /* Unconditionally restore VOP2 scanout to PostDisplay.PhysicAddress at HIGH_LEVEL so BSOD pixels are visible. */
    if (ReadBooleanAcquire(&ctx->VopHwFlipActive) && physAddr > 0ULL) {
        (VOID)MagiVopFlipAddressDirectNoSync(ctx, physAddr);
    }
    ctx->SourceVisible = TRUE;

    *Width       = ctx->PostDisplay.Width;
    *Height      = ctx->PostDisplay.Height;
    *ColorFormat = D3DDDIFMT_A8R8G8B8;
    return STATUS_SUCCESS;
}

VOID APIENTRY MagiSystemDisplayWrite(
    _In_ PVOID MiniportDeviceContext,
    _In_reads_bytes_(SourceHeight * SourceStride) PVOID Source,
    _In_ UINT SourceWidth,
    _In_ UINT SourceHeight,
    _In_ UINT SourceStride,
    _In_ UINT PositionX,
    _In_ UINT PositionY)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)MiniportDeviceContext;
    UCHAR *           fbBase;
    SIZE_T            fbBytes;
    BOOLEAN           nonCached;
    UINT              width;
    UINT              height;
    SIZE_T            dstPitch;
    D3DDDIFORMAT      fmt;
    UINT              row;
    ULONG             bpp;
    SIZE_T            copyBytes;
    const UCHAR *     src = (const UCHAR *)Source;

    if (!ctx || !src || !ReadBooleanAcquire(&ctx->DisplayActive)) {
        return;
    }
    /* Acquire-barrier snapshot at HIGH_LEVEL (mutex cannot be acquired during bugcheck). */
    KeMemoryBarrier();
    fbBase    = (UCHAR *)ctx->FramebufferVa;
    fbBytes   = ctx->FramebufferBytes;
    nonCached = ctx->FramebufferNonCached;
    width     = ctx->PostDisplay.Width;
    height    = ctx->PostDisplay.Height;
    dstPitch  = (SIZE_T)ctx->PostDisplay.Pitch;
    fmt       = ctx->PostDisplay.ColorFormat;

    if (!fbBase || fbBytes == 0u) {
        return;
    }
    bpp = MagiFormatBpp(fmt);
    if (bpp == 0u || PositionX >= width || PositionY >= height) {
        return;
    }

    if (SourceWidth > width - PositionX) {
        SourceWidth = width - PositionX;
    }
    if (SourceHeight > height - PositionY) {
        SourceHeight = height - PositionY;
    }

    copyBytes = (SIZE_T)SourceWidth * (SIZE_T)bpp;
    if (copyBytes > SourceStride) {
        copyBytes = SourceStride;
    }
    if (copyBytes == 0u || SourceHeight == 0u) {
        return;
    }

    for (row = 0u; row < SourceHeight; row++) {
        SIZE_T dstOff = (SIZE_T)(PositionY + row) * dstPitch
                      + (SIZE_T)PositionX * (SIZE_T)bpp;
        if (dstOff + copyBytes > fbBytes) {
            break;
        }
        MagiCopyToFramebufferBuffer(fbBase, nonCached, dstOff, src + (SIZE_T)row * (SIZE_T)SourceStride, copyBytes);
    }
    MagiArm64DsbSy();
}
