/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * MagiBootSwitch.exe - Windows ARM64 Dual-Boot Switcher for DOOGEE U10 (RK3562).
 *
 * Locates the GPT partition named "misc" on \\.\PhysicalDrive0, reads the
 * standard AOSP bootloader_control v1 block at offset 0x800 (sector 4),
 * switches the active A/B slot between _a (Android 13) and _b (Magi UEFI / Windows 11),
 * and optionally triggers a clean Windows reboot.
 *
 * Usage:
 *   MagiBootSwitch.exe --status
 *   MagiBootSwitch.exe --android [--reboot]
 *   MagiBootSwitch.exe --windows [--reboot]
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#include "android_bcb.h"

#pragma pack(push, 1)
typedef struct gpt_header {
    uint8_t  signature[8];
    uint32_t revision;
    uint32_t header_size;
    uint32_t header_crc32;
    uint32_t reserved;
    uint64_t my_lba;
    uint64_t alternate_lba;
    uint64_t first_usable_lba;
    uint64_t last_usable_lba;
    uint8_t  disk_guid[16];
    uint64_t partition_entry_lba;
    uint32_t num_partition_entries;
    uint32_t size_of_partition_entry;
    uint32_t partition_array_crc32;
} gpt_header_t;

typedef struct gpt_entry {
    uint8_t  type_guid[16];
    uint8_t  unique_guid[16];
    uint64_t starting_lba;
    uint64_t ending_lba;
    uint64_t attributes;
    uint16_t name[36];
} gpt_entry_t;
#pragma pack(pop)

static void write_str(const char *s)
{
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD len = 0u;
    DWORD written = 0u;

    if (!s || h == INVALID_HANDLE_VALUE || !h) {
        return;
    }
    while (s[len] != '\0') {
        len++;
    }
    WriteFile(h, s, len, &written, NULL);
}

static bool streq(const char *a, const char *b)
{
    if (!a || !b) {
        return false;
    }
    while (*a && *b) {
        if (*a != *b) {
            return false;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static bool is_nonzero_guid(const uint8_t guid[16])
{
    uint32_t i;
    for (i = 0u; i < 16u; ++i) {
        if (guid[i] != 0u) {
            return true;
        }
    }
    return false;
}

static bool find_misc_partition_lba(HANDLE disk, uint64_t *out_start_lba)
{
    static _Alignas(4096) uint8_t hdr_sec[512];
    static _Alignas(4096) uint8_t entries_buf[512 * 32];
    uint8_t hdr_copy[92];
    DWORD bytes = 0u;
    LARGE_INTEGER pos;
    const gpt_header_t *hdr;
    uint32_t i;
    uint32_t count;
    uint32_t max_entries_read;

    pos.QuadPart = 512;
    if (!SetFilePointerEx(disk, pos, NULL, FILE_BEGIN)) {
        return false;
    }
    if (!ReadFile(disk, hdr_sec, sizeof(hdr_sec), &bytes, NULL) || bytes != sizeof(hdr_sec)) {
        return false;
    }

    hdr = (const gpt_header_t *)hdr_sec;
    if (hdr->signature[0] != 'E' || hdr->signature[1] != 'F' || hdr->signature[2] != 'I' ||
        hdr->signature[3] != ' ' || hdr->signature[4] != 'P' || hdr->signature[5] != 'A' ||
        hdr->signature[6] != 'R' || hdr->signature[7] != 'T') {
        return false;
    }

    if (hdr->header_size != 92u || hdr->size_of_partition_entry != 128u ||
        hdr->my_lba != 1ULL ||
        hdr->num_partition_entries == 0u ||
        hdr->num_partition_entries > (sizeof(entries_buf) / 128u) ||
        hdr->partition_entry_lba < 2ULL ||
        hdr->partition_entry_lba > ((uint64_t)INT64_MAX / 512ULL) ||
        hdr->last_usable_lba < hdr->first_usable_lba) {
        return false;
    }

    memcpy(hdr_copy, hdr_sec, sizeof(hdr_copy));
    hdr_copy[16] = 0u;
    hdr_copy[17] = 0u;
    hdr_copy[18] = 0u;
    hdr_copy[19] = 0u;
    if (magi_bcb_crc32(hdr_copy, sizeof(hdr_copy)) != hdr->header_crc32) {
        return false;
    }

    pos.QuadPart = (LONGLONG)(hdr->partition_entry_lba * 512ULL);
    if (!SetFilePointerEx(disk, pos, NULL, FILE_BEGIN)) {
        return false;
    }
    if (!ReadFile(disk, entries_buf, sizeof(entries_buf), &bytes, NULL) || bytes < 512u) {
        return false;
    }

    max_entries_read = bytes / 128u;
    count = hdr->num_partition_entries;
    if (count > max_entries_read) {
        return false;
    }
    if (magi_bcb_crc32(entries_buf, (size_t)count * 128u) != hdr->partition_array_crc32) {
        return false;
    }

    for (i = 0u; i < count; ++i) {
        const gpt_entry_t *e = (const gpt_entry_t *)(entries_buf + (size_t)i * 128u);
        if (!is_nonzero_guid(e->type_guid)) {
            continue;
        }
        if (e->name[0] == L'm' && e->name[1] == L'i' && e->name[2] == L's' &&
            e->name[3] == L'c' && e->name[4] == L'\0') {
            if (e->starting_lba < hdr->first_usable_lba ||
                e->ending_lba > hdr->last_usable_lba ||
                e->ending_lba < e->starting_lba + 4ULL) {
                return false;
            }
            *out_start_lba = e->starting_lba;
            return true;
        }
    }

    return false;
}

static bool trigger_reboot(void)
{
    HANDLE token = NULL;
    TOKEN_PRIVILEGES tp;
    bool priv_ok = false;

    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
        if (LookupPrivilegeValueW(NULL, L"SeShutdownPrivilege", &tp.Privileges[0].Luid)) {
            tp.PrivilegeCount = 1u;
            tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
            if (AdjustTokenPrivileges(token, FALSE, &tp, 0u, NULL, NULL) &&
                GetLastError() == ERROR_SUCCESS) {
                priv_ok = true;
            }
        }
        CloseHandle(token);
    }

    if (!priv_ok) {
        return false;
    }

    return ExitWindowsEx(EWX_REBOOT | EWX_FORCEIFHUNG, SHTDN_REASON_MAJOR_OTHER) != 0;
}

int main(int argc, char **argv)
{
    bool do_status   = false;
    bool do_reboot   = false;
    bool interactive = false;
    int  target      = -1;
    int  i;
    HANDLE disk;
    uint64_t misc_lba = 0u;
    static _Alignas(4096) uint8_t sec[512];
    DWORD bytes = 0u;
    LARGE_INTEGER pos;
    magi_bcb_v1_t bcb;

    for (i = 1; i < argc; ++i) {
        if (streq(argv[i], "--status")) {
            do_status = true;
        } else if (streq(argv[i], "--android")) {
            target = (int)MAGI_BCB_SLOT_A;
        } else if (streq(argv[i], "--windows")) {
            target = (int)MAGI_BCB_SLOT_B;
        } else if (streq(argv[i], "--reboot")) {
            do_reboot = true;
        } else {
            write_str("Usage: MagiBootSwitch.exe [--status | --android | --windows] [--reboot]\r\n");
            return 2;
        }
    }

    if (argc == 1) {
        /* Default interactive double-click action on Desktop: switch to Android + reboot. */
        int ans = MessageBoxW(
            NULL,
            L"Przelaczyc tablet DOOGEE U10 na Androida 13 i uruchomic ponownie?\n\n"
            L"Kliknij TAK, aby uruchomic Androida (slot _a).",
            L"Magi Dual-Boot Switcher",
            MB_YESNO | MB_ICONQUESTION
        );
        if (ans != IDYES) {
            return 0;
        }
        interactive = true;
        target      = (int)MAGI_BCB_SLOT_A;
        do_reboot   = true;
    } else if ((do_status && (target >= 0 || do_reboot)) || (!do_status && target < 0)) {
        write_str("Usage: MagiBootSwitch.exe [--status | --android | --windows] [--reboot]\r\n");
        return 2;
    }

    disk = INVALID_HANDLE_VALUE;
    {
        wchar_t drive_path[32];
        wchar_t found_path[32];
        uint32_t drive_idx;
        bool any_opened = false;
        bool any_access_denied = false;
        bool found_misc = false;

        memcpy(drive_path, L"\\\\.\\PhysicalDrive0", sizeof(L"\\\\.\\PhysicalDrive0"));
        found_path[0] = L'\0';

        for (drive_idx = 0u; drive_idx < 8u; ++drive_idx) {
            HANDLE probe;
            drive_path[17] = (wchar_t)(L'0' + drive_idx);
            probe = CreateFileW(
                drive_path,
                GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE,
                NULL,
                OPEN_EXISTING,
                FILE_FLAG_NO_BUFFERING,
                NULL
            );
            if (probe == INVALID_HANDLE_VALUE) {
                if (GetLastError() == ERROR_ACCESS_DENIED) {
                    any_access_denied = true;
                }
                continue;
            }
            any_opened = true;
            if (find_misc_partition_lba(probe, &misc_lba)) {
                memcpy(found_path, drive_path, sizeof(L"\\\\.\\PhysicalDrive0"));
                found_misc = true;
                if (target < 0) {
                    disk = probe;
                } else {
                    CloseHandle(probe);
                }
                break;
            }
            CloseHandle(probe);
        }

        if (!found_misc) {
            if (!any_opened) {
                write_str("MagiBootSwitch: failed to open \\\\.\\PhysicalDrive0..7 (run as Administrator).\r\n");
                if (interactive) {
                    MessageBoxW(
                        NULL,
                        any_access_denied
                            ? L"Brak uprawnien administratora do otwarcia dysku fizycznego.\n\n"
                              L"Uruchom MagiBootSwitch.exe jako Administrator."
                            : L"Nie mozna otworzyc zadnego dysku fizycznego (PhysicalDrive0..7).",
                        L"Magi Dual-Boot Switcher",
                        MB_OK | MB_ICONERROR
                    );
                }
                return 1;
            }
            write_str("MagiBootSwitch: GPT partition 'misc' not found on PhysicalDrive0..7.\r\n");
            if (interactive) {
                MessageBoxW(
                    NULL,
                    L"Nie znaleziono partycji GPT 'misc' na dyskach fizycznych (PhysicalDrive0..7).",
                    L"Magi Dual-Boot Switcher",
                    MB_OK | MB_ICONERROR
                );
            }
            return 2;
        }

        if (target >= 0) {
            disk = CreateFileW(
                found_path,
                GENERIC_READ | GENERIC_WRITE,
                FILE_SHARE_READ | FILE_SHARE_WRITE,
                NULL,
                OPEN_EXISTING,
                FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH,
                NULL
            );
            if (disk == INVALID_HANDLE_VALUE) {
                DWORD open_err = GetLastError();
                write_str("MagiBootSwitch: failed to open target disk for write (run as Administrator).\r\n");
                if (interactive) {
                    MessageBoxW(
                        NULL,
                        (open_err == ERROR_ACCESS_DENIED)
                            ? L"Brak uprawnien administratora do zapisu partycji 'misc'.\n\n"
                              L"Uruchom MagiBootSwitch.exe jako Administrator."
                            : L"Nie mozna otworzyc dysku z partycja 'misc' do zapisu.",
                        L"Magi Dual-Boot Switcher",
                        MB_OK | MB_ICONERROR
                    );
                }
                return 1;
            }
        }
    }

    if (misc_lba > (((uint64_t)INT64_MAX - MAGI_BCB_OFFSET_BYTES) / 512ULL)) {
        write_str("MagiBootSwitch: misc partition LBA out of range.\r\n");
        if (interactive) {
            MessageBoxW(NULL, L"Nieprawidlowy offset partycji misc (LBA poza zakresem).",
                        L"Magi Dual-Boot", MB_OK | MB_ICONERROR);
        }
        CloseHandle(disk);
        return 2;
    }

    pos.QuadPart = (LONGLONG)((misc_lba * 512ULL) + MAGI_BCB_OFFSET_BYTES);
    if (!SetFilePointerEx(disk, pos, NULL, FILE_BEGIN) ||
        !ReadFile(disk, sec, sizeof(sec), &bytes, NULL) || bytes != sizeof(sec)) {
        write_str("MagiBootSwitch: failed to read misc BCB sector.\r\n");
        if (interactive) {
            MessageBoxW(NULL, L"Nie udalo sie odczytac sektora BCB z partycji misc.",
                        L"Magi Dual-Boot", MB_OK | MB_ICONERROR);
        }
        CloseHandle(disk);
        return 3;
    }

    memcpy(&bcb, sec, sizeof(bcb));

    if (do_status) {
        if (!magi_bcb_v1_is_valid(&bcb)) {
            write_str("MagiBootSwitch: misc BCB invalid/uninitialized.\r\n");
        } else if (magi_bcb_v1_active_slot(&bcb) == MAGI_BCB_SLOT_B) {
            write_str("MagiBootSwitch: active slot = _b (Magi UEFI / Windows 11 ARM64)\r\n");
        } else {
            write_str("MagiBootSwitch: active slot = _a (Android 13)\r\n");
        }
        CloseHandle(disk);
        return 0;
    }

    if (!magi_bcb_v1_switch_slot(&bcb, (uint8_t)target)) {
        write_str("MagiBootSwitch: invalid target slot.\r\n");
        if (interactive) {
            MessageBoxW(NULL, L"Nieprawidlowy docelowy slot rozruchowy.",
                        L"Magi Dual-Boot", MB_OK | MB_ICONERROR);
        }
        CloseHandle(disk);
        return 4;
    }

    memcpy(sec, &bcb, sizeof(bcb));
    if (!SetFilePointerEx(disk, pos, NULL, FILE_BEGIN) ||
        !WriteFile(disk, sec, sizeof(sec), &bytes, NULL) || bytes != sizeof(sec)) {
        write_str("MagiBootSwitch: failed to write misc BCB sector.\r\n");
        if (interactive) {
            MessageBoxW(NULL, L"Nie udalo sie zapisac sektora BCB na partycji misc.",
                        L"Magi Dual-Boot", MB_OK | MB_ICONERROR);
        }
        CloseHandle(disk);
        return 5;
    }

    FlushFileBuffers(disk);
    CloseHandle(disk);

    if (target == (int)MAGI_BCB_SLOT_A) {
        write_str("MagiBootSwitch: active slot switched to _a (Android 13).\r\n");
    } else {
        write_str("MagiBootSwitch: active slot switched to _b (Magi UEFI / Windows 11).\r\n");
    }

    if (do_reboot) {
        if (!trigger_reboot()) {
            write_str("MagiBootSwitch: slot switched; please reboot manually.\r\n");
            if (interactive) {
                MessageBoxW(
                    NULL,
                    L"Aktywny slot zostal przelaczony na Android 13, ale automatyczny restart nie powiodl sie.\n"
                    L"Uruchom tablet ponownie recznie.",
                    L"Magi Dual-Boot",
                    MB_OK | MB_ICONWARNING
                );
            }
            return 6;
        }
    }
    return 0;
}
