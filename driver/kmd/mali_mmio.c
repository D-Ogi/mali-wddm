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

/* Dedicated 32 KB KMD ramoops slice (0x00184000..0x0018C000, "KLGK") strictly inside Android console-ramoops-0. */
#define MAGI_KMD_RAMOOPS_BASE  0x00184000ULL
#define MAGI_KMD_RAMOOPS_SIZE  0x00008000u
#define MAGI_KMD_RAMOOPS_DATA  0x00007FC0u
#define MAGI_KMD_RAMOOPS_SIG   0x4B474C4Bu /* "KLGK" */

static KSPIN_LOCK g_MagiKmdRamoopsLock;

VOID MagiKmdRamoopsInit(VOID)
{
    KeInitializeSpinLock(&g_MagiKmdRamoopsLock);
}

VOID MagiKmdRamoopsWriteBytes(
    _In_ PMAGI_ADAPTER_CTX Ctx,
    _In_reads_(Len) const UCHAR * Data,
    _In_ ULONG Len)
{
    typedef struct _MAGI_KMD_PRAM {
        ULONG Sig;
        ULONG Start;
        ULONG Size;
        UCHAR Data[1];
    } MAGI_KMD_PRAM;

    PHYSICAL_ADDRESS phys;
    volatile MAGI_KMD_PRAM * pram;
    KIRQL oldIrql;
    ULONG i;

    /* ADR-0021 fail-closed: only touch RK3562 ramoops on positively-admitted DOOGEE U10. */
    if (!Ctx || Ctx->BoardEnv.board_id != MAGI_BOARD_RK3562_DOOGEE_U10 ||
        !Data || Len == 0u || KeGetCurrentIrql() > DISPATCH_LEVEL) {
        return;
    }

    phys.QuadPart = (LONGLONG)MAGI_KMD_RAMOOPS_BASE;
    pram = (volatile MAGI_KMD_PRAM *)MmMapIoSpaceEx(
        phys, MAGI_KMD_RAMOOPS_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (!pram) {
        return;
    }

    /* Stage caller bytes into a non-paged stack chunk BEFORE acquiring spinlock at DISPATCH_LEVEL,
     * because DxgkDdiEscape pPrivateDriverData lives in Paged Pool. */
    {
        ULONG off = 0u;
        while (off < Len) {
            UCHAR chunk[256];
            ULONG chunkLen = Len - off;
            if (chunkLen > sizeof(chunk)) {
                chunkLen = sizeof(chunk);
            }
            RtlCopyMemory(chunk, Data + off, chunkLen);

            KeAcquireSpinLock(&g_MagiKmdRamoopsLock, &oldIrql);
            {
                ULONG sig   = READ_REGISTER_ULONG((volatile ULONG *)&pram->Sig);
                ULONG start = READ_REGISTER_ULONG((volatile ULONG *)&pram->Start);
                ULONG size  = READ_REGISTER_ULONG((volatile ULONG *)&pram->Size);
                if (sig != MAGI_KMD_RAMOOPS_SIG ||
                    start > MAGI_KMD_RAMOOPS_DATA ||
                    size > MAGI_KMD_RAMOOPS_DATA) {
                    WRITE_REGISTER_ULONG((volatile ULONG *)&pram->Sig, MAGI_KMD_RAMOOPS_SIG);
                    start = 0u;
                    size  = 0u;
                    WRITE_REGISTER_ULONG((volatile ULONG *)&pram->Start, start);
                    WRITE_REGISTER_ULONG((volatile ULONG *)&pram->Size, size);
                }
                for (i = 0u; i < chunkLen; i++) {
                    ULONG pos = start;
                    if (pos >= MAGI_KMD_RAMOOPS_DATA) {
                        pos = 0u;
                    }
                    WRITE_REGISTER_UCHAR((volatile UCHAR *)&pram->Data[pos], chunk[i]);
                    pos++;
                    if (pos >= MAGI_KMD_RAMOOPS_DATA) {
                        pos  = 0u;
                        size = MAGI_KMD_RAMOOPS_DATA;
                    } else if (size < pos) {
                        size = pos;
                    }
                    start = pos;
                }
                WRITE_REGISTER_ULONG((volatile ULONG *)&pram->Size, size);
                WRITE_REGISTER_ULONG((volatile ULONG *)&pram->Start, start);
            }
            KeReleaseSpinLock(&g_MagiKmdRamoopsLock, oldIrql);
            off += chunkLen;
        }
    }
    MmUnmapIoSpace((PVOID)pram, MAGI_KMD_RAMOOPS_SIZE);
}

VOID MagiKmdRamoopsLog(_In_ PMAGI_ADAPTER_CTX Ctx, _In_z_ const char * Msg)
{
    ULONG len = 0u;
    if (!Msg) {
        return;
    }
    while (Msg[len] != '\0' && len < 512u) {
        len++;
    }
    MagiKmdRamoopsWriteBytes(Ctx, (const UCHAR *)Msg, len);
}

static ULONG MagiReadReg32(_In_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Offset)
{
    volatile UCHAR * maliBase;
    SIZE_T           maliBytes;

    if (!Ctx || (Offset & 3u) != 0u) {
        return 0u;
    }
    maliBase  = (volatile UCHAR *)ReadPointerAcquire((PVOID volatile *)&Ctx->MaliMmioVa);
    maliBytes = Ctx->MaliMmioBytes;
    if (!maliBase || Offset > maliBytes || (maliBytes - Offset) < 4u) {
        return 0u;
    }
    InterlockedIncrement64((volatile LONG64 *)&Ctx->MmIoReadCount);
    return READ_REGISTER_ULONG((volatile ULONG *)(maliBase + Offset));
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

NTSTATUS MagiMapResourcesAndPmu(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_opt_ PCM_RESOURCE_LIST TranslatedResources)
{
    ULONG i;
    ULONG j;
    ULONG memIdx = 0u;
    PHYSICAL_ADDRESS foundBase;
    SIZE_T           foundLen = 0u;

    if (!Ctx || !TranslatedResources) {
        return STATUS_SUCCESS;
    }

    Ctx->IsMessageSignaled = FALSE;
    Ctx->InterruptCount    = 0u;
    foundBase.QuadPart     = 0;
    {
        PCM_FULL_RESOURCE_DESCRIPTOR full = &TranslatedResources->List[0];
        for (i = 0u; i < TranslatedResources->Count; i++) {
            SIZE_T devSpecBytes = 0u;
            for (j = 0u; j < full->PartialResourceList.Count; j++) {
                PCM_PARTIAL_RESOURCE_DESCRIPTOR desc = &full->PartialResourceList.PartialDescriptors[j];
                if (desc->Type == CmResourceTypeMemory) {
                    BOOLEAN validRange = (desc->u.Memory.Start.QuadPart > 0 &&
                                          desc->u.Memory.Length > 0u &&
                                          (ULONGLONG)desc->u.Memory.Start.QuadPart <=
                                              ((ULONGLONG)MAXLONGLONG - (ULONGLONG)desc->u.Memory.Length));
                    if (validRange && memIdx == 0u && desc->u.Memory.Length >= 0x4000u && !Ctx->MaliMmioVa) {
                        foundBase = desc->u.Memory.Start;
                        foundLen  = desc->u.Memory.Length;
                    } else if (validRange && memIdx == 1u && desc->u.Memory.Length >= 0x2000u && !Ctx->VopMmioVa) {
                        PVOID vopVa = MmMapIoSpaceEx(
                            desc->u.Memory.Start,
                            desc->u.Memory.Length,
                            PAGE_READWRITE | PAGE_NOCACHE);
                        if (vopVa) {
                            Ctx->VopMmioPhys  = desc->u.Memory.Start;
                            Ctx->VopMmioBytes = desc->u.Memory.Length;
                            WritePointerRelease((PVOID volatile *)&Ctx->VopMmioVa, vopVa);
                        }
                    } else if (validRange && memIdx == 2u && desc->u.Memory.Length >= 0x1000u && !Ctx->PmuMmioVa) {
                        PVOID pmuVa = MmMapIoSpaceEx(
                            desc->u.Memory.Start,
                            desc->u.Memory.Length,
                            PAGE_READWRITE | PAGE_NOCACHE);
                        if (pmuVa) {
                            Ctx->PmuMmioPhys  = desc->u.Memory.Start;
                            Ctx->PmuMmioBytes = desc->u.Memory.Length;
                            WritePointerRelease((PVOID volatile *)&Ctx->PmuMmioVa, pmuVa);
                        }
                    }
                    memIdx++;
                } else if (desc->Type == CmResourceTypeInterrupt) {
                    if ((desc->Flags & CM_RESOURCE_INTERRUPT_MESSAGE) != 0u) {
                        Ctx->IsMessageSignaled = TRUE;
                    }
                    Ctx->InterruptCount++;
                } else if (desc->Type == CmResourceTypeDeviceSpecific) {
                    devSpecBytes += (SIZE_T)desc->u.DeviceSpecificData.DataSize;
                }
            }
            full = (PCM_FULL_RESOURCE_DESCRIPTOR)(
                (PUCHAR)&full->PartialResourceList.PartialDescriptors[full->PartialResourceList.Count] + devSpecBytes);
        }
    }

    if (foundLen > 0u && foundBase.QuadPart != 0 && !Ctx->MaliMmioVa) {
        PVOID maliVa = MmMapIoSpaceEx(
            foundBase,
            foundLen,
            PAGE_READWRITE | PAGE_NOCACHE);
        if (!maliVa) {
            MagiUnmapMaliMmio(Ctx);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        Ctx->MaliMmioPhys  = foundBase;
        Ctx->MaliMmioBytes = foundLen;
        WritePointerRelease((PVOID volatile *)&Ctx->MaliMmioVa, maliVa);
    }

    return STATUS_SUCCESS;
}

NTSTATUS MagiProbeMaliMmioReadOnly(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_opt_ PCM_RESOURCE_LIST TranslatedResources)
{
    ULONG rawGpuId;

    if (!Ctx) {
        return STATUS_SUCCESS;
    }
    if (TranslatedResources) {
        NTSTATUS mapSt = MagiMapResourcesAndPmu(Ctx, TranslatedResources);
        if (!NT_SUCCESS(mapSt)) {
            return mapSt;
        }
    }
    if (!Ctx->MaliMmioVa) {
        return STATUS_SUCCESS;
    }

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

    /* Expose PanVK Bifrost v7 texture and thread feature registers in reserved[0..4] (ABI-preserving). */
    Ctx->Caps.reserved[0]        = MagiReadReg32(Ctx, MALI_REG_TEXTURE_FEATURES_0);
    Ctx->Caps.reserved[1]        = MagiReadReg32(Ctx, MALI_REG_TEXTURE_FEATURES_1);
    Ctx->Caps.reserved[2]        = MagiReadReg32(Ctx, MALI_REG_TEXTURE_FEATURES_2);
    Ctx->Caps.reserved[3]        = MagiReadReg32(Ctx, MALI_REG_TEXTURE_FEATURES_3);
    Ctx->Caps.reserved[4]        = MagiReadReg32(Ctx, MALI_REG_THREAD_FEATURES);

    mali_mmu_features_decode(Ctx->Caps.mmu_features, &Ctx->Caps.va_bits, &Ctx->Caps.pa_bits);
    if (Ctx->Profile.uses_aarch64_lpae) {
        Ctx->Caps.flags |= MAGI_CAP_FLAG_LPAE_MMU;
    }

    Ctx->MaliProbed = TRUE;
    return STATUS_SUCCESS;
}

static BOOLEAN APIENTRY MagiUnmapDirqlBarrierRoutine(_In_opt_ PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);
    return TRUE;
}

VOID MagiUnmapMaliMmio(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    PVOID  maliVa;
    SIZE_T maliBytes;
    PVOID  vopVa;
    SIZE_T vopBytes;
    PVOID  pmuVa;
    SIZE_T pmuBytes;
    KIRQL  oldIrql;

    if (!Ctx) {
        return;
    }

    KeAcquireSpinLock(&Ctx->AsLock, &oldIrql);
    maliVa             = (PVOID)Ctx->MaliMmioVa;
    maliBytes          = Ctx->MaliMmioBytes;
    vopVa              = (PVOID)Ctx->VopMmioVa;
    vopBytes           = Ctx->VopMmioBytes;
    pmuVa              = (PVOID)Ctx->PmuMmioVa;
    pmuBytes           = Ctx->PmuMmioBytes;
    WritePointerRelease((PVOID volatile *)&Ctx->MaliMmioVa, NULL);
    WritePointerRelease((PVOID volatile *)&Ctx->VopMmioVa, NULL);
    WritePointerRelease((PVOID volatile *)&Ctx->PmuMmioVa, NULL);
    Ctx->MaliProbed    = FALSE;
    Ctx->GpuPowered    = FALSE;
    KeReleaseSpinLock(&Ctx->AsLock, oldIrql);

    /* Drain EVERY active interrupt vector (0..count-1) and IrqFallbackLock BEFORE zeroing sizes & unmapping VA. */
    KeMemoryBarrier();
    {
        ULONG count = (Ctx->IsMessageSignaled && Ctx->InterruptCount > 0u)
                          ? ((Ctx->InterruptCount > 64u) ? 64u : Ctx->InterruptCount)
                          : 1u;
        ULONG msg;
        for (msg = 0u; msg < count; msg++) {
            MagiSyncIrqMsg(Ctx, msg, MagiUnmapDirqlBarrierRoutine, NULL);
        }
        KeAcquireSpinLock(&Ctx->IrqFallbackLock, &oldIrql);
        KeReleaseSpinLock(&Ctx->IrqFallbackLock, oldIrql);
    }
    Ctx->MaliMmioBytes = 0u;
    Ctx->VopMmioBytes  = 0u;
    Ctx->PmuMmioBytes  = 0u;

    if (maliVa && maliBytes > 0u) {
        MmUnmapIoSpace(maliVa, maliBytes);
    }
    if (vopVa && vopBytes > 0u) {
        MmUnmapIoSpace(vopVa, vopBytes);
    }
    if (pmuVa && pmuBytes > 0u) {
        MmUnmapIoSpace(pmuVa, pmuBytes);
    }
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
            SIZE_T            minWin8 = FIELD_OFFSET(DXGK_DRIVERCAPS, WDDMVersion) + sizeof(caps->WDDMVersion);
            SIZE_T            zeroLen;
            if (pQueryAdapterInfo->OutputDataSize < minWin8) {
                return STATUS_BUFFER_TOO_SMALL;
            }
            caps    = (DXGK_DRIVERCAPS *)pQueryAdapterInfo->pOutputData;
            zeroLen = (pQueryAdapterInfo->OutputDataSize < sizeof(DXGK_DRIVERCAPS))
                          ? pQueryAdapterInfo->OutputDataSize
                          : sizeof(DXGK_DRIVERCAPS);
            RtlZeroMemory(caps, zeroLen);
            /* KMDOD registers DXGKDDI_INTERFACE_VERSION_WIN8 -> report clean WDDM 1.2 non-VGA caps. */
            caps->WDDMVersion = DXGKDDI_WDDMv1_2;
            caps->HighestAcceptableAddress.QuadPart = -1LL;
            if (zeroLen >= RTL_SIZEOF_THROUGH_FIELD(DXGK_DRIVERCAPS, SupportNonVGA)) {
                caps->SupportNonVGA = 1u;
            }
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

    InterlockedIncrement64((volatile LONG64 *)&ctx->EscapeCount);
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
            /* User-mode escapes exclusively target AS0 with 64-byte-aligned job chains and validated flags. */
            if (req->slot >= MAGI_NUM_GPU_NODES ||
                req->as_id != 0u ||
                (req->jc_gpu_va & 0x3FULL) != 0ULL ||
                (req->config_flags & ~MAGI_JOB_SUBMIT_FLAG_SKIP_CPU_FLUSH) != 0u) {
                hdr->status = (int32_t)STATUS_INVALID_PARAMETER;
                return STATUS_INVALID_PARAMETER;
            }
            ExAcquireFastMutex(&ctx->JmLock);
            {
                HANDLE curPid = PsGetCurrentProcessId();
                BOOLEAN ownerDenied = FALSE;
                ExAcquireFastMutex(&ctx->MmuLock);
                if (ctx->ActiveEscapeOwnerPid != NULL && ctx->ActiveEscapeOwnerPid != curPid) {
                    ownerDenied = TRUE;
                }
                ExReleaseFastMutex(&ctx->MmuLock);
                if (ownerDenied) {
                    ExReleaseFastMutex(&ctx->JmLock);
                    hdr->status = (int32_t)STATUS_ACCESS_DENIED;
                    return STATUS_ACCESS_DENIED;
                }
                if (req->jc_gpu_va != 0ULL &&
                    !MagiMmuValidateOwnerGpuVa(ctx, req->jc_gpu_va, curPid)) {
                    ExReleaseFastMutex(&ctx->JmLock);
                    hdr->status = (int32_t)STATUS_ACCESS_DENIED;
                    return STATUS_ACCESS_DENIED;
                }
            }
            {
                ULONG fence = (ULONG)InterlockedIncrement((volatile LONG *)&ctx->NextEscapeFence);
                if (fence == 0u) {
                    fence = (ULONG)InterlockedIncrement((volatile LONG *)&ctx->NextEscapeFence);
                }
                req->out_fence_id = fence;
            }
            st = MagiJmSubmitJobChainEx(
                ctx,
                req->slot,
                0u,
                req->jc_gpu_va,
                req->affinity_mask,
                req->out_fence_id,
                FALSE,
                ((req->config_flags & MAGI_JOB_SUBMIT_FLAG_SKIP_CPU_FLUSH) != 0u) ? TRUE : FALSE);
            ExReleaseFastMutex(&ctx->JmLock);
            hdr->payload_bytes = (uint32_t)sizeof(magi_job_submit_req_t);
            hdr->status        = (int32_t)st;
            return st;
        }

        case MAGI_ESC_OP_WAIT_FENCE:
        {
            magi_fence_wait_req_t * req;
            ULONG completed = 0u;
            NTSTATUS st;
            if (avail < sizeof(magi_fence_wait_req_t)) {
                hdr->status = (int32_t)STATUS_BUFFER_TOO_SMALL;
                return STATUS_BUFFER_TOO_SMALL;
            }
            req = (magi_fence_wait_req_t *)payload;
            if ((req->slot & ~(MAGI_FENCE_WAIT_SLOT_MASK | MAGI_FENCE_WAIT_FLAG_NO_CPU_INVAL)) != 0u ||
                (req->slot & MAGI_FENCE_WAIT_SLOT_MASK) >= MAGI_NUM_GPU_NODES) {
                hdr->status = (int32_t)STATUS_INVALID_PARAMETER;
                return STATUS_INVALID_PARAMETER;
            }
            st = MagiJmWaitFenceEx(
                ctx,
                req->slot & MAGI_FENCE_WAIT_SLOT_MASK,
                req->target_fence,
                req->timeout_ms,
                ((req->slot & MAGI_FENCE_WAIT_FLAG_NO_CPU_INVAL) != 0u) ? TRUE : FALSE,
                &completed);
            req->completed_fence = completed;
            hdr->payload_bytes   = (uint32_t)sizeof(magi_fence_wait_req_t);
            hdr->status          = (int32_t)st;
            return st;
        }

        case MAGI_ESC_OP_BO_MAP:
        {
            magi_bo_map_req_t * req;
            ULONG handle = 0u;
            ULONGLONG gpuVa = 0ULL;
            NTSTATUS st;
            if (avail < sizeof(magi_bo_map_req_t)) {
                hdr->status = (int32_t)STATUS_BUFFER_TOO_SMALL;
                return STATUS_BUFFER_TOO_SMALL;
            }
            req = (magi_bo_map_req_t *)payload;
            st = MagiMmuMapUserBuffer(
                ctx,
                req->user_va,
                req->size_bytes,
                req->flags,
                &handle,
                &gpuVa);
            req->out_handle    = handle;
            req->out_gpu_va    = gpuVa;
            hdr->payload_bytes = (uint32_t)sizeof(magi_bo_map_req_t);
            hdr->status        = (int32_t)st;
            return st;
        }

        case MAGI_ESC_OP_BO_UNMAP:
        {
            magi_bo_unmap_req_t * req;
            NTSTATUS st;
            if (avail < sizeof(magi_bo_unmap_req_t)) {
                hdr->status = (int32_t)STATUS_BUFFER_TOO_SMALL;
                return STATUS_BUFFER_TOO_SMALL;
            }
            req = (magi_bo_unmap_req_t *)payload;
            /* Serialize BO unmap with JmLock to eliminate submit/unmap TOCTOU on AS0. */
            ExAcquireFastMutex(&ctx->JmLock);
            st = MagiMmuUnmapUserBuffer(ctx, req->handle);
            ExReleaseFastMutex(&ctx->JmLock);
            hdr->payload_bytes = (uint32_t)sizeof(magi_bo_unmap_req_t);
            hdr->status        = (int32_t)st;
            return st;
        }

        case MAGI_ESC_OP_GET_VOP_INFO:
        {
            magi_vop_info_reply_t rep;
            BOOLEAN               hwFlip;
            if (avail < sizeof(rep)) {
                hdr->status = (int32_t)STATUS_BUFFER_TOO_SMALL;
                return STATUS_BUFFER_TOO_SMALL;
            }
            RtlZeroMemory(&rep, sizeof(rep));
            /* Acquire JmLock -> DisplayLock per global lock order so VOP2 teardown cannot tear fields. */
            ExAcquireFastMutex(&ctx->JmLock);
            ExAcquireFastMutex(&ctx->DisplayLock);
            hwFlip                 = ReadBooleanAcquire(&ctx->VopHwFlipActive);
            KeMemoryBarrier();
            rep.active_fb_phys     = (hwFlip && ctx->ActiveFbPhys)
                                         ? ctx->ActiveFbPhys
                                         : (ctx->DisplayActive ? (ULONGLONG)ctx->PostDisplay.PhysicAddress.QuadPart : 0ULL);
            rep.width              = ctx->PostDisplay.Width;
            rep.height             = ctx->PostDisplay.Height;
            rep.pitch              = ctx->PostDisplay.Pitch;
            rep.vop_hw_flip_active = hwFlip ? 1u : 0u;
            rep.vop_win_mst_offset = hwFlip ? ctx->VopWinMstOffset : 0u;
            rep.vsync_count        = ctx->VSyncCount;
            ExReleaseFastMutex(&ctx->DisplayLock);
            ExReleaseFastMutex(&ctx->JmLock);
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

        case MAGI_ESC_OP_RAMOOPS_LOG:
        {
            /* ADR-0021 fail-closed: only allowed on positively-admitted RK3562 DOOGEE U10. */
            ULONG writeLen = (hdr->payload_bytes < avail) ? hdr->payload_bytes : avail;
            if (ctx->BoardEnv.board_id != MAGI_BOARD_RK3562_DOOGEE_U10 || writeLen == 0u || writeLen > 3072u) {
                hdr->status = (int32_t)STATUS_INVALID_PARAMETER;
                return STATUS_INVALID_PARAMETER;
            }
            MagiKmdRamoopsWriteBytes(ctx, payload, writeLen);
            hdr->status = (int32_t)STATUS_SUCCESS;
            return STATUS_SUCCESS;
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
            ExAcquireFastMutex(&ctx->JmLock);
            {
                volatile UCHAR * maliBase  = (volatile UCHAR *)ReadPointerAcquire((PVOID volatile *)&ctx->MaliMmioVa);
                SIZE_T           maliBytes = ctx->MaliMmioBytes;
                if (!maliBase || !(ctx->PmuDomainPowered || ctx->GpuPowered) ||
                    ctx->GpuResetInProgress || ctx->GpuHwResetActive ||
                    (req->Offset & 3u) != 0u ||
                    req->Offset > maliBytes || (maliBytes - req->Offset) < 4u) {
                    ExReleaseFastMutex(&ctx->JmLock);
                    hdr->status = (int32_t)STATUS_INVALID_PARAMETER;
                    return STATUS_INVALID_PARAMETER;
                }
                InterlockedIncrement64((volatile LONG64 *)&ctx->MmIoReadCount);
                req->Value = READ_REGISTER_ULONG((volatile ULONG *)(maliBase + req->Offset));
            }
            ExReleaseFastMutex(&ctx->JmLock);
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
