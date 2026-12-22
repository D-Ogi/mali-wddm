/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Magi ARM64 UEFI Stage (magi-stage.efi)
 *
 * Freestanding PE32+ AArch64 EFI application serving two roles:
 *   1. Hardware/firmware reconnaissance inside UEFI (CurrentEL, MIDR_EL1, ID_AA64MMFR0_EL1,
 *      CNTFRQ_EL0, UEFI GOP framebuffer handoff, and EFI_ACPI_TABLE_PROTOCOL verification).
 *   2. Staging and checksum-verifying board ACPI 6.5 tables from \MAGI\ACPI\ before Windows
 *      Boot Manager (bootmgfw.efi) executes.
 */

#include "acpi_check.h"
#include "efi_types.h"

static EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL * g_conout = (EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *)0;

static void efi_puts(const char * s)
{
    CHAR16 buf[128];
    uint32_t n = 0;

    if (!g_conout || !s) {
        return;
    }

    while (*s != '\0') {
        if (*s == '\n') {
            if (n + 2u >= 127u) {
                buf[n] = 0;
                g_conout->OutputString(g_conout, buf);
                n = 0;
            }
            buf[n++] = (CHAR16)'\r';
            buf[n++] = (CHAR16)'\n';
        } else {
            if (n + 1u >= 127u) {
                buf[n] = 0;
                g_conout->OutputString(g_conout, buf);
                n = 0;
            }
            buf[n++] = (CHAR16)(uint8_t)(*s);
        }
        s++;
    }
    if (n > 0u) {
        buf[n] = 0;
        g_conout->OutputString(g_conout, buf);
    }
}

static void efi_put_hex64(uint64_t val, uint32_t digits)
{
    static const char hex[] = "0123456789ABCDEF";
    char out[20];
    uint32_t i;

    out[0] = '0';
    out[1] = 'x';
    for (i = 0; i < digits; i++) {
        uint32_t shift = (digits - 1u - i) * 4u;
        out[2u + i] = hex[(val >> shift) & 0xFu];
    }
    out[2u + digits] = '\0';
    efi_puts(out);
}

static void efi_put_dec(uint64_t val)
{
    char tmp[24];
    char out[24];
    uint32_t n = 0;
    uint32_t i;

    if (val == 0u) {
        efi_puts("0");
        return;
    }
    while (val > 0u && n < 22u) {
        tmp[n++] = (char)('0' + (val % 10u));
        val /= 10u;
    }
    for (i = 0; i < n; i++) {
        out[i] = tmp[n - 1u - i];
    }
    out[n] = '\0';
    efi_puts(out);
}

static uint64_t read_current_el(void)
{
    uint64_t v = 0;
    __asm__ volatile("mrs %0, CurrentEL" : "=r"(v));
    return v;
}

static uint64_t read_midr_el1(void)
{
    uint64_t v = 0;
    __asm__ volatile("mrs %0, midr_el1" : "=r"(v));
    return v;
}

static uint64_t read_mmfr0_el1(void)
{
    uint64_t v = 0;
    __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(v));
    return v;
}

static uint64_t read_cntfrq_el0(void)
{
    uint64_t v = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
}

static void ascii_to_char16(const char * src, CHAR16 * dst, uint32_t dst_cap)
{
    uint32_t i = 0;
    while (src[i] != '\0' && (i + 1u) < dst_cap) {
        dst[i] = (CHAR16)(uint8_t)src[i];
        i++;
    }
    dst[i] = 0;
}

static const char * decode_arm_part(uint32_t part)
{
    switch (part) {
        case 0xD03u: return "Cortex-A53";
        case 0xD05u: return "Cortex-A55";
        case 0xD07u: return "Cortex-A57";
        case 0xD08u: return "Cortex-A72";
        case 0xD0Bu: return "Cortex-A76";
        default:     return "Unknown-ARMv8";
    }
}

static uint32_t decode_pa_bits(uint32_t pa_range)
{
    static const uint32_t map[8] = { 32u, 36u, 40u, 42u, 44u, 48u, 52u, 0u };
    return (pa_range < 8u) ? map[pa_range] : 0u;
}

static int inspect_and_stage_acpi(
    EFI_HANDLE              ImageHandle,
    EFI_BOOT_SERVICES *     BS,
    EFI_ACPI_TABLE_PROTOCOL * AcpiProto)
{
    static const char * const kTables[6] = {
        "\\MAGI\\ACPI\\FADT.aml",
        "\\MAGI\\ACPI\\MADT.aml",
        "\\MAGI\\ACPI\\GTDT.aml",
        "\\MAGI\\ACPI\\SPCR.aml",
        "\\MAGI\\ACPI\\PPTT.aml",
        "\\MAGI\\ACPI\\DSDT.aml"
    };

    EFI_LOADED_IMAGE_PROTOCOL *       loaded = (EFI_LOADED_IMAGE_PROTOCOL *)0;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL * fs     = (EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *)0;
    EFI_FILE_PROTOCOL *               root   = (EFI_FILE_PROTOCOL *)0;
    EFI_STATUS                        st;
    uint32_t                          i;
    uint32_t                          verified = 0;
    int                               pptt_roundtrip_ok = 0;

    st = BS->HandleProtocol(ImageHandle, &gEfiLoadedImageProtocolGuid, (void **)&loaded);
    if (EFI_IS_ERROR(st) || !loaded) {
        efi_puts("[acpi] LoadedImageProtocol unavailable\n");
        return 0;
    }

    st = BS->HandleProtocol(loaded->DeviceHandle, &gEfiSimpleFileSystemProtocolGuid, (void **)&fs);
    if (EFI_IS_ERROR(st) || !fs) {
        efi_puts("[acpi] SimpleFileSystemProtocol unavailable\n");
        return 0;
    }

    st = fs->OpenVolume(fs, &root);
    if (EFI_IS_ERROR(st) || !root) {
        efi_puts("[acpi] OpenVolume failed\n");
        return 0;
    }

    for (i = 0; i < 6u; i++) {
        CHAR16 path16[64];
        EFI_FILE_PROTOCOL * f = (EFI_FILE_PROTOCOL *)0;
        uint8_t * buf = (uint8_t *)0;
        UINTN read_len = 65536u;
        magi_acpi_summary_t sum;

        ascii_to_char16(kTables[i], path16, 64u);
        st = root->Open(root, &f, path16, EFI_FILE_MODE_READ, 0u);
        if (EFI_IS_ERROR(st) || !f) {
            efi_puts("[acpi] missing: ");
            efi_puts(kTables[i]);
            efi_puts("\n");
            continue;
        }

        st = BS->AllocatePool(EFI_LOADER_DATA, read_len, (void **)&buf);
        if (EFI_IS_ERROR(st) || !buf) {
            f->Close(f);
            continue;
        }

        st = f->Read(f, &read_len, buf);
        f->Close(f);
        if (EFI_IS_ERROR(st)) {
            BS->FreePool(buf);
            continue;
        }

        if (magi_acpi_validate_table(buf, (size_t)read_len, &sum)) {
            verified++;
            efi_puts("[acpi] PASS ");
            efi_puts(sum.signature);
            efi_puts(" rev=");
            efi_put_dec(sum.revision);
            efi_puts(" len=");
            efi_put_dec(sum.length);
            efi_puts(" oem=\"");
            efi_puts(sum.oem_id);
            efi_puts("/");
            efi_puts(sum.oem_table_id);
            efi_puts("\" csum=OK\n");

            /* Live UEFI ACPI protocol round-trip test using our RK3562 PPTT table. */
            if (AcpiProto &&
                sum.signature[0] == 'P' && sum.signature[1] == 'P' &&
                sum.signature[2] == 'T' && sum.signature[3] == 'T') {
                UINTN key = 0;
                EFI_STATUS ist = AcpiProto->InstallAcpiTable(AcpiProto, buf, sum.length, &key);
                if (!EFI_IS_ERROR(ist)) {
                    EFI_STATUS ust = AcpiProto->UninstallAcpiTable(AcpiProto, key);
                    efi_puts("[acpi] EFI_ACPI_TABLE_PROTOCOL round-trip PPTT install+uninstall: ");
                    if (!EFI_IS_ERROR(ust)) {
                        efi_puts("OK (key=");
                        efi_put_dec(key);
                        efi_puts(")\n");
                        pptt_roundtrip_ok = 1;
                    } else {
                        efi_puts("UNINSTALL_ERR=");
                        efi_put_hex64(ust, 16u);
                        efi_puts("\n");
                    }
                } else {
                    efi_puts("[acpi] EFI_ACPI_TABLE_PROTOCOL InstallAcpiTable(PPTT) err=");
                    efi_put_hex64(ist, 16u);
                    efi_puts("\n");
                }
            }
        } else {
            efi_puts("[acpi] FAIL checksum/header: ");
            efi_puts(kTables[i]);
            efi_puts("\n");
        }

        BS->FreePool(buf);
    }

    root->Close(root);
    efi_puts("[acpi] verified_tables=");
    efi_put_dec(verified);
    efi_puts("/6 pptt_install_roundtrip=");
    efi_puts(pptt_roundtrip_ok ? "PASS\n" : "SKIP_OR_FAIL\n");
    return (verified == 6u && pptt_roundtrip_ok) ? 1 : 0;
}

EFI_STATUS efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE * SystemTable)
{
    EFI_BOOT_SERVICES *            BS;
    EFI_GRAPHICS_OUTPUT_PROTOCOL * gop = (EFI_GRAPHICS_OUTPUT_PROTOCOL *)0;
    EFI_ACPI_TABLE_PROTOCOL *      acpi = (EFI_ACPI_TABLE_PROTOCOL *)0;
    uint64_t                       cel;
    uint64_t                       midr;
    uint64_t                       mmfr0;
    uint64_t                       cntfrq;
    uint32_t                       el;
    uint32_t                       impl;
    uint32_t                       part;
    uint32_t                       var;
    uint32_t                       rev;
    uint32_t                       pa_bits;
    uint32_t                       tgran4;
    EFI_STATUS                     st;
    int                            acpi_ok;

    if (!SystemTable || !SystemTable->ConOut || !SystemTable->BootServices) {
        return EFI_ERROR_BIT | 2ULL;
    }

    g_conout = SystemTable->ConOut;
    BS       = SystemTable->BootServices;

    /* Disable UEFI watchdog timer during bring-up stage execution. */
    BS->SetWatchdogTimer(0u, 0u, 0u, (CHAR16 *)0);

    efi_puts("\n===========================================================\n");
    efi_puts("Magi ARM64 UEFI Stage (magi-stage.efi) v0.1\n");
    efi_puts("===========================================================\n");

    cel    = read_current_el();
    midr   = read_midr_el1();
    mmfr0  = read_mmfr0_el1();
    cntfrq = read_cntfrq_el0();

    el      = (uint32_t)((cel >> 2) & 3u);
    impl    = (uint32_t)((midr >> 24) & 0xFFu);
    var     = (uint32_t)((midr >> 20) & 0xFu);
    part    = (uint32_t)((midr >> 4) & 0xFFFu);
    rev     = (uint32_t)(midr & 0xFu);
    pa_bits = decode_pa_bits((uint32_t)(mmfr0 & 0xFu));
    tgran4  = (uint32_t)((mmfr0 >> 28) & 0xFu);

    efi_puts("[cpu] CurrentEL=");
    efi_put_dec(el);
    efi_puts(" (raw=");
    efi_put_hex64(cel, 8u);
    efi_puts(")\n");

    efi_puts("[cpu] MIDR_EL1=");
    efi_put_hex64(midr, 8u);
    efi_puts(" impl=");
    efi_put_hex64(impl, 2u);
    efi_puts(" part=");
    efi_put_hex64(part, 3u);
    efi_puts(" (");
    efi_puts(decode_arm_part(part));
    efi_puts(" r");
    efi_put_dec(var);
    efi_puts("p");
    efi_put_dec(rev);
    efi_puts(")\n");

    efi_puts("[cpu] ID_AA64MMFR0_EL1=");
    efi_put_hex64(mmfr0, 16u);
    efi_puts(" pa_bits=");
    efi_put_dec(pa_bits);
    efi_puts(" tgran4_supported=");
    efi_puts((tgran4 == 0u) ? "YES\n" : "NO\n");

    efi_puts("[timer] CNTFRQ_EL0=");
    efi_put_dec(cntfrq);
    efi_puts(" Hz\n");

    st = BS->LocateProtocol(&gEfiGraphicsOutputProtocolGuid, (void *)0, (void **)&gop);
    if (!EFI_IS_ERROR(st) && gop && gop->Mode && gop->Mode->Info) {
        efi_puts("[gop] PRESENT ");
        efi_put_dec(gop->Mode->Info->HorizontalResolution);
        efi_puts("x");
        efi_put_dec(gop->Mode->Info->VerticalResolution);
        efi_puts(" fmt=");
        efi_put_dec(gop->Mode->Info->PixelFormat);
        efi_puts(" fb=");
        efi_put_hex64(gop->Mode->FrameBufferBase, 16u);
        efi_puts(" size=");
        efi_put_hex64(gop->Mode->FrameBufferSize, 8u);
        efi_puts("\n");
    } else {
        efi_puts("[gop] NOT_PRESENT (headless/serial UEFI session)\n");
    }

    st = BS->LocateProtocol(&gEfiAcpiTableProtocolGuid, (void *)0, (void **)&acpi);
    if (!EFI_IS_ERROR(st) && acpi) {
        efi_puts("[acpi] EFI_ACPI_TABLE_PROTOCOL=PRESENT\n");
    } else {
        efi_puts("[acpi] EFI_ACPI_TABLE_PROTOCOL=MISSING\n");
    }

    acpi_ok = inspect_and_stage_acpi(ImageHandle, BS, acpi);

    if (acpi_ok && tgran4 == 0u && el >= 1u) {
        efi_puts("MAGI_STAGE_SELFTEST_PASS\n");
    } else {
        efi_puts("MAGI_STAGE_SELFTEST_INCOMPLETE\n");
    }

    efi_puts("[stage] Requesting EfiResetShutdown for clean exit...\n");
    if (SystemTable->RuntimeServices && SystemTable->RuntimeServices->ResetSystem) {
        SystemTable->RuntimeServices->ResetSystem(EfiResetShutdown, EFI_SUCCESS, 0u, (void *)0);
    }

    return EFI_SUCCESS;
}
