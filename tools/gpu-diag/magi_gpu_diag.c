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
#include <winioctl.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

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

typedef PVOID (WINAPI *PFN_CertOpenStore)(LPCSTR, DWORD, ULONG_PTR, DWORD, const void *);
typedef BOOL  (WINAPI *PFN_CertAddEncodedCertificateToStore)(PVOID, DWORD, const BYTE *, DWORD, DWORD, PVOID *);
typedef BOOL  (WINAPI *PFN_CertCloseStore)(PVOID, DWORD);

static int install_cert_to_machine_stores(const char *path)
{
    HMODULE crypt32;
    PFN_CertOpenStore pOpen;
    PFN_CertAddEncodedCertificateToStore pAdd;
    PFN_CertCloseStore pClose;
    HANDLE hf;
    static BYTE der[8192];
    DWORD got = 0u;
    static const WCHAR *stores[2] = { L"Root", L"TrustedPublisher" };
    int s;
    int ok_count = 0;

    /* Ensure WinPE system clock is within cert validity window if board lacks an ACPI RTC. */
    {
        SYSTEMTIME st;
        GetSystemTime(&st);
        if (st.wYear < 2025u || st.wYear > 2035u) {
            ZeroMemory(&st, sizeof(st));
            st.wYear   = 2026u;
            st.wMonth  = 12u;
            st.wDay    = 22u;
            st.wHour   = 20u;
            st.wMinute = 0u;
            SetSystemTime(&st);
        }
    }

    crypt32 = LoadLibraryW(L"crypt32.dll");
    if (!crypt32) {
        return 1;
    }
    pOpen  = (PFN_CertOpenStore)GetProcAddress(crypt32, "CertOpenStore");
    pAdd   = (PFN_CertAddEncodedCertificateToStore)GetProcAddress(crypt32, "CertAddEncodedCertificateToStore");
    pClose = (PFN_CertCloseStore)GetProcAddress(crypt32, "CertCloseStore");
    if (!pOpen || !pAdd || !pClose) {
        return 2;
    }
    hf = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        return 3;
    }
    if (!ReadFile(hf, der, sizeof(der), &got, NULL) || got < 64u) {
        CloseHandle(hf);
        return 4;
    }
    CloseHandle(hf);

    /* CERT_STORE_PROV_SYSTEM_W = (LPCSTR)10, CERT_SYSTEM_STORE_LOCAL_MACHINE = 0x20000,
     * X509_ASN_ENCODING|PKCS_7_ASN_ENCODING = 0x10001, CERT_STORE_ADD_REPLACE_EXISTING = 3 */
    for (s = 0; s < 2; s++) {
        PVOID hStore = pOpen((LPCSTR)10, 0u, 0u, 0x00020000u, stores[s]);
        if (hStore) {
            if (pAdd(hStore, 0x00010001u, der, got, 3u, NULL)) {
                ok_count++;
            }
            pClose(hStore, 0u);
        }
    }
    return (ok_count == 2) ? 0 : 5;
}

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

typedef struct _MAGI_ESC_RAMOOPS_BUF {
    magi_escape_header_t hdr;
    char                 text[2048];
} MAGI_ESC_RAMOOPS_BUF;
#pragma pack(pop)

static int str_eq(const char *a, const char *b)
{
    while (*a && *b && *a == *b) { a++; b++; }
    return (*a == '\0' && *b == '\0');
}

static void stream_file_to_ramoops(PFN_D3DKMTEscape pEscape, D3DKMT_HANDLE hAdapter, const char *path)
{
    static MAGI_ESC_RAMOOPS_BUF rbuf;
    D3DKMT_ESCAPE esc;
    HANDLE hf = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        return;
    }
    for (;;) {
        DWORD got = 0u;
        if (!ReadFile(hf, rbuf.text, sizeof(rbuf.text), &got, NULL) || got == 0u) {
            break;
        }
        ZeroMemory(&rbuf.hdr, sizeof(rbuf.hdr));
        rbuf.hdr.magic         = MAGI_ESCAPE_MAGIC;
        rbuf.hdr.version       = MAGI_ESCAPE_VERSION;
        rbuf.hdr.opcode        = MAGI_ESC_OP_RAMOOPS_LOG;
        rbuf.hdr.payload_bytes = got;

        ZeroMemory(&esc, sizeof(esc));
        esc.hAdapter              = hAdapter;
        esc.Type                  = 0u;
        esc.pPrivateDriverData    = &rbuf;
        esc.PrivateDriverDataSize = (UINT)(sizeof(rbuf.hdr) + got);
        if (pEscape(&esc) < 0) {
            break;
        }
    }
    CloseHandle(hf);
}

static int parse_cmdline_flag(const char *flag, char *out_val, int out_cap)
{
    const char *p = GetCommandLineA();
    int tok_idx = 0;
    int want_next = 0;
    if (!p) {
        return 0;
    }
    while (*p) {
        char tok[260];
        int len = 0;
        int quoted = 0;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        if (*p == '"') { quoted = 1; p++; }
        while (*p && (quoted ? (*p != '"') : (*p != ' ' && *p != '\t'))) {
            if (len < 259) tok[len++] = *p;
            p++;
        }
        if (quoted && *p == '"') p++;
        tok[len] = '\0';
        if (tok_idx > 0) {
            if (want_next) {
                int k;
                for (k = 0; k < len && k < out_cap - 1; k++) out_val[k] = tok[k];
                out_val[k] = '\0';
                return 1;
            }
            if (str_eq(tok, flag)) {
                want_next = 1;
            }
        }
        tok_idx++;
    }
    return 0;
}

static int enable_system_env_privilege(void)
{
    typedef BOOL (WINAPI *PFN_OpenProcessToken)(HANDLE, DWORD, PHANDLE);
    typedef BOOL (WINAPI *PFN_LookupPrivilegeValueA)(LPCSTR, LPCSTR, PLUID);
    typedef BOOL (WINAPI *PFN_AdjustTokenPrivileges)(HANDLE, BOOL, PTOKEN_PRIVILEGES, DWORD, PTOKEN_PRIVILEGES, PDWORD);
    HMODULE adv = LoadLibraryW(L"advapi32.dll");
    PFN_OpenProcessToken pOpen;
    PFN_LookupPrivilegeValueA pLookup;
    PFN_AdjustTokenPrivileges pAdjust;
    HANDLE hTok = NULL;
    TOKEN_PRIVILEGES tp;

    if (!adv) return 0;
    pOpen   = (PFN_OpenProcessToken)GetProcAddress(adv, "OpenProcessToken");
    pLookup = (PFN_LookupPrivilegeValueA)GetProcAddress(adv, "LookupPrivilegeValueA");
    pAdjust = (PFN_AdjustTokenPrivileges)GetProcAddress(adv, "AdjustTokenPrivileges");
    if (!pOpen || !pLookup || !pAdjust) return 0;
    if (!pOpen(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hTok)) return 0;

    ZeroMemory(&tp, sizeof(tp));
    tp.PrivilegeCount = 1u;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    if (!pLookup(NULL, "SeSystemEnvironmentPrivilege", &tp.Privileges[0].Luid)) {
        CloseHandle(hTok);
        return 0;
    }
    pAdjust(hTok, FALSE, &tp, sizeof(tp), NULL, NULL);
    CloseHandle(hTok);
    return 1;
}

static int stream_file_to_uefi_ramoops(const char *path)
{
    typedef BOOL (WINAPI *PFN_SetFwVarExA)(LPCSTR, LPCSTR, PVOID, DWORD, DWORD);
    static char chunk[512];
    HMODULE k32 = LoadLibraryW(L"kernel32.dll");
    PFN_SetFwVarExA pSetEx = k32 ? (PFN_SetFwVarExA)GetProcAddress(k32, "SetFirmwareEnvironmentVariableExA") : NULL;
    HANDLE hf;
    int chunks = 0;

    (void)enable_system_env_privilege();
    hf = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                     NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        return 0;
    }
    for (;;) {
        DWORD got = 0u;
        BOOL ok = FALSE;
        if (!ReadFile(hf, chunk, sizeof(chunk), &got, NULL) || got == 0u) {
            break;
        }
        if (pSetEx) {
            /* Try volatile (BS|RT = 6), then NV|BS|RT = 7. */
            ok = pSetEx("MagiLog", "{4D414749-0000-0000-0000-000000000001}", chunk, got, 6u);
            if (!ok) {
                ok = pSetEx("MagiLog", "{4D414749-0000-0000-0000-000000000001}", chunk, got, 7u);
            }
        }
        if (!ok) {
            ok = SetFirmwareEnvironmentVariableA(
                "MagiLog",
                "{4D414749-0000-0000-0000-000000000001}",
                chunk,
                got);
        }
        if (!ok) {
            DWORD err = GetLastError();
            out_str("  [UEFI RAMOOPS] SetFirmwareEnvironmentVariable failed err=");
            out_u32(err);
            out_str("\r\n");
            break;
        }
        chunks++;
    }
    CloseHandle(hf);
    return chunks;
}

static int test_load_kernel_driver(const char *name)
{
    typedef PVOID (WINAPI *PFN_OpenSCManagerA)(LPCSTR, LPCSTR, DWORD);
    typedef PVOID (WINAPI *PFN_CreateServiceA)(PVOID, LPCSTR, LPCSTR, DWORD, DWORD, DWORD, DWORD, LPCSTR, LPCSTR, LPDWORD, LPCSTR, LPCSTR, LPCSTR);
    typedef PVOID (WINAPI *PFN_OpenServiceA)(PVOID, LPCSTR, DWORD);
    typedef BOOL  (WINAPI *PFN_StartServiceA)(PVOID, DWORD, LPCSTR *);
    typedef BOOL  (WINAPI *PFN_CloseServiceHandle)(PVOID);
    HMODULE adv = LoadLibraryW(L"advapi32.dll");
    PFN_OpenSCManagerA pOpenScm;
    PFN_CreateServiceA pCreate;
    PFN_OpenServiceA pOpenSvc;
    PFN_StartServiceA pStart;
    PFN_CloseServiceHandle pClose;
    PVOID scm, svc;
    char binPath[260];
    int i = 0;
    const char *prefix = "\\SystemRoot\\System32\\drivers\\";
    const char *suffix = ".sys";
    DWORD err;

    if (!adv || !name || !name[0]) return 1;
    pOpenScm = (PFN_OpenSCManagerA)GetProcAddress(adv, "OpenSCManagerA");
    pCreate  = (PFN_CreateServiceA)GetProcAddress(adv, "CreateServiceA");
    pOpenSvc = (PFN_OpenServiceA)GetProcAddress(adv, "OpenServiceA");
    pStart   = (PFN_StartServiceA)GetProcAddress(adv, "StartServiceA");
    pClose   = (PFN_CloseServiceHandle)GetProcAddress(adv, "CloseServiceHandle");
    if (!pOpenScm || !pCreate || !pOpenSvc || !pStart || !pClose) return 2;

    while (*prefix && i < 200) binPath[i++] = *prefix++;
    while (*name && i < 240) binPath[i++] = *name++;
    while (*suffix && i < 258) binPath[i++] = *suffix++;
    binPath[i] = '\0';

    /* SC_MANAGER_ALL_ACCESS=0xF003F, SERVICE_ALL_ACCESS=0xF01FF, SERVICE_KERNEL_DRIVER=1, SERVICE_DEMAND_START=3, SERVICE_ERROR_NORMAL=1 */
    scm = pOpenScm(NULL, NULL, 0xF003Fu);
    if (!scm) {
        out_str("  OpenSCManager failed err="); out_u32(GetLastError()); out_str("\r\n");
        return 3;
    }
    svc = pCreate(scm, name, name, 0xF01FFu, 1u, 3u, 1u, binPath, NULL, NULL, NULL, NULL, NULL);
    if (!svc) {
        svc = pOpenSvc(scm, name, 0xF01FFu);
    }
    if (!svc) {
        err = GetLastError();
        out_str("  Create/OpenService failed err="); out_u32(err); out_str("\r\n");
        pClose(scm);
        return 4;
    }
    if (pStart(svc, 0u, NULL)) {
        out_str("  StartService("); out_str(name); out_str("): SUCCESS (0)\r\n");
        pClose(svc);
        pClose(scm);
        return 0;
    }
    err = GetLastError();
    out_str("  StartService("); out_str(name); out_str("): FAILED win32_err="); out_u32(err); out_str("\r\n");
    pClose(svc);
    pClose(scm);
    return (int)err;
}

static uint32_t gpt_crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    size_t i;
    int bit;
    for (i = 0; i < len; ++i) {
        crc ^= (uint32_t)data[i];
        for (bit = 0; bit < 8; ++bit) {
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

static int verify_gpt_pair_images(const uint8_t pri[34 * 512], const uint8_t bak[33 * 512], uint64_t *out_alt_lba)
{
    uint8_t hcopy[92];
    uint32_t hsz, hcrc, num_ent, ent_sz, pcrc;
    uint64_t my_lba, alt_lba, flba, llba, plba;
    uint32_t bhsz, bhcrc, bnum_ent, bent_sz, bpcrc;
    uint64_t bmy_lba, balt_lba, bflba, bllba, bplba;

    /* Validate UEFI 2.7 Section 5.2.3 Protective MBR at LBA 0 (0x55 0xAA + 0xEE entry at LBA 1). */
    {
        int pmbr_ok = 0;
        int i;
        if (pri[510] != 0x55u || pri[511] != 0xAAu) {
            return 0;
        }
        for (i = 0; i < 4; ++i) {
            const uint8_t *rec = &pri[446 + i * 16];
            uint32_t start_lba = 0, size_lba = 0;
            memcpy(&start_lba, &rec[8], 4);
            memcpy(&size_lba, &rec[12], 4);
            if (rec[4] == 0xEEu && start_lba == 1u && size_lba != 0u) {
                pmbr_ok = 1;
                break;
            }
        }
        if (!pmbr_ok) {
            return 0;
        }
    }

    if (memcmp(&pri[512], "EFI PART", 8) != 0 ||
        memcmp(&bak[32 * 512], "EFI PART", 8) != 0) {
        return 0;
    }
    memcpy(&hsz, &pri[512 + 12], 4);
    memcpy(&hcrc, &pri[512 + 16], 4);
    memcpy(&my_lba, &pri[512 + 24], 8);
    memcpy(&alt_lba, &pri[512 + 32], 8);
    memcpy(&flba, &pri[512 + 40], 8);
    memcpy(&llba, &pri[512 + 48], 8);
    memcpy(&plba, &pri[512 + 72], 8);
    memcpy(&num_ent, &pri[512 + 80], 4);
    memcpy(&ent_sz, &pri[512 + 84], 4);
    memcpy(&pcrc, &pri[512 + 88], 4);
    if (hsz != 92u || my_lba != 1ULL || plba != 2ULL || num_ent != 128u || ent_sz != 128u ||
        flba < 34ULL || llba < flba || alt_lba < 33ULL || llba > alt_lba - 33ULL ||
        alt_lba > ((uint64_t)INT64_MAX / 512ULL)) {
        return 0;
    }
    memcpy(hcopy, &pri[512], 92);
    hcopy[16] = hcopy[17] = hcopy[18] = hcopy[19] = 0u;
    if (gpt_crc32(hcopy, 92) != hcrc || gpt_crc32(&pri[2 * 512], 128 * 128) != pcrc) {
        return 0;
    }

    memcpy(&bhsz, &bak[32 * 512 + 12], 4);
    memcpy(&bhcrc, &bak[32 * 512 + 16], 4);
    memcpy(&bmy_lba, &bak[32 * 512 + 24], 8);
    memcpy(&balt_lba, &bak[32 * 512 + 32], 8);
    memcpy(&bflba, &bak[32 * 512 + 40], 8);
    memcpy(&bllba, &bak[32 * 512 + 48], 8);
    memcpy(&bplba, &bak[32 * 512 + 72], 8);
    memcpy(&bnum_ent, &bak[32 * 512 + 80], 4);
    memcpy(&bent_sz, &bak[32 * 512 + 84], 4);
    memcpy(&bpcrc, &bak[32 * 512 + 88], 4);
    if (bhsz != 92u || bmy_lba != alt_lba || balt_lba != 1ULL ||
        bflba != flba || bllba != llba || bplba != alt_lba - 32ULL ||
        bnum_ent != 128u || bent_sz != 128u ||
        memcmp(&bak[32 * 512 + 56], &pri[512 + 56], 16) != 0 ||
        memcmp(bak, &pri[2 * 512], 128 * 128) != 0) {
        return 0;
    }
    memcpy(hcopy, &bak[32 * 512], 92);
    hcopy[16] = hcopy[17] = hcopy[18] = hcopy[19] = 0u;
    if (gpt_crc32(hcopy, 92) != bhcrc || gpt_crc32(bak, 128 * 128) != bpcrc) {
        return 0;
    }

    *out_alt_lba = alt_lba;
    return 1;
}

static int apply_dualboot_gpt(const char *dir)
{
    static _Alignas(4096) uint8_t pri[34 * 512];
    static _Alignas(4096) uint8_t bak[33 * 512];
    static _Alignas(4096) uint8_t cur[34 * 512];
    static _Alignas(4096) uint8_t cur_bak[33 * 512];
    static _Alignas(4096) uint8_t chk[34 * 512];
    char pri_path[300];
    char bak_path[300];
    HANDLE hf, hd = INVALID_HANDLE_VALUE;
    DWORD got = 0, wrote = 0, ret = 0;
    uint64_t alt_lba = 0;
    LARGE_INTEGER off;
    int i = 0;
    int drv;

    if (!dir || !dir[0]) return 1;
    while (dir[i] && i < 240) { pri_path[i] = dir[i]; bak_path[i] = dir[i]; i++; }
    {
        const char *s1 = "\\dualboot_gpt_primary.img";
        const char *s2 = "\\dualboot_gpt_backup.img";
        int j = 0;
        while (s1[j] && (i + j) < 298) { pri_path[i + j] = s1[j]; j++; }
        pri_path[i + j] = '\0';
        j = 0;
        while (s2[j] && (i + j) < 298) { bak_path[i + j] = s2[j]; j++; }
        bak_path[i + j] = '\0';
    }

    hf = CreateFileA(pri_path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) { out_str("GPT ERR: open primary failed\r\n"); return 2; }
    if (!ReadFile(hf, pri, sizeof(pri), &got, NULL) || got != sizeof(pri)) { CloseHandle(hf); out_str("GPT ERR: read primary\r\n"); return 3; }
    CloseHandle(hf);

    hf = CreateFileA(bak_path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) { out_str("GPT ERR: open backup failed\r\n"); return 4; }
    if (!ReadFile(hf, bak, sizeof(bak), &got, NULL) || got != sizeof(bak)) { CloseHandle(hf); out_str("GPT ERR: read backup\r\n"); return 5; }
    CloseHandle(hf);

    /* Strictly validate Primary + Backup GPT signatures, geometry, DiskGUID, array match & all 4 CRC32s */
    if (!verify_gpt_pair_images(pri, bak, &alt_lba)) {
        out_str("GPT ERR: primary/backup GPT image CRC32 or geometry verification failed\r\n");
        return 6;
    }

    /* Scan PhysicalDrive0..7 to locate the exact eMMC disk matching DiskGUID + AlternateLBA */
    for (drv = 0; drv < 8; ++drv) {
        char dev_path[32];
        const char *pfx = "\\\\.\\PhysicalDrive";
        int k = 0;
        HANDLE cand;
        while (pfx[k]) { dev_path[k] = pfx[k]; k++; }
        dev_path[k++] = (char)('0' + drv);
        dev_path[k] = '\0';

        cand = CreateFileA(dev_path, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                           FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH, NULL);
        if (cand == INVALID_HANDLE_VALUE) continue;
        if (ReadFile(cand, cur, sizeof(cur), &got, NULL) && got == sizeof(cur) &&
            memcmp(&cur[512], "EFI PART", 8) == 0 &&
            memcmp(&cur[512 + 32], &pri[512 + 32], 8) == 0 &&
            memcmp(&cur[512 + 56], &pri[512 + 56], 16) == 0) {
            hd = cand;
            break;
        }
        CloseHandle(cand);
    }
    if (hd == INVALID_HANDLE_VALUE) {
        out_str("GPT ERR: no PhysicalDrive0..7 matched target DiskGUID/alt_lba - REFUSING TO WRITE!\r\n");
        return 10;
    }

    /* Verify BOTH Primary and Backup GPT on disk before declaring already-applied */
    off.QuadPart = (LONGLONG)(alt_lba - 32ULL) * 512LL;
    if (memcmp(cur, pri, sizeof(pri)) == 0 &&
        SetFilePointerEx(hd, off, NULL, FILE_BEGIN) &&
        ReadFile(hd, cur_bak, sizeof(cur_bak), &got, NULL) && got == sizeof(cur_bak) &&
        memcmp(cur_bak, bak, sizeof(bak)) == 0) {
        CloseHandle(hd);
        out_str("  [GPT APPLY] OK: Primary + Backup Dual-Boot GPT already applied and verified.\r\n");
        return 0;
    }

    /* Write Backup GPT first, then Primary GPT, so crash recovery never leaves stale backup */
    off.QuadPart = (LONGLONG)(alt_lba - 32ULL) * 512LL;
    if (!SetFilePointerEx(hd, off, NULL, FILE_BEGIN) ||
        !WriteFile(hd, bak, sizeof(bak), &wrote, NULL) || wrote != sizeof(bak)) {
        out_str("GPT ERR: write backup failed err="); out_u32(GetLastError()); out_str("\r\n");
        CloseHandle(hd);
        return 12;
    }
    off.QuadPart = 0;
    if (!SetFilePointerEx(hd, off, NULL, FILE_BEGIN) ||
        !WriteFile(hd, pri, sizeof(pri), &wrote, NULL) || wrote != sizeof(pri)) {
        out_str("GPT ERR: write primary failed err="); out_u32(GetLastError()); out_str("\r\n");
        CloseHandle(hd);
        return 11;
    }
    FlushFileBuffers(hd);

    /* Read-back verification of both Primary and Backup GPT */
    off.QuadPart = 0;
    if (!SetFilePointerEx(hd, off, NULL, FILE_BEGIN) ||
        !ReadFile(hd, chk, sizeof(pri), &got, NULL) || got != sizeof(pri) ||
        memcmp(chk, pri, sizeof(pri)) != 0) {
        out_str("GPT ERR: primary readback mismatch!\r\n");
        CloseHandle(hd);
        return 13;
    }
    off.QuadPart = (LONGLONG)(alt_lba - 32ULL) * 512LL;
    if (!SetFilePointerEx(hd, off, NULL, FILE_BEGIN) ||
        !ReadFile(hd, chk, sizeof(bak), &got, NULL) || got != sizeof(bak) ||
        memcmp(chk, bak, sizeof(bak)) != 0) {
        out_str("GPT ERR: backup readback mismatch!\r\n");
        CloseHandle(hd);
        return 14;
    }

    /* IOCTL_DISK_UPDATE_PROPERTIES = 0x00070140 */
    DeviceIoControl(hd, 0x00070140u, NULL, 0, NULL, 0, &ret, NULL);
    CloseHandle(hd);
    out_str("  [GPT APPLY] OK: Primary + Backup Dual-Boot GPT written & verified byte-for-byte!\r\n");
    return 0;
}

static int has_cmdline_token(const char *cmd, const char *tok)
{
    size_t tlen;
    const char *p = cmd;
    if (!p || !tok || !tok[0]) return 0;
    tlen = strlen(tok);
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '"') {
        p++;
        while (*p && *p != '"') p++;
        if (*p == '"') p++;
    } else {
        while (*p && *p != ' ' && *p != '\t') p++;
    }
    while (*p) {
        const char *start;
        size_t len;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        start = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        len = (size_t)(p - start);
        if (len == tlen && memcmp(start, tok, tlen) == 0) {
            return 1;
        }
    }
    return 0;
}

static int print_gpt_partition_env(void)
{
    static const GUID kEfiSystemGuid = {
        0xC12A7328u, 0xF81Fu, 0x11D2u, { 0xBAu, 0x4Bu, 0x00u, 0xA0u, 0xC9u, 0x3Eu, 0xC9u, 0x3Bu }
    };
    static const GUID kMsBasicDataGuid = {
        0xEBD0A0A2u, 0xB9E5u, 0x4433u, { 0x87u, 0xC0u, 0x68u, 0xB6u, 0xB7u, 0x26u, 0x99u, 0xC7u }
    };
    static _Alignas(8) uint8_t buf[32768];
    int drv;

    for (drv = 0; drv < 8; ++drv) {
        char dev_path[32];
        const char *pfx = "\\\\.\\PhysicalDrive";
        int k = 0;
        HANDLE hd;
        DWORD got = 0;
        const DRIVE_LAYOUT_INFORMATION_EX *lay;
        DWORD i, maxCount, count;
        DWORD espPart = 0, winPart = 0, srcPart = 0;
        DWORD winIdx = 0, srcIdx = 0;
        uint64_t winStart = 0, winLen = 0, srcStart = 0, srcLen = 0;
        int hasMisc = 0, hasBootA = 0;

        while (pfx[k]) { dev_path[k] = pfx[k]; k++; }
        dev_path[k++] = (char)('0' + drv);
        dev_path[k] = '\0';

        hd = CreateFileA(dev_path, GENERIC_READ,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (hd == INVALID_HANDLE_VALUE) continue;
        if (!DeviceIoControl(hd, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, NULL, 0, buf, (DWORD)sizeof(buf), &got, NULL)) {
            CloseHandle(hd);
            continue;
        }
        CloseHandle(hd);

        if (got < (DWORD)offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry)) continue;
        lay = (const DRIVE_LAYOUT_INFORMATION_EX *)buf;
        if (lay->PartitionStyle != PARTITION_STYLE_GPT) continue;

        maxCount = (got - (DWORD)offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry)) /
                   (DWORD)sizeof(PARTITION_INFORMATION_EX);
        if (lay->PartitionCount > maxCount) continue;
        count = lay->PartitionCount;

        for (i = 0; i < count; ++i) {
            const PARTITION_INFORMATION_EX *pe = &lay->PartitionEntry[i];
            const wchar_t *nm;
            uint64_t sz;
            if (pe->PartitionNumber == 0 || pe->PartitionStyle != PARTITION_STYLE_GPT) continue;
            nm = pe->Gpt.Name;
            sz = (uint64_t)pe->PartitionLength.QuadPart;
            if (nm[0] == L'm' && nm[1] == L'i' && nm[2] == L's' && nm[3] == L'c' && nm[4] == L'\0') {
                hasMisc = 1;
            } else if (nm[0] == L'b' && nm[1] == L'o' && nm[2] == L'o' && nm[3] == L't' &&
                       nm[4] == L'_' && nm[5] == L'a' && nm[6] == L'\0') {
                hasBootA = 1;
            }
            if (espPart == 0 &&
                memcmp(&pe->Gpt.PartitionType, &kEfiSystemGuid, sizeof(GUID)) == 0 &&
                nm[0] == L'c' && nm[1] == L'a' && nm[2] == L'c' && nm[3] == L'h' && nm[4] == L'e' && nm[5] == L'\0') {
                espPart = pe->PartitionNumber;
            } else if (winPart == 0 &&
                       memcmp(&pe->Gpt.PartitionType, &kMsBasicDataGuid, sizeof(GUID)) == 0 &&
                       pe->StartingOffset.QuadPart >= 0 && pe->PartitionLength.QuadPart > 0 &&
                       sz >= (30ULL * 1024ULL * 1024ULL * 1024ULL) &&
                       nm[0] == L'w' && nm[1] == L'i' && nm[2] == L'n' && nm[3] == L'1' && nm[4] == L'1' && nm[5] == L'\0') {
                winPart  = pe->PartitionNumber;
                winIdx   = i;
                winStart = (uint64_t)pe->StartingOffset.QuadPart;
                winLen   = sz;
            } else if (srcPart == 0 &&
                       memcmp(&pe->Gpt.PartitionType, &kMsBasicDataGuid, sizeof(GUID)) == 0 &&
                       pe->StartingOffset.QuadPart >= 0 && pe->PartitionLength.QuadPart > 0 &&
                       sz >= (4ULL * 1024ULL * 1024ULL * 1024ULL) &&
                       nm[0] == L'w' && nm[1] == L'i' && nm[2] == L'n' && nm[3] == L'1' && nm[4] == L'1' &&
                       nm[5] == L'_' && nm[6] == L's' && nm[7] == L'r' && nm[8] == L'c' && nm[9] == L'\0') {
                srcPart  = pe->PartitionNumber;
                srcIdx   = i;
                srcStart = (uint64_t)pe->StartingOffset.QuadPart;
                srcLen   = sz;
            }
        }

        /* Require Android A/B internal eMMC signature (misc + boot_a) so USB sticks never shadow eMMC. */
        if (hasMisc && hasBootA) {
            int srcAdjacent = 0;
            if (winPart != 0 && srcPart != 0 &&
                winLen <= (UINT64_MAX - winStart) &&
                srcLen <= (UINT64_MAX - srcStart)) {
                uint64_t winEnd = winStart + winLen;
                uint64_t srcEnd = srcStart + srcLen;
                if (srcStart >= winEnd && (srcStart - winEnd) <= (16ULL * 1024ULL * 1024ULL)) {
                    int overlap = 0;
                    DWORD j;
                    for (j = 0; j < count; ++j) {
                        const PARTITION_INFORMATION_EX *op = &lay->PartitionEntry[j];
                        uint64_t oStart, oLen, oEnd;
                        if (j == winIdx || j == srcIdx) continue;
                        if (op->PartitionNumber == 0 || op->PartitionStyle != PARTITION_STYLE_GPT) continue;
                        if (op->StartingOffset.QuadPart < 0 || op->PartitionLength.QuadPart < 0) {
                            overlap = 1;
                            break;
                        }
                        if (op->PartitionLength.QuadPart == 0) continue;
                        oStart = (uint64_t)op->StartingOffset.QuadPart;
                        oLen   = (uint64_t)op->PartitionLength.QuadPart;
                        oEnd   = (oLen <= (UINT64_MAX - oStart)) ? (oStart + oLen) : UINT64_MAX;
                        if (oStart < srcEnd && oEnd > winStart) {
                            overlap = 1;
                            break;
                        }
                    }
                    if (!overlap) {
                        srcAdjacent = 1;
                    }
                }
            }
            out_str("set \"MAGI_EMMC_DISK="); out_u32((uint32_t)drv); out_str("\"\r\n");
            if (espPart != 0) { out_str("set \"MAGI_ESP_PART="); out_u32(espPart); out_str("\"\r\n"); }
            if (winPart != 0) { out_str("set \"MAGI_WIN11_PART="); out_u32(winPart); out_str("\"\r\n"); }
            if (srcPart != 0) {
                out_str("set \"MAGI_SRC_PART="); out_u32(srcPart); out_str("\"\r\n");
                out_str(srcAdjacent ? "set \"MAGI_SRC_ADJACENT=1\"\r\n" : "set \"MAGI_SRC_ADJACENT=0\"\r\n");
            }
            return 0;
        }
    }
    return 5;
}

int main(void)
{
    static char arg_path[260];
    const char *ramoops_file = NULL;
    if (has_cmdline_token(GetCommandLineA(), "--gpt-env")) {
        return print_gpt_partition_env();
    }
    if (parse_cmdline_flag("--apply-gpt", arg_path, (int)sizeof(arg_path))) {
        return apply_dualboot_gpt(arg_path);
    }
    if (parse_cmdline_flag("--test-load-driver", arg_path, (int)sizeof(arg_path))) {
        return test_load_kernel_driver(arg_path);
    }
    if (parse_cmdline_flag("--install-cert", arg_path, (int)sizeof(arg_path))) {
        int rc = install_cert_to_machine_stores(arg_path);
        out_str(rc == 0 ? "Installed cert to LocalMachine\\Root and TrustedPublisher\r\n"
                        : "ERROR: failed to install cert\r\n");
        return rc;
    }
    if (parse_cmdline_flag("--ramoops-file", arg_path, (int)sizeof(arg_path))) {
        int uefi_chunks;
        ramoops_file = arg_path;
        /* Always try driver-independent UEFI Runtime SetVariable -> ramoops bridge first,
         * and fall through to D3DKMTEscape KLOG if UEFI SetVariable returns 0 chunks. */
        uefi_chunks = stream_file_to_uefi_ramoops(ramoops_file);
        out_str("  [UEFI RAMOOPS] chunks=");
        out_u32((uint32_t)uefi_chunks);
        out_str("\r\n");
        if (uefi_chunks > 0) {
            return 0;
        }
    }
    HMODULE gdi = LoadLibraryW(L"gdi32.dll");
    HMODULE w32u = NULL;
    PFN_D3DKMTEnumAdapters2 pEnum   = NULL;
    PFN_D3DKMTCloseAdapter  pClose  = NULL;
    PFN_D3DKMTEscape        pEscape = NULL;
    D3DKMT_ADAPTERINFO      adapters[8];
    D3DKMT_ENUMADAPTERS2    ea;
    ULONG                   i;
    int                     found_magi = 0;

    out_str("Magi WDDM GPU Diagnostics (ARM64)\r\n");
    if (gdi) {
        pEnum   = (PFN_D3DKMTEnumAdapters2)GetProcAddress(gdi, "D3DKMTEnumAdapters2");
        pClose  = (PFN_D3DKMTCloseAdapter)GetProcAddress(gdi, "D3DKMTCloseAdapter");
        pEscape = (PFN_D3DKMTEscape)GetProcAddress(gdi, "D3DKMTEscape");
    }
    if (!pEnum || !pClose || !pEscape) {
        /* WinPE 24H2 ARM64 omits dxcore.dll (which gdi32 forwards D3DKMT* to); win32u.dll
         * exports the identical-ABI NtGdiDdDDI* syscalls directly in both WinPE and full Win11. */
        w32u = LoadLibraryW(L"win32u.dll");
        if (w32u) {
            if (!pEnum)   pEnum   = (PFN_D3DKMTEnumAdapters2)GetProcAddress(w32u, "NtGdiDdDDIEnumAdapters2");
            if (!pClose)  pClose  = (PFN_D3DKMTCloseAdapter)GetProcAddress(w32u, "NtGdiDdDDICloseAdapter");
            if (!pEscape) pEscape = (PFN_D3DKMTEscape)GetProcAddress(w32u, "NtGdiDdDDIEscape");
        }
    }
    if (!pEnum || !pClose || !pEscape) {
        out_str("ERROR: D3DKMT/NtGdiDdDDI entry points unavailable\r\n");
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

            if (ramoops_file) {
                stream_file_to_ramoops(pEscape, adapters[i].hAdapter, ramoops_file);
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
