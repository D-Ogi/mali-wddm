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

    Ctx->FramebufferVa = MmMapIoSpaceEx(
        Ctx->PostDisplay.PhysicAddress,
        fbBytes,
        PAGE_READWRITE | PAGE_WRITECOMBINE);
    if (!Ctx->FramebufferVa) {
        Ctx->FramebufferVa = MmMapIoSpaceEx(
            Ctx->PostDisplay.PhysicAddress,
            fbBytes,
            PAGE_READWRITE | PAGE_NOCACHE);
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
    UNREFERENCED_PARAMETER(pSetPointerPosition);
    return STATUS_NOT_SUPPORTED;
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

static NTSTATUS MagiPinNativeSourceAndTargetModes(
    _In_ PMAGI_ADAPTER_CTX Ctx,
    _In_ D3DKMDT_HVIDPN hVidPn,
    _In_ CONST DXGK_VIDPN_INTERFACE * VidPnIf)
{
    D3DKMDT_HVIDPNSOURCEMODESET                 hSrcSet = 0;
    CONST DXGK_VIDPNSOURCEMODESET_INTERFACE *   srcIf = NULL;
    D3DKMDT_VIDPN_SOURCE_MODE *                 srcMode = NULL;
    D3DKMDT_HVIDPNTARGETMODESET                 hTgtSet = 0;
    CONST DXGK_VIDPNTARGETMODESET_INTERFACE *   tgtIf = NULL;
    D3DKMDT_VIDPN_TARGET_MODE *                 tgtMode = NULL;
    NTSTATUS                                    status;
    UINT                                        w = Ctx->PostDisplay.Width;
    UINT                                        h = Ctx->PostDisplay.Height;

    /* 1. Source mode set matching UEFI GOP linear framebuffer. */
    status = VidPnIf->pfnCreateNewSourceModeSet(hVidPn, MAGI_VIDPN_SOURCE_ID, &hSrcSet, &srcIf);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = srcIf->pfnCreateNewModeInfo(hSrcSet, &srcMode);
    if (!NT_SUCCESS(status)) {
        VidPnIf->pfnReleaseSourceModeSet(hVidPn, hSrcSet);
        return status;
    }

    srcMode->Type = D3DKMDT_RMT_GRAPHICS;
    srcMode->Format.Graphics.PrimSurfSize.cx     = w;
    srcMode->Format.Graphics.PrimSurfSize.cy     = h;
    srcMode->Format.Graphics.VisibleRegionSize   = srcMode->Format.Graphics.PrimSurfSize;
    srcMode->Format.Graphics.Stride              = Ctx->PostDisplay.Pitch;
    srcMode->Format.Graphics.PixelFormat         = Ctx->PostDisplay.ColorFormat;
    srcMode->Format.Graphics.ColorBasis          = D3DKMDT_CB_SRGB;
    srcMode->Format.Graphics.PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;

    status = srcIf->pfnAddMode(hSrcSet, srcMode);
    if (!NT_SUCCESS(status)) {
        srcIf->pfnReleaseModeInfo(hSrcSet, srcMode);
        VidPnIf->pfnReleaseSourceModeSet(hVidPn, hSrcSet);
        return status;
    }

    status = srcIf->pfnPinMode(hSrcSet, srcMode->Id);
    if (!NT_SUCCESS(status)) {
        VidPnIf->pfnReleaseSourceModeSet(hVidPn, hSrcSet);
        return status;
    }

    status = VidPnIf->pfnAssignSourceModeSet(hVidPn, MAGI_VIDPN_SOURCE_ID, hSrcSet);
    if (!NT_SUCCESS(status)) {
        VidPnIf->pfnReleaseSourceModeSet(hVidPn, hSrcSet);
        return status;
    }

    /* 2. Target mode set matching UEFI GOP panel timing. */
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

    status = tgtIf->pfnAddMode(hTgtSet, tgtMode);
    if (!NT_SUCCESS(status)) {
        tgtIf->pfnReleaseModeInfo(hTgtSet, tgtMode);
        VidPnIf->pfnReleaseTargetModeSet(hVidPn, hTgtSet);
        return status;
    }

    status = tgtIf->pfnPinMode(hTgtSet, tgtMode->Id);
    if (!NT_SUCCESS(status)) {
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

    return MagiPinNativeSourceAndTargetModes(
        ctx,
        pRecommendFunctionalVidPn->hRecommendedFunctionalVidPn,
        vidPnIf);
}

NTSTATUS APIENTRY MagiEnumVidPnCofuncModality(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_ENUMVIDPNCOFUNCMODALITY * CONST pEnumCofuncModality)
{
    PMAGI_ADAPTER_CTX            ctx = (PMAGI_ADAPTER_CTX)hAdapter;
    CONST DXGK_VIDPN_INTERFACE * vidPnIf = NULL;
    NTSTATUS                     status;

    if (!ctx || !pEnumCofuncModality) {
        return STATUS_INVALID_PARAMETER;
    }

    status = ctx->Dxgk.DxgkCbQueryVidPnInterface(
        pEnumCofuncModality->hConstrainingVidPn,
        DXGK_VIDPN_INTERFACE_VERSION_V1,
        &vidPnIf);
    if (!NT_SUCCESS(status) || !vidPnIf) {
        return status;
    }

    if (pEnumCofuncModality->EnumPivotType == D3DKMDT_EPT_NOPIVOT) {
        (VOID)MagiPinNativeSourceAndTargetModes(
            ctx,
            pEnumCofuncModality->hConstrainingVidPn,
            vidPnIf);
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MagiSetVidPnSourceVisibility(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_SETVIDPNSOURCEVISIBILITY * pSetVidPnSourceVisibility)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)hAdapter;
    if (!ctx || !pSetVidPnSourceVisibility) {
        return STATUS_INVALID_PARAMETER;
    }

    ctx->SourceVisible = pSetVidPnSourceVisibility->Visible;
    if (!ctx->SourceVisible && ctx->FramebufferVa && ctx->FramebufferBytes > 0u) {
        RtlZeroMemory(ctx->FramebufferVa, ctx->FramebufferBytes);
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
    UCHAR * dstBase = (UCHAR *)Ctx->FramebufferVa;
    SIZE_T  dstPitch = (SIZE_T)Ctx->PostDisplay.Pitch;

    if (!dstBase || !SrcBase || SrcPitch <= 0 || Bpp != 4u) {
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
        RtlCopyMemory(dstBase + dstOff, SrcBase + srcOff, rowBytes);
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

    ctx->PresentCount++;
    if (!ctx->DisplayActive || !ctx->FramebufferVa || !pPresentDisplayOnly->pSource) {
        return STATUS_SUCCESS;
    }
    if (pPresentDisplayOnly->BytesPerPixel != 4u || pPresentDisplayOnly->Pitch <= 0) {
        return STATUS_SUCCESS;
    }

    if (pPresentDisplayOnly->NumDirtyRects > 0u && pPresentDisplayOnly->pDirtyRect) {
        for (i = 0u; i < pPresentDisplayOnly->NumDirtyRects; i++) {
            MagiBlitRectChecked(
                ctx,
                (const UCHAR *)pPresentDisplayOnly->pSource,
                pPresentDisplayOnly->Pitch,
                pPresentDisplayOnly->BytesPerPixel,
                &pPresentDisplayOnly->pDirtyRect[i]);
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
    ctx->Started = FALSE;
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
    SIZE_T            copyBytes;
    const UCHAR *     src = (const UCHAR *)Source;
    UCHAR *           dst;

    if (!ctx || !ctx->DisplayActive || !ctx->FramebufferVa || !src) {
        return;
    }
    if (PositionX >= ctx->PostDisplay.Width || PositionY >= ctx->PostDisplay.Height) {
        return;
    }

    if (PositionX + SourceWidth > ctx->PostDisplay.Width) {
        SourceWidth = ctx->PostDisplay.Width - PositionX;
    }
    if (PositionY + SourceHeight > ctx->PostDisplay.Height) {
        SourceHeight = ctx->PostDisplay.Height - PositionY;
    }

    copyBytes = (SIZE_T)SourceWidth * 4u;
    if (copyBytes > SourceStride) {
        copyBytes = SourceStride;
    }

    dst = (UCHAR *)ctx->FramebufferVa;
    for (row = 0u; row < SourceHeight; row++) {
        SIZE_T dstOff = (SIZE_T)(PositionY + row) * (SIZE_T)ctx->PostDisplay.Pitch
                      + (SIZE_T)PositionX * 4u;
        if (dstOff + copyBytes > ctx->FramebufferBytes) {
            break;
        }
        RtlCopyMemory(dst + dstOff, src + (SIZE_T)row * (SIZE_T)SourceStride, copyBytes);
    }
}
