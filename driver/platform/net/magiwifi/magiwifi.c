/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Clean-room ARM64 NDIS 6.80 Miniport (magiwifi.sys) for SeekWave SWT6621S Wi-Fi 6.
 * Binds MAGISDIO\SKW6621_WIFI enumerated by magisdio.sys and communicates exclusively
 * over GUID_MAGI_SDIO_INTERFACE (ports 1/4/6, CP service 0) with zero direct MMIO.
 */

#define NDIS680_MINIPORT 1
#define NDIS_MINIPORT_DRIVER 1
#include <ndis.h>
#include <initguid.h>

#include "../../../contract/magi_sdio_iface.h"
#include "magiwifi_sdio.h"

#define MAGI_WIFI_POOL_TAG          ((ULONG)'FWGM')
#define MAGI_WIFI_SUPPORTED_FILTERS (NDIS_PACKET_TYPE_DIRECTED | NDIS_PACKET_TYPE_MULTICAST | NDIS_PACKET_TYPE_BROADCAST)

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
    NDIS_HANDLE            MiniportHandle;
    MAGI_SDIO_INTERFACE_V1 SdioIface;
    BOOLEAN                IfaceBound;
    BOOLEAN                CmdPortReg;
    BOOLEAN                Data0PortReg;
    BOOLEAN                Data1PortReg;
    BOOLEAN                ServiceEnabled;
    UCHAR                  MacAddr[6];
    USHORT                 SdioVid;
    USHORT                 SdioPid;
    ULONG                  CurrentPacketFilter;
    ULONG                  CurrentLookahead;
    UCHAR                  MulticastList[32u * 6u];
    ULONG                  MulticastListBytes;
    ULONG64                TxPackets;
    ULONG64                TxErrors;
    ULONG64                RxPackets;
    BOOLEAN                SdioDetected;
    BOOLEAN                FirmwareLoaded;
    volatile LONG          Paused;
    EX_RUNDOWN_REF         SendRundown;
} MAGI_WIFI_ADAPTER, *PMAGI_WIFI_ADAPTER;

static NDIS_HANDLE g_MagiWifiDriverHandle = NULL;

static NTSTATUS MagiWifiQueryIfaceCompletion(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_reads_opt_(_Inexpressible_("varies")) PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);
    if (Context) {
        KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
    }
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS MagiWifiQuerySdioInterface(
    _In_ PDEVICE_OBJECT TargetDev,
    _Out_ PMAGI_SDIO_INTERFACE_V1 OutIface)
{
    PIRP               irp;
    PIO_STACK_LOCATION sp;
    KEVENT             ev;
    NTSTATUS           st;

    if (!TargetDev || !OutIface) {
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(OutIface, sizeof(*OutIface));
    irp = IoAllocateIrp(TargetDev->StackSize, FALSE);
    if (!irp) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    KeInitializeEvent(&ev, NotificationEvent, FALSE);
    irp->IoStatus.Status      = STATUS_NOT_SUPPORTED;
    irp->IoStatus.Information = 0u;

    sp = IoGetNextIrpStackLocation(irp);
    sp->MajorFunction                           = IRP_MJ_PNP;
    sp->MinorFunction                           = IRP_MN_QUERY_INTERFACE;
    sp->Parameters.QueryInterface.InterfaceType = &GUID_MAGI_SDIO_INTERFACE;
    sp->Parameters.QueryInterface.Size          = (USHORT)sizeof(MAGI_SDIO_INTERFACE_V1);
    sp->Parameters.QueryInterface.Version       = MAGI_SDIO_IFACE_VERSION_1;
    sp->Parameters.QueryInterface.Interface     = (PINTERFACE)OutIface;
    sp->Parameters.QueryInterface.InterfaceSpecificData = NULL;

    IoSetCompletionRoutine(irp, MagiWifiQueryIfaceCompletion, &ev, TRUE, TRUE, TRUE);
    st = IoCallDriver(TargetDev, irp);
    if (st == STATUS_PENDING) {
        (VOID)KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
        st = irp->IoStatus.Status;
    }
    IoFreeIrp(irp);

    if (!NT_SUCCESS(st)) {
        RtlZeroMemory(OutIface, sizeof(*OutIface));
        return st;
    }

    if (OutIface->Header.Size < sizeof(MAGI_SDIO_INTERFACE_V1) ||
        OutIface->Header.Version != MAGI_SDIO_IFACE_VERSION_1 ||
        !OutIface->Header.InterfaceDereference ||
        !OutIface->RegisterPort ||
        !OutIface->UnregisterPort ||
        !OutIface->SetServiceState ||
        !OutIface->SendPortPacket ||
        !OutIface->QueuePortPacket ||
        !OutIface->QueryBusInfo) {
        if (OutIface->Header.InterfaceDereference) {
            OutIface->Header.InterfaceDereference(OutIface->Header.Context);
        }
        RtlZeroMemory(OutIface, sizeof(*OutIface));
        return STATUS_REVISION_MISMATCH;
    }
    return STATUS_SUCCESS;
}

static VOID MagiWifiSdioRxCallback(
    _In_opt_ PVOID ClientContext,
    _In_ UCHAR Port,
    _In_reads_bytes_(Length) const UCHAR * Data,
    _In_ ULONG Length)
{
    PMAGI_WIFI_ADAPTER adapter = (PMAGI_WIFI_ADAPTER)ClientContext;
    UNREFERENCED_PARAMETER(Port);
    if (!adapter || !Data || Length == 0u) {
        return;
    }
    InterlockedIncrement64((volatile LONG64 *)&adapter->RxPackets);
}

static VOID MagiWifiReleaseSdioBinding(_Inout_ PMAGI_WIFI_ADAPTER Adapter)
{
    if (!Adapter || !Adapter->IfaceBound) {
        return;
    }
    if (Adapter->CmdPortReg) {
        Adapter->SdioIface.UnregisterPort(Adapter->SdioIface.Header.Context, MAGI_SDIO_PORT_WIFI_CMD);
        Adapter->CmdPortReg = FALSE;
    }
    if (Adapter->Data0PortReg) {
        Adapter->SdioIface.UnregisterPort(Adapter->SdioIface.Header.Context, MAGI_SDIO_PORT_WIFI_DATA0);
        Adapter->Data0PortReg = FALSE;
    }
    if (Adapter->Data1PortReg) {
        Adapter->SdioIface.UnregisterPort(Adapter->SdioIface.Header.Context, MAGI_SDIO_PORT_WIFI_DATA1);
        Adapter->Data1PortReg = FALSE;
    }
    if (Adapter->ServiceEnabled) {
        (VOID)Adapter->SdioIface.SetServiceState(
            Adapter->SdioIface.Header.Context, MagiSdioServiceWifi, FALSE);
        Adapter->ServiceEnabled = FALSE;
    }
    Adapter->SdioIface.Header.InterfaceDereference(Adapter->SdioIface.Header.Context);
    RtlZeroMemory(&Adapter->SdioIface, sizeof(Adapter->SdioIface));
    Adapter->IfaceBound = FALSE;
}

static NDIS_STATUS MagiWifiInitializeEx(
    _In_ NDIS_HANDLE MiniportAdapterHandle,
    _In_ NDIS_HANDLE MiniportDriverContext,
    _In_ PNDIS_MINIPORT_INIT_PARAMETERS InitParams)
{
    PMAGI_WIFI_ADAPTER                            adapter;
    NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES regAttr;
    NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES      genAttr;
    PDEVICE_OBJECT                                pdo = NULL;
    PDEVICE_OBJECT                                nextDev = NULL;
    PDEVICE_OBJECT                                queryTarget = NULL;
    MAGI_SDIO_BUS_INFO                            busInfo;
    NDIS_STATUS                                   status;
    NTSTATUS                                      ntSt;

    UNREFERENCED_PARAMETER(MiniportDriverContext);
    UNREFERENCED_PARAMETER(InitParams);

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
    adapter->Paused              = 1; /* Per NDIS 6.x: Initializing -> Paused -> MiniportRestart */
    ExInitializeRundownProtection(&adapter->SendRundown);
    ExWaitForRundownProtectionRelease(&adapter->SendRundown);
    adapter->CurrentPacketFilter = 0u;
    adapter->CurrentLookahead    = 1500u;
    adapter->MacAddr[0]          = 0x02u;
    adapter->MacAddr[1]          = 0x4Du;
    adapter->MacAddr[2]          = 0x41u;
    adapter->MacAddr[3]          = 0x47u;
    adapter->MacAddr[4]          = 0x49u;
    adapter->MacAddr[5]          = 0x01u;

    NdisMGetDeviceProperty(MiniportAdapterHandle, &pdo, NULL, &nextDev, NULL, NULL);
    queryTarget = nextDev ? nextDev : pdo;
    if (!queryTarget) {
        status = NDIS_STATUS_ADAPTER_NOT_FOUND;
        goto fail;
    }

    ntSt = MagiWifiQuerySdioInterface(queryTarget, &adapter->SdioIface);
    if (!NT_SUCCESS(ntSt)) {
        status = NDIS_STATUS_ADAPTER_NOT_FOUND;
        goto fail;
    }
    adapter->IfaceBound = TRUE;

    RtlZeroMemory(&busInfo, sizeof(busInfo));
    busInfo.Size = sizeof(busInfo);
    if (NT_SUCCESS(adapter->SdioIface.QueryBusInfo(adapter->SdioIface.Header.Context, &busInfo))) {
        adapter->SdioDetected   = busInfo.SdioDetected;
        adapter->FirmwareLoaded = busInfo.FirmwareLoaded;
        adapter->SdioVid        = busInfo.VendorId;
        adapter->SdioPid        = busInfo.DeviceId;
        NdisMoveMemory(adapter->MacAddr, busInfo.MacAddr, sizeof(adapter->MacAddr));
    }

    if (NT_SUCCESS(adapter->SdioIface.RegisterPort(
            adapter->SdioIface.Header.Context, MAGI_SDIO_PORT_WIFI_CMD, MagiWifiSdioRxCallback, adapter))) {
        adapter->CmdPortReg = TRUE;
    }
    if (NT_SUCCESS(adapter->SdioIface.RegisterPort(
            adapter->SdioIface.Header.Context, MAGI_SDIO_PORT_WIFI_DATA0, MagiWifiSdioRxCallback, adapter))) {
        adapter->Data0PortReg = TRUE;
    }
    if (NT_SUCCESS(adapter->SdioIface.RegisterPort(
            adapter->SdioIface.Header.Context, MAGI_SDIO_PORT_WIFI_DATA1, MagiWifiSdioRxCallback, adapter))) {
        adapter->Data1PortReg = TRUE;
    }
    if (!adapter->CmdPortReg || !adapter->Data0PortReg || !adapter->Data1PortReg) {
        status = NDIS_STATUS_FAILURE;
        goto fail;
    }

    if (NT_SUCCESS(adapter->SdioIface.SetServiceState(
            adapter->SdioIface.Header.Context, MagiSdioServiceWifi, TRUE))) {
        adapter->ServiceEnabled = TRUE;
    }

    NdisZeroMemory(&regAttr, sizeof(regAttr));
    regAttr.Header.Type     = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES;
    regAttr.Header.Revision = NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_1;
    regAttr.Header.Size     = NDIS_SIZEOF_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_1;
    regAttr.MiniportAdapterContext = adapter;
    regAttr.AttributeFlags  = NDIS_MINIPORT_ATTRIBUTES_HARDWARE_DEVICE;
    regAttr.CheckForHangTimeInSeconds = 4u;
    regAttr.InterfaceType   = NdisInterfacePNPBus;

    status = NdisMSetMiniportAttributes(MiniportAdapterHandle, (PNDIS_MINIPORT_ADAPTER_ATTRIBUTES)&regAttr);
    if (status != NDIS_STATUS_SUCCESS) {
        goto fail;
    }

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

    return NDIS_STATUS_SUCCESS;

fail:
    MagiWifiReleaseSdioBinding(adapter);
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
    InterlockedExchange(&adapter->Paused, 1);
    ExWaitForRundownProtectionRelease(&adapter->SendRundown);
    MagiWifiReleaseSdioBinding(adapter);
    NdisFreeMemory(adapter, sizeof(*adapter), 0u);
}

static NDIS_STATUS MagiWifiPause(_In_ NDIS_HANDLE Ctx, _In_ PNDIS_MINIPORT_PAUSE_PARAMETERS Params)
{
    PMAGI_WIFI_ADAPTER adapter = (PMAGI_WIFI_ADAPTER)Ctx;
    UNREFERENCED_PARAMETER(Params);
    InterlockedExchange(&adapter->Paused, 1);
    ExWaitForRundownProtectionRelease(&adapter->SendRundown);
    return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS MagiWifiRestart(_In_ NDIS_HANDLE Ctx, _In_ PNDIS_MINIPORT_RESTART_PARAMETERS Params)
{
    PMAGI_WIFI_ADAPTER adapter = (PMAGI_WIFI_ADAPTER)Ctx;
    UNREFERENCED_PARAMETER(Params);
    ExReInitializeRundownProtection(&adapter->SendRundown);
    InterlockedExchange(&adapter->Paused, 0);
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
                ((PNDIS_STATISTICS_INFO)buf)->SupportedStatistics =
                    NDIS_STATISTICS_FLAGS_VALID_DIRECTED_FRAMES_XMIT |
                    NDIS_STATISTICS_FLAGS_VALID_XMIT_ERROR |
                    NDIS_STATISTICS_FLAGS_VALID_DIRECTED_FRAMES_RCV;
                ((PNDIS_STATISTICS_INFO)buf)->ifHCOutUcastPkts = (ULONG64)InterlockedCompareExchange64((volatile LONG64 *)&adapter->TxPackets, 0, 0);
                ((PNDIS_STATISTICS_INFO)buf)->ifOutErrors      = (ULONG64)InterlockedCompareExchange64((volatile LONG64 *)&adapter->TxErrors, 0, 0);
                ((PNDIS_STATISTICS_INFO)buf)->ifHCInUcastPkts  = (ULONG64)InterlockedCompareExchange64((volatile LONG64 *)&adapter->RxPackets, 0, 0);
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
    BOOLEAN paused;

    UNREFERENCED_PARAMETER(Port);
    if (!adapter || !Nbl) {
        return;
    }

    if (!ExAcquireRundownProtection(&adapter->SendRundown)) {
        while (cur) {
            NET_BUFFER_LIST_STATUS(cur) = NDIS_STATUS_PAUSED;
            cur = NET_BUFFER_LIST_NEXT_NBL(cur);
        }
        NdisMSendNetBufferListsComplete(
            adapter->MiniportHandle,
            Nbl,
            (Flags & NDIS_SEND_FLAGS_DISPATCH_LEVEL) ? NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL : 0u);
        return;
    }

    paused = (InterlockedCompareExchange(&adapter->Paused, 1, 1) != 0) ? TRUE : FALSE;
    while (cur) {
        NDIS_STATUS nblStatus = paused ? NDIS_STATUS_PAUSED : NDIS_STATUS_MEDIA_DISCONNECTED;
        if (!paused && adapter->IfaceBound && adapter->SdioDetected && adapter->FirmwareLoaded) {
            PNET_BUFFER nb = NET_BUFFER_LIST_FIRST_NB(cur);
            nblStatus = NDIS_STATUS_SUCCESS;
            while (nb) {
                ULONG dataLen = NET_BUFFER_DATA_LENGTH(nb);
                if (dataLen > 0u && dataLen <= MAGI_SDIO_MAX_PACKET_BYTES) {
                    const UCHAR * linear = (const UCHAR *)NdisGetDataBuffer(nb, dataLen, NULL, 1u, 0u);
                    PUCHAR bounce = NULL;
                    if (!linear) {
                        bounce = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, dataLen, MAGI_WIFI_POOL_TAG);
                        if (bounce) {
                            linear = (const UCHAR *)NdisGetDataBuffer(nb, dataLen, bounce, 1u, 0u);
                        }
                    }
                    if (linear) {
                        NTSTATUS qSt = adapter->SdioIface.QueuePortPacket(
                            adapter->SdioIface.Header.Context,
                            MAGI_SDIO_PORT_WIFI_DATA0,
                            linear,
                            dataLen);
                        if (NT_SUCCESS(qSt)) {
                            InterlockedIncrement64((volatile LONG64 *)&adapter->TxPackets);
                        } else {
                            InterlockedIncrement64((volatile LONG64 *)&adapter->TxErrors);
                            nblStatus = NDIS_STATUS_RESOURCES;
                        }
                    } else {
                        InterlockedIncrement64((volatile LONG64 *)&adapter->TxErrors);
                        nblStatus = NDIS_STATUS_RESOURCES;
                    }
                    if (bounce) {
                        ExFreePoolWithTag(bounce, MAGI_WIFI_POOL_TAG);
                    }
                } else if (dataLen > MAGI_SDIO_MAX_PACKET_BYTES) {
                    InterlockedIncrement64((volatile LONG64 *)&adapter->TxErrors);
                    nblStatus = NDIS_STATUS_INVALID_LENGTH;
                }
                nb = NET_BUFFER_NEXT_NB(nb);
            }
        } else if (!paused) {
            InterlockedIncrement64((volatile LONG64 *)&adapter->TxErrors);
        }
        NET_BUFFER_LIST_STATUS(cur) = nblStatus;
        cur = NET_BUFFER_LIST_NEXT_NBL(cur);
    }

    NdisMSendNetBufferListsComplete(
        adapter->MiniportHandle,
        Nbl,
        (Flags & NDIS_SEND_FLAGS_DISPATCH_LEVEL) ? NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL : 0u);
    ExReleaseRundownProtection(&adapter->SendRundown);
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

    NdisZeroMemory(&ch, sizeof(ch));
    ch.Header.Type     = NDIS_OBJECT_TYPE_MINIPORT_DRIVER_CHARACTERISTICS;
    ch.Header.Revision = NDIS_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_3;
    ch.Header.Size     = NDIS_SIZEOF_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_3;
    ch.MajorNdisVersion = 6u;
    ch.MinorNdisVersion = 80u;
    ch.MajorDriverVersion = 0u;
    ch.MinorDriverVersion = 2u;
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
