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

static bool find_misc_partition_lba(HANDLE disk, uint64_t *out_start_lba)
{
    static uint8_t hdr_sec[512];
    static uint8_t entries_buf[512 * 32];
    DWORD bytes = 0u;
    LARGE_INTEGER pos;
    const gpt_header_t *hdr;
    uint32_t i;
    uint32_t count;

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

    if (hdr->size_of_partition_entry != 128u || hdr->num_partition_entries == 0u) {
        return false;
    }

    pos.QuadPart = (LONGLONG)(hdr->partition_entry_lba * 512ULL);
    if (!SetFilePointerEx(disk, pos, NULL, FILE_BEGIN)) {
        return false;
    }
    if (!ReadFile(disk, entries_buf, sizeof(entries_buf), &bytes, NULL) || bytes < 512u) {
        return false;
    }

    count = hdr->num_partition_entries;
    if (count > sizeof(entries_buf) / 128u) {
        count = (uint32_t)(sizeof(entries_buf) / 128u);
    }

    for (i = 0u; i < count; ++i) {
        const gpt_entry_t *e = (const gpt_entry_t *)(entries_buf + (size_t)i * 128u);
        if (e->name[0] == L'm' && e->name[1] == L'i' && e->name[2] == L's' &&
            e->name[3] == L'c' && e->name[4] == L'\0') {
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

    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
        if (LookupPrivilegeValueW(NULL, L"SeShutdownPrivilege", &tp.Privileges[0].Luid)) {
            tp.PrivilegeCount = 1u;
            tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
            AdjustTokenPrivileges(token, FALSE, &tp, 0u, NULL, NULL);
        }
        CloseHandle(token);
    }

    return ExitWindowsEx(EWX_REBOOT | EWX_FORCEIFHUNG, SHTDN_REASON_MAJOR_OTHER) != 0;
}

int main(int argc, char **argv)
{
    bool do_status  = false;
    bool do_reboot  = false;
    int  target     = -1;
    int  i;
    HANDLE disk;
    uint64_t misc_lba = 0u;
    uint8_t sec[512];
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
        }
    }

    if (!do_status && target < 0) {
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
        target    = (int)MAGI_BCB_SLOT_A;
        do_reboot = true;
    }

    disk = CreateFileW(
        L"\\\\.\\PhysicalDrive0",
        GENERIC_READ | ((target >= 0) ? GENERIC_WRITE : 0u),
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL,
        OPEN_EXISTING,
        FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH,
        NULL
    );
    if (disk == INVALID_HANDLE_VALUE) {
        write_str("MagiBootSwitch: failed to open \\\\.\\PhysicalDrive0 (run as Administrator).\r\n");
        return 1;
    }

    if (!find_misc_partition_lba(disk, &misc_lba)) {
        write_str("MagiBootSwitch: GPT partition 'misc' not found on PhysicalDrive0.\r\n");
        CloseHandle(disk);
        return 2;
    }

    pos.QuadPart = (LONGLONG)((misc_lba * 512ULL) + MAGI_BCB_OFFSET_BYTES);
    if (!SetFilePointerEx(disk, pos, NULL, FILE_BEGIN) ||
        !ReadFile(disk, sec, sizeof(sec), &bytes, NULL) || bytes != sizeof(sec)) {
        write_str("MagiBootSwitch: failed to read misc BCB sector.\r\n");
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
        CloseHandle(disk);
        return 4;
    }

    memcpy(sec, &bcb, sizeof(bcb));
    if (!SetFilePointerEx(disk, pos, NULL, FILE_BEGIN) ||
        !WriteFile(disk, sec, sizeof(sec), &bytes, NULL) || bytes != sizeof(sec)) {
        write_str("MagiBootSwitch: failed to write misc BCB sector.\r\n");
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
        }
    }
    return 0;
}
