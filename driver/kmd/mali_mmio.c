/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Stage M4 read-only Mali-G52 MMIO positive control, QueryAdapterInfo, and flavour-gated Escape.
 *
 * All Mali register offsets come exclusively from driver/kmd/mali_regs.generated.h (CLAUDE.md #1).
 * Release flavour compiles out raw MMIO read escapes completely (CLAUDE.md #10).
 */

#include "magikmd.h"

#ifdef MAGI_WDDM_LAB_FLAVOUR
const char g_MagiLabEscMarker[] = MAGI_LAB_ESC_MARKER;
#endif

static ULONG MagiReadReg32(_In_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Offset)
{
    if (!Ctx || !Ctx->MaliMmioVa || (Offset & 3u) != 0u || (SIZE_T)(Offset + 4u) > Ctx->MaliMmioBytes) {
        return 0u;
    }
    Ctx->MmIoReadCount++;
    return READ_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Ctx->MaliMmioVa + Offset));
}

static ULONGLONG MagiReadReg64(_In_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG OffsetLo, _In_ ULONG OffsetHi)
{
    ULONGLONG lo = (ULONGLONG)MagiReadReg32(Ctx, OffsetLo);
    ULONGLONG hi = (ULONGLONG)MagiReadReg32(Ctx, OffsetHi);
    return lo | (hi << 32);
}

VOID MagiPopulateBaseCaps(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    if (!Ctx) {
        return;
    }

    RtlZeroMemory(&Ctx->Caps, sizeof(Ctx->Caps));
    Ctx->Caps.magic     = MAGI_CAPS_MAGIC;
    Ctx->Caps.version   = MAGI_CAPS_VERSION;
    Ctx->Caps.size      = sizeof(magi_adapter_caps_v1_t);
    Ctx->Caps.flags     = MAGI_CAP_FLAG_DISPLAY_ONLY;
#ifdef MAGI_WDDM_LAB_FLAVOUR
    Ctx->Caps.flags    |= MAGI_CAP_FLAG_LAB_FLAVOUR;
#endif
    Ctx->Caps.luid_low  = Ctx->AdapterLuid.LowPart;
    Ctx->Caps.luid_high = (uint32_t)Ctx->AdapterLuid.HighPart;
    Ctx->Caps.kmd_major = MAGI_KMD_VER_MAJOR;
    Ctx->Caps.kmd_minor = MAGI_KMD_VER_MINOR;
    Ctx->Caps.kmd_patch = MAGI_KMD_VER_PATCH;
}

NTSTATUS MagiProbeMaliMmioReadOnly(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_opt_ PCM_RESOURCE_LIST TranslatedResources)
{
    ULONG i;
    ULONG j;
    ULONG memIdx = 0u;
    PHYSICAL_ADDRESS foundBase;
    SIZE_T           foundLen = 0u;
    ULONG            rawGpuId;

    if (!Ctx || !TranslatedResources) {
        return STATUS_SUCCESS;
    }

    foundBase.QuadPart = 0;
    for (i = 0u; i < TranslatedResources->Count; i++) {
        PCM_FULL_RESOURCE_DESCRIPTOR full = &TranslatedResources->List[i];
        for (j = 0u; j < full->PartialResourceList.Count; j++) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR desc = &full->PartialResourceList.PartialDescriptors[j];
            if (desc->Type == CmResourceTypeMemory) {
                if (memIdx == 0u && desc->u.Memory.Length >= 0x4000u) {
                    foundBase = desc->u.Memory.Start;
                    foundLen  = desc->u.Memory.Length;
                } else if (memIdx == 1u && desc->u.Memory.Length >= 0x2000u && !Ctx->VopMmioVa) {
                    Ctx->VopMmioVa = (volatile ULONG *)MmMapIoSpaceEx(
                        desc->u.Memory.Start,
                        desc->u.Memory.Length,
                        PAGE_READWRITE | PAGE_NOCACHE);
                    if (Ctx->VopMmioVa) {
                        Ctx->VopMmioPhys  = desc->u.Memory.Start;
                        Ctx->VopMmioBytes = desc->u.Memory.Length;
                    }
                } else if (memIdx == 2u && desc->u.Memory.Length >= 0x1000u && !Ctx->PmuMmioVa) {
                    Ctx->PmuMmioVa = (volatile ULONG *)MmMapIoSpaceEx(
                        desc->u.Memory.Start,
                        desc->u.Memory.Length,
                        PAGE_READWRITE | PAGE_NOCACHE);
                    if (Ctx->PmuMmioVa) {
                        Ctx->PmuMmioPhys  = desc->u.Memory.Start;
                        Ctx->PmuMmioBytes = desc->u.Memory.Length;
                    }
                }
                memIdx++;
            }
        }
    }

    if (foundLen == 0u || foundBase.QuadPart == 0) {
        return STATUS_SUCCESS;
    }

    Ctx->MaliMmioVa = (volatile ULONG *)MmMapIoSpaceEx(
        foundBase,
        foundLen,
        PAGE_READWRITE | PAGE_NOCACHE);
    if (!Ctx->MaliMmioVa) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Ctx->MaliMmioPhys  = foundBase;
    Ctx->MaliMmioBytes = foundLen;

    /* Positive-control read-only register identity sweep (zero writes). */
    rawGpuId = MagiReadReg32(Ctx, MALI_REG_GPU_ID);
    mali_gpu_id_decode(rawGpuId, &Ctx->GpuId);

    if (!Ctx->GpuId.supported || !mali_profile_resolve(&Ctx->GpuId, &Ctx->Profile)) {
        /* Fail closed for GPU acceleration; display-only mode remains unaffected. */
        Ctx->MaliProbed   = FALSE;
        Ctx->Caps.gpu_id  = rawGpuId;
        return STATUS_SUCCESS;
    }

    Ctx->Caps.gpu_id             = rawGpuId;
    Ctx->Caps.l2_features        = MagiReadReg32(Ctx, MALI_REG_L2_FEATURES);
    Ctx->Caps.tiler_features     = MagiReadReg32(Ctx, MALI_REG_TILER_FEATURES);
    Ctx->Caps.mem_features       = MagiReadReg32(Ctx, MALI_REG_MEM_FEATURES);
    Ctx->Caps.mmu_features       = MagiReadReg32(Ctx, MALI_REG_MMU_FEATURES);
    Ctx->Caps.as_present         = MagiReadReg32(Ctx, MALI_REG_AS_PRESENT);
    Ctx->Caps.js_present         = MagiReadReg32(Ctx, MALI_REG_JS_PRESENT);
    Ctx->Caps.coherency_features = MagiReadReg32(Ctx, MALI_REG_COHERENCY_FEATURES);
    Ctx->Caps.shader_present     = MagiReadReg64(Ctx, MALI_REG_SHADER_PRESENT_LO, MALI_REG_SHADER_PRESENT_HI);
    Ctx->Caps.tiler_present      = MagiReadReg64(Ctx, MALI_REG_TILER_PRESENT_LO, MALI_REG_TILER_PRESENT_HI);
    Ctx->Caps.l2_present         = MagiReadReg64(Ctx, MALI_REG_L2_PRESENT_LO, MALI_REG_L2_PRESENT_HI);

    mali_mmu_features_decode(Ctx->Caps.mmu_features, &Ctx->Caps.va_bits, &Ctx->Caps.pa_bits);
    if (Ctx->Profile.uses_aarch64_lpae) {
        Ctx->Caps.flags |= MAGI_CAP_FLAG_LPAE_MMU;
    }

    Ctx->MaliProbed = TRUE;
    return STATUS_SUCCESS;
}

VOID MagiUnmapMaliMmio(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    if (!Ctx) {
        return;
    }
    if (Ctx->MaliMmioVa && Ctx->MaliMmioBytes > 0u) {
        MmUnmapIoSpace((PVOID)Ctx->MaliMmioVa, Ctx->MaliMmioBytes);
    }
    if (Ctx->VopMmioVa && Ctx->VopMmioBytes > 0u) {
        MmUnmapIoSpace((PVOID)Ctx->VopMmioVa, Ctx->VopMmioBytes);
    }
    if (Ctx->PmuMmioVa && Ctx->PmuMmioBytes > 0u) {
        MmUnmapIoSpace((PVOID)Ctx->PmuMmioVa, Ctx->PmuMmioBytes);
    }
    Ctx->MaliMmioVa    = NULL;
    Ctx->MaliMmioBytes = 0u;
    Ctx->VopMmioVa     = NULL;
    Ctx->VopMmioBytes  = 0u;
    Ctx->PmuMmioVa     = NULL;
    Ctx->PmuMmioBytes  = 0u;
    Ctx->MaliProbed    = FALSE;
    Ctx->GpuPowered    = FALSE;
}

NTSTATUS APIENTRY MagiQueryAdapterInfo(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_QUERYADAPTERINFO * pQueryAdapterInfo)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)hAdapter;

    if (!ctx || !pQueryAdapterInfo || !pQueryAdapterInfo->pOutputData) {
        return STATUS_INVALID_PARAMETER;
    }

    switch (pQueryAdapterInfo->Type) {
        case DXGKQAITYPE_DRIVERCAPS:
        {
            DXGK_DRIVERCAPS * caps;
            if (pQueryAdapterInfo->OutputDataSize < sizeof(DXGK_DRIVERCAPS)) {
                return STATUS_BUFFER_TOO_SMALL;
            }
            caps = (DXGK_DRIVERCAPS *)pQueryAdapterInfo->pOutputData;
            RtlZeroMemory(caps, sizeof(DXGK_DRIVERCAPS));
            caps->WDDMVersion = DXGKDDI_WDDMv2;
            caps->MaxAllocationListSlotId = 32u;
            caps->ApertureSegmentCommitLimit = 0u;
            caps->MaxPointerWidth  = 0u;
            caps->MaxPointerHeight = 0u;
            caps->PointerCaps.Value = 0u;
            caps->InterruptMessageNumber = 0u;
            caps->NumberOfSwizzlingRanges = 0u;
            caps->MaxOverlays = 0u;
            caps->GammaRampCaps.Gamma_Rgb256x3x16 = 0u;
            caps->PresentationCaps.NoScreenToScreenBlt = 1u;
            caps->MaxQueuedFlipOnVSync = 0u;
            caps->FlipCaps.FlipOnVSyncWithNoWait = 0u;
            caps->SchedulingCaps.MultiEngineAware = 0u;
            caps->MemoryManagementCaps.OutOfOrderLock = 0u;
            caps->GpuEngineTopology.NbAsymetricProcessingNodes = 0u;
            return STATUS_SUCCESS;
        }

        case DXGKQAITYPE_UMDRIVERPRIVATE:
            if (pQueryAdapterInfo->OutputDataSize < sizeof(magi_adapter_caps_v1_t)) {
                return STATUS_BUFFER_TOO_SMALL;
            }
            RtlCopyMemory(pQueryAdapterInfo->pOutputData, &ctx->Caps, sizeof(magi_adapter_caps_v1_t));
            return STATUS_SUCCESS;

        default:
            return STATUS_NOT_SUPPORTED;
    }
}

NTSTATUS APIENTRY MagiEscape(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_ESCAPE * pEscape)
{
    PMAGI_ADAPTER_CTX     ctx = (PMAGI_ADAPTER_CTX)hAdapter;
    magi_escape_header_t * hdr;
    UCHAR *                payload;
    ULONG                  avail;

    if (!ctx || !pEscape || !pEscape->pPrivateDriverData ||
        pEscape->PrivateDriverDataSize < sizeof(magi_escape_header_t)) {
        return STATUS_INVALID_PARAMETER;
    }

    ctx->EscapeCount++;
    hdr = (magi_escape_header_t *)pEscape->pPrivateDriverData;
    if (hdr->magic != MAGI_ESCAPE_MAGIC || hdr->version != MAGI_ESCAPE_VERSION) {
        return STATUS_INVALID_PARAMETER;
    }

    payload = (UCHAR *)(hdr + 1);
    avail   = pEscape->PrivateDriverDataSize - (ULONG)sizeof(magi_escape_header_t);

    switch (hdr->opcode) {
        case MAGI_ESC_OP_QUERY_IDENTITY:
            if (avail < sizeof(magi_adapter_caps_v1_t)) {
                hdr->status = (int32_t)STATUS_BUFFER_TOO_SMALL;
                return STATUS_BUFFER_TOO_SMALL;
            }
            RtlCopyMemory(payload, &ctx->Caps, sizeof(magi_adapter_caps_v1_t));
            hdr->payload_bytes = (uint32_t)sizeof(magi_adapter_caps_v1_t);
            hdr->status        = (int32_t)STATUS_SUCCESS;
            return STATUS_SUCCESS;

        case MAGI_ESC_OP_QUERY_STATS:
        {
            MAGI_ESCAPE_STATS_REPLY rep;
            if (avail < sizeof(rep)) {
                hdr->status = (int32_t)STATUS_BUFFER_TOO_SMALL;
                return STATUS_BUFFER_TOO_SMALL;
            }
            rep.PresentCount  = ctx->PresentCount;
            rep.EscapeCount   = ctx->EscapeCount;
            rep.MmIoReadCount = ctx->MmIoReadCount;
            rep.DisplayActive = ctx->DisplayActive ? 1u : 0u;
            rep.MaliProbed    = ctx->MaliProbed ? 1u : 0u;
            RtlCopyMemory(payload, &rep, sizeof(rep));
            hdr->payload_bytes = (uint32_t)sizeof(rep);
            hdr->status        = (int32_t)STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }

        case MAGI_ESC_OP_SUBMIT_JOB:
        {
            magi_job_submit_req_t * req;
            NTSTATUS st;
            if (avail < sizeof(magi_job_submit_req_t)) {
                hdr->status = (int32_t)STATUS_BUFFER_TOO_SMALL;
                return STATUS_BUFFER_TOO_SMALL;
            }
            req = (magi_job_submit_req_t *)payload;
            req->out_fence_id = ++ctx->NextEscapeFence;
            st = MagiJmSubmitJobChain(
                ctx,
                req->slot,
                req->as_id,
                req->jc_gpu_va,
                req->affinity_mask,
                req->out_fence_id);
            hdr->payload_bytes = (uint32_t)sizeof(magi_job_submit_req_t);
            hdr->status        = (int32_t)st;
            return st;
        }

        case MAGI_ESC_OP_WAIT_FENCE:
        {
            magi_fence_wait_req_t * req;
            if (avail < sizeof(magi_fence_wait_req_t)) {
                hdr->status = (int32_t)STATUS_BUFFER_TOO_SMALL;
                return STATUS_BUFFER_TOO_SMALL;
            }
            req = (magi_fence_wait_req_t *)payload;
            if (req->slot >= MAGI_NUM_GPU_NODES) {
                hdr->status = (int32_t)STATUS_INVALID_PARAMETER;
                return STATUS_INVALID_PARAMETER;
            }
            req->completed_fence = ctx->JmSlots[req->slot].LastCompletedFence;
            hdr->payload_bytes   = (uint32_t)sizeof(magi_fence_wait_req_t);
            hdr->status          = (int32_t)STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }

        case MAGI_ESC_OP_GET_VOP_INFO:
        {
            magi_vop_info_reply_t rep;
            if (avail < sizeof(rep)) {
                hdr->status = (int32_t)STATUS_BUFFER_TOO_SMALL;
                return STATUS_BUFFER_TOO_SMALL;
            }
            RtlZeroMemory(&rep, sizeof(rep));
            rep.active_fb_phys     = ctx->ActiveFbPhys ? ctx->ActiveFbPhys : (ULONGLONG)ctx->PostDisplay.PhysicAddress.QuadPart;
            rep.width              = ctx->PostDisplay.Width;
            rep.height             = ctx->PostDisplay.Height;
            rep.pitch              = ctx->PostDisplay.Pitch;
            rep.vop_hw_flip_active = ctx->VopHwFlipActive ? 1u : 0u;
            rep.vop_win_mst_offset = ctx->VopWinMstOffset;
            rep.vsync_count        = ctx->VSyncCount;
            RtlCopyMemory(payload, &rep, sizeof(rep));
            hdr->payload_bytes = (uint32_t)sizeof(rep);
            hdr->status        = (int32_t)STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }

        case MAGI_ESC_OP_GPU_SELFTEST:
        {
            magi_gpu_selftest_reply_t rep;
            NTSTATUS st;
            if (avail < sizeof(rep)) {
                hdr->status = (int32_t)STATUS_BUFFER_TOO_SMALL;
                return STATUS_BUFFER_TOO_SMALL;
            }
            st = MagiRunGpuHardwareSelftest(ctx, &rep);
            RtlCopyMemory(payload, &rep, sizeof(rep));
            hdr->payload_bytes = (uint32_t)sizeof(rep);
            hdr->status        = (int32_t)st;
            return st;
        }

#ifdef MAGI_WDDM_LAB_FLAVOUR
        case MAGI_ESC_OP_LAB_MMIO_READ:
        {
            MAGI_LAB_MMIO_READ_REQ * req;
            if (avail < sizeof(MAGI_LAB_MMIO_READ_REQ)) {
                hdr->status = (int32_t)STATUS_BUFFER_TOO_SMALL;
                return STATUS_BUFFER_TOO_SMALL;
            }
            req = (MAGI_LAB_MMIO_READ_REQ *)payload;
            if (!ctx->MaliMmioVa || (req->Offset & 3u) != 0u ||
                (SIZE_T)(req->Offset + 4u) > ctx->MaliMmioBytes) {
                hdr->status = (int32_t)STATUS_INVALID_PARAMETER;
                return STATUS_INVALID_PARAMETER;
            }
            req->Value         = MagiReadReg32(ctx, req->Offset);
            hdr->payload_bytes = (uint32_t)sizeof(MAGI_LAB_MMIO_READ_REQ);
            hdr->status        = (int32_t)STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
#endif

        default:
            hdr->status = (int32_t)STATUS_NOT_SUPPORTED;
            return STATUS_NOT_SUPPORTED;
    }
}
