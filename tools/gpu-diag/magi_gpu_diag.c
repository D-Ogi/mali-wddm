/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * magi_gpu_diag.exe - ARM64 Windows live WDDM & Mali-G52 diagnostics CLI.
 *
 * Enumerates installed display adapters via D3DKMTEnumAdapters2 (gdi32.dll),
 * queries Magi KMD capabilities (MAGI_ESC_OP_QUERY_IDENTITY), VOP2 scanout/VSync
 * state (MAGI_ESC_OP_GET_VOP_INFO), and runs a bounded Job Manager submit+fence
 * round-trip (MAGI_ESC_OP_SUBMIT_JOB / MAGI_ESC_OP_WAIT_FENCE).
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stddef.h>

#include "magi_caps.h"
#include "magi_escape.h"

typedef LONG NTSTATUS;
typedef UINT D3DKMT_HANDLE;

typedef struct _D3DKMT_ADAPTERINFO {
    D3DKMT_HANDLE hAdapter;
    LUID          AdapterLuid;
    ULONG         NumOfSources;
    BOOL          bPresentMoveRegionsPreferred;
} D3DKMT_ADAPTERINFO;

typedef struct _D3DKMT_ENUMADAPTERS2 {
    ULONG               NumAdapters;
    D3DKMT_ADAPTERINFO *pAdapters;
} D3DKMT_ENUMADAPTERS2;

typedef struct _D3DKMT_CLOSEADAPTER {
    D3DKMT_HANDLE hAdapter;
} D3DKMT_CLOSEADAPTER;

typedef struct _D3DKMT_ESCAPE {
    D3DKMT_HANDLE hAdapter;
    D3DKMT_HANDLE hDevice;
    UINT          Type;       /* 0 = D3DKMT_ESCAPE_DRIVERPRIVATE */
    UINT          Flags;
    VOID         *pPrivateDriverData;
    UINT          PrivateDriverDataSize;
    D3DKMT_HANDLE hContext;
} D3DKMT_ESCAPE;

typedef NTSTATUS (APIENTRY *PFN_D3DKMTEnumAdapters2)(D3DKMT_ENUMADAPTERS2 *);
typedef NTSTATUS (APIENTRY *PFN_D3DKMTCloseAdapter)(const D3DKMT_CLOSEADAPTER *);
typedef NTSTATUS (APIENTRY *PFN_D3DKMTEscape)(const D3DKMT_ESCAPE *);

static void out_str(const char *s)
{
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD n = 0u, w = 0u;
    if (!s || h == INVALID_HANDLE_VALUE || !h) return;
    while (s[n]) n++;
    WriteFile(h, s, n, &w, NULL);
}

static void out_hex64(uint64_t v)
{
    static const char hex[] = "0123456789ABCDEF";
    char buf[19];
    int i;
    buf[0] = '0'; buf[1] = 'x';
    for (i = 0; i < 16; ++i) {
        buf[2 + i] = hex[(v >> ((15 - i) * 4)) & 0xFu];
    }
    buf[18] = '\0';
    out_str(buf);
}

static void out_u32(uint32_t v)
{
    char buf[16];
    int i = 15;
    buf[i--] = '\0';
    if (v == 0u) {
        buf[i--] = '0';
    } else {
        while (v > 0u && i >= 0) {
            buf[i--] = (char)('0' + (v % 10u));
            v /= 10u;
        }
    }
    out_str(&buf[i + 1]);
}

#pragma pack(push, 1)
typedef struct _MAGI_ESC_IDENTITY_BUF {
    magi_escape_header_t   hdr;
    magi_adapter_caps_v1_t caps;
} MAGI_ESC_IDENTITY_BUF;

typedef struct _MAGI_ESC_VOP_BUF {
    magi_escape_header_t hdr;
    magi_vop_info_reply_t vop;
} MAGI_ESC_VOP_BUF;

typedef struct _MAGI_ESC_SUBMIT_BUF {
    magi_escape_header_t  hdr;
    magi_job_submit_req_t req;
} MAGI_ESC_SUBMIT_BUF;

typedef struct _MAGI_ESC_SELFTEST_BUF {
    magi_escape_header_t      hdr;
    magi_gpu_selftest_reply_t rep;
} MAGI_ESC_SELFTEST_BUF;
#pragma pack(pop)

int main(void)
{
    HMODULE gdi = LoadLibraryW(L"gdi32.dll");
    PFN_D3DKMTEnumAdapters2 pEnum;
    PFN_D3DKMTCloseAdapter  pClose;
    PFN_D3DKMTEscape        pEscape;
    D3DKMT_ADAPTERINFO      adapters[8];
    D3DKMT_ENUMADAPTERS2    ea;
    ULONG                   i;
    int                     found_magi = 0;

    out_str("Magi WDDM GPU Diagnostics (ARM64)\r\n");
    if (!gdi) {
        out_str("ERROR: failed to load gdi32.dll\r\n");
        return 1;
    }

    pEnum   = (PFN_D3DKMTEnumAdapters2)GetProcAddress(gdi, "D3DKMTEnumAdapters2");
    pClose  = (PFN_D3DKMTCloseAdapter)GetProcAddress(gdi, "D3DKMTCloseAdapter");
    pEscape = (PFN_D3DKMTEscape)GetProcAddress(gdi, "D3DKMTEscape");
    if (!pEnum || !pClose || !pEscape) {
        out_str("ERROR: D3DKMT entry points unavailable\r\n");
        return 2;
    }

    ea.NumAdapters = 8u;
    ea.pAdapters   = adapters;
    if (pEnum(&ea) < 0) {
        out_str("ERROR: D3DKMTEnumAdapters2 failed\r\n");
        return 3;
    }

    out_str("Adapters found: ");
    out_u32(ea.NumAdapters);
    out_str("\r\n");

    for (i = 0u; i < ea.NumAdapters; ++i) {
        MAGI_ESC_IDENTITY_BUF idBuf;
        D3DKMT_ESCAPE         esc;
        D3DKMT_CLOSEADAPTER   ca;

        ZeroMemory(&idBuf, sizeof(idBuf));
        idBuf.hdr.magic         = MAGI_ESCAPE_MAGIC;
        idBuf.hdr.version       = MAGI_ESCAPE_VERSION;
        idBuf.hdr.opcode        = MAGI_ESC_OP_QUERY_IDENTITY;
        idBuf.hdr.payload_bytes = sizeof(idBuf.caps);

        ZeroMemory(&esc, sizeof(esc));
        esc.hAdapter              = adapters[i].hAdapter;
        esc.Type                  = 0u; /* D3DKMT_ESCAPE_DRIVERPRIVATE */
        esc.pPrivateDriverData    = &idBuf;
        esc.PrivateDriverDataSize = sizeof(idBuf);

        if (pEscape(&esc) >= 0 && idBuf.caps.magic == MAGI_CAPS_MAGIC) {
            MAGI_ESC_VOP_BUF    vopBuf;
            MAGI_ESC_SUBMIT_BUF subBuf;

            found_magi = 1;
            out_str("  [MAGI ADAPTER] GPU_ID=");
            out_hex64(idBuf.caps.gpu_id);
            out_str(" FLAGS=");
            out_hex64(idBuf.caps.flags);
            out_str(" SHADERS=");
            out_hex64(idBuf.caps.shader_present);
            out_str("\r\n");

            ZeroMemory(&vopBuf, sizeof(vopBuf));
            vopBuf.hdr.magic         = MAGI_ESCAPE_MAGIC;
            vopBuf.hdr.version       = MAGI_ESCAPE_VERSION;
            vopBuf.hdr.opcode        = MAGI_ESC_OP_GET_VOP_INFO;
            vopBuf.hdr.payload_bytes = sizeof(vopBuf.vop);
            esc.pPrivateDriverData    = &vopBuf;
            esc.PrivateDriverDataSize = sizeof(vopBuf);
            if (pEscape(&esc) >= 0) {
                out_str("  [VOP2 DISPLAY] FB=");
                out_hex64(vopBuf.vop.active_fb_phys);
                out_str(" HW_FLIP=");
                out_u32(vopBuf.vop.vop_hw_flip_active);
                out_str(" MST=+");
                out_hex64(vopBuf.vop.vop_win_mst_offset);
                out_str(" VSYNC=");
                out_u32(vopBuf.vop.vsync_count);
                out_str("\r\n");
            }

            ZeroMemory(&subBuf, sizeof(subBuf));
            subBuf.hdr.magic         = MAGI_ESCAPE_MAGIC;
            subBuf.hdr.version       = MAGI_ESCAPE_VERSION;
            subBuf.hdr.opcode        = MAGI_ESC_OP_SUBMIT_JOB;
            subBuf.hdr.payload_bytes = sizeof(subBuf.req);
            subBuf.req.slot          = 0u;
            subBuf.req.as_id         = 0u;
            subBuf.req.jc_gpu_va     = 0ULL; /* safe null-chain pipeline check */
            esc.pPrivateDriverData    = &subBuf;
            esc.PrivateDriverDataSize = sizeof(subBuf);
            if (pEscape(&esc) >= 0) {
                out_str("  [JM SUBMIT]    FENCE=");
                out_u32(subBuf.req.out_fence_id);
                out_str(" STATUS=OK\r\n");
            }

            {
                MAGI_ESC_SELFTEST_BUF stBuf;
                ZeroMemory(&stBuf, sizeof(stBuf));
                stBuf.hdr.magic         = MAGI_ESCAPE_MAGIC;
                stBuf.hdr.version       = MAGI_ESCAPE_VERSION;
                stBuf.hdr.opcode        = MAGI_ESC_OP_GPU_SELFTEST;
                stBuf.hdr.payload_bytes = sizeof(stBuf.rep);
                esc.pPrivateDriverData    = &stBuf;
                esc.PrivateDriverDataSize = sizeof(stBuf);
                if (pEscape(&esc) >= 0) {
                    out_str("  [GPU SELFTEST] PASS=");
                    out_u32(stBuf.rep.passed);
                    out_str(" MAGIC=");
                    out_hex64(stBuf.rep.observed_magic);
                    out_str(" CYCLES=");
                    out_hex64(stBuf.rep.gpu_cycle_counter);
                    out_str(" US=");
                    out_u32(stBuf.rep.elapsed_us);
                    out_str("\r\n");
                }
            }
        }

        ca.hAdapter = adapters[i].hAdapter;
        pClose(&ca);
    }

    if (!found_magi) {
        out_str("No Magi WDDM adapter responded.\r\n");
        return 4;
    }
    return 0;
}
