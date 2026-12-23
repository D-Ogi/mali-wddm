/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Clean-room ARM64 NDIS 6.80 Miniport for SeekWave SKW6621S Wi-Fi 6 on Rockchip RK3562
 * DW-MSHC SDIO (0xFF890000, GPIO0_A0 VBAT, GPIO0_B3 RST, ACPI\RKCP6621).
 */

#define NDIS680_MINIPORT 1
#define NDIS_MINIPORT_DRIVER 1
#include <ndis.h>

#include "magiwifi_sdio.h"

#define MAGI_WIFI_POOL_TAG          ((ULONG)'FWGM')
#define MAGI_WIFI_SUPPORTED_FILTERS (NDIS_PACKET_TYPE_DIRECTED | NDIS_PACKET_TYPE_MULTICAST | NDIS_PACKET_TYPE_BROADCAST)
#define RK_GPIO_DR_L                0x0000u
#define RK_GPIO_DDR_L               0x0008u
#define DWMMC_CMD_WAIT_PRV          (1u << 13)
#define DWMMC_CMD_INIT              (1u << 15)
#define DWMMC_VERID                 0x006Cu

/* RK3562 PERICRU (0xFF130000) and GPIO1_IOC (0xFF060000) registers for SDMMC1 (0xFF890000). */
#define RK3562_PERICRU_BASE         0xFF130000ULL
#define RK3562_PERICLKSEL_CON17     0x0144u /* cclk_sdmmc1: bits[15:14]=2 (24MHz XIN), bits[7:0]=div */
#define RK3562_PERIGATE_CON04       0x0310u /* bit2=hclk_sdmmc1_en (0=on), bit3=cclk_sdmmc1_en (0=on) */
#define RK3562_PERISOFTRST_CON04    0x0410u /* bit2=srst_h_sdmmc1 (reset ID 0xC0042) */
#define RK3562_GPIO1_IOC_BASE       0xFF060000ULL
#define RK3562_GPIO1C_IOMUX_SEL_L   0x0010u /* C1..C3 = SDMMC1 D0..D2 (func 1) */
#define RK3562_GPIO1C_IOMUX_SEL_H   0x0014u /* C4..C6 = SDMMC1 D3/CMD/CLK (func 1) */
#define RK3562_GPIO1C_PULL          0x0088u /* Reset 0xAAAA (pull-down); 0x3FFC1554 sets C1..C6 weak pull-up */

/* Dedicated 16 KB ramoops slice (0x0018C000..0x00190000, "KLGW") strictly inside Android console-ramoops-0. */
#define MAGI_WIFI_RAMOOPS_BASE  0x0018C000ULL
#define MAGI_WIFI_RAMOOPS_SIZE  0x00004000u
#define MAGI_WIFI_RAMOOPS_DATA  0x00003FC0u
#define MAGI_WIFI_RAMOOPS_SIG   0x57474C4Bu /* "KLGW" */

typedef struct _MAGI_WIFI_PRAM {
    ULONG Sig;
    ULONG Start;
    ULONG Size;
    UCHAR Data[1];
} MAGI_WIFI_PRAM;

static KSPIN_LOCK g_MagiWifiRamoopsLock = 0;

static const NDIS_OID g_MagiWifiSupportedOids[] = {
    OID_GEN_SUPPORTED_LIST,
    OID_GEN_HARDWARE_STATUS,
    OID_GEN_MEDIA_SUPPORTED,
    OID_GEN_MEDIA_IN_USE,
    OID_GEN_MAXIMUM_LOOKAHEAD,
    OID_GEN_MAXIMUM_FRAME_SIZE,
    OID_GEN_LINK_SPEED,
    OID_GEN_TRANSMIT_BUFFER_SPACE,
    OID_GEN_RECEIVE_BUFFER_SPACE,
    OID_GEN_TRANSMIT_BLOCK_SIZE,
    OID_GEN_RECEIVE_BLOCK_SIZE,
    OID_GEN_VENDOR_ID,
    OID_GEN_VENDOR_DESCRIPTION,
    OID_GEN_CURRENT_PACKET_FILTER,
    OID_GEN_CURRENT_LOOKAHEAD,
    OID_GEN_DRIVER_VERSION,
    OID_GEN_MAXIMUM_TOTAL_SIZE,
    OID_GEN_MAC_OPTIONS,
    OID_GEN_MEDIA_CONNECT_STATUS,
    OID_GEN_STATISTICS,
    OID_802_3_PERMANENT_ADDRESS,
    OID_802_3_CURRENT_ADDRESS,
    OID_802_3_MULTICAST_LIST,
    OID_802_3_MAXIMUM_LIST_SIZE
};

typedef struct _MAGI_WIFI_ADAPTER {
    NDIS_HANDLE      MiniportHandle;
    volatile UCHAR * SdioBase;
    SIZE_T           SdioLen;
    volatile UCHAR * Gpio0Base;
    UCHAR            MacAddr[6];
    USHORT           SdioVid;
    USHORT           SdioPid;
    ULONG            CurrentPacketFilter;
    ULONG            CurrentLookahead;
    UCHAR            MulticastList[32u * 6u];
    ULONG            MulticastListBytes;
    BOOLEAN          IsRk3562Hw;
    BOOLEAN          SdioDetected;
    BOOLEAN          FirmwareLoaded;
    BOOLEAN          Paused;
} MAGI_WIFI_ADAPTER, *PMAGI_WIFI_ADAPTER;

static VOID WifiRamoopsLog(_In_opt_ PMAGI_WIFI_ADAPTER Adapter, _In_z_ const char * Msg)
{
    PHYSICAL_ADDRESS phys;
    volatile MAGI_WIFI_PRAM * buf;
    KIRQL oldIrql;
    SIZE_T i;

    /* Only touch RK3562 ramoops when ACPI translated resource verified RK3562 SDIO 0xFF890000. */
    if (!Adapter || !Adapter->IsRk3562Hw || !Msg || KeGetCurrentIrql() > DISPATCH_LEVEL) {
        return;
    }
    phys.QuadPart = (LONGLONG)MAGI_WIFI_RAMOOPS_BASE;
    buf = (volatile MAGI_WIFI_PRAM *)MmMapIoSpaceEx(
        phys, MAGI_WIFI_RAMOOPS_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (!buf) {
        return;
    }
    KeAcquireSpinLock(&g_MagiWifiRamoopsLock, &oldIrql);
    {
        ULONG sig   = READ_REGISTER_ULONG((volatile ULONG *)&buf->Sig);
        ULONG start = READ_REGISTER_ULONG((volatile ULONG *)&buf->Start);
        ULONG size  = READ_REGISTER_ULONG((volatile ULONG *)&buf->Size);
        if (sig != MAGI_WIFI_RAMOOPS_SIG ||
            start > MAGI_WIFI_RAMOOPS_DATA ||
            size > MAGI_WIFI_RAMOOPS_DATA) {
            WRITE_REGISTER_ULONG((volatile ULONG *)&buf->Sig, MAGI_WIFI_RAMOOPS_SIG);
            start = 0u;
            size  = 0u;
            WRITE_REGISTER_ULONG((volatile ULONG *)&buf->Start, 0u);
            WRITE_REGISTER_ULONG((volatile ULONG *)&buf->Size, 0u);
        }
        for (i = 0u; Msg[i] != '\0'; i++) {
            ULONG pos = start;
            if (pos >= MAGI_WIFI_RAMOOPS_DATA) {
                pos = 0u;
            }
            WRITE_REGISTER_UCHAR((volatile UCHAR *)&buf->Data[pos], (UCHAR)Msg[i]);
            pos++;
            if (pos >= MAGI_WIFI_RAMOOPS_DATA) {
                pos  = 0u;
                size = MAGI_WIFI_RAMOOPS_DATA;
            } else if (size < pos) {
                size = pos;
            }
            start = pos;
        }
        WRITE_REGISTER_ULONG((volatile ULONG *)&buf->Size, size);
        WRITE_REGISTER_ULONG((volatile ULONG *)&buf->Start, start);
    }
    KeReleaseSpinLock(&g_MagiWifiRamoopsLock, oldIrql);
    MmUnmapIoSpace((PVOID)buf, MAGI_WIFI_RAMOOPS_SIZE);
}

static NDIS_HANDLE g_MagiWifiDriverHandle = NULL;

static VOID WifiSetGpio0(_In_ PMAGI_WIFI_ADAPTER Adapter, _In_ ULONG Pin, _In_ BOOLEAN High)
{
    ULONG bit  = 1u << (Pin & 15u);
    ULONG mask = bit << 16;
    if (!Adapter->Gpio0Base) {
        return;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->Gpio0Base + RK_GPIO_DDR_L), mask | bit);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->Gpio0Base + RK_GPIO_DR_L), mask | (High ? bit : 0u));
}

static BOOLEAN DwMmcUpdateClock(_In_ PMAGI_WIFI_ADAPTER Adapter)
{
    ULONG i;
    if (!Adapter->SdioBase) {
        return FALSE;
    }
    /* Synopsys DW-MMC CMD_UPD_CLK clears CMD[31] (START) on completion; it does NOT assert RINTSTS.CD. */
    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CMDARG), 0u);
    WRITE_REGISTER_ULONG(
        (volatile ULONG *)(Adapter->SdioBase + DWMMC_CMD),
        DWMMC_CMD_START | DWMMC_CMD_UPD_CLK | DWMMC_CMD_WAIT_PRV);
    for (i = 0u; i < 50u; i++) {
        if ((READ_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CMD)) & DWMMC_CMD_START) == 0u) {
            return TRUE;
        }
        NdisStallExecution(1u);
    }
    for (i = 0u; i < 50u; i++) {
        NdisMSleep(1000u);
        if ((READ_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CMD)) & DWMMC_CMD_START) == 0u) {
            return TRUE;
        }
    }
    return FALSE;
}

static BOOLEAN DwMmcSendCmd(
    _In_ PMAGI_WIFI_ADAPTER Adapter,
    _In_ ULONG CmdReg,
    _In_ ULONG Arg,
    _Out_opt_ ULONG * Resp0)
{
    ULONG i;
    if (!Adapter->SdioBase) {
        return FALSE;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_RINTSTS), 0xFFFFFFFFu);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CMDARG), Arg);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CMD), CmdReg | DWMMC_CMD_START | DWMMC_CMD_USE_HOLD);

    for (i = 0u; i < 25u; i++) {
        ULONG st = READ_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_RINTSTS));
        if ((st & (1u << 2)) != 0u) { /* CD: Command Done */
            if (Resp0) {
                *Resp0 = READ_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_RESP0));
            }
            return ((st & 0xBFC2u) == 0u) ? TRUE : FALSE;
        }
        NdisStallExecution(2u);
    }
    for (i = 0u; i < 100u; i++) {
        ULONG st;
        NdisMSleep(1000u);
        st = READ_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_RINTSTS));
        if ((st & (1u << 2)) != 0u) { /* CD: Command Done */
            if (Resp0) {
                *Resp0 = READ_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_RESP0));
            }
            return ((st & 0xBFC2u) == 0u) ? TRUE : FALSE;
        }
    }
    return FALSE;
}

static BOOLEAN SdioCmd52(
    _In_ PMAGI_WIFI_ADAPTER Adapter,
    _In_ BOOLEAN Write,
    _In_ UCHAR Fn,
    _In_ ULONG Addr,
    _In_ UCHAR Val,
    _Out_opt_ UCHAR * OutVal)
{
    ULONG arg  = magi_sdio_cmd52_arg(Write ? true : false, Fn, false, Addr, Val);
    ULONG resp = 0u;
    if (!DwMmcSendCmd(Adapter, 52u | DWMMC_CMD_RESP_EXP | DWMMC_CMD_CHK_CRC, arg, &resp)) {
        return FALSE;
    }
    if (OutVal) {
        *OutVal = (UCHAR)(resp & 0xFFu);
    }
    return TRUE;
}

static BOOLEAN SdioCmd53WriteBlocks(
    _In_ PMAGI_WIFI_ADAPTER Adapter,
    _In_ UCHAR Fn,
    _In_ ULONG RegAddr,
    _In_reads_(NumBlocks * 512) const UCHAR * Buf,
    _In_ USHORT NumBlocks)
{
    ULONG totalBytes = (ULONG)NumBlocks * 512u;
    ULONG totalWords = totalBytes / 4u;
    ULONG arg;
    ULONG w = 0u;
    ULONG guard;

    if (!Adapter->SdioBase || !Buf || NumBlocks == 0u || NumBlocks > 64u) {
        return FALSE;
    }

    /* Reset DW-MMC FIFO before PIO block stream (<= 50 us spin, then PASSIVE_LEVEL yield). */
    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CTRL), 0x02u);
    for (guard = 0u; guard < 50u; guard++) {
        if ((READ_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CTRL)) & 0x02u) == 0u) {
            break;
        }
        NdisStallExecution(1u);
    }
    for (guard = 0u; guard < 10u && (READ_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CTRL)) & 0x02u) != 0u; guard++) {
        NdisMSleep(1000u);
    }

    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_BLKSIZ), 512u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_BYTCNT), totalBytes);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_RINTSTS), 0xFFFFFFFFu);

    arg = magi_sdio_cmd53_arg(true, Fn, true, false, RegAddr, NumBlocks);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CMDARG), arg);
    WRITE_REGISTER_ULONG(
        (volatile ULONG *)(Adapter->SdioBase + DWMMC_CMD),
        53u | DWMMC_CMD_START | DWMMC_CMD_USE_HOLD | DWMMC_CMD_RESP_EXP |
        DWMMC_CMD_CHK_CRC | DWMMC_CMD_DATA_EXP | DWMMC_CMD_WRITE);

    guard = 0u;
    while (w < totalWords && guard < 200u) {
        ULONG st = READ_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_STATUS));
        if ((st & (1u << 3)) == 0u) { /* FIFO not full */
            ULONG val;
            NdisMoveMemory(&val, Buf + (w * 4u), 4u);
            WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_DATA), val);
            w++;
            guard = 0u;
        } else {
            ULONG ints = READ_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_RINTSTS));
            if ((ints & 0xBFC2u) != 0u) {
                WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_RINTSTS), ints);
                return FALSE;
            }
            guard++;
            if (guard <= 40u) {
                NdisStallExecution(1u);
            } else {
                NdisMSleep(1000u);
            }
        }
    }
    if (w < totalWords) {
        return FALSE;
    }

    for (guard = 0u; guard < 25u; guard++) {
        ULONG ints = READ_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_RINTSTS));
        if ((ints & (1u << 3)) != 0u) { /* DTO: Data Transfer Over */
            WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_RINTSTS), 0xFFFFFFFFu);
            return ((ints & 0xBFC2u) == 0u) ? TRUE : FALSE;
        }
        NdisStallExecution(2u);
    }
    for (guard = 0u; guard < 400u; guard++) {
        ULONG ints;
        NdisMSleep(1000u);
        ints = READ_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_RINTSTS));
        if ((ints & (1u << 3)) != 0u) { /* DTO: Data Transfer Over */
            WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_RINTSTS), 0xFFFFFFFFu);
            return ((ints & 0xBFC2u) == 0u) ? TRUE : FALSE;
        }
    }
    return FALSE;
}

static BOOLEAN SkwDownloadBlobToSdio(
    _In_ PMAGI_WIFI_ADAPTER Adapter,
    _In_ PCWSTR Path,
    _In_ ULONG TargetAddr,
    _Out_ ULONG * OutBytes)
{
    UNICODE_STRING            uPath;
    OBJECT_ATTRIBUTES         oa;
    IO_STATUS_BLOCK           iosb;
    HANDLE                    hFile = NULL;
    FILE_STANDARD_INFORMATION fsi;
    PUCHAR                    buf = NULL;
    NTSTATUS                  st;
    ULONG                     len;
    ULONG                     padded;
    ULONG                     off;
    BOOLEAN                   ok = FALSE;

    *OutBytes = 0u;
    RtlInitUnicodeString(&uPath, Path);
    InitializeObjectAttributes(&oa, &uPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    st = ZwCreateFile(
        &hFile,
        GENERIC_READ | SYNCHRONIZE,
        &oa,
        &iosb,
        NULL,
        FILE_ATTRIBUTE_NORMAL,
        FILE_SHARE_READ,
        FILE_OPEN,
        FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
        NULL,
        0u);
    if (!NT_SUCCESS(st)) {
        return FALSE;
    }

    RtlZeroMemory(&fsi, sizeof(fsi));
    st = ZwQueryInformationFile(hFile, &iosb, &fsi, sizeof(fsi), FileStandardInformation);
    if (NT_SUCCESS(st) && fsi.EndOfFile.QuadPart > 0 && fsi.EndOfFile.QuadPart <= 512 * 1024) {
        len    = (ULONG)fsi.EndOfFile.QuadPart;
        padded = (len + 511u) & ~511u;
        buf    = (PUCHAR)NdisAllocateMemoryWithTagPriority(
            Adapter->MiniportHandle, padded, MAGI_WIFI_POOL_TAG, NormalPoolPriority);
        if (buf) {
            NdisZeroMemory(buf, padded);
            st = ZwReadFile(hFile, NULL, NULL, NULL, &iosb, buf, len, NULL, NULL);
            if (NT_SUCCESS(st) && iosb.Information == len) {
                /* Latch 32-bit target SRAM address in SWT6621S Fn1 regs 0x15C..0x15F (verified live). */
                ok = TRUE;
                for (off = 0u; off < padded; off += 16384u) {
                    ULONG  chunk = ((padded - off) > 16384u) ? 16384u : (padded - off);
                    ULONG  addr  = TargetAddr + off;
                    USHORT blks  = (USHORT)(chunk / 512u);
                    if (!SdioCmd52(Adapter, TRUE, 1u, 0x15Cu, (UCHAR)(addr & 0xFFu), NULL) ||
                        !SdioCmd52(Adapter, TRUE, 1u, 0x15Du, (UCHAR)((addr >> 8) & 0xFFu), NULL) ||
                        !SdioCmd52(Adapter, TRUE, 1u, 0x15Eu, (UCHAR)((addr >> 16) & 0xFFu), NULL) ||
                        !SdioCmd52(Adapter, TRUE, 1u, 0x15Fu, (UCHAR)((addr >> 24) & 0xFFu), NULL) ||
                        !SdioCmd53WriteBlocks(Adapter, 1u, 0x0Fu, buf + off, blks)) {
                        ok = FALSE;
                        break;
                    }
                }
                if (ok) {
                    *OutBytes = len;
                }
            }
            NdisFreeMemory(buf, padded, 0u);
        }
    }
    ZwClose(hFile);
    return ok;
}

static VOID WifiLogHex32(_In_opt_ PMAGI_WIFI_ADAPTER Adapter, _In_z_ const char * Prefix, _In_ ULONG Val)
{
    static const char hex[] = "0123456789ABCDEF";
    char buf[64];
    ULONG n = 0u;
    ULONG i;

    if (!Prefix) {
        return;
    }
    while (Prefix[n] != '\0' && n < (sizeof(buf) - 12u)) {
        buf[n] = Prefix[n];
        n++;
    }
    buf[n++] = '0';
    buf[n++] = 'x';
    for (i = 0u; i < 8u; i++) {
        buf[n++] = hex[(Val >> (28u - i * 4u)) & 0xFu];
    }
    buf[n++] = '\n';
    buf[n]   = '\0';
    WifiRamoopsLog(Adapter, buf);
}

static VOID WifiEnableRk3562Sdmmc1ClocksAndPins(_In_ PMAGI_WIFI_ADAPTER Adapter)
{
    PHYSICAL_ADDRESS phys;
    volatile UCHAR * periCru;
    volatile UCHAR * gpio1Ioc;

    if (!Adapter || !Adapter->IsRk3562Hw) {
        return;
    }

    /* 1. Ungate hclk_sdmmc1 & cclk_sdmmc1, select 24 MHz XIN/1, and pulse srst_h_sdmmc1 (atomic write masks). */
    phys.QuadPart = (LONGLONG)RK3562_PERICRU_BASE;
    periCru = (volatile UCHAR *)MmMapIoSpaceEx(phys, 0x1000u, PAGE_READWRITE | PAGE_NOCACHE);
    if (periCru) {
        WRITE_REGISTER_ULONG((volatile ULONG *)(periCru + RK3562_PERIGATE_CON04), 0x000C0000u);
        WRITE_REGISTER_ULONG((volatile ULONG *)(periCru + RK3562_PERICLKSEL_CON17), 0xC0FF8000u);
        WRITE_REGISTER_ULONG((volatile ULONG *)(periCru + RK3562_PERISOFTRST_CON04), 0x00040004u);
        NdisMSleep(1000u);
        WRITE_REGISTER_ULONG((volatile ULONG *)(periCru + RK3562_PERISOFTRST_CON04), 0x00040000u);
        NdisMSleep(1000u);
        MmUnmapIoSpace((PVOID)periCru, 0x1000u);
    }

    /* 2. Mux GPIO1_C1..C6 (D0..D3, CMD, CLK) to func 1 (SDMMC1) and switch reset pull-down to weak pull-up
     *    (per rk-kernel.dtb /pinctrl/sdmmc1 pcfg-pull-up-drv-level-2; prevents false CMD start bits). */
    phys.QuadPart = (LONGLONG)RK3562_GPIO1_IOC_BASE;
    gpio1Ioc = (volatile UCHAR *)MmMapIoSpaceEx(phys, 0x1000u, PAGE_READWRITE | PAGE_NOCACHE);
    if (gpio1Ioc) {
        WRITE_REGISTER_ULONG((volatile ULONG *)(gpio1Ioc + RK3562_GPIO1C_IOMUX_SEL_L), 0xFFF01110u);
        WRITE_REGISTER_ULONG((volatile ULONG *)(gpio1Ioc + RK3562_GPIO1C_IOMUX_SEL_H), 0x0FFF0111u);
        WRITE_REGISTER_ULONG((volatile ULONG *)(gpio1Ioc + RK3562_GPIO1C_PULL), 0x3FFC1554u);
        MmUnmapIoSpace((PVOID)gpio1Ioc, 0x1000u);
    }
}

static VOID WifiResetDwMmcForProbe(_In_ PMAGI_WIFI_ADAPTER Adapter)
{
    ULONG i;
    /* Reset DW-MSHC controller, FIFO, DMA and start 400 KHz SDIO probe clock (24 MHz / (2*30)). */
    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CTRL), 0x07u);
    for (i = 0u; i < 50u; i++) {
        if ((READ_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CTRL)) & 0x07u) == 0u) {
            break;
        }
        NdisStallExecution(1u);
    }
    for (i = 0u; i < 10u && (READ_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CTRL)) & 0x07u) != 0u; i++) {
        NdisMSleep(1000u);
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_PWREN), 1u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_TMOUT), 0xFFFFFFFFu);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CTYPE), 0u);
    /* Synopsys DW-MSHC safe clock update sequence (disable -> divider/src -> enable) avoids HLE. */
    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CLKENA), 0u);
    (VOID)DwMmcUpdateClock(Adapter);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CLKDIV), 30u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CLKSRC), 0u);
    (VOID)DwMmcUpdateClock(Adapter);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CLKENA), 1u);
    (VOID)DwMmcUpdateClock(Adapter);
}

static VOID WifiPowerAndProbeSkw6621s(_Inout_ PMAGI_WIFI_ADAPTER Adapter)
{
    ULONG   resp = 0u;
    ULONG   i;
    BOOLEAN cmd5Ok = FALSE;

    if (!Adapter->SdioBase) {
        WifiRamoopsLog(Adapter, "MAGIWIFI: no SDIO MMIO resource\n");
        return;
    }

    /* 1. Ungate RK3562 PERICRU sdmmc1 clocks, deassert reset, and mux GPIO1_C1..C6 to SDMMC1. */
    WifiEnableRk3562Sdmmc1ClocksAndPins(Adapter);
    WifiLogHex32(Adapter, "MAGIWIFI: DWMMC_VERID=", READ_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_VERID)));

    /* 2. Power-on sequence matching rk-kernel.dtb /sdio-pwrseq (GPIO0_A0 VBAT + GPIO0_B3 RST, 200 ms delay). */
    WifiSetGpio0(Adapter, SKW_WIFI_VBAT_PIN, TRUE);
    WifiSetGpio0(Adapter, SKW_WIFI_RST_PIN, FALSE);
    NdisMSleep(20000u);
    WifiSetGpio0(Adapter, SKW_WIFI_RST_PIN, TRUE);
    NdisMSleep(200000u);

    WifiResetDwMmcForProbe(Adapter);

    /* 3. SDIO CMD5 IO_SEND_OP_COND probe with 80-clock DWMMC_CMD_INIT prefix; retry active-low VBAT if needed. */
    cmd5Ok = DwMmcSendCmd(Adapter, 5u | DWMMC_CMD_RESP_EXP | DWMMC_CMD_INIT, 0u, &resp) && (resp != 0u);
    if (!cmd5Ok && Adapter->IsRk3562Hw && Adapter->Gpio0Base) {
        WifiSetGpio0(Adapter, SKW_WIFI_VBAT_PIN, FALSE);
        WifiSetGpio0(Adapter, SKW_WIFI_RST_PIN, FALSE);
        NdisMSleep(20000u);
        WifiSetGpio0(Adapter, SKW_WIFI_RST_PIN, TRUE);
        NdisMSleep(200000u);
        WifiResetDwMmcForProbe(Adapter);
        cmd5Ok = DwMmcSendCmd(Adapter, 5u | DWMMC_CMD_RESP_EXP | DWMMC_CMD_INIT, 0u, &resp) && (resp != 0u);
    }

    if (cmd5Ok) {
        ULONG cardOcr = resp & 0x00FF8000u;
        if (cardOcr == 0u) {
            cardOcr = 0x00300000u;
        }
        WifiLogHex32(Adapter, "MAGIWIFI: CMD5_R4=", resp);
        for (i = 0u; i < 50u; i++) {
            if (DwMmcSendCmd(Adapter, 5u | DWMMC_CMD_RESP_EXP, cardOcr, &resp) && (resp & 0x80000000u) != 0u) {
                break;
            }
            NdisMSleep(10000u);
        }
        if ((resp & 0x80000000u) == 0u) {
            WifiLogHex32(Adapter, "MAGIWIFI: CMD5_OCR_FAIL=", resp);
        } else if (!DwMmcSendCmd(Adapter, 3u | DWMMC_CMD_RESP_EXP | DWMMC_CMD_CHK_CRC, 0u, &resp)) {
            WifiRamoopsLog(Adapter, "MAGIWIFI: CMD3 failed\n");
        } else {
            ULONG rca = resp & 0xFFFF0000u;
            WifiLogHex32(Adapter, "MAGIWIFI: CMD3_RCA=", rca);
            if (DwMmcSendCmd(Adapter, 7u | DWMMC_CMD_RESP_EXP | DWMMC_CMD_CHK_CRC, rca, &resp)) {
                UCHAR c0 = 0u, c1 = 0u, c2 = 0u;
                UCHAR cisBuf[64];
                ULONG cisPtr = 0u;
                ULONG cisRead = 0u;
                uint16_t vid = SKW6621S_SDIO_VENDOR_ID;
                uint16_t pid = SKW6621S_SDIO_DEVICE_ID;
                ULONG iramBytes = 0u, dramBytes = 0u;

                NdisZeroMemory(cisBuf, sizeof(cisBuf));
                /* Read Common CIS pointer from CCCR 0x09..0x0B and decode CISTPL_MANFID. */
                if (SdioCmd52(Adapter, FALSE, 0u, 0x09u, 0u, &c0) &&
                    SdioCmd52(Adapter, FALSE, 0u, 0x0Au, 0u, &c1) &&
                    SdioCmd52(Adapter, FALSE, 0u, 0x0Bu, 0u, &c2)) {
                    cisPtr = (ULONG)c0 | ((ULONG)c1 << 8) | ((ULONG)c2 << 16);
                    if (cisPtr >= 0x1000u && cisPtr <= 0x17F00u) {
                        for (i = 0u; i < sizeof(cisBuf); i++) {
                            if (!SdioCmd52(Adapter, FALSE, 0u, cisPtr + i, 0u, &cisBuf[i])) {
                                break;
                            }
                            cisRead++;
                        }
                        if (cisRead > 0u) {
                            (VOID)magi_sdio_parse_cis_manfid(cisBuf, cisRead, &vid, &pid);
                        }
                    }
                }

                /* Enable SDIO Function 1 (CCCR 0x02 bit1) and verify CCCR 0x03 IOR1 before Fn1 I/O. */
                {
                    BOOLEAN fn1Ready = FALSE;
                    if (SdioCmd52(Adapter, TRUE, 0u, 0x02u, 0x02u, NULL)) {
                        for (i = 0u; i < 100u; i++) {
                            UCHAR ior = 0u;
                            if (SdioCmd52(Adapter, FALSE, 0u, 0x03u, 0u, &ior) && (ior & 0x02u) != 0u) {
                                fn1Ready = TRUE;
                                break;
                            }
                            NdisMSleep(1000u);
                        }
                    }

                    if (!fn1Ready || !SdioCmd52(Adapter, TRUE, 0u, 0x07u, 0x02u, NULL)) {
                        WifiRamoopsLog(Adapter, "MAGIWIFI: SDIO Fn1 enable/bus-width failed\n");
                        return;
                    }

                    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CTYPE), 1u);

                    /* Step SDIO bus clock up to 12 MHz (24 MHz / (2*1)) for fast CMD53 firmware download. */
                    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CLKENA), 0u);
                    (VOID)DwMmcUpdateClock(Adapter);
                    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CLKDIV), 1u);
                    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CLKSRC), 0u);
                    (VOID)DwMmcUpdateClock(Adapter);
                    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CLKENA), 1u);
                    (VOID)DwMmcUpdateClock(Adapter);

                    if (!SdioCmd52(Adapter, TRUE, 0u, 0x110u, 0x00u, NULL) ||
                        !SdioCmd52(Adapter, TRUE, 0u, 0x111u, 0x02u, NULL)) {
                        WifiRamoopsLog(Adapter, "MAGIWIFI: SDIO Fn1 block-size setup failed\n");
                        return;
                    }
                }

                Adapter->SdioDetected = TRUE;
                Adapter->SdioVid      = vid;
                Adapter->SdioPid      = pid;
                WifiRamoopsLog(Adapter, "MAGIWIFI: SDIO Fn1 ready\n");

                if (SkwDownloadBlobToSdio(
                        Adapter,
                        L"\\SystemRoot\\System32\\drivers\\MagiFw\\SWT6621S_IRAM_SDIO.bin",
                        0x00100000u,
                        &iramBytes) &&
                    SkwDownloadBlobToSdio(
                        Adapter,
                        L"\\SystemRoot\\System32\\drivers\\MagiFw\\SWT6621S_DRAM_SDIO.bin",
                        0x20200000u,
                        &dramBytes)) {
                    /* Kick SWT6621S CP boot via Fn1 reg 0x161 = 0x01 (live hardware spec). */
                    (VOID)SdioCmd52(Adapter, TRUE, 1u, 0x161u, 0x01u, NULL);
                    Adapter->FirmwareLoaded = TRUE;
                    WifiRamoopsLog(Adapter, "MAGIWIFI: SWT6621S FW booted\n");
                } else {
                    WifiRamoopsLog(Adapter, "MAGIWIFI: FW blob skipped/failed\n");
                }
            }
        }
    } else {
        WifiLogHex32(Adapter, "MAGIWIFI: CMD5 fail RINTSTS=", READ_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_RINTSTS)));
        WifiRamoopsLog(Adapter, "MAGIWIFI: CMD5 probe no response\n");
    }
}

static NDIS_STATUS MagiWifiInitializeEx(
    _In_ NDIS_HANDLE MiniportAdapterHandle,
    _In_ NDIS_HANDLE MiniportDriverContext,
    _In_ PNDIS_MINIPORT_INIT_PARAMETERS InitParams)
{
    PMAGI_WIFI_ADAPTER                     adapter;
    NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES regAttr;
    NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES      genAttr;
    PHYSICAL_ADDRESS                              gpioPhys;
    NDIS_STATUS                                   status;

    UNREFERENCED_PARAMETER(MiniportDriverContext);

    adapter = (PMAGI_WIFI_ADAPTER)NdisAllocateMemoryWithTagPriority(
        MiniportAdapterHandle,
        sizeof(MAGI_WIFI_ADAPTER),
        MAGI_WIFI_POOL_TAG,
        NormalPoolPriority);
    if (!adapter) {
        return NDIS_STATUS_RESOURCES;
    }
    NdisZeroMemory(adapter, sizeof(*adapter));
    adapter->MiniportHandle      = MiniportAdapterHandle;
    adapter->Paused              = TRUE; /* Per NDIS 6.x state machine: Initializing -> Paused -> MiniportRestart */
    adapter->CurrentPacketFilter = 0u;
    adapter->CurrentLookahead    = 1500u;
    /* Locally administered unicast MAC for initial bring-up (02:4D:41:47:49:01 = "MAGI"). */
    adapter->MacAddr[0] = 0x02u;
    adapter->MacAddr[1] = 0x4Du;
    adapter->MacAddr[2] = 0x41u;
    adapter->MacAddr[3] = 0x47u;
    adapter->MacAddr[4] = 0x49u;
    adapter->MacAddr[5] = 0x01u;

    if (InitParams && InitParams->AllocatedResources) {
        ULONG i;
        for (i = 0u; i < InitParams->AllocatedResources->Count; i++) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &InitParams->AllocatedResources->PartialDescriptors[i];
            if (d->Type == CmResourceTypeMemory && !adapter->SdioBase && d->u.Memory.Length >= 0x204u) {
                adapter->SdioBase   = (volatile UCHAR *)MmMapIoSpaceEx(
                    d->u.Memory.Start, d->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
                adapter->SdioLen    = adapter->SdioBase ? d->u.Memory.Length : 0u;
                adapter->IsRk3562Hw = (adapter->SdioBase != NULL && d->u.Memory.Start.QuadPart == 0xFF890000LL)
                                          ? TRUE
                                          : FALSE;
            }
        }
    }

    if (adapter->IsRk3562Hw) {
        gpioPhys.QuadPart  = (LONGLONG)RK_GPIO0_BASE_ADDR;
        adapter->Gpio0Base = (volatile UCHAR *)MmMapIoSpaceEx(gpioPhys, 0x1000u, PAGE_READWRITE | PAGE_NOCACHE);
    }

    NdisZeroMemory(&regAttr, sizeof(regAttr));
    regAttr.Header.Type     = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES;
    regAttr.Header.Revision = NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_1;
    regAttr.Header.Size     = NDIS_SIZEOF_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_1;
    regAttr.MiniportAdapterContext = adapter;
    regAttr.AttributeFlags  = NDIS_MINIPORT_ATTRIBUTES_HARDWARE_DEVICE;
    regAttr.CheckForHangTimeInSeconds = 4u;
    regAttr.InterfaceType   = NdisInterfaceInternal;

    status = NdisMSetMiniportAttributes(MiniportAdapterHandle, (PNDIS_MINIPORT_ADAPTER_ATTRIBUTES)&regAttr);
    if (status != NDIS_STATUS_SUCCESS) {
        goto fail;
    }

    WifiPowerAndProbeSkw6621s(adapter);

    NdisZeroMemory(&genAttr, sizeof(genAttr));
    genAttr.Header.Type     = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES;
    genAttr.Header.Revision = NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_2;
    genAttr.Header.Size     = NDIS_SIZEOF_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_2;
    genAttr.MediaType       = NdisMedium802_3;
    genAttr.PhysicalMediumType = NdisPhysicalMedium802_3;
    genAttr.MtuSize         = 1500u;
    genAttr.MaxXmitLinkSpeed = 150000000ULL;
    genAttr.MaxRcvLinkSpeed  = 150000000ULL;
    genAttr.XmitLinkSpeed    = adapter->SdioDetected ? 150000000ULL : NDIS_LINK_SPEED_UNKNOWN;
    genAttr.RcvLinkSpeed     = adapter->SdioDetected ? 150000000ULL : NDIS_LINK_SPEED_UNKNOWN;
    genAttr.MediaConnectState = MediaConnectStateDisconnected;
    genAttr.MediaDuplexState  = MediaDuplexStateFull;
    genAttr.LookaheadSize    = 1500u;
    genAttr.MacOptions       = NDIS_MAC_OPTION_COPY_LOOKAHEAD_DATA | NDIS_MAC_OPTION_TRANSFERS_NOT_PEND;
    genAttr.SupportedPacketFilters = MAGI_WIFI_SUPPORTED_FILTERS;
    genAttr.MaxMulticastListSize   = 32u;
    genAttr.MacAddressLength       = 6u;
    NdisMoveMemory(genAttr.PermanentMacAddress, adapter->MacAddr, 6u);
    NdisMoveMemory(genAttr.CurrentMacAddress, adapter->MacAddr, 6u);
    genAttr.AccessType       = NET_IF_ACCESS_BROADCAST;
    genAttr.DirectionType    = NET_IF_DIRECTION_SENDRECEIVE;
    genAttr.ConnectionType   = NET_IF_CONNECTION_DEDICATED;
    genAttr.IfType           = IF_TYPE_ETHERNET_CSMACD;
    genAttr.IfConnectorPresent = TRUE;
    genAttr.SupportedOidList = (PNDIS_OID)g_MagiWifiSupportedOids;
    genAttr.SupportedOidListLength = sizeof(g_MagiWifiSupportedOids);

    status = NdisMSetMiniportAttributes(MiniportAdapterHandle, (PNDIS_MINIPORT_ADAPTER_ATTRIBUTES)&genAttr);
    if (status != NDIS_STATUS_SUCCESS) {
        goto fail;
    }

    WifiRamoopsLog(adapter, "MAGIWIFI: InitializeEx OK\n");
    return NDIS_STATUS_SUCCESS;

fail:
    if (adapter->SdioBase) {
        MmUnmapIoSpace((PVOID)adapter->SdioBase, adapter->SdioLen);
    }
    if (adapter->Gpio0Base) {
        MmUnmapIoSpace((PVOID)adapter->Gpio0Base, 0x1000u);
    }
    NdisFreeMemory(adapter, sizeof(*adapter), 0u);
    return status;
}

static VOID MagiWifiHaltEx(_In_ NDIS_HANDLE Ctx, _In_ NDIS_HALT_ACTION Action)
{
    PMAGI_WIFI_ADAPTER adapter = (PMAGI_WIFI_ADAPTER)Ctx;
    UNREFERENCED_PARAMETER(Action);
    if (!adapter) {
        return;
    }
    if (adapter->SdioBase) {
        MmUnmapIoSpace((PVOID)adapter->SdioBase, adapter->SdioLen);
    }
    if (adapter->Gpio0Base) {
        MmUnmapIoSpace((PVOID)adapter->Gpio0Base, 0x1000u);
    }
    NdisFreeMemory(adapter, sizeof(*adapter), 0u);
}

static NDIS_STATUS MagiWifiPause(_In_ NDIS_HANDLE Ctx, _In_ PNDIS_MINIPORT_PAUSE_PARAMETERS Params)
{
    UNREFERENCED_PARAMETER(Params);
    ((PMAGI_WIFI_ADAPTER)Ctx)->Paused = TRUE;
    return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS MagiWifiRestart(_In_ NDIS_HANDLE Ctx, _In_ PNDIS_MINIPORT_RESTART_PARAMETERS Params)
{
    UNREFERENCED_PARAMETER(Params);
    ((PMAGI_WIFI_ADAPTER)Ctx)->Paused = FALSE;
    return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS MagiWifiOidRequest(_In_ NDIS_HANDLE Ctx, _In_ PNDIS_OID_REQUEST Req)
{
    PMAGI_WIFI_ADAPTER adapter = (PMAGI_WIFI_ADAPTER)Ctx;

    if (!adapter || !Req) {
        return NDIS_STATUS_INVALID_PARAMETER;
    }

    if (Req->RequestType == NdisRequestQueryInformation ||
        Req->RequestType == NdisRequestQueryStatistics) {
        ULONG oid = Req->DATA.QUERY_INFORMATION.Oid;
        PVOID buf = Req->DATA.QUERY_INFORMATION.InformationBuffer;
        ULONG len = Req->DATA.QUERY_INFORMATION.InformationBufferLength;

        if (!buf && len > 0u) {
            return NDIS_STATUS_INVALID_PARAMETER;
        }

        switch (oid) {
            case OID_GEN_SUPPORTED_LIST:
                if (len < sizeof(g_MagiWifiSupportedOids)) {
                    Req->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(g_MagiWifiSupportedOids);
                    return NDIS_STATUS_BUFFER_TOO_SHORT;
                }
                NdisMoveMemory(buf, g_MagiWifiSupportedOids, sizeof(g_MagiWifiSupportedOids));
                Req->DATA.QUERY_INFORMATION.BytesWritten = sizeof(g_MagiWifiSupportedOids);
                return NDIS_STATUS_SUCCESS;

            case OID_GEN_HARDWARE_STATUS:
            {
                NDIS_HARDWARE_STATUS hws = NdisHardwareStatusReady;
                if (len < sizeof(hws)) {
                    Req->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(hws);
                    return NDIS_STATUS_BUFFER_TOO_SHORT;
                }
                NdisMoveMemory(buf, &hws, sizeof(hws));
                Req->DATA.QUERY_INFORMATION.BytesWritten = sizeof(hws);
                return NDIS_STATUS_SUCCESS;
            }

            case OID_GEN_MEDIA_SUPPORTED:
            case OID_GEN_MEDIA_IN_USE:
            {
                NDIS_MEDIUM med = NdisMedium802_3;
                if (len < sizeof(med)) {
                    Req->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(med);
                    return NDIS_STATUS_BUFFER_TOO_SHORT;
                }
                NdisMoveMemory(buf, &med, sizeof(med));
                Req->DATA.QUERY_INFORMATION.BytesWritten = sizeof(med);
                return NDIS_STATUS_SUCCESS;
            }

            case OID_GEN_MAXIMUM_LOOKAHEAD:
            case OID_GEN_MAXIMUM_FRAME_SIZE:
            {
                ULONG v = 1500u;
                if (len < sizeof(ULONG)) {
                    Req->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(ULONG);
                    return NDIS_STATUS_BUFFER_TOO_SHORT;
                }
                NdisMoveMemory(buf, &v, sizeof(ULONG));
                Req->DATA.QUERY_INFORMATION.BytesWritten = sizeof(ULONG);
                return NDIS_STATUS_SUCCESS;
            }

            case OID_GEN_CURRENT_LOOKAHEAD:
            {
                ULONG v = adapter->CurrentLookahead;
                if (len < sizeof(ULONG)) {
                    Req->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(ULONG);
                    return NDIS_STATUS_BUFFER_TOO_SHORT;
                }
                NdisMoveMemory(buf, &v, sizeof(ULONG));
                Req->DATA.QUERY_INFORMATION.BytesWritten = sizeof(ULONG);
                return NDIS_STATUS_SUCCESS;
            }

            case OID_GEN_LINK_SPEED:
            {
                ULONG speed100bps = adapter->SdioDetected ? 1500000u : 0u;
                if (len < sizeof(ULONG)) {
                    Req->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(ULONG);
                    return NDIS_STATUS_BUFFER_TOO_SHORT;
                }
                NdisMoveMemory(buf, &speed100bps, sizeof(ULONG));
                Req->DATA.QUERY_INFORMATION.BytesWritten = sizeof(ULONG);
                return NDIS_STATUS_SUCCESS;
            }

            case OID_GEN_TRANSMIT_BUFFER_SPACE:
            case OID_GEN_RECEIVE_BUFFER_SPACE:
            {
                ULONG sp = 65536u;
                if (len < sizeof(ULONG)) {
                    Req->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(ULONG);
                    return NDIS_STATUS_BUFFER_TOO_SHORT;
                }
                NdisMoveMemory(buf, &sp, sizeof(ULONG));
                Req->DATA.QUERY_INFORMATION.BytesWritten = sizeof(ULONG);
                return NDIS_STATUS_SUCCESS;
            }

            case OID_GEN_VENDOR_ID:
            {
                ULONG vid = 0x004D4147u; /* "MAG" */
                if (len < sizeof(ULONG)) {
                    Req->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(ULONG);
                    return NDIS_STATUS_BUFFER_TOO_SHORT;
                }
                NdisMoveMemory(buf, &vid, sizeof(ULONG));
                Req->DATA.QUERY_INFORMATION.BytesWritten = sizeof(ULONG);
                return NDIS_STATUS_SUCCESS;
            }

            case OID_GEN_VENDOR_DESCRIPTION:
            {
                static const char desc[] = "Magi SeekWave SKW6621S SDIO Wi-Fi";
                if (len < sizeof(desc)) {
                    Req->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(desc);
                    return NDIS_STATUS_BUFFER_TOO_SHORT;
                }
                NdisMoveMemory(buf, desc, sizeof(desc));
                Req->DATA.QUERY_INFORMATION.BytesWritten = sizeof(desc);
                return NDIS_STATUS_SUCCESS;
            }

            case OID_GEN_DRIVER_VERSION:
            {
                USHORT ver = 0x0650u; /* NDIS 6.80 */
                if (len < sizeof(USHORT)) {
                    Req->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(USHORT);
                    return NDIS_STATUS_BUFFER_TOO_SHORT;
                }
                NdisMoveMemory(buf, &ver, sizeof(USHORT));
                Req->DATA.QUERY_INFORMATION.BytesWritten = sizeof(USHORT);
                return NDIS_STATUS_SUCCESS;
            }

            case OID_GEN_MAC_OPTIONS:
            {
                ULONG opts = NDIS_MAC_OPTION_COPY_LOOKAHEAD_DATA | NDIS_MAC_OPTION_TRANSFERS_NOT_PEND;
                if (len < sizeof(ULONG)) {
                    Req->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(ULONG);
                    return NDIS_STATUS_BUFFER_TOO_SHORT;
                }
                NdisMoveMemory(buf, &opts, sizeof(ULONG));
                Req->DATA.QUERY_INFORMATION.BytesWritten = sizeof(ULONG);
                return NDIS_STATUS_SUCCESS;
            }

            case OID_GEN_MEDIA_CONNECT_STATUS:
            {
                ULONG cs = (ULONG)NdisMediaStateDisconnected;
                if (len < sizeof(ULONG)) {
                    Req->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(ULONG);
                    return NDIS_STATUS_BUFFER_TOO_SHORT;
                }
                NdisMoveMemory(buf, &cs, sizeof(ULONG));
                Req->DATA.QUERY_INFORMATION.BytesWritten = sizeof(ULONG);
                return NDIS_STATUS_SUCCESS;
            }

            case OID_802_3_MAXIMUM_LIST_SIZE:
            {
                ULONG mls = 32u;
                if (len < sizeof(ULONG)) {
                    Req->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(ULONG);
                    return NDIS_STATUS_BUFFER_TOO_SHORT;
                }
                NdisMoveMemory(buf, &mls, sizeof(ULONG));
                Req->DATA.QUERY_INFORMATION.BytesWritten = sizeof(ULONG);
                return NDIS_STATUS_SUCCESS;
            }

            case OID_GEN_CURRENT_PACKET_FILTER:
            {
                ULONG pf = adapter->CurrentPacketFilter;
                if (len < sizeof(ULONG)) {
                    Req->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(ULONG);
                    return NDIS_STATUS_BUFFER_TOO_SHORT;
                }
                NdisMoveMemory(buf, &pf, sizeof(ULONG));
                Req->DATA.QUERY_INFORMATION.BytesWritten = sizeof(ULONG);
                return NDIS_STATUS_SUCCESS;
            }

            case OID_802_3_PERMANENT_ADDRESS:
            case OID_802_3_CURRENT_ADDRESS:
                if (len < 6u) {
                    Req->DATA.QUERY_INFORMATION.BytesNeeded = 6u;
                    return NDIS_STATUS_BUFFER_TOO_SHORT;
                }
                NdisMoveMemory(buf, adapter->MacAddr, 6u);
                Req->DATA.QUERY_INFORMATION.BytesWritten = 6u;
                return NDIS_STATUS_SUCCESS;

            case OID_GEN_MAXIMUM_TOTAL_SIZE:
            case OID_GEN_TRANSMIT_BLOCK_SIZE:
            case OID_GEN_RECEIVE_BLOCK_SIZE:
            {
                ULONG mtu = 1514u;
                if (len < sizeof(ULONG)) {
                    Req->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(ULONG);
                    return NDIS_STATUS_BUFFER_TOO_SHORT;
                }
                NdisMoveMemory(buf, &mtu, sizeof(ULONG));
                Req->DATA.QUERY_INFORMATION.BytesWritten = sizeof(ULONG);
                return NDIS_STATUS_SUCCESS;
            }

            case OID_802_3_MULTICAST_LIST:
                if (len < adapter->MulticastListBytes) {
                    Req->DATA.QUERY_INFORMATION.BytesNeeded = adapter->MulticastListBytes;
                    return NDIS_STATUS_BUFFER_TOO_SHORT;
                }
                if (adapter->MulticastListBytes > 0u) {
                    if (!buf) {
                        return NDIS_STATUS_INVALID_DATA;
                    }
                    NdisMoveMemory(buf, adapter->MulticastList, adapter->MulticastListBytes);
                }
                Req->DATA.QUERY_INFORMATION.BytesWritten = adapter->MulticastListBytes;
                return NDIS_STATUS_SUCCESS;

            case OID_GEN_STATISTICS:
                if (len < sizeof(NDIS_STATISTICS_INFO)) {
                    Req->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(NDIS_STATISTICS_INFO);
                    return NDIS_STATUS_BUFFER_TOO_SHORT;
                }
                NdisZeroMemory(buf, sizeof(NDIS_STATISTICS_INFO));
                ((PNDIS_STATISTICS_INFO)buf)->Header.Type     = NDIS_OBJECT_TYPE_DEFAULT;
                ((PNDIS_STATISTICS_INFO)buf)->Header.Revision = NDIS_STATISTICS_INFO_REVISION_1;
                ((PNDIS_STATISTICS_INFO)buf)->Header.Size     = NDIS_SIZEOF_STATISTICS_INFO_REVISION_1;
                Req->DATA.QUERY_INFORMATION.BytesWritten = sizeof(NDIS_STATISTICS_INFO);
                return NDIS_STATUS_SUCCESS;

            default:
                break;
        }
    } else if (Req->RequestType == NdisRequestSetInformation) {
        ULONG oid = Req->DATA.SET_INFORMATION.Oid;
        PVOID buf = Req->DATA.SET_INFORMATION.InformationBuffer;
        ULONG len = Req->DATA.SET_INFORMATION.InformationBufferLength;

        if (oid == OID_GEN_CURRENT_PACKET_FILTER) {
            ULONG pf = 0u;
            if (!buf || len < sizeof(ULONG)) {
                Req->DATA.SET_INFORMATION.BytesNeeded = sizeof(ULONG);
                return NDIS_STATUS_INVALID_LENGTH;
            }
            NdisMoveMemory(&pf, buf, sizeof(ULONG));
            if ((pf & ~MAGI_WIFI_SUPPORTED_FILTERS) != 0u) {
                return NDIS_STATUS_NOT_SUPPORTED;
            }
            adapter->CurrentPacketFilter        = pf;
            Req->DATA.SET_INFORMATION.BytesRead = sizeof(ULONG);
            return NDIS_STATUS_SUCCESS;
        }
        if (oid == OID_GEN_CURRENT_LOOKAHEAD) {
            ULONG la = 0u;
            if (!buf || len < sizeof(ULONG)) {
                Req->DATA.SET_INFORMATION.BytesNeeded = sizeof(ULONG);
                return NDIS_STATUS_INVALID_LENGTH;
            }
            NdisMoveMemory(&la, buf, sizeof(ULONG));
            if (la > 1500u) {
                return NDIS_STATUS_INVALID_DATA;
            }
            adapter->CurrentLookahead           = la;
            Req->DATA.SET_INFORMATION.BytesRead = sizeof(ULONG);
            return NDIS_STATUS_SUCCESS;
        }
        if (oid == OID_802_3_MULTICAST_LIST) {
            if ((len > 0u && !buf) || (len % 6u) != 0u) {
                return NDIS_STATUS_INVALID_LENGTH;
            }
            if (len > sizeof(adapter->MulticastList)) {
                return NDIS_STATUS_MULTICAST_FULL;
            }
            if (len > 0u) {
                NdisMoveMemory(adapter->MulticastList, buf, len);
            }
            adapter->MulticastListBytes         = len;
            Req->DATA.SET_INFORMATION.BytesRead = len;
            return NDIS_STATUS_SUCCESS;
        }
    }

    return NDIS_STATUS_NOT_SUPPORTED;
}

static VOID MagiWifiSendNetBufferLists(
    _In_ NDIS_HANDLE Ctx,
    _In_ PNET_BUFFER_LIST Nbl,
    _In_ NDIS_PORT_NUMBER Port,
    _In_ ULONG Flags)
{
    PMAGI_WIFI_ADAPTER adapter = (PMAGI_WIFI_ADAPTER)Ctx;
    PNET_BUFFER_LIST cur = Nbl;
    NDIS_STATUS compStatus;
    UNREFERENCED_PARAMETER(Port);
    if (!adapter || !Nbl) {
        return;
    }
    compStatus = adapter->Paused ? NDIS_STATUS_PAUSED : NDIS_STATUS_SUCCESS;
    while (cur) {
        NET_BUFFER_LIST_STATUS(cur) = compStatus;
        cur = NET_BUFFER_LIST_NEXT_NBL(cur);
    }
    NdisMSendNetBufferListsComplete(
        adapter->MiniportHandle,
        Nbl,
        (Flags & NDIS_SEND_FLAGS_DISPATCH_LEVEL) ? NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL : 0u);
}

static VOID MagiWifiReturnNetBufferLists(_In_ NDIS_HANDLE Ctx, _In_ PNET_BUFFER_LIST Nbl, _In_ ULONG Flags)
{
    UNREFERENCED_PARAMETER(Ctx);
    UNREFERENCED_PARAMETER(Nbl);
    UNREFERENCED_PARAMETER(Flags);
}

static VOID MagiWifiCancelSend(_In_ NDIS_HANDLE Ctx, _In_ PVOID CancelId)
{
    UNREFERENCED_PARAMETER(Ctx);
    UNREFERENCED_PARAMETER(CancelId);
}

static VOID MagiWifiCancelOid(_In_ NDIS_HANDLE Ctx, _In_ PVOID RequestId)
{
    UNREFERENCED_PARAMETER(Ctx);
    UNREFERENCED_PARAMETER(RequestId);
}

static BOOLEAN MagiWifiCheckForHang(_In_ NDIS_HANDLE Ctx)
{
    UNREFERENCED_PARAMETER(Ctx);
    return FALSE;
}

static NDIS_STATUS MagiWifiReset(_In_ NDIS_HANDLE Ctx, _Out_ PBOOLEAN AddressingReset)
{
    UNREFERENCED_PARAMETER(Ctx);
    *AddressingReset = FALSE;
    return NDIS_STATUS_SUCCESS;
}

static VOID MagiWifiShutdown(_In_ NDIS_HANDLE Ctx, _In_ NDIS_SHUTDOWN_ACTION Action)
{
    UNREFERENCED_PARAMETER(Ctx);
    UNREFERENCED_PARAMETER(Action);
}

static VOID MagiWifiDevicePnPEventNotify(_In_ NDIS_HANDLE Ctx, _In_ PNET_DEVICE_PNP_EVENT PnpEvent)
{
    UNREFERENCED_PARAMETER(Ctx);
    UNREFERENCED_PARAMETER(PnpEvent);
}

static VOID MagiWifiUnload(_In_ PDRIVER_OBJECT DriverObject)
{
    UNREFERENCED_PARAMETER(DriverObject);
    if (g_MagiWifiDriverHandle) {
        NdisMDeregisterMiniportDriver(g_MagiWifiDriverHandle);
        g_MagiWifiDriverHandle = NULL;
    }
}

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    NDIS_MINIPORT_DRIVER_CHARACTERISTICS ch;

    KeInitializeSpinLock(&g_MagiWifiRamoopsLock);
    NdisZeroMemory(&ch, sizeof(ch));
    ch.Header.Type     = NDIS_OBJECT_TYPE_MINIPORT_DRIVER_CHARACTERISTICS;
    ch.Header.Revision = NDIS_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_3;
    ch.Header.Size     = NDIS_SIZEOF_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_3;
    ch.MajorNdisVersion = 6u;
    ch.MinorNdisVersion = 80u;
    ch.MajorDriverVersion = 0u;
    ch.MinorDriverVersion = 1u;
    ch.InitializeHandlerEx        = MagiWifiInitializeEx;
    ch.HaltHandlerEx              = MagiWifiHaltEx;
    ch.UnloadHandler              = MagiWifiUnload;
    ch.PauseHandler               = MagiWifiPause;
    ch.RestartHandler             = MagiWifiRestart;
    ch.OidRequestHandler          = MagiWifiOidRequest;
    ch.SendNetBufferListsHandler  = MagiWifiSendNetBufferLists;
    ch.ReturnNetBufferListsHandler = MagiWifiReturnNetBufferLists;
    ch.CancelSendHandler          = MagiWifiCancelSend;
    ch.CancelOidRequestHandler    = MagiWifiCancelOid;
    ch.CheckForHangHandlerEx      = MagiWifiCheckForHang;
    ch.ResetHandlerEx             = MagiWifiReset;
    ch.ShutdownHandlerEx          = MagiWifiShutdown;
    ch.DevicePnPEventNotifyHandler = MagiWifiDevicePnPEventNotify;

    return NdisMRegisterMiniportDriver(DriverObject, RegistryPath, NULL, &ch, &g_MagiWifiDriverHandle);
}
