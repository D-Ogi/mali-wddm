/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Stage M3 Display-Only KMDOD callbacks: UEFI GOP framebuffer handoff, single-output VidPN
 * presentation, bounds-checked PresentDisplayOnly blitter, and bugcheck system display.
 */

#include "magikmd.h"

static ULONG MagiFormatBpp(D3DDDIFORMAT fmt)
{
    switch (fmt) {
        case D3DDDIFMT_A8R8G8B8:
        case D3DDDIFMT_X8R8G8B8:
        case D3DDDIFMT_A8B8G8R8:
        case D3DDDIFMT_X8B8G8R8:
            return 4u;
        case D3DDDIFMT_R8G8B8:
            return 3u;
        case D3DDDIFMT_R5G6B5:
            return 2u;
        default:
            return 0u;
    }
}

NTSTATUS MagiAcquireAndMapPostDisplay(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    NTSTATUS status;
    SIZE_T   fbBytes;

    if (!Ctx || !Ctx->Dxgk.DxgkCbAcquirePostDisplayOwnership) {
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(&Ctx->PostDisplay, sizeof(Ctx->PostDisplay));
    status = Ctx->Dxgk.DxgkCbAcquirePostDisplayOwnership(
        Ctx->Dxgk.DeviceHandle,
        &Ctx->PostDisplay);

    if (!NT_SUCCESS(status) || Ctx->PostDisplay.Width == 0u || Ctx->PostDisplay.Height == 0u) {
        /* Fallback defaults allow headless/early bring-up without crashing StartDevice. */
        Ctx->PostDisplay.Width       = MAGI_DEFAULT_WIDTH;
        Ctx->PostDisplay.Height      = MAGI_DEFAULT_HEIGHT;
        Ctx->PostDisplay.Pitch       = MAGI_DEFAULT_WIDTH * 4u;
        Ctx->PostDisplay.ColorFormat = D3DDDIFMT_X8R8G8B8;
        Ctx->PostDisplay.TargetId    = MAGI_VIDPN_TARGET_ID;
        Ctx->DisplayActive           = FALSE;
        return STATUS_SUCCESS;
    }

    if (Ctx->PostDisplay.Pitch == 0u) {
        ULONG bpp = MagiFormatBpp(Ctx->PostDisplay.ColorFormat);
        if (bpp == 0u) {
            bpp = 4u;
            Ctx->PostDisplay.ColorFormat = D3DDDIFMT_X8R8G8B8;
        }
        Ctx->PostDisplay.Pitch = Ctx->PostDisplay.Width * bpp;
    }

    fbBytes = (SIZE_T)Ctx->PostDisplay.Pitch * (SIZE_T)Ctx->PostDisplay.Height;
    if (Ctx->PostDisplay.PhysicAddress.QuadPart == 0 || fbBytes == 0u ||
        fbBytes / Ctx->PostDisplay.Pitch != Ctx->PostDisplay.Height) {
        Ctx->DisplayActive = FALSE;
        return STATUS_SUCCESS;
    }

    Ctx->FramebufferNonCached = FALSE;
    Ctx->FramebufferVa = MmMapIoSpaceEx(
        Ctx->PostDisplay.PhysicAddress,
        fbBytes,
        PAGE_READWRITE | PAGE_WRITECOMBINE);
    if (!Ctx->FramebufferVa) {
        Ctx->FramebufferVa = MmMapIoSpaceEx(
            Ctx->PostDisplay.PhysicAddress,
            fbBytes,
            PAGE_READWRITE | PAGE_NOCACHE);
        if (Ctx->FramebufferVa) {
            Ctx->FramebufferNonCached = TRUE;
        }
    }
    if (!Ctx->FramebufferVa) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Ctx->FramebufferBytes = fbBytes;
    Ctx->DisplayActive    = TRUE;
    Ctx->SourceVisible    = TRUE;
    return STATUS_SUCCESS;
}

VOID MagiUnmapPostDisplay(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    if (!Ctx) {
        return;
    }
    if (Ctx->FramebufferVa && Ctx->FramebufferBytes > 0u) {
        MmUnmapIoSpace(Ctx->FramebufferVa, Ctx->FramebufferBytes);
    }
    Ctx->FramebufferVa    = NULL;
    Ctx->FramebufferBytes = 0u;
    Ctx->DisplayActive    = FALSE;
}

NTSTATUS APIENTRY MagiQueryChildRelations(
    _In_ PVOID MiniportDeviceContext,
    _Out_writes_bytes_(ChildRelationsSize) PDXGK_CHILD_DESCRIPTOR ChildRelations,
    _In_ ULONG ChildRelationsSize)
{
    ULONG count;

    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    if (!ChildRelations || ChildRelationsSize < 2u * sizeof(DXGK_CHILD_DESCRIPTOR)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    count = ChildRelationsSize / sizeof(DXGK_CHILD_DESCRIPTOR);
    RtlZeroMemory(ChildRelations, ChildRelationsSize);

    /* Child 0: integrated MIPI-DSI / UEFI GOP display output. */
    ChildRelations[0].ChildDeviceType = TypeVideoOutput;
    ChildRelations[0].ChildCapabilities.Type.VideoOutput.InterfaceTechnology = D3DKMDT_VOT_INTERNAL;
    ChildRelations[0].ChildCapabilities.Type.VideoOutput.MonitorOrientationAwareness =
        D3DKMDT_MOA_INTERRUPTIBLE;
    ChildRelations[0].ChildCapabilities.Type.VideoOutput.SupportsSdtvModes = FALSE;
    ChildRelations[0].ChildCapabilities.HpdAwareness = HpdAwarenessAlwaysConnected;
    ChildRelations[0].AcpiUid  = 0u;
    ChildRelations[0].ChildUid = MAGI_VIDPN_TARGET_ID;

    /* Final entry remains zeroed (TypeUninitialized terminator). */
    UNREFERENCED_PARAMETER(count);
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
            ChildStatus->HotPlug.Connected = ctx->DisplayActive ? TRUE : TRUE;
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
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(ChildUid);
    UNREFERENCED_PARAMETER(DeviceDescriptor);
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
    UNREFERENCED_PARAMETER(hAdapter);
    if (!pSetPointerPosition) {
        return STATUS_INVALID_PARAMETER;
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

NTSTATUS APIENTRY MagiIsSupportedVidPn(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_ISSUPPORTEDVIDPN * pIsSupportedVidPn)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)hAdapter;
    CONST DXGK_VIDPN_INTERFACE * vidPnIf = NULL;
    D3DKMDT_HVIDPNTOPOLOGY       hTopo = 0;
    CONST DXGK_VIDPNTOPOLOGY_INTERFACE * topoIf = NULL;
    SIZE_T                       numPaths = 0;
    NTSTATUS                     status;

    if (!ctx || !pIsSupportedVidPn) {
        return STATUS_INVALID_PARAMETER;
    }

    pIsSupportedVidPn->IsVidPnSupported = FALSE;
    if (pIsSupportedVidPn->hDesiredVidPn == 0) {
        pIsSupportedVidPn->IsVidPnSupported = TRUE;
        return STATUS_SUCCESS;
    }

    status = ctx->Dxgk.DxgkCbQueryVidPnInterface(
        pIsSupportedVidPn->hDesiredVidPn,
        DXGK_VIDPN_INTERFACE_VERSION_V1,
        &vidPnIf);
    if (!NT_SUCCESS(status) || !vidPnIf) {
        return status;
    }

    status = vidPnIf->pfnGetTopology(pIsSupportedVidPn->hDesiredVidPn, &hTopo, &topoIf);
    if (!NT_SUCCESS(status) || !topoIf) {
        return status;
    }

    status = topoIf->pfnGetNumPathsFromSource(hTopo, MAGI_VIDPN_SOURCE_ID, &numPaths);
    if (status == STATUS_GRAPHICS_SOURCE_NOT_IN_TOPOLOGY) {
        pIsSupportedVidPn->IsVidPnSupported = TRUE;
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(status)) {
        return status;
    }

    pIsSupportedVidPn->IsVidPnSupported = (numPaths <= 1u) ? TRUE : FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS MagiPopulateNativeSourceModeSet(
    _In_ PMAGI_ADAPTER_CTX Ctx,
    _In_ D3DKMDT_HVIDPN hVidPn,
    _In_ CONST DXGK_VIDPN_INTERFACE * VidPnIf,
    _In_ BOOLEAN PinMode)
{
    D3DKMDT_HVIDPNSOURCEMODESET                 hSrcSet = 0;
    CONST DXGK_VIDPNSOURCEMODESET_INTERFACE *   srcIf = NULL;
    D3DKMDT_VIDPN_SOURCE_MODE *                 srcMode = NULL;
    D3DKMDT_VIDEO_PRESENT_SOURCE_MODE_ID        srcModeId = 0u;
    D3DDDIFORMAT                                fmts[2];
    ULONG                                       fmtCount = 1u;
    ULONG                                       f;
    NTSTATUS                                    status;
    UINT                                        w = Ctx->PostDisplay.Width;
    UINT                                        h = Ctx->PostDisplay.Height;

    fmts[0] = Ctx->PostDisplay.ColorFormat;
    if (fmts[0] == D3DDDIFMT_A8R8G8B8) {
        fmts[1]  = D3DDDIFMT_X8R8G8B8;
        fmtCount = 2u;
    } else if (fmts[0] == D3DDDIFMT_X8R8G8B8) {
        fmts[1]  = D3DDDIFMT_A8R8G8B8;
        fmtCount = 2u;
    }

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
        srcMode->Format.Graphics.ColorBasis           = D3DKMDT_CB_SRGB;
        srcMode->Format.Graphics.PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;
        /* Cache ModeId BEFORE pfnAddMode releases ownership of srcMode (WDK d3dkmddi.h:7297). */
        if (f == 0u) {
            srcModeId = srcMode->Id;
        }

        status = srcIf->pfnAddMode(hSrcSet, srcMode);
        if (!NT_SUCCESS(status)) {
            srcIf->pfnReleaseModeInfo(hSrcSet, srcMode);
            VidPnIf->pfnReleaseSourceModeSet(hVidPn, hSrcSet);
            return status;
        }
    }

    if (PinMode) {
        status = srcIf->pfnPinMode(hSrcSet, srcModeId);
        if (!NT_SUCCESS(status)) {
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
    _In_ CONST DXGK_VIDPN_INTERFACE * VidPnIf,
    _In_ BOOLEAN PinMode)
{
    D3DKMDT_HVIDPNTARGETMODESET                 hTgtSet = 0;
    CONST DXGK_VIDPNTARGETMODESET_INTERFACE *   tgtIf = NULL;
    D3DKMDT_VIDPN_TARGET_MODE *                 tgtMode = NULL;
    D3DKMDT_VIDEO_PRESENT_TARGET_MODE_ID        tgtModeId;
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
    tgtMode->VideoSignalInfo.VSyncFreq.Numerator     = MAGI_DEFAULT_REFRESH;
    tgtMode->VideoSignalInfo.VSyncFreq.Denominator   = 1u;
    tgtMode->VideoSignalInfo.HSyncFreq.Numerator     = h * MAGI_DEFAULT_REFRESH;
    tgtMode->VideoSignalInfo.HSyncFreq.Denominator   = 1u;
    tgtMode->VideoSignalInfo.PixelRate               = (SIZE_T)w * (SIZE_T)h * MAGI_DEFAULT_REFRESH;
    tgtMode->VideoSignalInfo.ScanLineOrdering        = D3DDDI_VSSLO_PROGRESSIVE;
    tgtMode->Preference                              = D3DKMDT_MP_PREFERRED;
    /* Cache ModeId BEFORE pfnAddMode releases ownership of tgtMode (WDK d3dkmddi.h:7410). */
    tgtModeId = tgtMode->Id;

    status = tgtIf->pfnAddMode(hTgtSet, tgtMode);
    if (!NT_SUCCESS(status)) {
        tgtIf->pfnReleaseModeInfo(hTgtSet, tgtMode);
        VidPnIf->pfnReleaseTargetModeSet(hVidPn, hTgtSet);
        return status;
    }

    if (PinMode) {
        status = tgtIf->pfnPinMode(hTgtSet, tgtModeId);
        if (!NT_SUCCESS(status)) {
            VidPnIf->pfnReleaseTargetModeSet(hVidPn, hTgtSet);
            return status;
        }
    }

    status = VidPnIf->pfnAssignTargetModeSet(hVidPn, MAGI_VIDPN_TARGET_ID, hTgtSet);
    if (!NT_SUCCESS(status)) {
        VidPnIf->pfnReleaseTargetModeSet(hVidPn, hTgtSet);
        return status;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS MagiPopulateNativeSourceAndTargetModes(
    _In_ PMAGI_ADAPTER_CTX Ctx,
    _In_ D3DKMDT_HVIDPN hVidPn,
    _In_ CONST DXGK_VIDPN_INTERFACE * VidPnIf,
    _In_ BOOLEAN PinModes)
{
    NTSTATUS status = MagiPopulateNativeSourceModeSet(Ctx, hVidPn, VidPnIf, PinModes);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    return MagiPopulateNativeTargetModeSet(Ctx, hVidPn, VidPnIf, PinModes);
}

NTSTATUS APIENTRY MagiRecommendFunctionalVidPn(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_RECOMMENDFUNCTIONALVIDPN * CONST pRecommendFunctionalVidPn)
{
    PMAGI_ADAPTER_CTX                    ctx = (PMAGI_ADAPTER_CTX)hAdapter;
    CONST DXGK_VIDPN_INTERFACE *         vidPnIf = NULL;
    D3DKMDT_HVIDPNTOPOLOGY               hTopo = 0;
    CONST DXGK_VIDPNTOPOLOGY_INTERFACE * topoIf = NULL;
    D3DKMDT_VIDPN_PRESENT_PATH *         path = NULL;
    NTSTATUS                             status;

    if (!ctx || !pRecommendFunctionalVidPn) {
        return STATUS_INVALID_PARAMETER;
    }

    status = ctx->Dxgk.DxgkCbQueryVidPnInterface(
        pRecommendFunctionalVidPn->hRecommendedFunctionalVidPn,
        DXGK_VIDPN_INTERFACE_VERSION_V1,
        &vidPnIf);
    if (!NT_SUCCESS(status) || !vidPnIf) {
        return status;
    }

    status = vidPnIf->pfnGetTopology(
        pRecommendFunctionalVidPn->hRecommendedFunctionalVidPn,
        &hTopo,
        &topoIf);
    if (!NT_SUCCESS(status) || !topoIf) {
        return status;
    }

    status = topoIf->pfnCreateNewPathInfo(hTopo, &path);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    path->VidPnSourceId = MAGI_VIDPN_SOURCE_ID;
    path->VidPnTargetId = MAGI_VIDPN_TARGET_ID;
    path->ImportanceOrdinal = D3DKMDT_VPPI_PRIMARY;
    path->ContentTransformation.Scaling = D3DKMDT_VPPS_IDENTITY;
    path->ContentTransformation.ScalingSupport.Identity = 1u;
    path->ContentTransformation.Rotation = D3DKMDT_VPPR_IDENTITY;
    path->ContentTransformation.RotationSupport.Identity = 1u;
    path->VisibleFromActiveTLOffset.cx = 0;
    path->VisibleFromActiveTLOffset.cy = 0;
    path->VisibleFromActiveBROffset.cx = 0;
    path->VisibleFromActiveBROffset.cy = 0;
    path->VidPnTargetColorBasis = D3DKMDT_CB_SRGB;
    path->VidPnTargetColorCoeffDynamicRanges.FirstChannel  = 8u;
    path->VidPnTargetColorCoeffDynamicRanges.SecondChannel = 8u;
    path->VidPnTargetColorCoeffDynamicRanges.ThirdChannel  = 8u;
    path->VidPnTargetColorCoeffDynamicRanges.FourthChannel = 0u;
    path->Content = D3DKMDT_VPPC_GRAPHICS;
    path->CopyProtection.CopyProtectionType = D3DKMDT_VPPMT_NOPROTECTION;
    path->GammaRamp.Type = D3DDDI_GAMMARAMP_DEFAULT;

    status = topoIf->pfnAddPath(hTopo, path);
    if (!NT_SUCCESS(status)) {
        topoIf->pfnReleasePathInfo(hTopo, path);
        return status;
    }

    return MagiPopulateNativeSourceAndTargetModes(
        ctx,
        pRecommendFunctionalVidPn->hRecommendedFunctionalVidPn,
        vidPnIf,
        TRUE);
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
        BOOLEAN needSrc = (path->VidPnSourceId == MAGI_VIDPN_SOURCE_ID) &&
                          !(pEnumCofuncModality->EnumPivotType == D3DKMDT_EPT_VIDPNSOURCE &&
                            pEnumCofuncModality->EnumPivot.VidPnSourceId == path->VidPnSourceId);
        BOOLEAN needTgt = (path->VidPnTargetId == MAGI_VIDPN_TARGET_ID) &&
                          !(pEnumCofuncModality->EnumPivotType == D3DKMDT_EPT_VIDPNTARGET &&
                            pEnumCofuncModality->EnumPivot.VidPnTargetId == path->VidPnTargetId);
        BOOLEAN updScale = (path->ContentTransformation.Scaling == D3DKMDT_VPPS_UNPINNED) &&
                           !(pEnumCofuncModality->EnumPivotType == D3DKMDT_EPT_SCALING &&
                             pEnumCofuncModality->EnumPivot.VidPnSourceId == path->VidPnSourceId &&
                             pEnumCofuncModality->EnumPivot.VidPnTargetId == path->VidPnTargetId);
        BOOLEAN updRot   = (path->ContentTransformation.Rotation == D3DKMDT_VPPR_UNPINNED) &&
                           !(pEnumCofuncModality->EnumPivotType == D3DKMDT_EPT_ROTATION &&
                             pEnumCofuncModality->EnumPivot.VidPnSourceId == path->VidPnSourceId &&
                             pEnumCofuncModality->EnumPivot.VidPnTargetId == path->VidPnTargetId);

        if (needSrc) {
            D3DKMDT_HVIDPNSOURCEMODESET hCurSrc = 0;
            CONST DXGK_VIDPNSOURCEMODESET_INTERFACE * curSrcIf = NULL;
            if (NT_SUCCESS(vidPnIf->pfnAcquireSourceModeSet(hVidPn, path->VidPnSourceId, &hCurSrc, &curSrcIf))) {
                CONST D3DKMDT_VIDPN_SOURCE_MODE * pinnedSrc = NULL;
                if (NT_SUCCESS(curSrcIf->pfnAcquirePinnedModeInfo(hCurSrc, &pinnedSrc)) && pinnedSrc) {
                    curSrcIf->pfnReleaseModeInfo(hCurSrc, pinnedSrc);
                    needSrc = FALSE;
                }
                vidPnIf->pfnReleaseSourceModeSet(hVidPn, hCurSrc);
            }
            if (needSrc) {
                status = MagiPopulateNativeSourceModeSet(ctx, hVidPn, vidPnIf, FALSE);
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
                if (NT_SUCCESS(curTgtIf->pfnAcquirePinnedModeInfo(hCurTgt, &pinnedTgt)) && pinnedTgt) {
                    curTgtIf->pfnReleaseModeInfo(hCurTgt, pinnedTgt);
                    needTgt = FALSE;
                }
                vidPnIf->pfnReleaseTargetModeSet(hVidPn, hCurTgt);
            }
            if (needTgt) {
                status = MagiPopulateNativeTargetModeSet(ctx, hVidPn, vidPnIf, FALSE);
                if (!NT_SUCCESS(status)) {
                    topoIf->pfnReleasePathInfo(hTopo, path);
                    return status;
                }
            }
        }

        if (updScale || updRot) {
            D3DKMDT_VIDPN_PRESENT_PATH upd = *path;
            /* Always populate BOTH ScalingSupport and RotationSupport on every pfnUpdatePathSupportInfo
             * call so dxgkrnl never rejects a zeroed support mask when only one field was unpinned. */
            RtlZeroMemory(&upd.ContentTransformation.ScalingSupport, sizeof(upd.ContentTransformation.ScalingSupport));
            upd.ContentTransformation.ScalingSupport.Identity = 1u;
            RtlZeroMemory(&upd.ContentTransformation.RotationSupport, sizeof(upd.ContentTransformation.RotationSupport));
            upd.ContentTransformation.RotationSupport.Identity = 1u;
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

static VOID MagiZeroFramebuffer(_In_ PMAGI_ADAPTER_CTX Ctx)
{
    if (!Ctx || !Ctx->FramebufferVa || Ctx->FramebufferBytes == 0u) {
        return;
    }
    if (!Ctx->FramebufferNonCached) {
        RtlZeroMemory(Ctx->FramebufferVa, Ctx->FramebufferBytes);
        return;
    }
    /* Avoid RtlZeroMemory (dc zva) on ARM64 Device-nGnRnE (PAGE_NOCACHE) memory. */
    {
        SIZE_T words = Ctx->FramebufferBytes / sizeof(ULONG);
        SIZE_T i;
        volatile ULONG * dst = (volatile ULONG *)Ctx->FramebufferVa;
        for (i = 0u; i < words; i++) {
            WRITE_REGISTER_ULONG(&dst[i], 0u);
        }
    }
}

static VOID MagiCopyToFramebuffer(
    _In_ PMAGI_ADAPTER_CTX Ctx,
    _In_ SIZE_T DstOff,
    _In_ const UCHAR * Src,
    _In_ SIZE_T Len)
{
    UCHAR * dst = (UCHAR *)Ctx->FramebufferVa + DstOff;
    if (!Ctx->FramebufferNonCached) {
        RtlCopyMemory(dst, Src, Len);
        return;
    }
    /* Handle arbitrary alignment + trailing bytes safely on ARM64 Device-nGnRnE memory. */
    {
        SIZE_T off = 0u;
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
    }
}

NTSTATUS APIENTRY MagiSetVidPnSourceVisibility(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_SETVIDPNSOURCEVISIBILITY * pSetVidPnSourceVisibility)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)hAdapter;
    if (!ctx || !pSetVidPnSourceVisibility) {
        return STATUS_INVALID_PARAMETER;
    }

    /* SetVidPnSourceVisibility: preserve UEFI GOP framebuffer until first PresentDisplayOnly arrives. */
    ctx->SourceVisible = pSetVidPnSourceVisibility->Visible;
    if (!ctx->SourceVisible && ctx->PresentCount > 0LL && ctx->FramebufferVa && ctx->FramebufferBytes > 0u) {
        MagiZeroFramebuffer(ctx);
    }
    if (!ctx->LoggedVis) {
        ctx->LoggedVis = TRUE;
        MagiKmdRamoopsLog(ctx, ctx->SourceVisible ? "MAGIKMD: Vis=1\n" : "MAGIKMD: Vis=0\n");
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MagiCommitVidPn(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_COMMITVIDPN * CONST pCommitVidPn)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)hAdapter;
    if (!ctx || !pCommitVidPn) {
        return STATUS_INVALID_PARAMETER;
    }
    ctx->VidPnCommitted = TRUE;
    if (!ctx->LoggedCommit) {
        ctx->LoggedCommit = TRUE;
        MagiKmdRamoopsLog(ctx, "MAGIKMD: CommitVidPn OK\n");
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MagiUpdateActiveVidPnPresentPath(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH * CONST pUpdateActiveVidPnPresentPath)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!pUpdateActiveVidPnPresentPath) {
        return STATUS_INVALID_PARAMETER;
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
    mode->VideoSignalInfo.VSyncFreq.Numerator   = MAGI_DEFAULT_REFRESH;
    mode->VideoSignalInfo.VSyncFreq.Denominator = 1u;
    mode->VideoSignalInfo.HSyncFreq.Numerator   = h * MAGI_DEFAULT_REFRESH;
    mode->VideoSignalInfo.HSyncFreq.Denominator = 1u;
    mode->VideoSignalInfo.PixelRate             = (SIZE_T)w * (SIZE_T)h * MAGI_DEFAULT_REFRESH;
    mode->VideoSignalInfo.ScanLineOrdering      = D3DDDI_VSSLO_PROGRESSIVE;
    mode->ColorBasis                            = D3DKMDT_CB_SRGB;
    mode->ColorCoeffDynamicRanges.FirstChannel  = 8u;
    mode->ColorCoeffDynamicRanges.SecondChannel = 8u;
    mode->ColorCoeffDynamicRanges.ThirdChannel  = 8u;
    mode->ColorCoeffDynamicRanges.FourthChannel = 8u;
    mode->Origin                                = D3DKMDT_MCO_DRIVER;
    mode->Preference                            = D3DKMDT_MP_PREFERRED;

    status = pRecommendMonitorModes->pMonitorSourceModeSetInterface->pfnAddMode(
        pRecommendMonitorModes->hMonitorSourceModeSet,
        mode);
    if (!NT_SUCCESS(status)) {
        pRecommendMonitorModes->pMonitorSourceModeSetInterface->pfnReleaseModeInfo(
            pRecommendMonitorModes->hMonitorSourceModeSet,
            mode);
        return status;
    }

    return STATUS_SUCCESS;
}

static VOID MagiBlitRectChecked(
    _In_ PMAGI_ADAPTER_CTX Ctx,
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
    SIZE_T  dstPitch = (SIZE_T)Ctx->PostDisplay.Pitch;

    if (!Ctx->FramebufferVa || !SrcBase || SrcPitch <= 0 || Bpp != 4u) {
        return;
    }

    left   = (R->left   < 0) ? 0 : R->left;
    top    = (R->top    < 0) ? 0 : R->top;
    right  = (R->right  > (LONG)Ctx->PostDisplay.Width)  ? (LONG)Ctx->PostDisplay.Width  : R->right;
    bottom = (R->bottom > (LONG)Ctx->PostDisplay.Height) ? (LONG)Ctx->PostDisplay.Height : R->bottom;
    if (left >= right || top >= bottom) {
        return;
    }

    rowBytes = (SIZE_T)(right - left) * (SIZE_T)Bpp;
    for (y = top; y < bottom; y++) {
        SIZE_T dstOff = (SIZE_T)y * dstPitch + (SIZE_T)left * (SIZE_T)Bpp;
        SIZE_T srcOff = (SIZE_T)y * (SIZE_T)SrcPitch + (SIZE_T)left * (SIZE_T)Bpp;
        if (dstOff + rowBytes > Ctx->FramebufferBytes) {
            break;
        }
        MagiCopyToFramebuffer(Ctx, dstOff, SrcBase + srcOff, rowBytes);
    }
}

NTSTATUS APIENTRY MagiPresentDisplayOnly(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_PRESENT_DISPLAYONLY * pPresentDisplayOnly)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)hAdapter;
    ULONG             i;

    if (!ctx || !pPresentDisplayOnly) {
        return STATUS_INVALID_PARAMETER;
    }

    if (InterlockedIncrement64((volatile LONG64 *)&ctx->PresentCount) == 1LL) {
        MagiKmdRamoopsLog(ctx, "MAGIKMD: FirstPresent OK\n");
    }
    if (!ctx->DisplayActive || !ctx->FramebufferVa || !pPresentDisplayOnly->pSource) {
        return STATUS_SUCCESS;
    }
    if (pPresentDisplayOnly->BytesPerPixel != 4u || pPresentDisplayOnly->Pitch <= 0) {
        return STATUS_SUCCESS;
    }

    {
        BOOLEAN hasMoves = (pPresentDisplayOnly->NumMoves > 0u && pPresentDisplayOnly->pMoves != NULL);
        BOOLEAN hasDirty = (pPresentDisplayOnly->NumDirtyRects > 0u && pPresentDisplayOnly->pDirtyRect != NULL);

        if (hasMoves || hasDirty) {
            /* Per WDK DXGKDDI_PRESENTDISPLAYONLY, process all Move dest rects before Dirty rects;
             * pSource already holds the fully composited post-move image in cached system memory. */
            if (hasMoves) {
                for (i = 0u; i < pPresentDisplayOnly->NumMoves; i++) {
                    MagiBlitRectChecked(
                        ctx,
                        (const UCHAR *)pPresentDisplayOnly->pSource,
                        pPresentDisplayOnly->Pitch,
                        pPresentDisplayOnly->BytesPerPixel,
                        &pPresentDisplayOnly->pMoves[i].DestRect);
                }
            }
            if (hasDirty) {
                for (i = 0u; i < pPresentDisplayOnly->NumDirtyRects; i++) {
                    MagiBlitRectChecked(
                        ctx,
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
            full.right  = (LONG)ctx->PostDisplay.Width;
            full.bottom = (LONG)ctx->PostDisplay.Height;
            MagiBlitRectChecked(
                ctx,
                (const UCHAR *)pPresentDisplayOnly->pSource,
                pPresentDisplayOnly->Pitch,
                pPresentDisplayOnly->BytesPerPixel,
                &full);
        }
    }

    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MagiQueryVidPnHWCapability(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_QUERYVIDPNHWCAPABILITY * pVidPnHWCaps)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!pVidPnHWCaps) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(&pVidPnHWCaps->VidPnHWCaps, sizeof(pVidPnHWCaps->VidPnHWCaps));
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MagiStopDeviceAndReleasePostDisplayOwnership(
    _In_ PVOID MiniportDeviceContext,
    _In_ D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
    _Out_ PDXGK_DISPLAY_INFORMATION DisplayInfo)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)MiniportDeviceContext;

    UNREFERENCED_PARAMETER(TargetId);
    if (!ctx || !DisplayInfo) {
        return STATUS_INVALID_PARAMETER;
    }

    *DisplayInfo = ctx->PostDisplay;
    MagiVopSetVSyncEnable(ctx, FALSE);
    MagiQuiesceAndMaskAllIrqs(ctx);
    MagiMmuCleanup(ctx);
    MagiUnmapPostDisplay(ctx);
    MagiUnmapMaliMmio(ctx);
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

    UNREFERENCED_PARAMETER(TargetId);
    UNREFERENCED_PARAMETER(Flags);
    if (!ctx || !Width || !Height || !ColorFormat) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!ctx->DisplayActive || !ctx->FramebufferVa) {
        return STATUS_UNSUCCESSFUL;
    }

    *Width       = ctx->PostDisplay.Width;
    *Height      = ctx->PostDisplay.Height;
    *ColorFormat = ctx->PostDisplay.ColorFormat;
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
    UINT              row;
    ULONG             bpp;
    SIZE_T            copyBytes;
    const UCHAR *     src = (const UCHAR *)Source;

    if (!ctx || !ctx->DisplayActive || !ctx->FramebufferVa || !src) {
        return;
    }
    bpp = MagiFormatBpp(ctx->PostDisplay.ColorFormat);
    if (bpp == 0u) {
        return;
    }
    if (PositionX >= ctx->PostDisplay.Width || PositionY >= ctx->PostDisplay.Height) {
        return;
    }

    if (SourceWidth > ctx->PostDisplay.Width - PositionX) {
        SourceWidth = ctx->PostDisplay.Width - PositionX;
    }
    if (SourceHeight > ctx->PostDisplay.Height - PositionY) {
        SourceHeight = ctx->PostDisplay.Height - PositionY;
    }

    copyBytes = (SIZE_T)SourceWidth * (SIZE_T)bpp;
    if (copyBytes > SourceStride) {
        copyBytes = SourceStride;
    }

    for (row = 0u; row < SourceHeight; row++) {
        SIZE_T dstOff = (SIZE_T)(PositionY + row) * (SIZE_T)ctx->PostDisplay.Pitch
                      + (SIZE_T)PositionX * (SIZE_T)bpp;
        if (dstOff + copyBytes > ctx->FramebufferBytes) {
            break;
        }
        MagiCopyToFramebuffer(ctx, dstOff, src + (SIZE_T)row * (SIZE_T)SourceStride, copyBytes);
    }
}
