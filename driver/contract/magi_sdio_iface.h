/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Shared kernel-mode bus interface between magisdio.sys (SeekWave SWT6621S SDIO bus
 * FDO/enumerator on ACPI\RKCP6621) and its child function drivers:
 *   - magiwifi.sys (MAGISDIO\SKW6621_WIFI, WiFiCx 1.2 + NetAdapterCx 2.5)
 *   - magibt.sys   (MAGISDIO\SKW6621_BT, KMDF BTHX lower filter)
 */
#pragma once

#define MAGI_SDIO_IFACE_VERSION_1    1u
#define MAGI_SDIO_MAX_PORTS          12u
/* SeekWave SV6160LITE SDIO2 slot is 1536 bytes: 4B header + 1528B max payload + 4B EOF. */
#define MAGI_SDIO_MAX_PACKET_BYTES   1528u

/* SeekWave SWT6621S (SV6160LITE, SDIO2) logical SDIO channel/port assignments. */
#define MAGI_SDIO_PORT_LOOPCHECK     1u
#define MAGI_SDIO_PORT_BT_CMD        2u
#define MAGI_SDIO_PORT_BT_AUDIO      3u
#define MAGI_SDIO_PORT_BT_ISOC       4u
#define MAGI_SDIO_PORT_BT_DATA       5u
#define MAGI_SDIO_PORT_WIFI_CMD      6u
#define MAGI_SDIO_PORT_WIFI_DATA0    7u
#define MAGI_SDIO_PORT_WIFI_DATA1    8u
#define MAGI_SDIO_PORT_CP_LOG        9u

/* Per-child allowed logical port bitmasks enforced by magisdio.sys. */
#define MAGI_SDIO_WIFI_PORT_MASK     ((1u << MAGI_SDIO_PORT_WIFI_CMD) | \
                                      (1u << MAGI_SDIO_PORT_WIFI_DATA0) | \
                                      (1u << MAGI_SDIO_PORT_WIFI_DATA1))
#define MAGI_SDIO_BT_PORT_MASK       ((1u << MAGI_SDIO_PORT_BT_CMD) | \
                                      (1u << MAGI_SDIO_PORT_BT_AUDIO) | \
                                      (1u << MAGI_SDIO_PORT_BT_ISOC) | \
                                      (1u << MAGI_SDIO_PORT_BT_DATA))

/* SeekWave SWT6621S SDIO2 packet header byte-2 EOF marker (0x00800000 LE). */
#define MAGI_SDIO_PKT_FLAG_EOF       0x80u

/* Child PDO hardware IDs enumerated by magisdio.sys. */
#define MAGI_SDIO_HWID_WIFI_W        L"MAGISDIO\\SKW6621_WIFI"
#define MAGI_SDIO_HWID_BT_W          L"MAGISDIO\\SKW6621_BT"

/* SWT6621S CP logical service identifiers (service=0 Wi-Fi, service=1 BT). */
typedef enum _MAGI_SDIO_SERVICE {
    MagiSdioServiceWifi  = 0,
    MagiSdioServiceBt    = 1,
    MagiSdioServiceCount = 2
} MAGI_SDIO_SERVICE;

#if defined(_KERNEL_MODE) && (defined(_NTDDK_) || defined(_WDMDDK_) || defined(_NDIS_))

/* {4D414749-5344-494F-4255-533636323153} */
DEFINE_GUID(
    GUID_MAGI_SDIO_INTERFACE,
    0x4D414749u, 0x5344u, 0x494Fu,
    0x42u, 0x55u, 0x53u, 0x36u, 0x36u, 0x32u, 0x31u, 0x53u);

typedef struct _MAGI_SDIO_BUS_INFO {
    ULONG   Size;
    USHORT  VendorId;
    USHORT  DeviceId;
    ULONG   ClockKhz;
    UCHAR   BusWidth;
    UCHAR   MacAddr[6];
    BOOLEAN SdioDetected;
    BOOLEAN FirmwareLoaded;
} MAGI_SDIO_BUS_INFO, *PMAGI_SDIO_BUS_INFO;

/*
 * RX callback invoked by magisdio.sys at PASSIVE_LEVEL outside BusIoLock under per-port
 * EX_RUNDOWN_REF (while RxWorkLock is held). Callbacks MUST NOT invoke RegisterPort,
 * UnregisterPort, or SetServiceState (re-entering PortRegLock/EX_RUNDOWN_REF deadlocks,
 * and SetServiceState(Enable=TRUE) waits for RxWorkItem to drain WIFIREADY/BTREADY).
 */
_IRQL_requires_(PASSIVE_LEVEL)
typedef VOID (*PFN_MAGI_SDIO_RX_CALLBACK)(
    _In_opt_ PVOID ClientContext,
    _In_ UCHAR Port,
    _In_reads_bytes_(Length) const UCHAR * Data,
    _In_ ULONG Length);

/* Register an RX callback for an allowed SDIO2 port (PASSIVE/APC_LEVEL). */
_IRQL_requires_max_(APC_LEVEL)
typedef NTSTATUS (*PFN_MAGI_SDIO_REGISTER_PORT)(
    _In_ PVOID Context,
    _In_ UCHAR Port,
    _In_ PFN_MAGI_SDIO_RX_CALLBACK RxCallback,
    _In_opt_ PVOID ClientContext);

/* Synchronously drains in-flight RX callbacks via EX_RUNDOWN_REF (PASSIVE/APC_LEVEL). */
_IRQL_requires_max_(APC_LEVEL)
typedef VOID (*PFN_MAGI_SDIO_UNREGISTER_PORT)(
    _In_ PVOID Context,
    _In_ UCHAR Port);

/* Ref-counted per-service enable/disable (PASSIVE_LEVEL). */
_IRQL_requires_(PASSIVE_LEVEL)
typedef NTSTATUS (*PFN_MAGI_SDIO_SET_SERVICE_STATE)(
    _In_ PVOID Context,
    _In_ MAGI_SDIO_SERVICE Service,
    _In_ BOOLEAN Enable);

/* Synchronous TX over DW-MSHC SDIO (PASSIVE_LEVEL only). */
_IRQL_requires_(PASSIVE_LEVEL)
typedef NTSTATUS (*PFN_MAGI_SDIO_SEND_PORT_PACKET)(
    _In_ PVOID Context,
    _In_ UCHAR Port,
    _In_reads_bytes_(Length) const UCHAR * Data,
    _In_ ULONG Length);

/* Non-blocking TX enqueue safe at <= DISPATCH_LEVEL (drained by PASSIVE_LEVEL work item).
 * Data MUST reside in nonpaged memory (copied under spinlock even when called at PASSIVE_LEVEL). */
_IRQL_requires_max_(DISPATCH_LEVEL)
typedef NTSTATUS (*PFN_MAGI_SDIO_QUEUE_PORT_PACKET)(
    _In_ PVOID Context,
    _In_ UCHAR Port,
    _In_reads_bytes_(Length) const UCHAR * Data,
    _In_ ULONG Length);

/* Snapshot current SDIO bus identity and link/firmware readiness (safe at <= DISPATCH_LEVEL).
 * Callers must initialize OutInfo->Size = sizeof(MAGI_SDIO_BUS_INFO) before calling. */
_IRQL_requires_max_(DISPATCH_LEVEL)
typedef NTSTATUS (*PFN_MAGI_SDIO_QUERY_BUS_INFO)(
    _In_ PVOID Context,
    _Inout_ PMAGI_SDIO_BUS_INFO OutInfo);

typedef struct _MAGI_SDIO_INTERFACE_V1 {
    INTERFACE                       Header;
    PFN_MAGI_SDIO_REGISTER_PORT     RegisterPort;
    PFN_MAGI_SDIO_UNREGISTER_PORT   UnregisterPort;
    PFN_MAGI_SDIO_SET_SERVICE_STATE SetServiceState;
    PFN_MAGI_SDIO_SEND_PORT_PACKET  SendPortPacket;
    PFN_MAGI_SDIO_QUEUE_PORT_PACKET QueuePortPacket;
    PFN_MAGI_SDIO_QUERY_BUS_INFO    QueryBusInfo;
} MAGI_SDIO_INTERFACE_V1, *PMAGI_SDIO_INTERFACE_V1;

#endif /* _KERNEL_MODE */
