/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Clean-room ARM64 NDIS 6.80 Miniport for SeekWave SKW6621S Wi-Fi 6 on Rockchip RK3562
 * DW-MSHC SDIO (0xFF890000, GPIO0_A0 VBAT, GPIO0_B3 RST, ACPI\RKCP6621).
 */

#define NDIS680_MINIPORT 1
#define NDIS_MINIPORT_DRIVER 1
#include <ndis.h>

#include "magiwifi_sdio.h"

#define MAGI_WIFI_POOL_TAG ((ULONG)'FWGM')
#define RK_GPIO_DR_L       0x0000u
#define RK_GPIO_DDR_L      0x0008u

typedef struct _MAGI_WIFI_ADAPTER {
    NDIS_HANDLE      MiniportHandle;
    volatile UCHAR * SdioBase;
    SIZE_T           SdioLen;
    volatile UCHAR * Gpio0Base;
    UCHAR            MacAddr[6];
    USHORT           SdioVid;
    USHORT           SdioPid;
    BOOLEAN          SdioDetected;
    BOOLEAN          FirmwareLoaded;
    BOOLEAN          Paused;
} MAGI_WIFI_ADAPTER, *PMAGI_WIFI_ADAPTER;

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

    for (i = 0u; i < 50000u; i++) {
        ULONG st = READ_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_RINTSTS));
        if ((st & (1u << 2)) != 0u) { /* CD: Command Done */
            if (Resp0) {
                *Resp0 = READ_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_RESP0));
            }
            return ((st & 0xB7C2u) == 0u) ? TRUE : FALSE;
        }
        NdisStallExecution(2u);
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

static BOOLEAN WifiLoadFirmwareBlob(
    _In_ PCWSTR Path,
    _Out_ ULONG * OutBytes)
{
    UNICODE_STRING    uPath;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK   iosb;
    HANDLE            hFile = NULL;
    FILE_STANDARD_INFORMATION fsi;
    NTSTATUS          st;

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
    if (NT_SUCCESS(st) && fsi.EndOfFile.QuadPart > 0 && fsi.EndOfFile.QuadPart <= 1024 * 1024) {
        *OutBytes = (ULONG)fsi.EndOfFile.QuadPart;
    }
    ZwClose(hFile);
    return (*OutBytes > 0u) ? TRUE : FALSE;
}

static VOID WifiPowerAndProbeSkw6621s(_Inout_ PMAGI_WIFI_ADAPTER Adapter)
{
    ULONG resp = 0u;
    ULONG i;

    /* 1. Power-on sequence matching rk-kernel.dtb /sdio-pwrseq (GPIO0_A0 VBAT + GPIO0_B3 RST). */
    WifiSetGpio0(Adapter, SKW_WIFI_VBAT_PIN, TRUE);
    WifiSetGpio0(Adapter, SKW_WIFI_RST_PIN, FALSE);
    NdisMSleep(20000u);
    WifiSetGpio0(Adapter, SKW_WIFI_RST_PIN, TRUE);
    NdisMSleep(50000u);

    if (!Adapter->SdioBase) {
        return;
    }

    /* 2. Reset DW-MSHC controller, FIFO, DMA and start 400 KHz SDIO probe clock. */
    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CTRL), 0x07u);
    for (i = 0u; i < 10000u; i++) {
        if ((READ_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CTRL)) & 0x07u) == 0u) {
            break;
        }
        NdisStallExecution(1u);
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_PWREN), 1u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_TMOUT), 0xFFFFFFFFu);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CTYPE), 0u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CLKDIV), 30u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CLKENA), 1u);
    (VOID)DwMmcSendCmd(Adapter, DWMMC_CMD_UPD_CLK, 0u, NULL);

    /* 3. SDIO CMD5 IO_SEND_OP_COND probe + CMD3 SEND_RELATIVE_ADDR + CMD7 SELECT_CARD. */
    if (DwMmcSendCmd(Adapter, 5u | DWMMC_CMD_RESP_EXP, 0u, &resp) && resp != 0u) {
        for (i = 0u; i < 50u; i++) {
            if (DwMmcSendCmd(Adapter, 5u | DWMMC_CMD_RESP_EXP, 0x00300000u, &resp) && (resp & 0x80000000u) != 0u) {
                break;
            }
            NdisMSleep(10000u);
        }
        if ((resp & 0x80000000u) != 0u &&
            DwMmcSendCmd(Adapter, 3u | DWMMC_CMD_RESP_EXP | DWMMC_CMD_CHK_CRC, 0u, &resp)) {
            ULONG rca = resp & 0xFFFF0000u;
            if (DwMmcSendCmd(Adapter, 7u | DWMMC_CMD_RESP_EXP | DWMMC_CMD_CHK_CRC, rca, &resp)) {
                UCHAR c0 = 0u, c1 = 0u, c2 = 0u;
                UCHAR cisBuf[64];
                ULONG cisPtr = 0u;
                uint16_t vid = SKW6621S_SDIO_VENDOR_ID;
                uint16_t pid = SKW6621S_SDIO_DEVICE_ID;
                ULONG iramBytes = 0u, dramBytes = 0u;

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
                        }
                        (VOID)magi_sdio_parse_cis_manfid(cisBuf, (uint32_t)sizeof(cisBuf), &vid, &pid);
                    }
                }

                /* Enable SDIO Function 1 (CCCR 0x02 bit1), 4-bit bus (CCCR 0x07 = 0x02), 512 B block. */
                (VOID)SdioCmd52(Adapter, TRUE, 0u, 0x02u, 0x02u, NULL);
                (VOID)SdioCmd52(Adapter, TRUE, 0u, 0x07u, 0x02u, NULL);
                WRITE_REGISTER_ULONG((volatile ULONG *)(Adapter->SdioBase + DWMMC_CTYPE), 1u);
                (VOID)SdioCmd52(Adapter, TRUE, 0u, 0x110u, 0x00u, NULL);
                (VOID)SdioCmd52(Adapter, TRUE, 0u, 0x111u, 0x02u, NULL);

                Adapter->SdioDetected = TRUE;
                Adapter->SdioVid      = vid;
                Adapter->SdioPid      = pid;

                if (WifiLoadFirmwareBlob(L"\\SystemRoot\\System32\\drivers\\MagiFw\\SWT6621S_IRAM_SDIO.bin", &iramBytes) &&
                    WifiLoadFirmwareBlob(L"\\SystemRoot\\System32\\drivers\\MagiFw\\SWT6621S_DRAM_SDIO.bin", &dramBytes)) {
                    Adapter->FirmwareLoaded = TRUE;
                }
            }
        }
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
    adapter->MiniportHandle = MiniportAdapterHandle;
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
            if (d->Type == CmResourceTypeMemory && !adapter->SdioBase) {
                adapter->SdioBase = (volatile UCHAR *)MmMapIoSpaceEx(
                    d->u.Memory.Start, d->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
                adapter->SdioLen = d->u.Memory.Length;
            }
        }
    }

    gpioPhys.QuadPart  = (LONGLONG)RK_GPIO0_BASE_ADDR;
    adapter->Gpio0Base = (volatile UCHAR *)MmMapIoSpaceEx(gpioPhys, 0x1000u, PAGE_READWRITE | PAGE_NOCACHE);

    NdisZeroMemory(&regAttr, sizeof(regAttr));
    regAttr.Header.Type     = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES;
    regAttr.Header.Revision = NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_1;
    regAttr.Header.Size     = sizeof(regAttr);
    regAttr.MiniportAdapterContext = adapter;
    regAttr.AttributeFlags  = NDIS_MINIPORT_ATTRIBUTES_HARDWARE_DEVICE;
    regAttr.CheckForHangTimeInSeconds = 4u;
    regAttr.InterfaceType   = NdisInterfaceInternal;

    status = NdisMSetMiniportAttributes(MiniportAdapterHandle, (PNDIS_MINIPORT_ADAPTER_ATTRIBUTES)&regAttr);
    if (status != NDIS_STATUS_SUCCESS) {
        NdisFreeMemory(adapter, sizeof(*adapter), 0u);
        return status;
    }

    WifiPowerAndProbeSkw6621s(adapter);

    NdisZeroMemory(&genAttr, sizeof(genAttr));
    genAttr.Header.Type     = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES;
    genAttr.Header.Revision = NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_2;
    genAttr.Header.Size     = sizeof(genAttr);
    genAttr.MediaType       = NdisMedium802_3;
    genAttr.PhysicalMediumType = NdisPhysicalMediumNative802_11;
    genAttr.MtuSize         = 1500u;
    genAttr.MaxXmitLinkSpeed = 150000000ULL;
    genAttr.MaxRcvLinkSpeed  = 150000000ULL;
    genAttr.XmitLinkSpeed    = adapter->SdioDetected ? 150000000ULL : NDIS_LINK_SPEED_UNKNOWN;
    genAttr.RcvLinkSpeed     = adapter->SdioDetected ? 150000000ULL : NDIS_LINK_SPEED_UNKNOWN;
    genAttr.MediaConnectState = MediaConnectStateDisconnected;
    genAttr.MediaDuplexState  = MediaDuplexStateFull;
    genAttr.LookaheadSize    = 1500u;
    genAttr.MacOptions       = NDIS_MAC_OPTION_COPY_LOOKAHEAD_DATA | NDIS_MAC_OPTION_TRANSFERS_NOT_PEND;
    genAttr.SupportedPacketFilters = NDIS_PACKET_TYPE_DIRECTED | NDIS_PACKET_TYPE_MULTICAST | NDIS_PACKET_TYPE_BROADCAST;
    genAttr.MaxMulticastListSize   = 32u;
    genAttr.MacAddressLength       = 6u;
    NdisMoveMemory(genAttr.PermanentMacAddress, adapter->MacAddr, 6u);
    NdisMoveMemory(genAttr.CurrentMacAddress, adapter->MacAddr, 6u);
    genAttr.AccessType       = NET_IF_ACCESS_BROADCAST;
    genAttr.DirectionType    = NET_IF_DIRECTION_SENDRECEIVE;
    genAttr.ConnectionType   = NET_IF_CONNECTION_DEDICATED;
    genAttr.IfType           = IF_TYPE_IEEE80211;
    genAttr.IfConnectorPresent = TRUE;

    return NdisMSetMiniportAttributes(MiniportAdapterHandle, (PNDIS_MINIPORT_ADAPTER_ATTRIBUTES)&genAttr);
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

        switch (oid) {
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
        if (oid == OID_GEN_CURRENT_PACKET_FILTER || oid == OID_802_3_MULTICAST_LIST) {
            Req->DATA.SET_INFORMATION.BytesRead = Req->DATA.SET_INFORMATION.InformationBufferLength;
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
    UNREFERENCED_PARAMETER(Port);
    while (cur) {
        NET_BUFFER_LIST_STATUS(cur) = NDIS_STATUS_SUCCESS;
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

    NdisZeroMemory(&ch, sizeof(ch));
    ch.Header.Type     = NDIS_OBJECT_TYPE_MINIPORT_DRIVER_CHARACTERISTICS;
    ch.Header.Revision = NDIS_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_2;
    ch.Header.Size     = NDIS_SIZEOF_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_2;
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

    return NdisMRegisterMiniportDriver(DriverObject, RegistryPath, NULL, &ch, &g_MagiWifiDriverHandle);
}
