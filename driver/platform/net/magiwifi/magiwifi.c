/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Clean-room ARM64 Windows 11 24H2 WiFiCx 1.2 + NetAdapterCx 2.5 driver
 * (magiwifi.sys) for the SeekWave SWT6621S SDIO Wi-Fi 6 chip.
 *
 * Binds MAGISDIO\SKW6621_WIFI enumerated by magisdio.sys and communicates
 * exclusively over GUID_MAGI_SDIO_INTERFACE (ports 6/7/8, CP service 0).
 */

#define WDF_TYPE_DEFAULT_SECTION_NAME ".rdata"
#include <ntddk.h>
#include <wdf.h>
#include <netadaptercx.h>
#include <net/virtualaddress.h>
#include <net/wifi/exemptionaction.h>
#include <wificx.h>
#include <initguid.h>

#include "../../../contract/magi_sdio_iface.h"
#include "magiwifi_proto.h"

#define MAGI_WIFI_POOL_TAG              ((ULONG)'FWGM')
#define MAGI_WIFI_CMD_TIMEOUT_MS        3000LL
#define MAGI_WIFI_SCAN_TIMEOUT_MS       12000LL
#define MAGI_WIFI_AUTH_TIMEOUT_MS       2500LL
#define MAGI_WIFI_ASSOC_TIMEOUT_MS      2500LL
#define MAGI_WIFI_MAX_BSS_CACHE         64u
#define MAGI_WIFI_MAX_BEACON_BODY_BYTES 1024u
#define MAGI_WIFI_AUTH_RESP_MAX_BYTES   256u
#define MAGI_WIFI_ASSOC_RESP_MAX_BYTES  1536u
#define MAGI_WIFI_RX_RING_SLOTS         64u
#define MAGI_WIFI_RX_SLOT_BYTES         1536u
#define MAGI_WIFI_WDI_QUEUE_SLOTS       16u
#define MAGI_WIFI_LINK_SPEED_BPS        150000000ULL

#define MAGI_LOG(fmt, ...) \
    DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_INFO_LEVEL, "magiwifi: " fmt "\n", ##__VA_ARGS__)

/* ==================== Context & Cache Structures ==================== */

typedef struct _MAGI_BSS_CACHE_ENTRY {
    BOOLEAN   Valid;
    ULONGLONG Timestamp100ns;
    UCHAR     Bssid[6];
    UCHAR     Ssid[32];
    UCHAR     SsidLen;
    UCHAR     Channel;
    UCHAR     SkwBand;
    SHORT     RssiDbm;
    USHORT    BeaconInterval;
    USHORT    Capability;
    USHORT    BeaconBodyLen;
    UCHAR     BeaconBody[MAGI_WIFI_MAX_BEACON_BODY_BYTES];
} MAGI_BSS_CACHE_ENTRY;

typedef struct _MAGI_WIFI_SCRATCH {
    /* Used exclusively by port-6 RX callback (serialized by magisdio). */
    UCHAR                BeaconTlvBuf[2048];
    /* Guarded by StateLock. */
    UCHAR                AuthRespFrame[MAGI_WIFI_AUTH_RESP_MAX_BYTES];
    UCHAR                AssocRespFrame[MAGI_WIFI_ASSOC_RESP_MAX_BYTES];
    /* Used exclusively by WdiWorkItem (serialized). */
    skw_scan_channel_t   ScanChTmp[48];
    skw_scan_ssid_t      ScanSsidTmp[8];
    UCHAR                ScanCmdBuf[MAGI_SDIO_MAX_PACKET_BYTES];
    UCHAR                ConnectCmdBuf[MAGI_SDIO_MAX_PACKET_BYTES];
    UCHAR                AssocIesBuf[1024];
    UCHAR                AssocReqBodyBuf[1280];
    UCHAR                AuthSnapBuf[MAGI_WIFI_AUTH_RESP_MAX_BYTES];
    UCHAR                AssocSnapBuf[MAGI_WIFI_ASSOC_RESP_MAX_BYTES];
    UCHAR                AssocIndBuf[4096];
    MAGI_BSS_CACHE_ENTRY ConnectBssTmp;
} MAGI_WIFI_SCRATCH;

typedef struct _MAGI_RX_FRAME_SLOT {
    ULONG Length;
    UCHAR Data[MAGI_WIFI_RX_SLOT_BYTES];
} MAGI_RX_FRAME_SLOT;

typedef struct _MAGI_RX_FRAME_RING {
    ULONG              Head;
    ULONG              Tail;
    ULONG              Count;
    MAGI_RX_FRAME_SLOT Slots[MAGI_WIFI_RX_RING_SLOTS];
} MAGI_RX_FRAME_RING;

typedef struct _MAGI_WIFI_DEVICE_CTX {
    WDFDEVICE              Device;
    NETADAPTER             Adapter;
    EX_RUNDOWN_REF         AdapterRundown;

    /* SDIO bus interface binding (all calls protected by SdioIfaceRundown) */
    MAGI_SDIO_INTERFACE_V1 SdioIface;
    EX_RUNDOWN_REF         SdioIfaceRundown;
    BOOLEAN                IfaceBound;
    BOOLEAN                CmdPortReg;
    BOOLEAN                Data0PortReg;
    BOOLEAN                Data1PortReg;
    BOOLEAN                ServiceEnabled;
    BOOLEAN                SdioDetected;
    BOOLEAN                FirmwareLoaded;
    BOOLEAN                DevOpened;
    volatile LONG          HardwareReady;
    volatile LONG          BringUpActive;
    KEVENT                 TeardownEvent;
    KEVENT                 TaskCancelEvent;

    /* Identity & radio state (MAC fields guarded by StateLock) */
    UCHAR                  MacAddr[6];
    BOOLEAN                HasFwMac;
    UCHAR                  FwMac[6];
    BOOLEAN                HasPortMac;
    UCHAR                  PortMac[6];
    BOOLEAN                SoftwareRadioOn;
    BOOLEAN                HardwareRadioOn;
    USHORT                 ActivePortId;
    BOOLEAN                PortCreated;

    /* Synchronous firmware command/ACK channel (PASSIVE_LEVEL CmdMutex) */
    KMUTEX                 CmdMutex;
    KSPIN_LOCK             AckLock;
    KEVENT                 AckEvent;
    USHORT                 NextSeq;
    BOOLEAN                AckPending;
    BOOLEAN                AckReceived;
    UCHAR                  PendingCmdId;
    USHORT                 PendingSeq;
    USHORT                 AckStatus;
    USHORT                 AckPayloadLen;
    UCHAR                  AckPayload[512];

    /* Async WDI request dispatch queue (serialized by PASSIVE_LEVEL WdiWorkLock) */
    KMUTEX                 WdiWorkLock;
    KMUTEX                 ScanCmdLock;
    WDFWORKITEM            WdiWorkItem;
    WDFWORKITEM            StopScanWorkItem;
    KSPIN_LOCK             WdiQueueLock;
    WIFIREQUEST            WdiQueue[MAGI_WIFI_WDI_QUEUE_SLOTS];
    ULONG                  WdiQueueHead;
    ULONG                  WdiQueueTail;
    ULONG                  WdiQueueCount;

    /* Active scan state & safety timeout */
    WDFTIMER               ScanTimer;
    KSPIN_LOCK             StateLock;
    BOOLEAN                ScanActive;
    USHORT                 ScanPortId;
    ULONG                  ScanTransId;
    ULONG                  StopScanTargetTransId;
    ULONG                  ScanReportCount;

    /* Connection / association state (guarded by StateLock) */
    BOOLEAN                Connecting;
    BOOLEAN                ConnectingTargetReady;
    BOOLEAN                ConnectAborted;
    BOOLEAN                ConnectIndicating;
    BOOLEAN                ConnectDisconnected;
    USHORT                 ConnectDisconnectReason;
    BOOLEAN                DeferredDisassocPending;
    UCHAR                  DeferredDisassocBssid[6];
    ULONG                  ConnectTransId;
    USHORT                 ConnectPortId;
    UCHAR                  ConnectingBssid[6];
    BOOLEAN                Connected;
    BOOLEAN                PairwiseKeyInstalled;
    struct {
        USHORT EtherType;   /* host byte order */
        ULONG  ActionType;  /* WDI_EXEMPT_ACTION_TYPE */
        ULONG  PacketType;  /* WDI_EXEMPT_PACKET_TYPE */
    }                      PrivacyExemptions[8];
    ULONG                  PrivacyExemptionCount;
    UCHAR                  PeerIdx;
    UCHAR                  BcMcPeerIdx;
    UCHAR                  LmacId;
    UCHAR                  ConnectedBssid[6];
    UCHAR                  ConnectedChannel;
    UCHAR                  ConnectedBand;
    USHORT                 ConnectedPortId;
    KEVENT                 AuthRespEvent;
    BOOLEAN                AuthRespReceived;
    USHORT                 AuthRespStatusCode;
    USHORT                 AuthRespLen;
    KEVENT                 AssocRespEvent;
    BOOLEAN                AssocRespReceived;
    USHORT                 AssocRespStatusCode;
    USHORT                 AssocRespLen;

    /* NonPagedPool caches and scratch buffers */
    MAGI_BSS_CACHE_ENTRY * BssCache;
    MAGI_WIFI_SCRATCH *    Scratch;

    /* RX Ethernet data ring (guarded by RxRingLock + RxQueueRundown) */
    KSPIN_LOCK             RxRingLock;
    EX_RUNDOWN_REF         RxQueueRundown;
    MAGI_RX_FRAME_RING *   RxRing;
    NETPACKETQUEUE         RxQueue;
    BOOLEAN                RxQueueStopped;
    BOOLEAN                RxNotifyEnabled;

    /* Counters */
    ULONG64                TxPackets;
    ULONG64                TxErrors;
    ULONG64                RxPackets;
    ULONG64                RxDropped;
    ULONG64                RxCreditSkipped;
} MAGI_WIFI_DEVICE_CTX, *PMAGI_WIFI_DEVICE_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MAGI_WIFI_DEVICE_CTX, MagiWifiGetDeviceCtx);

typedef struct _MAGI_WIFI_ADAPTER_CTX {
    PMAGI_WIFI_DEVICE_CTX DevCtx;
} MAGI_WIFI_ADAPTER_CTX, *PMAGI_WIFI_ADAPTER_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MAGI_WIFI_ADAPTER_CTX, MagiWifiGetAdapterCtx);

typedef struct _MAGI_WIFI_QUEUE_CTX {
    PMAGI_WIFI_DEVICE_CTX        DevCtx;
    const NET_RING_COLLECTION *  Rings;
    NET_EXTENSION                VaExtension;
    NET_EXTENSION                ExemptionActionExtension;
    UCHAR                        EthScratch[MAGI_WIFI_RX_SLOT_BYTES];
    UCHAR                        TxScratch[SKW_MSG_HDR_BYTES + SKW_TX_DESC_BYTES + SKW_ETH_MAX_FRAME_BYTES];
} MAGI_WIFI_QUEUE_CTX, *PMAGI_WIFI_QUEUE_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MAGI_WIFI_QUEUE_CTX, MagiWifiGetQueueCtx);

/* ==================== Static Capability Tables ==================== */

static DOT11_AUTH_CIPHER_PAIR g_MagiUnicastAlgos[] = {
    { DOT11_AUTH_ALGO_80211_OPEN,   DOT11_CIPHER_ALGO_NONE },
    { DOT11_AUTH_ALGO_80211_OPEN,   DOT11_CIPHER_ALGO_WEP40 },
    { DOT11_AUTH_ALGO_80211_OPEN,   DOT11_CIPHER_ALGO_WEP104 },
    { DOT11_AUTH_ALGO_WPA_PSK,      DOT11_CIPHER_ALGO_TKIP },
    { DOT11_AUTH_ALGO_WPA_PSK,      DOT11_CIPHER_ALGO_CCMP },
    { DOT11_AUTH_ALGO_RSNA_PSK,     DOT11_CIPHER_ALGO_CCMP },
    { DOT11_AUTH_ALGO_RSNA_PSK,     DOT11_CIPHER_ALGO_TKIP },
    { DOT11_AUTH_ALGO_RSNA,         DOT11_CIPHER_ALGO_CCMP }
};

static DOT11_AUTH_CIPHER_PAIR g_MagiMulticastAlgos[] = {
    { DOT11_AUTH_ALGO_80211_OPEN,   DOT11_CIPHER_ALGO_NONE },
    { DOT11_AUTH_ALGO_80211_OPEN,   DOT11_CIPHER_ALGO_WEP40 },
    { DOT11_AUTH_ALGO_80211_OPEN,   DOT11_CIPHER_ALGO_WEP104 },
    { DOT11_AUTH_ALGO_WPA_PSK,      DOT11_CIPHER_ALGO_TKIP },
    { DOT11_AUTH_ALGO_WPA_PSK,      DOT11_CIPHER_ALGO_CCMP },
    { DOT11_AUTH_ALGO_RSNA_PSK,     DOT11_CIPHER_ALGO_CCMP },
    { DOT11_AUTH_ALGO_RSNA_PSK,     DOT11_CIPHER_ALGO_TKIP },
    { DOT11_AUTH_ALGO_RSNA,         DOT11_CIPHER_ALGO_CCMP }
};

static DOT11_AUTH_CIPHER_PAIR g_MagiMulticastMgmtAlgos[] = {
    { DOT11_AUTH_ALGO_RSNA_PSK,     DOT11_CIPHER_ALGO_BIP },
    { DOT11_AUTH_ALGO_RSNA,         DOT11_CIPHER_ALGO_BIP },
    { DOT11_AUTH_ALGO_RSNA_PSK,     (DOT11_CIPHER_ALGORITHM)WDI_CIPHER_ALGO_BIP_GMAC_256 },
    { DOT11_AUTH_ALGO_RSNA,         (DOT11_CIPHER_ALGORITHM)WDI_CIPHER_ALGO_BIP_GMAC_256 }
};

static WDI_PHY_TYPE g_MagiPhyTypes2G[] = {
    WDI_PHY_TYPE_HRDSSS,
    WDI_PHY_TYPE_ERP,
    WDI_PHY_TYPE_HT,
    WDI_PHY_TYPE_HE
};

static WDI_PHY_TYPE g_MagiPhyTypes5G[] = {
    WDI_PHY_TYPE_OFDM,
    WDI_PHY_TYPE_HT,
    WDI_PHY_TYPE_VHT,
    WDI_PHY_TYPE_HE
};

static WDI_CHANNEL_MAPPING_ENTRY g_MagiChannels2G[] = {
    {  1u, 2412u }, {  2u, 2417u }, {  3u, 2422u }, {  4u, 2427u },
    {  5u, 2432u }, {  6u, 2437u }, {  7u, 2442u }, {  8u, 2447u },
    {  9u, 2452u }, { 10u, 2457u }, { 11u, 2462u }, { 12u, 2467u },
    { 13u, 2472u }
};

static WDI_CHANNEL_MAPPING_ENTRY g_MagiChannels5G[] = {
    {  36u, 5180u }, {  40u, 5200u }, {  44u, 5220u }, {  48u, 5240u },
    {  52u, 5260u }, {  56u, 5280u }, {  60u, 5300u }, {  64u, 5320u },
    { 100u, 5500u }, { 104u, 5520u }, { 108u, 5540u }, { 112u, 5560u },
    { 116u, 5580u }, { 120u, 5600u }, { 124u, 5620u }, { 128u, 5640u },
    { 132u, 5660u }, { 136u, 5680u }, { 140u, 5700u }, { 144u, 5720u },
    { 149u, 5745u }, { 153u, 5765u }, { 157u, 5785u }, { 161u, 5805u },
    { 165u, 5825u }
};

static UINT32 g_MagiChannelWidths2G[] = { 20u, 40u };
static UINT32 g_MagiChannelWidths5G[] = { 20u, 40u, 80u };

/* All 6 PHY types matching g_MagiPhyTypes2G and g_MagiPhyTypes5G (static const, zero stack usage). */
static const WIFI_PHY_INFO g_MagiPhyInfos[6] = {
    {
        WDI_PHY_TYPE_HRDSSS,
        4u,
        {
            { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 2u },
            { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 4u },
            { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 11u },
            { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 22u }
        }
    },
    {
        WDI_PHY_TYPE_OFDM,
        8u,
        {
            { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 12u },
            { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 18u },
            { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 24u },
            { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 36u },
            { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 48u },
            { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 72u },
            { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 96u },
            { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 108u }
        }
    },
    {
        WDI_PHY_TYPE_ERP,
        8u,
        {
            { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 12u },
            { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 18u },
            { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 24u },
            { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 36u },
            { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 48u },
            { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 72u },
            { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 96u },
            { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 108u }
        }
    },
    {
        WDI_PHY_TYPE_HT,
        1u,
        {
            { WDI_DATA_RATE_NON_STANDARD | WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 300u }
        }
    },
    {
        WDI_PHY_TYPE_VHT,
        1u,
        {
            { WDI_DATA_RATE_NON_STANDARD | WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 866u }
        }
    },
    {
        WDI_PHY_TYPE_HE,
        1u,
        {
            { WDI_DATA_RATE_NON_STANDARD | WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 1200u }
        }
    }
};

/* ==================== Forward Declarations ==================== */

static EVT_WDF_DRIVER_DEVICE_ADD              MagiWifiEvtDeviceAdd;
static EVT_WDF_DEVICE_PREPARE_HARDWARE        MagiWifiEvtPrepareHardware;
static EVT_WDF_DEVICE_RELEASE_HARDWARE        MagiWifiEvtReleaseHardware;
static EVT_WDF_DEVICE_D0_ENTRY                MagiWifiEvtD0Entry;
static EVT_WDF_DEVICE_D0_EXIT                 MagiWifiEvtD0Exit;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP         MagiWifiEvtDeviceCleanup;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP         MagiWifiEvtAdapterCleanup;
static EVT_WDF_WORKITEM                       MagiWifiWdiWorkItem;
static EVT_WDF_WORKITEM                       MagiWifiStopScanWorkItem;
static EVT_WDF_TIMER                          MagiWifiScanTimeoutTimer;
static EVT_WIFI_DEVICE_SEND_COMMAND           MagiWifiEvtSendCommand;
static EVT_WIFI_DEVICE_CREATE_ADAPTER         MagiWifiEvtCreateAdapter;
static EVT_WIFI_DEVICE_CREATE_WIFIDIRECTDEVICE MagiWifiEvtCreateWifiDirectDevice;
static EVT_NET_ADAPTER_CREATE_TXQUEUE         MagiWifiEvtCreateTxQueue;
static EVT_NET_ADAPTER_CREATE_RXQUEUE         MagiWifiEvtCreateRxQueue;
static EVT_PACKET_QUEUE_START                 MagiWifiEvtRxStart;
static EVT_PACKET_QUEUE_STOP                  MagiWifiEvtRxStop;
static EVT_PACKET_QUEUE_ADVANCE               MagiWifiEvtTxAdvance;
static EVT_PACKET_QUEUE_ADVANCE               MagiWifiEvtRxAdvance;
static EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED MagiWifiEvtTxSetNotificationEnabled;
static EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED MagiWifiEvtRxSetNotificationEnabled;
static EVT_PACKET_QUEUE_CANCEL                MagiWifiEvtTxCancel;
static EVT_PACKET_QUEUE_CANCEL                MagiWifiEvtRxCancel;

/* ==================== WDI Indication Helpers ==================== */

static VOID MagiWifiSendIndication(
    _In_ PMAGI_WIFI_DEVICE_CTX DevCtx,
    _In_ UINT16 MessageId,
    _In_ USHORT PortId,
    _In_ ULONG TransactionId,
    _In_ NDIS_STATUS WdiStatus,
    _In_reads_bytes_opt_(TlvLen) const UCHAR * TlvBytes,
    _In_ ULONG TlvLen)
{
    WDFMEMORY             mem = NULL;
    WDF_OBJECT_ATTRIBUTES attr;
    PUCHAR                buf = NULL;
    ULONG                 totalLen = (ULONG)sizeof(WDI_MESSAGE_HEADER) + TlvLen;
    PWDI_MESSAGE_HEADER   hdr;
    NTSTATUS              st;

    if (!DevCtx || !DevCtx->Device) {
        return;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = DevCtx->Device;
    st = WdfMemoryCreate(&attr, NonPagedPoolNx, MAGI_WIFI_POOL_TAG, totalLen, &mem, (PVOID *)&buf);
    if (!NT_SUCCESS(st) || !buf) {
        MAGI_LOG("indication alloc failed msg=0x%x st=0x%x", MessageId, st);
        return;
    }

    RtlZeroMemory(buf, totalLen);
    hdr                = (PWDI_MESSAGE_HEADER)buf;
    hdr->PortId        = PortId;
    hdr->Status        = WdiStatus;
    hdr->TransactionId = TransactionId;
    hdr->IhvSpecificId = 0u;
    if (TlvBytes && TlvLen > 0u) {
        RtlCopyMemory(buf + sizeof(WDI_MESSAGE_HEADER), TlvBytes, TlvLen);
    }

    WifiDeviceReceiveIndication(DevCtx->Device, MessageId, mem);
    WdfObjectDelete(mem);
}

static VOID MagiWifiSendDisassocIndication(
    _In_ PMAGI_WIFI_DEVICE_CTX DevCtx,
    _In_ USHORT PortId,
    _In_reads_(6) const UCHAR Bssid[6],
    _In_ WDI_ASSOC_STATUS ReasonStatus)
{
    UCHAR                 tlvBuf[32];
    UCHAR                 paramBuf[10];
    magiwifi_tlv_writer_t w;

    RtlCopyMemory(paramBuf, Bssid, 6u);
    magiwifi_wr32_le(paramBuf + 6u, (uint32_t)ReasonStatus);
    magiwifi_tlv_writer_init(&w, tlvBuf, sizeof(tlvBuf));
    if (magiwifi_tlv_put_raw(&w, MAGI_WDI_TLV_DISASSOC_IND_PARAMETERS, paramBuf, sizeof(paramBuf))) {
        MagiWifiSendIndication(
            DevCtx,
            WDI_INDICATION_DISASSOCIATION,
            PortId,
            WDI_TRANSACTION_ID_UNSOLICIT,
            NDIS_STATUS_SUCCESS,
            tlvBuf,
            (ULONG)w.len);
    }
}

static BOOLEAN MagiWifiIsZeroMac(_In_reads_(6) const UCHAR Mac[6])
{
    return ((Mac[0] | Mac[1] | Mac[2] | Mac[3] | Mac[4] | Mac[5]) == 0u) ? TRUE : FALSE;
}

static VOID MagiWifiClearBssCache(_In_ PMAGI_WIFI_DEVICE_CTX DevCtx)
{
    if (DevCtx && DevCtx->BssCache) {
        KIRQL oldIrql;
        KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
        RtlZeroMemory(DevCtx->BssCache, sizeof(MAGI_BSS_CACHE_ENTRY) * MAGI_WIFI_MAX_BSS_CACHE);
        KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);
    }
}

static VOID MagiWifiUpdateLinkState(_In_ PMAGI_WIFI_DEVICE_CTX DevCtx, _In_ BOOLEAN Connected)
{
    NET_ADAPTER_LINK_STATE linkState;
    NETADAPTER             adapter = NULL;
    BOOLEAN                rundownAcquired = FALSE;
    KIRQL                  oldIrql;

    if (!DevCtx) {
        return;
    }

    KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
    adapter = DevCtx->Adapter;
    if (adapter != NULL) {
        rundownAcquired = ExAcquireRundownProtection(&DevCtx->AdapterRundown);
    }
    KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);

    if (!rundownAcquired || !adapter) {
        return;
    }

    if (Connected) {
        NET_ADAPTER_LINK_STATE_INIT(
            &linkState,
            MAGI_WIFI_LINK_SPEED_BPS,
            MediaConnectStateConnected,
            MediaDuplexStateFull,
            NetAdapterPauseFunctionTypeUnsupported,
            NetAdapterAutoNegotiationFlagNone);
    } else {
        NET_ADAPTER_LINK_STATE_INIT_DISCONNECTED(&linkState);
    }
    NetAdapterSetLinkState(adapter, &linkState);
    ExReleaseRundownProtection(&DevCtx->AdapterRundown);
}

/* ==================== Synchronous Firmware Command/ACK ==================== */

static NTSTATUS MagiWifiSendSkwCmdSyncEx(
    _In_ PMAGI_WIFI_DEVICE_CTX DevCtx,
    _In_ UCHAR CmdId,
    _In_reads_bytes_(CmdLen) const UCHAR * CmdPacket,
    _In_ ULONG CmdLen,
    _In_ USHORT Seq,
    _In_ BOOLEAN AllowBringUp,
    _Out_opt_ USHORT * OutAckStatus,
    _Out_writes_bytes_to_opt_(OutPayloadCap, *OutPayloadLen) UCHAR * OutPayload,
    _In_ USHORT OutPayloadCap,
    _Out_opt_ USHORT * OutPayloadLen)
{
    KIRQL         oldIrql;
    LARGE_INTEGER timeout;
    PVOID         waitObjs[2];
    NTSTATUS      st;
    NTSTATUS      waitSt;
    BOOLEAN       ready;

    if (OutAckStatus) {
        *OutAckStatus = 0xFFFFu;
    }
    if (OutPayloadLen) {
        *OutPayloadLen = 0u;
    }
    if (!DevCtx || !CmdPacket || CmdLen < SKW_MSG_HDR_BYTES || CmdLen > MAGI_SDIO_MAX_PACKET_BYTES) {
        return STATUS_INVALID_PARAMETER;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    (VOID)KeWaitForSingleObject(&DevCtx->CmdMutex, Executive, KernelMode, FALSE, NULL);

    /* Re-check readiness inside CmdMutex and acquire SdioIfaceRundown before touching SdioIface. */
    ready = (InterlockedCompareExchange(&DevCtx->HardwareReady, 1, 1) != 0) ||
            (AllowBringUp && InterlockedCompareExchange(&DevCtx->BringUpActive, 1, 1) != 0);
    if (!DevCtx->IfaceBound || !DevCtx->SdioDetected || !DevCtx->FirmwareLoaded ||
        !ready ||
        !ExAcquireRundownProtection(&DevCtx->SdioIfaceRundown)) {
        KeReleaseMutex(&DevCtx->CmdMutex, FALSE);
        return STATUS_DEVICE_NOT_READY;
    }

    KeAcquireSpinLock(&DevCtx->AckLock, &oldIrql);
    DevCtx->AckPending    = TRUE;
    DevCtx->AckReceived   = FALSE;
    DevCtx->PendingCmdId  = CmdId;
    DevCtx->PendingSeq    = Seq;
    DevCtx->AckStatus     = 0xFFFFu;
    DevCtx->AckPayloadLen = 0u;
    KeClearEvent(&DevCtx->AckEvent);
    KeReleaseSpinLock(&DevCtx->AckLock, oldIrql);

    /* Never hold AckLock across SendPortPacket; release SdioIfaceRundown right after TX. */
    st = DevCtx->SdioIface.SendPortPacket(
        DevCtx->SdioIface.Header.Context,
        MAGI_SDIO_PORT_WIFI_CMD,
        CmdPacket,
        CmdLen);
    ExReleaseRundownProtection(&DevCtx->SdioIfaceRundown);

    if (!NT_SUCCESS(st)) {
        KeAcquireSpinLock(&DevCtx->AckLock, &oldIrql);
        DevCtx->AckPending = FALSE;
        KeReleaseSpinLock(&DevCtx->AckLock, oldIrql);
        KeReleaseMutex(&DevCtx->CmdMutex, FALSE);
        MAGI_LOG("cmd=0x%02x seq=%u tx failed st=0x%x", CmdId, Seq, st);
        return st;
    }

    waitObjs[0]      = &DevCtx->AckEvent;
    waitObjs[1]      = &DevCtx->TeardownEvent;
    timeout.QuadPart = -10000LL * MAGI_WIFI_CMD_TIMEOUT_MS;
    waitSt = KeWaitForMultipleObjects(2u, waitObjs, WaitAny, Executive, KernelMode, FALSE, &timeout, NULL);

    {
        BOOLEAN ackReceived = FALSE;

        KeAcquireSpinLock(&DevCtx->AckLock, &oldIrql);
        DevCtx->AckPending = FALSE;
        ackReceived        = DevCtx->AckReceived;
        if (waitSt == STATUS_WAIT_0 && ackReceived) {
            if (OutAckStatus) {
                *OutAckStatus = DevCtx->AckStatus;
            }
            if (OutPayload && OutPayloadCap > 0u && DevCtx->AckPayloadLen > 0u) {
                USHORT copyLen = DevCtx->AckPayloadLen;
                if (copyLen > OutPayloadCap) {
                    copyLen = OutPayloadCap;
                }
                RtlCopyMemory(OutPayload, DevCtx->AckPayload, copyLen);
                if (OutPayloadLen) {
                    *OutPayloadLen = copyLen;
                }
            }
        }
        KeReleaseSpinLock(&DevCtx->AckLock, oldIrql);
        KeReleaseMutex(&DevCtx->CmdMutex, FALSE);

        if (waitSt == STATUS_WAIT_1 || (waitSt == STATUS_WAIT_0 && !ackReceived)) {
            return STATUS_DEVICE_NOT_READY;
        }
        if (waitSt == STATUS_TIMEOUT) {
            MAGI_LOG("cmd=0x%02x seq=%u ACK timeout", CmdId, Seq);
            return STATUS_IO_TIMEOUT;
        }
        if (waitSt != STATUS_WAIT_0) {
            return waitSt;
        }
        return STATUS_SUCCESS;
    }
}

static NTSTATUS MagiWifiSendSkwCmdSync(
    _In_ PMAGI_WIFI_DEVICE_CTX DevCtx,
    _In_ UCHAR CmdId,
    _In_reads_bytes_(CmdLen) const UCHAR * CmdPacket,
    _In_ ULONG CmdLen,
    _In_ USHORT Seq,
    _Out_opt_ USHORT * OutAckStatus,
    _Out_writes_bytes_to_opt_(OutPayloadCap, *OutPayloadLen) UCHAR * OutPayload,
    _In_ USHORT OutPayloadCap,
    _Out_opt_ USHORT * OutPayloadLen)
{
    return MagiWifiSendSkwCmdSyncEx(
        DevCtx,
        CmdId,
        CmdPacket,
        CmdLen,
        Seq,
        FALSE,
        OutAckStatus,
        OutPayload,
        OutPayloadCap,
        OutPayloadLen);
}

static USHORT MagiWifiAllocSeq(_In_ PMAGI_WIFI_DEVICE_CTX DevCtx)
{
    USHORT seq;
    KIRQL  oldIrql;

    KeAcquireSpinLock(&DevCtx->AckLock, &oldIrql);
    DevCtx->NextSeq++;
    if (DevCtx->NextSeq == 0u) {
        DevCtx->NextSeq = 1u;
    }
    seq = DevCtx->NextSeq;
    KeReleaseSpinLock(&DevCtx->AckLock, oldIrql);
    return seq;
}

/* ==================== BSS Cache Helpers ==================== */

static VOID MagiWifiCacheBss(
    _In_ PMAGI_WIFI_DEVICE_CTX DevCtx,
    _In_ const magiwifi_beacon_info_t * Beacon,
    _In_ UCHAR Channel,
    _In_ UCHAR SkwBand,
    _In_ SHORT RssiDbm,
    _In_ ULONGLONG Timestamp100ns)
{
    KIRQL oldIrql;
    ULONG i;
    ULONG slot = MAGI_WIFI_MAX_BSS_CACHE;

    if (!DevCtx || !DevCtx->BssCache || !Beacon) {
        return;
    }

    KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
    for (i = 0u; i < MAGI_WIFI_MAX_BSS_CACHE; i++) {
        if (DevCtx->BssCache[i].Valid &&
            RtlCompareMemory(DevCtx->BssCache[i].Bssid, Beacon->bssid, 6u) == 6u) {
            slot = i;
            break;
        }
        if (!DevCtx->BssCache[i].Valid && slot == MAGI_WIFI_MAX_BSS_CACHE) {
            slot = i;
        }
    }
    if (slot == MAGI_WIFI_MAX_BSS_CACHE) {
        /* Evict oldest entry (smallest Timestamp100ns), breaking ties by weakest RssiDbm. */
        slot = 0u;
        for (i = 1u; i < MAGI_WIFI_MAX_BSS_CACHE; i++) {
            const MAGI_BSS_CACHE_ENTRY * cand = &DevCtx->BssCache[i];
            const MAGI_BSS_CACHE_ENTRY * best = &DevCtx->BssCache[slot];
            if (cand->Timestamp100ns < best->Timestamp100ns ||
                (cand->Timestamp100ns == best->Timestamp100ns && cand->RssiDbm < best->RssiDbm)) {
                slot = i;
            }
        }
    }

    {
        MAGI_BSS_CACHE_ENTRY * e = &DevCtx->BssCache[slot];
        RtlZeroMemory(e, sizeof(*e));
        e->Valid          = TRUE;
        e->Timestamp100ns = Timestamp100ns;
        RtlCopyMemory(e->Bssid, Beacon->bssid, 6u);
        e->SsidLen        = (Beacon->ssid_len <= 32u) ? Beacon->ssid_len : 32u;
        if (e->SsidLen > 0u) {
            RtlCopyMemory(e->Ssid, Beacon->ssid, e->SsidLen);
        }
        e->Channel        = Channel;
        e->SkwBand        = SkwBand;
        e->RssiDbm        = RssiDbm;
        e->BeaconInterval = Beacon->beacon_interval ? Beacon->beacon_interval : 100u;
        e->Capability     = Beacon->capability;
        if (Beacon->body && Beacon->body_len > 0u) {
            SIZE_T copyLen = magiwifi_clamp_beacon_body_ie_boundary(
                Beacon->body, Beacon->body_len, MAGI_WIFI_MAX_BEACON_BODY_BYTES);
            if (copyLen > 0u) {
                RtlCopyMemory(e->BeaconBody, Beacon->body, copyLen);
                e->BeaconBodyLen = (USHORT)copyLen;
            }
        }
    }
    KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);
}

static BOOLEAN MagiWifiFindCachedBss(
    _In_ PMAGI_WIFI_DEVICE_CTX DevCtx,
    _In_ BOOLEAN HaveBssid,
    _In_reads_opt_(6) const UCHAR * Bssid,
    _In_reads_opt_(SsidLen) const UCHAR * Ssid,
    _In_ UCHAR SsidLen,
    _Out_ MAGI_BSS_CACHE_ENTRY * OutEntry)
{
    KIRQL   oldIrql;
    ULONG   i;
    BOOLEAN found = FALSE;
    SHORT   bestRssi = -128;

    if (!DevCtx || !DevCtx->BssCache || !OutEntry) {
        return FALSE;
    }

    KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
    for (i = 0u; i < MAGI_WIFI_MAX_BSS_CACHE; i++) {
        const MAGI_BSS_CACHE_ENTRY * e = &DevCtx->BssCache[i];
        BOOLEAN match = FALSE;

        if (!e->Valid) {
            continue;
        }
        if (HaveBssid && Bssid) {
            if (RtlCompareMemory(e->Bssid, Bssid, 6u) == 6u) {
                match = TRUE;
            }
        } else if (Ssid && SsidLen > 0u) {
            if (e->SsidLen == SsidLen && RtlCompareMemory(e->Ssid, Ssid, SsidLen) == SsidLen) {
                match = TRUE;
            }
        }
        if (match && (!found || e->RssiDbm > bestRssi)) {
            *OutEntry = *e;
            bestRssi  = e->RssiDbm;
            found     = TRUE;
        }
    }
    KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);
    return found;
}

/* ==================== Firmware Event Handling (Port 6 RX) ==================== */

static VOID MagiWifiCompleteScanForTrans(
    _In_ PMAGI_WIFI_DEVICE_CTX DevCtx,
    _In_ ULONG ExpectedTransId,
    _In_ BOOLEAN MatchTransId,
    _In_ NDIS_STATUS WdiStatus)
{
    KIRQL   oldIrql;
    BOOLEAN wasActive = FALSE;
    USHORT  portId = 0u;
    ULONG   transId = 0u;
    ULONG   reports = 0u;

    if (!DevCtx) {
        return;
    }

    KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
    if (DevCtx->ScanActive && (!MatchTransId || DevCtx->ScanTransId == ExpectedTransId)) {
        wasActive          = TRUE;
        portId             = DevCtx->ScanPortId;
        transId            = DevCtx->ScanTransId;
        reports            = DevCtx->ScanReportCount;
        DevCtx->ScanActive = FALSE;
        if (DevCtx->ScanTimer) {
            (VOID)WdfTimerStop(DevCtx->ScanTimer, FALSE);
        }
    }
    KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);

    if (wasActive) {
        MAGI_LOG("scan complete status=0x%x bss_reports=%u", WdiStatus, reports);
        MagiWifiSendIndication(
            DevCtx,
            WDI_INDICATION_SCAN_COMPLETE,
            portId,
            transId,
            WdiStatus,
            NULL,
            0u);
    }
}

static VOID MagiWifiCompleteScan(_In_ PMAGI_WIFI_DEVICE_CTX DevCtx, _In_ NDIS_STATUS WdiStatus)
{
    MagiWifiCompleteScanForTrans(DevCtx, 0u, FALSE, WdiStatus);
}

static VOID MagiWifiStopActiveScanAndComplete(
    _In_ PMAGI_WIFI_DEVICE_CTX DevCtx,
    _In_ NDIS_STATUS WdiStatus)
{
    KIRQL   oldIrql;
    BOOLEAN wasActive = FALSE;
    USHORT  portId = 0u;
    ULONG   transId = 0u;
    ULONG   reports = 0u;

    if (!DevCtx) {
        return;
    }

    (VOID)KeWaitForSingleObject(&DevCtx->ScanCmdLock, Executive, KernelMode, FALSE, NULL);
    KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
    if (DevCtx->ScanActive) {
        wasActive          = TRUE;
        portId             = DevCtx->ScanPortId;
        transId            = DevCtx->ScanTransId;
        reports            = DevCtx->ScanReportCount;
        DevCtx->ScanActive = FALSE;
        if (DevCtx->ScanTimer) {
            (VOID)WdfTimerStop(DevCtx->ScanTimer, FALSE);
        }
    }
    KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);

    if (wasActive && InterlockedCompareExchange(&DevCtx->HardwareReady, 1, 1) != 0) {
        UCHAR  stopBuf[32];
        USHORT stopSeq = MagiWifiAllocSeq(DevCtx);
        SIZE_T stopLen = skw_encode_stop_scan(stopBuf, sizeof(stopBuf), 0u, stopSeq);
        if (stopLen > 0u) {
            (VOID)MagiWifiSendSkwCmdSync(
                DevCtx, SKW_CMD_STOP_SCAN, stopBuf, (ULONG)stopLen, stopSeq, NULL, NULL, 0u, NULL);
        }
    }
    KeReleaseMutex(&DevCtx->ScanCmdLock, FALSE);

    if (wasActive) {
        MAGI_LOG("scan complete status=0x%x bss_reports=%u", WdiStatus, reports);
        MagiWifiSendIndication(
            DevCtx,
            WDI_INDICATION_SCAN_COMPLETE,
            portId,
            transId,
            WdiStatus,
            NULL,
            0u);
    }
}

static VOID MagiWifiStopScanWorkItem(_In_ WDFWORKITEM WorkItem)
{
    WDFDEVICE             dev = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PMAGI_WIFI_DEVICE_CTX devCtx = MagiWifiGetDeviceCtx(dev);
    KIRQL                 oldIrql;
    BOOLEAN               wasActive = FALSE;
    USHORT                portId = 0u;
    ULONG                 transId = 0u;
    ULONG                 reports = 0u;

    if (!devCtx) {
        return;
    }

    (VOID)KeWaitForSingleObject(&devCtx->ScanCmdLock, Executive, KernelMode, FALSE, NULL);
    KeAcquireSpinLock(&devCtx->StateLock, &oldIrql);
    if (devCtx->ScanActive && devCtx->ScanTransId == devCtx->StopScanTargetTransId) {
        wasActive          = TRUE;
        portId             = devCtx->ScanPortId;
        transId            = devCtx->ScanTransId;
        reports            = devCtx->ScanReportCount;
        devCtx->ScanActive = FALSE;
        if (devCtx->ScanTimer) {
            (VOID)WdfTimerStop(devCtx->ScanTimer, FALSE);
        }
    }
    KeReleaseSpinLock(&devCtx->StateLock, oldIrql);

    if (wasActive && InterlockedCompareExchange(&devCtx->HardwareReady, 1, 1) != 0) {
        UCHAR  cmdBuf[32];
        USHORT seq = MagiWifiAllocSeq(devCtx);
        SIZE_T cmdLen = skw_encode_stop_scan(cmdBuf, sizeof(cmdBuf), 0u, seq);
        if (cmdLen > 0u) {
            (VOID)MagiWifiSendSkwCmdSync(
                devCtx, SKW_CMD_STOP_SCAN, cmdBuf, (ULONG)cmdLen, seq, NULL, NULL, 0u, NULL);
        }
    }
    KeReleaseMutex(&devCtx->ScanCmdLock, FALSE);

    if (wasActive) {
        MAGI_LOG("scan complete status=0x%x bss_reports=%u", NDIS_STATUS_SUCCESS, reports);
        MagiWifiSendIndication(
            devCtx,
            WDI_INDICATION_SCAN_COMPLETE,
            portId,
            transId,
            NDIS_STATUS_SUCCESS,
            NULL,
            0u);
    }
}

static VOID MagiWifiScanTimeoutTimer(_In_ WDFTIMER Timer)
{
    WDFDEVICE             dev = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PMAGI_WIFI_DEVICE_CTX devCtx = MagiWifiGetDeviceCtx(dev);
    KIRQL                 oldIrql;
    ULONG                 targetTransId = 0u;
    BOOLEAN               shouldStop = FALSE;

    if (!devCtx) {
        return;
    }
    KeAcquireSpinLock(&devCtx->StateLock, &oldIrql);
    if (devCtx->ScanActive) {
        targetTransId                 = devCtx->ScanTransId;
        devCtx->StopScanTargetTransId = targetTransId;
        shouldStop                    = TRUE;
    }
    KeReleaseSpinLock(&devCtx->StateLock, oldIrql);

    if (!shouldStop) {
        return;
    }
    MAGI_LOG("scan timeout fallback fired trans=%u", targetTransId);
    /* Send SKW_CMD_STOP_SCAN and complete scan on PASSIVE_LEVEL workitem, never at DISPATCH_LEVEL. */
    if (devCtx->StopScanWorkItem &&
        InterlockedCompareExchange(&devCtx->HardwareReady, 1, 1) != 0) {
        WdfWorkItemEnqueue(devCtx->StopScanWorkItem);
    } else {
        MagiWifiCompleteScanForTrans(devCtx, targetTransId, TRUE, NDIS_STATUS_SUCCESS);
    }
}

static VOID MagiWifiHandleFwEvent(
    _In_ PMAGI_WIFI_DEVICE_CTX DevCtx,
    _In_ const skw_msg_parsed_t * Msg)
{
    if (!DevCtx || !Msg) {
        return;
    }

    switch (Msg->id) {
        case SKW_EVT_SCAN_REPORT:
        {
            skw_scan_report_t      rep;
            magiwifi_beacon_info_t beacon;
            magiwifi_tlv_writer_t  w;
            LARGE_INTEGER          sysTime;
            UCHAR                  ch;
            USHORT                 portId;
            BOOLEAN                scanActive;
            KIRQL                  oldIrql;

            if (!DevCtx->Scratch) {
                break;
            }
            if (!skw_decode_scan_report(Msg->payload, Msg->payload_len, &rep)) {
                break;
            }
            if (!magiwifi_parse_beacon_frame(rep.frame, rep.frame_len, &beacon)) {
                break;
            }

            ch = (rep.channel == 0u && beacon.has_ds_channel) ? beacon.ds_channel : rep.channel;
            KeQuerySystemTimePrecise(&sysTime);
            MagiWifiCacheBss(DevCtx, &beacon, ch, rep.band, rep.rssi_dbm, (ULONGLONG)sysTime.QuadPart);

            KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
            scanActive = DevCtx->ScanActive;
            portId     = DevCtx->ScanActive ? DevCtx->ScanPortId : DevCtx->ActivePortId;
            if (scanActive) {
                DevCtx->ScanReportCount++;
            }
            KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);

            magiwifi_tlv_writer_init(&w, DevCtx->Scratch->BeaconTlvBuf, sizeof(DevCtx->Scratch->BeaconTlvBuf));
            if (magiwifi_build_wdi_bss_entry_tlv(
                    &w,
                    &beacon,
                    ch,
                    rep.band,
                    (int32_t)rep.rssi_dbm,
                    (uint64_t)sysTime.QuadPart)) {
                MagiWifiSendIndication(
                    DevCtx,
                    WDI_INDICATION_BSS_ENTRY_LIST,
                    portId,
                    WDI_TRANSACTION_ID_UNSOLICIT,
                    NDIS_STATUS_SUCCESS,
                    DevCtx->Scratch->BeaconTlvBuf,
                    (ULONG)w.len);
            }
            break;
        }

        case SKW_EVT_NORMAL_SCAN_CMPL:
            MagiWifiCompleteScan(DevCtx, NDIS_STATUS_SUCCESS);
            break;

        case SKW_EVT_RX_MGMT:
        {
            skw_rx_mgmt_t mgmt;
            if (!DevCtx->Scratch) {
                break;
            }
            if (!skw_decode_rx_mgmt(Msg->payload, Msg->payload_len, &mgmt)) {
                break;
            }
            if (mgmt.frame_len >= 30u) {
                USHORT fc      = magiwifi_rd16_le(mgmt.frame);
                UCHAR  ftype   = (UCHAR)((fc >> 2) & 0x03u);
                UCHAR  subtype = (UCHAR)((fc >> 4) & 0x0Fu);
                if (ftype == 0u && subtype == 0x0Bu) {
                    /* 802.11 Authentication Response (body: +24 algo, +26 seq, +28 status). */
                    KIRQL   oldIrql;
                    USHORT  authSeq    = magiwifi_rd16_le(mgmt.frame + 26u);
                    USHORT  statusCode = magiwifi_rd16_le(mgmt.frame + 28u);
                    SIZE_T  copyLen    = (mgmt.frame_len <= sizeof(DevCtx->Scratch->AuthRespFrame))
                                             ? mgmt.frame_len
                                             : sizeof(DevCtx->Scratch->AuthRespFrame);
                    BOOLEAN matched = FALSE;

                    if (authSeq >= 2u) {
                        KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
                        if (DevCtx->Connecting &&
                            !DevCtx->AuthRespReceived &&
                            RtlEqualMemory(mgmt.frame + 16u, DevCtx->ConnectingBssid, 6u)) {
                            DevCtx->AuthRespStatusCode = statusCode;
                            DevCtx->AuthRespLen        = (USHORT)copyLen;
                            RtlCopyMemory(DevCtx->Scratch->AuthRespFrame, mgmt.frame, copyLen);
                            DevCtx->AuthRespReceived   = TRUE;
                            KeSetEvent(&DevCtx->AuthRespEvent, IO_NO_INCREMENT, FALSE);
                            matched = TRUE;
                        }
                        KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);
                        if (matched) {
                            MAGI_LOG("rx auth_resp seq=%u status=%u len=%u", authSeq, statusCode, mgmt.frame_len);
                        }
                    }
                } else if (ftype == 0u && (subtype == 0x01u || subtype == 0x03u)) {
                    /* 802.11 AssocResp (0x01) or ReassocResp (0x03). */
                    KIRQL   oldIrql;
                    USHORT  statusCode = magiwifi_rd16_le(mgmt.frame + 26u);
                    SIZE_T  copyLen = (mgmt.frame_len <= sizeof(DevCtx->Scratch->AssocRespFrame))
                                          ? mgmt.frame_len
                                          : sizeof(DevCtx->Scratch->AssocRespFrame);
                    BOOLEAN matched = FALSE;

                    KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
                    if (DevCtx->Connecting &&
                        RtlEqualMemory(mgmt.frame + 16u, DevCtx->ConnectingBssid, 6u)) {
                        DevCtx->AssocRespStatusCode = statusCode;
                        DevCtx->AssocRespLen        = (USHORT)copyLen;
                        RtlCopyMemory(DevCtx->Scratch->AssocRespFrame, mgmt.frame, copyLen);
                        DevCtx->AssocRespReceived   = TRUE;
                        /* Signal event while holding StateLock to prevent race with clear/waiter. */
                        KeSetEvent(&DevCtx->AssocRespEvent, IO_NO_INCREMENT, FALSE);
                        matched = TRUE;
                    }
                    KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);
                    if (matched) {
                        MAGI_LOG("rx assoc_resp subtype=%u status=%u len=%u", subtype, statusCode, mgmt.frame_len);
                    }
                }
            }
            break;
        }

        case SKW_EVT_DISCONNECT:
        {
            skw_disconnect_evt_t  disc;
            KIRQL                 oldIrql;
            BOOLEAN               wasConn;
            USHORT                portId;
            UCHAR                 connBssid[6];
            BOOLEAN               discBssidZero;
            BOOLEAN               wokeConnect = FALSE;
            BOOLEAN               deferred = FALSE;
            BOOLEAN               emitDisassocNow = FALSE;

            if (!skw_decode_disconnect_evt(Msg->payload, Msg->payload_len, &disc)) {
                break;
            }
            discBssidZero = MagiWifiIsZeroMac(disc.bssid);

            wasConn = FALSE;
            portId  = 0u;
            RtlZeroMemory(connBssid, sizeof(connBssid));

            KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
            if (DevCtx->Connected &&
                (discBssidZero || RtlEqualMemory(disc.bssid, DevCtx->ConnectedBssid, 6u))) {
                wasConn                      = TRUE;
                portId                       = DevCtx->ConnectedPortId;
                RtlCopyMemory(connBssid, DevCtx->ConnectedBssid, 6u);
                DevCtx->Connected            = FALSE;
                DevCtx->PairwiseKeyInstalled = FALSE;
            }

            if (DevCtx->Connecting &&
                DevCtx->ConnectingTargetReady &&
                (discBssidZero || RtlEqualMemory(disc.bssid, DevCtx->ConnectingBssid, 6u))) {
                DevCtx->ConnectDisconnected     = TRUE;
                DevCtx->ConnectDisconnectReason = (disc.reason_code != 0u) ? disc.reason_code : 1u;
                KeSetEvent(&DevCtx->AuthRespEvent, IO_NO_INCREMENT, FALSE);
                KeSetEvent(&DevCtx->AssocRespEvent, IO_NO_INCREMENT, FALSE);
                wokeConnect = TRUE;
            }
            if (wasConn) {
                if (DevCtx->ConnectIndicating) {
                    /*
                     * Connect indications are in flight: halt TX immediately (Connected = FALSE above)
                     * and defer LinkState(FALSE) + WDI_INDICATION_DISASSOCIATION until strictly after
                     * WDI_INDICATION_CONNECT_COMPLETE / ROAM_COMPLETE completes.
                     */
                    DevCtx->DeferredDisassocPending = TRUE;
                    RtlCopyMemory(DevCtx->DeferredDisassocBssid, connBssid, 6u);
                    deferred = TRUE;
                } else {
                    emitDisassocNow = TRUE;
                }
            }
            KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);

            MAGI_LOG("evt disconnect reason=%u was_conn=%u woke_conn=%u deferred=%u",
                     disc.reason_code,
                     wasConn ? 1u : 0u,
                     wokeConnect ? 1u : 0u,
                     deferred ? 1u : 0u);
            if (emitDisassocNow) {
                MagiWifiUpdateLinkState(DevCtx, FALSE);
                MagiWifiSendDisassocIndication(
                    DevCtx,
                    portId,
                    connBssid,
                    WDI_ASSOC_STATUS_PEER_DEAUTHENTICATED);
            }
            break;
        }

        case SKW_EVT_CREDIT_UPDATE:
            /* Credit accounting notification; TX pacing handled by magisdio queue. */
            break;

        default:
            break;
    }
}

/* ==================== SDIO Port RX Callback (Ports 6/7/8) ==================== */

static VOID MagiWifiSdioRxCallback(
    _In_opt_ PVOID ClientContext,
    _In_ UCHAR Port,
    _In_reads_bytes_(Length) const UCHAR * Data,
    _In_ ULONG Length)
{
    PMAGI_WIFI_DEVICE_CTX devCtx = (PMAGI_WIFI_DEVICE_CTX)ClientContext;
    BOOLEAN               hwReady;
    BOOLEAN               bringUpActive;

    if (!devCtx || !Data || Length == 0u) {
        return;
    }
    hwReady       = (InterlockedCompareExchange(&devCtx->HardwareReady, 1, 1) != 0) ? TRUE : FALSE;
    bringUpActive = (!hwReady && InterlockedCompareExchange(&devCtx->BringUpActive, 1, 1) != 0) ? TRUE : FALSE;
    if (!hwReady && !bringUpActive) {
        return;
    }

    if (Port == MAGI_SDIO_PORT_WIFI_CMD) {
        skw_msg_parsed_t msg;

        /* Port 6 RX from CP always carries a 12-byte CP prefix before skw_msg. */
        if (Length <= SKW_CMD_RX_CP_PREFIX_BYTES) {
            return;
        }
        if (!skw_parse_cmd_rx(Data, Length, true, &msg)) {
            return;
        }

        if (msg.msg_type == SKW_MSG_TYPE_CMD_ACK) {
            KIRQL oldIrql;

            KeAcquireSpinLock(&devCtx->AckLock, &oldIrql);
            if (devCtx->AckPending &&
                devCtx->PendingCmdId == msg.id &&
                devCtx->PendingSeq == msg.seq) {
                USHORT copyLen = msg.payload_len;
                if (copyLen > sizeof(devCtx->AckPayload)) {
                    copyLen = sizeof(devCtx->AckPayload);
                }
                devCtx->AckStatus     = msg.ack_status;
                devCtx->AckPayloadLen = copyLen;
                if (copyLen > 0u && msg.payload) {
                    RtlCopyMemory(devCtx->AckPayload, msg.payload, copyLen);
                }
                devCtx->AckReceived = TRUE;
                devCtx->AckPending  = FALSE;
                /* Signal AckEvent while holding AckLock to close race with next command. */
                KeSetEvent(&devCtx->AckEvent, IO_NO_INCREMENT, FALSE);
            }
            KeReleaseSpinLock(&devCtx->AckLock, oldIrql);
        } else if (hwReady && (msg.msg_type == SKW_MSG_TYPE_EVENT || msg.msg_type == SKW_MSG_TYPE_EVENT_LOCAL)) {
            MagiWifiHandleFwEvent(devCtx, &msg);
        }
        return;
    }

    if (!hwReady) {
        return;
    }

    if (Port == MAGI_SDIO_PORT_WIFI_DATA0 || Port == MAGI_SDIO_PORT_WIFI_DATA1) {
        const uint8_t *        ethPtr = NULL;
        size_t                 ethLen = 0u;
        skw_rx_unwrap_status_t uSt;
        KIRQL                  oldIrql;
        NETPACKETQUEUE         rxQ = NULL;
        BOOLEAN                rundownAcquired = FALSE;

        uSt = skw_rx_unwrap_eth_frame(Data, Length, &ethPtr, &ethLen);
        if (uSt == SKW_RX_UNWRAP_CREDIT_OR_SPECIAL) {
            InterlockedIncrement64((volatile LONG64 *)&devCtx->RxCreditSkipped);
            return;
        }
        if (uSt != SKW_RX_UNWRAP_OK || !ethPtr || ethLen > MAGI_WIFI_RX_SLOT_BYTES) {
            InterlockedIncrement64((volatile LONG64 *)&devCtx->RxDropped);
            return;
        }

        KeAcquireSpinLock(&devCtx->RxRingLock, &oldIrql);
        if (devCtx->RxRing && devCtx->RxRing->Count < MAGI_WIFI_RX_RING_SLOTS) {
            MAGI_RX_FRAME_SLOT * slot = &devCtx->RxRing->Slots[devCtx->RxRing->Tail];
            slot->Length = (ULONG)ethLen;
            RtlCopyMemory(slot->Data, ethPtr, ethLen);
            devCtx->RxRing->Tail = (devCtx->RxRing->Tail + 1u) % MAGI_WIFI_RX_RING_SLOTS;
            devCtx->RxRing->Count++;
            if (devCtx->RxQueue && devCtx->RxNotifyEnabled && !devCtx->RxQueueStopped) {
                if (ExAcquireRundownProtection(&devCtx->RxQueueRundown)) {
                    rxQ             = devCtx->RxQueue;
                    rundownAcquired = TRUE;
                }
            }
            InterlockedIncrement64((volatile LONG64 *)&devCtx->RxPackets);
        } else {
            InterlockedIncrement64((volatile LONG64 *)&devCtx->RxDropped);
        }
        KeReleaseSpinLock(&devCtx->RxRingLock, oldIrql);

        if (rundownAcquired) {
            NetRxQueueNotifyMoreReceivedPacketsAvailable(rxQ);
            ExReleaseRundownProtection(&devCtx->RxQueueRundown);
        }
    }
}

/* ==================== Firmware Bring-Up Sequence ==================== */

static NTSTATUS MagiWifiBringUpFirmware(_In_ PMAGI_WIFI_DEVICE_CTX DevCtx)
{
    UCHAR    cmdBuf[128];
    UCHAR    ackBuf[256];
    UCHAR    openMac[6];
    USHORT   ackStatus = 0u;
    USHORT   ackLen = 0u;
    USHORT   seq;
    SIZE_T   cmdLen;
    NTSTATUS st;
    KIRQL    oldIrql;

    if (!DevCtx->SdioDetected || !DevCtx->FirmwareLoaded) {
        MAGI_LOG("bus not ready (detected=%u fw=%u); deferring FW commands",
                 DevCtx->SdioDetected ? 1u : 0u,
                 DevCtx->FirmwareLoaded ? 1u : 0u);
        return STATUS_SUCCESS;
    }

    InterlockedExchange(&DevCtx->BringUpActive, 1);

    /* 1. CMD_SYN_VERSION (0x02) */
    seq    = MagiWifiAllocSeq(DevCtx);
    cmdLen = skw_encode_syn_version(cmdBuf, sizeof(cmdBuf), 0u, seq);
    if (cmdLen > 0u) {
        st = MagiWifiSendSkwCmdSyncEx(DevCtx, SKW_CMD_SYN_VERSION, cmdBuf, (ULONG)cmdLen, seq, TRUE,
                                      &ackStatus, NULL, 0u, NULL);
        MAGI_LOG("CMD_SYN_VERSION st=0x%x ack=%u", st, ackStatus);
    }

    /* 2. CMD_GET_INFO (0x01) -> read firmware MAC at +0x40 */
    seq    = MagiWifiAllocSeq(DevCtx);
    cmdLen = skw_encode_get_info(cmdBuf, sizeof(cmdBuf), 0u, seq, 0ULL);
    if (cmdLen > 0u) {
        st = MagiWifiSendSkwCmdSyncEx(DevCtx, SKW_CMD_GET_INFO, cmdBuf, (ULONG)cmdLen, seq, TRUE,
                                      &ackStatus, ackBuf, sizeof(ackBuf), &ackLen);
        if (NT_SUCCESS(st) && ackStatus == 0u) {
            UCHAR fwMac[6];
            if (skw_decode_get_info_ack(ackBuf, ackLen, fwMac)) {
                KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
                RtlCopyMemory(DevCtx->FwMac, fwMac, 6u);
                DevCtx->HasFwMac = TRUE;
                if (!DevCtx->PortCreated || !DevCtx->HasPortMac) {
                    RtlCopyMemory(DevCtx->MacAddr, fwMac, 6u);
                }
                KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);
                MAGI_LOG("CMD_GET_INFO mac=%02x:%02x:%02x:%02x:%02x:%02x",
                         fwMac[0], fwMac[1], fwMac[2], fwMac[3], fwMac[4], fwMac[5]);
            }
        } else {
            MAGI_LOG("CMD_GET_INFO st=0x%x ack=%u len=%u", st, ackStatus, ackLen);
        }
    }

    /* 3. CMD_OPEN_DEV (0x03) -> preserve active PortMac across D3->D0, else use FwMac / MacAddr */
    KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
    if (DevCtx->PortCreated && DevCtx->HasPortMac) {
        RtlCopyMemory(openMac, DevCtx->PortMac, 6u);
        RtlCopyMemory(DevCtx->MacAddr, DevCtx->PortMac, 6u);
    } else if (DevCtx->HasFwMac) {
        RtlCopyMemory(openMac, DevCtx->FwMac, 6u);
        RtlCopyMemory(DevCtx->MacAddr, DevCtx->FwMac, 6u);
    } else {
        RtlCopyMemory(openMac, DevCtx->MacAddr, 6u);
    }
    KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);

    seq    = MagiWifiAllocSeq(DevCtx);
    cmdLen = skw_encode_open_dev(cmdBuf, sizeof(cmdBuf), 0u, seq, SKW_DEV_MODE_STA, 0u, openMac);
    if (cmdLen == 0u) {
        InterlockedExchange(&DevCtx->BringUpActive, 0);
        return STATUS_INVALID_PARAMETER;
    }
    st = MagiWifiSendSkwCmdSyncEx(DevCtx, SKW_CMD_OPEN_DEV, cmdBuf, (ULONG)cmdLen, seq, TRUE,
                                  &ackStatus, NULL, 0u, NULL);
    InterlockedExchange(&DevCtx->BringUpActive, 0);
    MAGI_LOG("CMD_OPEN_DEV st=0x%x ack=%u", st, ackStatus);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    if (ackStatus != 0u) {
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    DevCtx->DevOpened = TRUE;
    return STATUS_SUCCESS;
}

/* ==================== WDI Command Handlers (PASSIVE_LEVEL) ==================== */

static BOOLEAN MagiWifiIsDfsChannel(_In_ UCHAR Channel)
{
    return (Channel >= 52u && Channel <= 144u) ? TRUE : FALSE;
}

static BOOLEAN MagiWifiIsSupportedChannel(_In_ UCHAR SkwBand, _In_ UCHAR Channel)
{
    ULONG i;
    if (SkwBand == SKW_BAND_2G) {
        for (i = 0u; i < RTL_NUMBER_OF(g_MagiChannels2G); i++) {
            if (g_MagiChannels2G[i].ChannelNumber == Channel) {
                return TRUE;
            }
        }
    } else if (SkwBand == SKW_BAND_5G) {
        for (i = 0u; i < RTL_NUMBER_OF(g_MagiChannels5G); i++) {
            if (g_MagiChannels5G[i].ChannelNumber == Channel) {
                return TRUE;
            }
        }
    }
    return FALSE;
}

static VOID MagiWifiAddScanChannel(
    _Inout_updates_(MaxChannels) skw_scan_channel_t * Channels,
    _In_ ULONG MaxChannels,
    _Inout_ ULONG * NumCh,
    _In_ UCHAR SkwBand,
    _In_ UCHAR Channel)
{
    ULONG i;

    if (!MagiWifiIsSupportedChannel(SkwBand, Channel) || *NumCh >= MaxChannels) {
        return;
    }
    for (i = 0u; i < *NumCh; i++) {
        if (Channels[i].band == SkwBand && Channels[i].channel == Channel) {
            return;
        }
    }
    Channels[*NumCh].channel = Channel;
    Channels[*NumCh].band    = SkwBand;
    Channels[*NumCh].flags   = (SkwBand == SKW_BAND_5G && MagiWifiIsDfsChannel(Channel))
                                   ? SKW_SCAN_CH_FLAG_PASSIVE
                                   : 0u;
    (*NumCh)++;
}

static VOID MagiWifiParseBandChannelTlv(
    _In_reads_bytes_(ValLen) const UCHAR * Val,
    _In_ ULONG ValLen,
    _Inout_updates_(MaxChannels) skw_scan_channel_t * Channels,
    _In_ ULONG MaxChannels,
    _Inout_ ULONG * NumCh)
{
    uint32_t wdiBand = (UINT32)WDI_BAND_ID_UNKNOWN;
    uint8_t  parsedCh[48];
    size_t   parsedCount = 0u;
    bool     hasChList = false;
    UCHAR    skwBand;
    ULONG    i;

    if (!magiwifi_parse_wdi_band_channel_tlv(
            Val, ValLen, &wdiBand, parsedCh, RTL_NUMBER_OF(parsedCh), &parsedCount, &hasChList)) {
        return;
    }
    if (wdiBand != (UINT32)WDI_BAND_ID_2400 && wdiBand != (UINT32)WDI_BAND_ID_5000) {
        return;
    }

    skwBand = magiwifi_wdi_band_to_skw(wdiBand);
    if (hasChList) {
        for (i = 0u; i < (ULONG)parsedCount; i++) {
            MagiWifiAddScanChannel(Channels, MaxChannels, NumCh, skwBand, parsedCh[i]);
        }
    } else if (skwBand == SKW_BAND_2G) {
        for (i = 0u; i < RTL_NUMBER_OF(g_MagiChannels2G); i++) {
            MagiWifiAddScanChannel(Channels, MaxChannels, NumCh, SKW_BAND_2G, (UCHAR)g_MagiChannels2G[i].ChannelNumber);
        }
    } else if (skwBand == SKW_BAND_5G) {
        for (i = 0u; i < RTL_NUMBER_OF(g_MagiChannels5G); i++) {
            MagiWifiAddScanChannel(Channels, MaxChannels, NumCh, SKW_BAND_5G, (UCHAR)g_MagiChannels5G[i].ChannelNumber);
        }
    }
}

static VOID MagiWifiHandleScanTask(
    _In_ PMAGI_WIFI_DEVICE_CTX DevCtx,
    _In_ USHORT PortId,
    _In_ ULONG TransId,
    _In_reads_bytes_opt_(InTlvLen) const UCHAR * InTlv,
    _In_ ULONG InTlvLen)
{
    skw_scan_channel_t * channels;
    skw_scan_ssid_t *    ssids;
    UCHAR *              cmdBuf;
    ULONG                numCh = 0u;
    ULONG                numSsids = 0u;
    USHORT               seq;
    USHORT               ackStatus = 0u;
    SIZE_T               cmdLen;
    NTSTATUS             st;
    KIRQL                oldIrql;
    BOOLEAN              radioOn = TRUE;
    BOOLEAN              passiveOnly = FALSE;
    BOOLEAN              stillActive = FALSE;
    ULONG                i;

    UNREFERENCED_PARAMETER(PortId);

    if (!DevCtx || !DevCtx->Scratch) {
        MagiWifiCompleteScanForTrans(DevCtx, TransId, TRUE, NDIS_STATUS_FAILURE);
        return;
    }

    KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
    radioOn = (DevCtx->SoftwareRadioOn && DevCtx->HardwareRadioOn) ? TRUE : FALSE;
    KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);
    if (!radioOn) {
        MAGI_LOG("scan rejected: software/hardware radio is off");
        MagiWifiCompleteScanForTrans(DevCtx, TransId, TRUE, NDIS_STATUS_DOT11_POWER_STATE_INVALID);
        return;
    }

    channels = DevCtx->Scratch->ScanChTmp;
    ssids    = DevCtx->Scratch->ScanSsidTmp;
    cmdBuf   = DevCtx->Scratch->ScanCmdBuf;

    /* Parse optional WDI_TLV_SCAN_MODE (0x0006), SSID list, WDI_TLV_BAND_CHANNEL, and WDI_TLV_BAND_CHANNEL_LIST. */
    if (InTlv && InTlvLen > 0u) {
        magiwifi_tlv_reader_t r;
        magiwifi_tlv_view_t   tlv;
        magiwifi_tlv_reader_init(&r, InTlv, InTlvLen);
        while (magiwifi_tlv_next(&r, &tlv)) {
            if (tlv.type == MAGI_WDI_TLV_SCAN_MODE && tlv.length >= 5u) {
                /* Packed WDI_SCAN_MODE: +0 ScanRepeatCount (u8), +1 AllowedScanType (u32 LE). */
                UINT32 scanType = magiwifi_rd32_le(tlv.value + 1u);
                if (scanType == (UINT32)WDI_SCAN_TYPE_PASSIVE_ONLY) {
                    passiveOnly = TRUE;
                }
            } else if ((tlv.type == MAGI_WDI_TLV_SSID_LIST || tlv.type == MAGI_WDI_TLV_SSID) &&
                numSsids < RTL_NUMBER_OF(DevCtx->Scratch->ScanSsidTmp)) {
                if (tlv.type == MAGI_WDI_TLV_SSID && tlv.length <= 32u) {
                    RtlZeroMemory(&ssids[numSsids], sizeof(ssids[numSsids]));
                    if (tlv.length > 0u) {
                        RtlCopyMemory(ssids[numSsids].ssid, tlv.value, tlv.length);
                    }
                    ssids[numSsids].ssid_len = (UCHAR)tlv.length;
                    numSsids++;
                } else if (tlv.type == MAGI_WDI_TLV_SSID_LIST) {
                    magiwifi_tlv_reader_t sr;
                    magiwifi_tlv_view_t   stlv;
                    magiwifi_tlv_reader_init(&sr, tlv.value, tlv.length);
                    while (magiwifi_tlv_next(&sr, &stlv) && numSsids < RTL_NUMBER_OF(DevCtx->Scratch->ScanSsidTmp)) {
                        if (stlv.type == MAGI_WDI_TLV_SSID && stlv.length <= 32u) {
                            RtlZeroMemory(&ssids[numSsids], sizeof(ssids[numSsids]));
                            if (stlv.length > 0u) {
                                RtlCopyMemory(ssids[numSsids].ssid, stlv.value, stlv.length);
                            }
                            ssids[numSsids].ssid_len = (UCHAR)stlv.length;
                            numSsids++;
                        }
                    }
                }
            } else if (tlv.type == MAGI_WDI_TLV_BAND_CHANNEL) {
                MagiWifiParseBandChannelTlv(
                    tlv.value,
                    tlv.length,
                    channels,
                    RTL_NUMBER_OF(DevCtx->Scratch->ScanChTmp),
                    &numCh);
            } else if (tlv.type == MAGI_WDI_TLV_BAND_CHANNEL_LIST) {
                magiwifi_band_channel_entry_t entries[48];
                size_t                        entryCount = magiwifi_parse_wdi_band_channel_list_tlv(
                    tlv.value, tlv.length, entries, RTL_NUMBER_OF(entries));
                size_t                        ei;
                for (ei = 0u; ei < entryCount; ei++) {
                    if (entries[ei].wdi_band == (UINT32)WDI_BAND_ID_2400 ||
                        entries[ei].wdi_band == (UINT32)WDI_BAND_ID_5000) {
                        MagiWifiAddScanChannel(
                            channels,
                            RTL_NUMBER_OF(DevCtx->Scratch->ScanChTmp),
                            &numCh,
                            magiwifi_wdi_band_to_skw(entries[ei].wdi_band),
                            entries[ei].channel);
                    }
                }
            }
        }
    }

    /* Fall back to all supported 2.4 GHz + 5 GHz channels (DFS 52..144 marked passive). */
    if (numCh == 0u) {
        for (i = 0u; i < RTL_NUMBER_OF(g_MagiChannels2G); i++) {
            MagiWifiAddScanChannel(channels, RTL_NUMBER_OF(DevCtx->Scratch->ScanChTmp), &numCh,
                                   SKW_BAND_2G, (UCHAR)g_MagiChannels2G[i].ChannelNumber);
        }
        for (i = 0u; i < RTL_NUMBER_OF(g_MagiChannels5G); i++) {
            MagiWifiAddScanChannel(channels, RTL_NUMBER_OF(DevCtx->Scratch->ScanChTmp), &numCh,
                                   SKW_BAND_5G, (UCHAR)g_MagiChannels5G[i].ChannelNumber);
        }
    }

    /* Enforce passive-only mode when requested via WDI_TLV_SCAN_MODE. */
    if (passiveOnly) {
        for (i = 0u; i < numCh; i++) {
            channels[i].flags |= SKW_SCAN_CH_FLAG_PASSIVE;
        }
        numSsids = 0u;
    }

    /* ScanActive/ScanTransId/ScanPortId were published before WifiRequestComplete; check for early abort. */
    (VOID)KeWaitForSingleObject(&DevCtx->ScanCmdLock, Executive, KernelMode, FALSE, NULL);
    KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
    stillActive = (DevCtx->ScanActive && DevCtx->ScanTransId == TransId) ? TRUE : FALSE;
    KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);
    if (!stillActive) {
        KeReleaseMutex(&DevCtx->ScanCmdLock, FALSE);
        return;
    }

    if (InterlockedCompareExchange(&DevCtx->HardwareReady, 1, 1) == 0) {
        KeReleaseMutex(&DevCtx->ScanCmdLock, FALSE);
        MagiWifiCompleteScanForTrans(DevCtx, TransId, TRUE, NDIS_STATUS_SUCCESS);
        return;
    }

    seq    = MagiWifiAllocSeq(DevCtx);
    cmdLen = skw_encode_start_scan(cmdBuf, sizeof(DevCtx->Scratch->ScanCmdBuf), 0u, seq,
                                   channels, numCh,
                                   (numSsids > 0u) ? ssids : NULL, numSsids,
                                   NULL, 0u);
    MAGI_LOG("scan start ch=%u ssids=%u", numCh, numSsids);
    st = (cmdLen > 0u)
             ? MagiWifiSendSkwCmdSync(DevCtx, SKW_CMD_START_SCAN, cmdBuf, (ULONG)cmdLen, seq,
                                      &ackStatus, NULL, 0u, NULL)
             : STATUS_INVALID_PARAMETER;
    if (!NT_SUCCESS(st) || ackStatus != 0u) {
        KeReleaseMutex(&DevCtx->ScanCmdLock, FALSE);
        MAGI_LOG("CMD_START_SCAN failed st=0x%x ack=%u; completing scan cleanly", st, ackStatus);
        MagiWifiCompleteScanForTrans(DevCtx, TransId, TRUE, NDIS_STATUS_SUCCESS);
        return;
    }

    /*
     * Arm ScanTimer strictly after CMD_START_SCAN succeeds and under StateLock only if
     * this exact scan transaction is still active and hardware is still ready.
     */
    KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
    stillActive = (DevCtx->ScanActive && DevCtx->ScanTransId == TransId) ? TRUE : FALSE;
    if (stillActive && DevCtx->ScanTimer &&
        InterlockedCompareExchange(&DevCtx->HardwareReady, 1, 1) != 0) {
        (VOID)WdfTimerStart(DevCtx->ScanTimer, WDF_REL_TIMEOUT_IN_MS(MAGI_WIFI_SCAN_TIMEOUT_MS));
    }
    KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);

    /* If aborted while CMD_START_SCAN was in flight, stop firmware scan cleanly while holding ScanCmdLock. */
    if (!stillActive) {
        UCHAR  stopBuf[32];
        USHORT stopSeq = MagiWifiAllocSeq(DevCtx);
        SIZE_T stopLen = skw_encode_stop_scan(stopBuf, sizeof(stopBuf), 0u, stopSeq);
        if (stopLen > 0u) {
            (VOID)MagiWifiSendSkwCmdSync(
                DevCtx, SKW_CMD_STOP_SCAN, stopBuf, (ULONG)stopLen, stopSeq, NULL, NULL, 0u, NULL);
        }
    }
    KeReleaseMutex(&DevCtx->ScanCmdLock, FALSE);
}

typedef struct _MAGI_CONNECT_BSS_HINT {
    BOOLEAN       Valid;
    UCHAR         Bssid[6];
    BOOLEAN       HaveChannel;
    UCHAR         Channel;
    UCHAR         SkwBand;
    SHORT         RssiDbm;
    BOOLEAN       HavePmkid;
    UCHAR         Pmkid[16];
    const UCHAR * PerBssIes;
    USHORT        PerBssIeLen;
    const UCHAR * BeaconBody;
    USHORT        BeaconBodyLen;
} MAGI_CONNECT_BSS_HINT;

static VOID MagiWifiParseConnectBssEntry(
    _In_reads_bytes_(ValLen) const UCHAR * Val,
    _In_ ULONG ValLen,
    _Out_ MAGI_CONNECT_BSS_HINT * OutHint)
{
    magiwifi_tlv_reader_t br;
    magiwifi_tlv_view_t   btlv;

    RtlZeroMemory(OutHint, sizeof(*OutHint));
    OutHint->RssiDbm = -60;

    magiwifi_tlv_reader_init(&br, Val, ValLen);
    while (magiwifi_tlv_next(&br, &btlv)) {
        if (btlv.type == MAGI_WDI_TLV_BSSID && btlv.length >= 6u) {
            RtlCopyMemory(OutHint->Bssid, btlv.value, 6u);
            OutHint->Valid = TRUE;
        } else if (btlv.type == MAGI_WDI_TLV_BSS_ENTRY_CHANNEL_INFO && btlv.length >= 8u) {
            UINT32 ch   = magiwifi_rd32_le(btlv.value + 0u);
            UINT32 band = magiwifi_rd32_le(btlv.value + 4u);
            if (ch > 0u && ch <= 255u) {
                OutHint->Channel     = (UCHAR)ch;
                OutHint->SkwBand     = magiwifi_wdi_band_to_skw(band);
                OutHint->HaveChannel = TRUE;
            }
        } else if (btlv.type == MAGI_WDI_TLV_BSS_ENTRY_SIGNAL_INFO && btlv.length >= 4u) {
            OutHint->RssiDbm = (SHORT)(INT32)magiwifi_rd32_le(btlv.value);
        } else if (btlv.type == MAGI_WDI_TLV_PMKID && btlv.length >= 16u) {
            RtlCopyMemory(OutHint->Pmkid, btlv.value, 16u);
            OutHint->HavePmkid = TRUE;
        } else if ((btlv.type == MAGI_WDI_TLV_VENDOR_SPECIFIC_IE ||
                    btlv.type == MAGI_WDI_TLV_EXTRA_ASSOC_REQUEST_IES) &&
                   btlv.length > 0u) {
            OutHint->PerBssIes   = btlv.value;
            OutHint->PerBssIeLen = btlv.length;
        } else if ((btlv.type == MAGI_WDI_TLV_PROBE_RESPONSE_FRAME ||
                    btlv.type == MAGI_WDI_TLV_BEACON_FRAME) &&
                   btlv.length >= 12u) {
            OutHint->BeaconBody    = btlv.value;
            OutHint->BeaconBodyLen = btlv.length;
        }
    }
}

static VOID MagiWifiReadU32TlvList(
    _In_reads_bytes_(TlvLen) const UCHAR * Val,
    _In_ ULONG TlvLen,
    _Inout_updates_(MaxCount) uint32_t * OutList,
    _In_ SIZE_T MaxCount,
    _Inout_ SIZE_T * OutCount)
{
    ULONG off;

    for (off = 0u; off + 4u <= TlvLen && *OutCount < MaxCount; off += 4u) {
        OutList[*OutCount] = magiwifi_rd32_le(Val + off);
        (*OutCount)++;
    }
}

static VOID MagiWifiHandleConnectTask(
    _In_ PMAGI_WIFI_DEVICE_CTX DevCtx,
    _In_ UINT16 MessageId,
    _In_ USHORT PortId,
    _In_ ULONG TransId,
    _In_reads_bytes_opt_(InTlvLen) const UCHAR * InTlv,
    _In_ ULONG InTlvLen)
{
    UCHAR                  targetSsid[32];
    UCHAR                  targetSsidLen = 0u;
    uint32_t               authList[MAGI_SEC_MAX_SUITES];
    SIZE_T                 authCount = 0u;
    uint32_t               ucList[MAGI_SEC_MAX_SUITES];
    SIZE_T                 ucCount = 0u;
    uint32_t               mcList[MAGI_SEC_MAX_SUITES];
    SIZE_T                 mcCount = 0u;
    UINT32                 authAlgo = (UINT32)WDI_AUTH_ALGO_80211_OPEN;
    UCHAR                  akmSuite = 0u;
    UINT32                 ucCipher = (UINT32)WDI_CIPHER_ALGO_NONE;
    UINT32                 mcCipher = (UINT32)WDI_CIPHER_ALGO_NONE;
    UINT32                 mgmtCipher = (UINT32)WDI_CIPHER_ALGO_NONE;
    BOOLEAN                mfpEnabled = FALSE;
    BOOLEAN                useMfp = FALSE;
    BOOLEAN                mfpRequired = FALSE;
    const UCHAR *          extraAssocIes = NULL;
    USHORT                 extraAssocIeLen = 0u;
    MAGI_CONNECT_BSS_HINT  chosenHint;
    MAGI_BSS_CACHE_ENTRY * bss;
    BOOLEAN                haveBss = FALSE;
    UCHAR *                cmdBuf;
    UCHAR                  ackBuf[32];
    USHORT                 ackStatus = 0u;
    USHORT                 ackLen = 0u;
    USHORT                 seq;
    SIZE_T                 cmdLen;
    NTSTATUS               st;
    BOOLEAN                joined = FALSE;
    skw_join_ack_t         joinAck;
    BOOLEAN                assocOk = FALSE;
    BOOLEAN                wasConnected = FALSE;
    BOOLEAN                clearedOldConn = FALSE;
    BOOLEAN                connectDisconnected = FALSE;
    BOOLEAN                radioOn = TRUE;
    BOOLEAN                abortedEarly = FALSE;
    USHORT                 prevConnPortId = PortId;
    UCHAR                  prevBssid[6];
    SIZE_T                 assocIesLen = 0u;
    SIZE_T                 assocReqBodyLen = 0u;
    UINT32                 peerStatusCode = 0u;
    WDI_ASSOC_STATUS       wdiAssocStatus = WDI_ASSOC_STATUS_FAILURE;
    NDIS_STATUS            connectFailStatus = NDIS_STATUS_FAILURE;
    BOOLEAN                isRoam = (MessageId == WDI_TASK_ROAM) ? TRUE : FALSE;

    if (!DevCtx || !DevCtx->Scratch) {
        if (DevCtx) {
            KIRQL oldIrql;
            KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
            DevCtx->Connecting            = FALSE;
            DevCtx->ConnectingTargetReady = FALSE;
            KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);
        }
        MagiWifiSendIndication(
            DevCtx,
            isRoam ? WDI_INDICATION_ROAM_COMPLETE : WDI_INDICATION_CONNECT_COMPLETE,
            PortId,
            TransId,
            NDIS_STATUS_FAILURE,
            NULL,
            0u);
        return;
    }

    bss    = &DevCtx->Scratch->ConnectBssTmp;
    cmdBuf = DevCtx->Scratch->ConnectCmdBuf;
    RtlZeroMemory(targetSsid, sizeof(targetSsid));
    RtlZeroMemory(prevBssid, sizeof(prevBssid));
    RtlZeroMemory(&chosenHint, sizeof(chosenHint));
    RtlZeroMemory(&joinAck, sizeof(joinAck));
    RtlZeroMemory(bss, sizeof(*bss));

    /*
     * Iterate top-level WDI_TASK_CONNECT / WDI_TASK_ROAM TLVs:
     *   - Descend into WDI_TLV_CONNECT_PARAMETERS (0x0033) for SSID/auth/cipher/extra IEs.
     *   - Separately descend into top-level sibling WDI_TLV_CONNECT_BSS_ENTRY (0x0034)
     *     containers for BSSID, channel/band, PMKID, per-BSS extra IEs, and beacon body.
     */
    if (InTlv && InTlvLen > 0u) {
        magiwifi_tlv_reader_t topR;
        magiwifi_tlv_view_t   topTlv;

        magiwifi_tlv_reader_init(&topR, InTlv, InTlvLen);
        while (magiwifi_tlv_next(&topR, &topTlv)) {
            if (topTlv.type == MAGI_WDI_TLV_CONNECT_PARAMETERS) {
                magiwifi_tlv_reader_t cpR;
                magiwifi_tlv_view_t   cpTlv;
                magiwifi_tlv_reader_init(&cpR, topTlv.value, topTlv.length);
                while (magiwifi_tlv_next(&cpR, &cpTlv)) {
                    if (cpTlv.type == MAGI_WDI_TLV_SSID && cpTlv.length > 0u && cpTlv.length <= 32u) {
                        RtlCopyMemory(targetSsid, cpTlv.value, cpTlv.length);
                        targetSsidLen = (UCHAR)cpTlv.length;
                    } else if (cpTlv.type == MAGI_WDI_TLV_AUTH_ALGO_LIST && cpTlv.length >= 4u) {
                        MagiWifiReadU32TlvList(cpTlv.value, cpTlv.length, authList, MAGI_SEC_MAX_SUITES, &authCount);
                    } else if (cpTlv.type == MAGI_WDI_TLV_UNICAST_CIPHER_ALGO_LIST && cpTlv.length >= 4u) {
                        MagiWifiReadU32TlvList(cpTlv.value, cpTlv.length, ucList, MAGI_SEC_MAX_SUITES, &ucCount);
                    } else if (cpTlv.type == MAGI_WDI_TLV_MULTICAST_CIPHER_ALGO_LIST && cpTlv.length >= 4u) {
                        MagiWifiReadU32TlvList(cpTlv.value, cpTlv.length, mcList, MAGI_SEC_MAX_SUITES, &mcCount);
                    } else if (cpTlv.type == MAGI_WDI_TLV_CONNECTION_SETTINGS && cpTlv.length >= 4u) {
                        /* WDI_CONNECTION_SETTINGS byte +3 = BOOLEAN MFPEnabled. */
                        mfpEnabled = (cpTlv.value[3u] != 0u) ? TRUE : FALSE;
                    } else if (cpTlv.type == MAGI_WDI_TLV_EXTRA_ASSOC_REQUEST_IES && cpTlv.length > 0u) {
                        extraAssocIes   = cpTlv.value;
                        extraAssocIeLen = cpTlv.length;
                    } else if (cpTlv.type == MAGI_WDI_TLV_BSSID && cpTlv.length >= 6u && !chosenHint.Valid) {
                        RtlCopyMemory(chosenHint.Bssid, cpTlv.value, 6u);
                        chosenHint.Valid = TRUE;
                    } else if (cpTlv.type == MAGI_WDI_TLV_CONNECT_BSS_ENTRY && !chosenHint.Valid) {
                        MagiWifiParseConnectBssEntry(cpTlv.value, cpTlv.length, &chosenHint);
                    }
                }
            } else if (topTlv.type == MAGI_WDI_TLV_CONNECT_BSS_ENTRY) {
                MAGI_CONNECT_BSS_HINT cand;
                MagiWifiParseConnectBssEntry(topTlv.value, topTlv.length, &cand);
                if (cand.Valid) {
                    if (!haveBss && MagiWifiFindCachedBss(DevCtx, TRUE, cand.Bssid, NULL, 0u, bss)) {
                        chosenHint = cand;
                        haveBss    = TRUE;
                    } else if (!chosenHint.Valid) {
                        chosenHint = cand;
                    }
                }
            } else if (topTlv.type == MAGI_WDI_TLV_SSID && topTlv.length > 0u && topTlv.length <= 32u) {
                RtlCopyMemory(targetSsid, topTlv.value, topTlv.length);
                targetSsidLen = (UCHAR)topTlv.length;
            } else if (topTlv.type == MAGI_WDI_TLV_BSSID && topTlv.length >= 6u && !chosenHint.Valid) {
                RtlCopyMemory(chosenHint.Bssid, topTlv.value, 6u);
                chosenHint.Valid = TRUE;
            } else if (topTlv.type == MAGI_WDI_TLV_AUTH_ALGO_LIST && topTlv.length >= 4u) {
                MagiWifiReadU32TlvList(topTlv.value, topTlv.length, authList, MAGI_SEC_MAX_SUITES, &authCount);
            } else if (topTlv.type == MAGI_WDI_TLV_UNICAST_CIPHER_ALGO_LIST && topTlv.length >= 4u) {
                MagiWifiReadU32TlvList(topTlv.value, topTlv.length, ucList, MAGI_SEC_MAX_SUITES, &ucCount);
            } else if (topTlv.type == MAGI_WDI_TLV_MULTICAST_CIPHER_ALGO_LIST && topTlv.length >= 4u) {
                MagiWifiReadU32TlvList(topTlv.value, topTlv.length, mcList, MAGI_SEC_MAX_SUITES, &mcCount);
            } else if (topTlv.type == MAGI_WDI_TLV_CONNECTION_SETTINGS && topTlv.length >= 4u) {
                mfpEnabled = (topTlv.value[3u] != 0u) ? TRUE : FALSE;
            } else if (topTlv.type == MAGI_WDI_TLV_EXTRA_ASSOC_REQUEST_IES && topTlv.length > 0u) {
                extraAssocIes   = topTlv.value;
                extraAssocIeLen = topTlv.length;
            }
        }
    }

    if (authCount > 0u) {
        authAlgo = authList[0];
    }
    if (ucCount > 0u) {
        ucCipher = ucList[0];
    }
    if (mcCount > 0u) {
        mcCipher = mcList[0];
    }

    {
        KIRQL oldIrql;
        KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
        radioOn = (DevCtx->SoftwareRadioOn && DevCtx->HardwareRadioOn) ? TRUE : FALSE;
        KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);
    }
    if (!radioOn) {
        MAGI_LOG("connect rejected: software/hardware radio is off");
        wdiAssocStatus    = WDI_ASSOC_STATUS_RADIO_OFF;
        connectFailStatus = NDIS_STATUS_DOT11_POWER_STATE_INVALID;
        goto indicate_result;
    }

    if (!haveBss) {
        haveBss = MagiWifiFindCachedBss(
            DevCtx,
            chosenHint.Valid,
            chosenHint.Valid ? chosenHint.Bssid : NULL,
            targetSsid,
            targetSsidLen,
            bss);
    }
    if (!haveBss && chosenHint.Valid && !MagiWifiIsZeroMac(chosenHint.Bssid)) {
        RtlCopyMemory(bss->Bssid, chosenHint.Bssid, 6u);
        bss->Channel        = chosenHint.HaveChannel ? chosenHint.Channel : 1u;
        bss->SkwBand        = chosenHint.HaveChannel ? chosenHint.SkwBand : SKW_BAND_2G;
        bss->BeaconInterval = 100u;
        bss->Capability     = 0x0411u;
        bss->RssiDbm        = chosenHint.RssiDbm;
        if (targetSsidLen > 0u) {
            RtlCopyMemory(bss->Ssid, targetSsid, targetSsidLen);
            bss->SsidLen = targetSsidLen;
        }
        haveBss = TRUE;
    }

    if (!haveBss) {
        MAGI_LOG("connect: no matching BSS in cache");
        wdiAssocStatus = WDI_ASSOC_STATUS_UNREACHABLE;
        goto indicate_result;
    }

    /* Enrich BSS entry with channel/band/beacon body provided in WDI_TLV_CONNECT_BSS_ENTRY. */
    if (chosenHint.Valid && RtlEqualMemory(chosenHint.Bssid, bss->Bssid, 6u)) {
        if (bss->Channel == 0u && chosenHint.HaveChannel) {
            bss->Channel = chosenHint.Channel;
            bss->SkwBand = chosenHint.SkwBand;
        }
        if (bss->BeaconBodyLen < 12u && chosenHint.BeaconBody && chosenHint.BeaconBodyLen >= 12u) {
            SIZE_T copyLen = magiwifi_clamp_beacon_body_ie_boundary(
                chosenHint.BeaconBody, chosenHint.BeaconBodyLen, MAGI_WIFI_MAX_BEACON_BODY_BYTES);
            if (copyLen >= 12u) {
                RtlCopyMemory(bss->BeaconBody, chosenHint.BeaconBody, copyLen);
                bss->BeaconBodyLen  = (USHORT)copyLen;
                bss->BeaconInterval = magiwifi_rd16_le(bss->BeaconBody + 8u);
                if (bss->BeaconInterval == 0u) {
                    bss->BeaconInterval = 100u;
                }
                bss->Capability = magiwifi_rd16_le(bss->BeaconBody + 10u);
            }
        }
    }

    /* Intersect WDI auth/cipher lists with target AP Beacon/ProbeResp RSN/WPA IEs and negotiate MFP. */
    {
        magiwifi_sec_ie_info_t   apSec;
        magiwifi_sec_selection_t secSel;
        BOOLEAN                  haveApSec = FALSE;

        if (bss->BeaconBodyLen > 12u) {
            haveApSec = magiwifi_parse_sec_ies(
                bss->BeaconBody + 12u, (size_t)(bss->BeaconBodyLen - 12u), &apSec) ? TRUE : FALSE;
        }
        magiwifi_select_security_suites(
            authList, authCount,
            ucList, ucCount,
            mcList, mcCount,
            haveApSec ? &apSec : NULL,
            mfpEnabled ? true : false,
            &secSel);
        if (secSel.mfp_mismatch) {
            MAGI_LOG("connect rejected: AP/auth requires MFP but ConnectionSettings.MFPEnabled=0");
            wdiAssocStatus = WDI_ASSOC_STATUS_FAILURE;
            goto indicate_result;
        }
        authAlgo    = secSel.auth_algo;
        akmSuite    = secSel.akm_suite;
        ucCipher    = secSel.uc_cipher;
        mcCipher    = secSel.mc_cipher;
        mgmtCipher  = secSel.mgmt_cipher;
        useMfp      = secSel.use_mfp ? TRUE : FALSE;
        mfpRequired = secSel.mfp_required ? TRUE : FALSE;

        /* Restrict MulticastMgmtCipherAlgorithm to algorithms advertised in g_MagiMulticastMgmtAlgos. */
        if (useMfp &&
            mgmtCipher != (UINT32)WDI_CIPHER_ALGO_BIP &&
            mgmtCipher != (UINT32)WDI_CIPHER_ALGO_BIP_GMAC_256) {
            if (!mfpRequired) {
                useMfp     = FALSE;
                mgmtCipher = (UINT32)WDI_CIPHER_ALGO_NONE;
            } else {
                mgmtCipher = (UINT32)WDI_CIPHER_ALGO_BIP;
            }
        }
    }

    {
        KIRQL oldIrql;
        KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
        /* Connecting/ConnectTransId/ConnectPortId/TaskCancelEvent were initialized before WifiRequestComplete. */
        RtlCopyMemory(DevCtx->ConnectingBssid, bss->Bssid, 6u);
        abortedEarly   = DevCtx->ConnectAborted;
        wasConnected   = DevCtx->Connected;
        prevConnPortId = DevCtx->ConnectedPortId;
        RtlCopyMemory(prevBssid, DevCtx->ConnectedBssid, 6u);
        KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);
    }

    if (abortedEarly ||
        KeReadStateEvent(&DevCtx->TaskCancelEvent) != 0 ||
        KeReadStateEvent(&DevCtx->TeardownEvent) != 0) {
        wdiAssocStatus = WDI_ASSOC_STATUS_ABORTED;
        goto indicate_result;
    }

    MAGI_LOG("connect bssid=%02x:%02x:%02x:%02x:%02x:%02x ch=%u band=%u auth=%u uc=%u mc=%u mfp=%u",
             bss->Bssid[0], bss->Bssid[1], bss->Bssid[2],
             bss->Bssid[3], bss->Bssid[4], bss->Bssid[5],
             bss->Channel, bss->SkwBand, authAlgo, ucCipher, mcCipher, useMfp ? 1u : 0u);

    /* Build combined AssocReq IEs: RSN/WPA IE (when needed) + extraAssocIes + perBssIes. */
    {
        UCHAR * assocIesBuf = DevCtx->Scratch->AssocIesBuf;
        SIZE_T  cap         = sizeof(DevCtx->Scratch->AssocIesBuf);
        UCHAR   secIe[64];
        SIZE_T  secIeLen = 0u;
        BOOLEAN wantRsn  = (authAlgo == (UINT32)WDI_AUTH_ALGO_RSNA ||
                            authAlgo == (UINT32)WDI_AUTH_ALGO_RSNA_PSK ||
                            authAlgo == (UINT32)WDI_AUTH_ALGO_WPA3_SAE ||
                            authAlgo == (UINT32)WDI_AUTH_ALGO_OWE ||
                            authAlgo == (UINT32)WDI_AUTH_ALGO_WPA3_ENT ||
                            authAlgo == (UINT32)WDI_AUTH_ALGO_WPA3_ENT_192) ? TRUE : FALSE;
        BOOLEAN alreadyHasSec = FALSE;

        if (extraAssocIes && extraAssocIeLen > 0u &&
            magiwifi_ies_have_security_ie(extraAssocIes, extraAssocIeLen, wantRsn ? true : false)) {
            alreadyHasSec = TRUE;
        }
        if (!alreadyHasSec && chosenHint.PerBssIes && chosenHint.PerBssIeLen > 0u &&
            magiwifi_ies_have_security_ie(chosenHint.PerBssIes, chosenHint.PerBssIeLen, wantRsn ? true : false)) {
            alreadyHasSec = TRUE;
        }
        if (!alreadyHasSec) {
            secIeLen = magiwifi_build_security_ie_ex(
                secIe,
                sizeof(secIe),
                authAlgo,
                akmSuite,
                ucCipher,
                mcCipher,
                mgmtCipher,
                useMfp ? true : false,
                mfpRequired ? true : false,
                chosenHint.HavePmkid ? chosenHint.Pmkid : NULL,
                chosenHint.HavePmkid ? 16u : 0u);
        }
        if (secIeLen > 0u && secIeLen <= cap) {
            RtlCopyMemory(assocIesBuf, secIe, secIeLen);
            assocIesLen = secIeLen;
        }
        if (extraAssocIes && extraAssocIeLen > 0u && extraAssocIeLen <= cap - assocIesLen) {
            RtlCopyMemory(assocIesBuf + assocIesLen, extraAssocIes, extraAssocIeLen);
            assocIesLen += extraAssocIeLen;
        }
        if (chosenHint.PerBssIes && chosenHint.PerBssIeLen > 0u &&
            chosenHint.PerBssIeLen <= cap - assocIesLen) {
            RtlCopyMemory(assocIesBuf + assocIesLen, chosenHint.PerBssIes, chosenHint.PerBssIeLen);
            assocIesLen += chosenHint.PerBssIeLen;
        }

        /* Keep MulticastMgmtCipherAlgorithm consistent if caller supplied an RSN IE directly. */
        if (alreadyHasSec && wantRsn && assocIesLen > 0u) {
            magiwifi_sec_ie_info_t suppliedSec;
            if (magiwifi_parse_sec_ies(assocIesBuf, assocIesLen, &suppliedSec) && suppliedSec.has_rsn) {
                useMfp     = (suppliedSec.rsn_mfpc || suppliedSec.rsn_mfpr) ? TRUE : FALSE;
                mgmtCipher = useMfp
                                 ? (suppliedSec.rsn_group_mgmt_cipher
                                        ? suppliedSec.rsn_group_mgmt_cipher
                                        : (UINT32)WDI_CIPHER_ALGO_BIP)
                                 : (UINT32)WDI_CIPHER_ALGO_NONE;
            }
        }

        /* Build 802.11 AssocReq/ReassocReq body for WDI_TLV_ASSOCIATION_REQUEST_FRAME. */
        {
            const UCHAR * reqSsid    = (targetSsidLen > 0u) ? targetSsid : bss->Ssid;
            UCHAR         reqSsidLen = (targetSsidLen > 0u) ? targetSsidLen : bss->SsidLen;
            USHORT        reqCap     = bss->Capability ? bss->Capability : 0x0411u;
            assocReqBodyLen = magiwifi_build_assoc_req_body(
                DevCtx->Scratch->AssocReqBodyBuf,
                sizeof(DevCtx->Scratch->AssocReqBodyBuf),
                reqCap,
                10u,
                (isRoam && wasConnected) ? true : false,
                (isRoam && wasConnected) ? prevBssid : NULL,
                reqSsid,
                reqSsidLen,
                (assocIesLen > 0u) ? assocIesBuf : NULL,
                assocIesLen);
        }
    }

    /* Arm target-BSSID disconnect matching and pause prior association TX right before CMD_JOIN. */
    {
        KIRQL oldIrql;
        KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
        DevCtx->ConnectingTargetReady = TRUE;
        if (DevCtx->Connected) {
            DevCtx->Connected            = FALSE;
            DevCtx->PairwiseKeyInstalled = FALSE;
            clearedOldConn               = TRUE;
        }
        KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);
    }

    /* Step 1: CMD_JOIN (0x09) */
    {
        skw_join_params_t jp;
        RtlZeroMemory(&jp, sizeof(jp));
        jp.channel         = bss->Channel;
        jp.center_chn1     = bss->Channel;
        jp.center_chn2     = 0u;
        jp.bw              = SKW_BW_20MHZ;
        jp.band            = bss->SkwBand;
        jp.signal_mbm      = (int32_t)bss->RssiDbm * 100;
        jp.beacon_interval = bss->BeaconInterval;
        RtlCopyMemory(jp.bssid, bss->Bssid, 6u);
        jp.flags           = isRoam ? 1u : 0u;
        if (bss->BeaconBodyLen > 12u) {
            jp.ie     = bss->BeaconBody + 12u;
            jp.ie_len = (uint32_t)(bss->BeaconBodyLen - 12u);
        }

        seq    = MagiWifiAllocSeq(DevCtx);
        cmdLen = skw_encode_join(cmdBuf, sizeof(DevCtx->Scratch->ConnectCmdBuf), 0u, seq, &jp);
        st     = (cmdLen > 0u)
                     ? MagiWifiSendSkwCmdSync(DevCtx, SKW_CMD_JOIN, cmdBuf, (ULONG)cmdLen, seq,
                                              &ackStatus, ackBuf, sizeof(ackBuf), &ackLen)
                     : STATUS_INVALID_PARAMETER;
        if (!NT_SUCCESS(st) || ackStatus != 0u) {
            MAGI_LOG("CMD_JOIN failed st=0x%x ack=%u", st, ackStatus);
            wdiAssocStatus = WDI_ASSOC_STATUS_UNREACHABLE;
            goto indicate_result;
        }
        joined = TRUE;
        if (!skw_decode_join_ack(ackBuf, ackLen, &joinAck)) {
            MAGI_LOG("CMD_JOIN ACK decode failed len=%u", ackLen);
            wdiAssocStatus = WDI_ASSOC_STATUS_FAILURE;
            goto indicate_result;
        }
        MAGI_LOG("CMD_JOIN ok peer=%u lmac=%u bcmc=%u",
                 joinAck.peer_idx, joinAck.lmac_id, joinAck.bc_mc_peer_idx);
    }

    if (KeReadStateEvent(&DevCtx->TaskCancelEvent) != 0 ||
        KeReadStateEvent(&DevCtx->TeardownEvent) != 0) {
        wdiAssocStatus = WDI_ASSOC_STATUS_ABORTED;
        goto indicate_result;
    }

    /* Step 2: CMD_AUTH (0x0A) + wait for 802.11 AuthResp via EVT_RX_MGMT */
    {
        skw_auth_params_t ap;
        KIRQL             oldIrql;
        LARGE_INTEGER     waitTo;
        PVOID             waitObjs[3];
        NTSTATUS          wSt;

        RtlZeroMemory(&ap, sizeof(ap));
        ap.auth_algo = (authAlgo == (UINT32)WDI_AUTH_ALGO_80211_SHARED_KEY)
                           ? SKW_AUTH_ALGO_SHARED
                           : SKW_AUTH_ALGO_OPEN;
        seq    = MagiWifiAllocSeq(DevCtx);
        cmdLen = skw_encode_auth(cmdBuf, sizeof(DevCtx->Scratch->ConnectCmdBuf), 0u, seq, &ap);
        st     = (cmdLen > 0u)
                     ? MagiWifiSendSkwCmdSync(DevCtx, SKW_CMD_AUTH, cmdBuf, (ULONG)cmdLen, seq,
                                              &ackStatus, NULL, 0u, NULL)
                     : STATUS_INVALID_PARAMETER;
        if (!NT_SUCCESS(st) || ackStatus != 0u) {
            MAGI_LOG("CMD_AUTH failed st=0x%x ack=%u", st, ackStatus);
            wdiAssocStatus = WDI_ASSOC_STATUS_AUTH_EXCHANGE_FAILURE;
            goto indicate_result;
        }

        waitObjs[0]     = &DevCtx->AuthRespEvent;
        waitObjs[1]     = &DevCtx->TaskCancelEvent;
        waitObjs[2]     = &DevCtx->TeardownEvent;
        waitTo.QuadPart = -10000LL * MAGI_WIFI_AUTH_TIMEOUT_MS;
        wSt = KeWaitForMultipleObjects(3u, waitObjs, WaitAny, Executive, KernelMode, FALSE, &waitTo, NULL);
        if (wSt == STATUS_WAIT_0) {
            BOOLEAN authRecv = FALSE;
            USHORT  authCode = 0u;
            USHORT  discReason = 0u;
            KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
            connectDisconnected = DevCtx->ConnectDisconnected;
            discReason          = DevCtx->ConnectDisconnectReason;
            authRecv            = DevCtx->AuthRespReceived;
            authCode            = DevCtx->AuthRespStatusCode;
            KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);

            if (connectDisconnected) {
                peerStatusCode = discReason;
                wdiAssocStatus = WDI_ASSOC_STATUS_PEER_DEAUTHENTICATED;
                goto indicate_result;
            }
            if (!authRecv) {
                wdiAssocStatus = WDI_ASSOC_STATUS_ABORTED;
                goto indicate_result;
            }
            if (authCode != 0u) {
                peerStatusCode = authCode;
                wdiAssocStatus = WDI_ASSOC_STATUS_AUTH_FAILED_BY_PEER;
                goto indicate_result;
            }
        } else if (wSt == STATUS_WAIT_1 || wSt == STATUS_WAIT_2) {
            wdiAssocStatus = WDI_ASSOC_STATUS_ABORTED;
            goto indicate_result;
        } else {
            wdiAssocStatus = WDI_ASSOC_STATUS_NO_AUTH_RESPONSE;
            goto indicate_result;
        }
    }

    if (KeReadStateEvent(&DevCtx->TaskCancelEvent) != 0 ||
        KeReadStateEvent(&DevCtx->TeardownEvent) != 0) {
        wdiAssocStatus = WDI_ASSOC_STATUS_ABORTED;
        goto indicate_result;
    }

    /* Step 3: CMD_ASSOC (0x0B) + wait for AssocResp via EVT_RX_MGMT */
    {
        skw_assoc_params_t asp;
        KIRQL              oldIrql;
        LARGE_INTEGER      waitTo;
        PVOID              waitObjs[3];
        NTSTATUS           wSt;

        RtlZeroMemory(&asp, sizeof(asp));
        RtlCopyMemory(asp.bssid, bss->Bssid, 6u);
        if (isRoam && wasConnected) {
            RtlCopyMemory(asp.prev_bssid, prevBssid, 6u);
        }
        asp.req_ie     = (assocIesLen > 0u) ? DevCtx->Scratch->AssocIesBuf : NULL;
        asp.req_ie_len = (uint16_t)assocIesLen;

        seq    = MagiWifiAllocSeq(DevCtx);
        cmdLen = skw_encode_assoc(cmdBuf, sizeof(DevCtx->Scratch->ConnectCmdBuf), 0u, seq, &asp);
        st     = (cmdLen > 0u)
                     ? MagiWifiSendSkwCmdSync(DevCtx, SKW_CMD_ASSOC, cmdBuf, (ULONG)cmdLen, seq,
                                              &ackStatus, NULL, 0u, NULL)
                     : STATUS_INVALID_PARAMETER;
        if (!NT_SUCCESS(st) || ackStatus != 0u) {
            MAGI_LOG("CMD_ASSOC failed st=0x%x ack=%u", st, ackStatus);
            wdiAssocStatus = WDI_ASSOC_STATUS_ASSOC_EXCHANGE_FAILURE;
            goto indicate_result;
        }

        waitObjs[0]     = &DevCtx->AssocRespEvent;
        waitObjs[1]     = &DevCtx->TaskCancelEvent;
        waitObjs[2]     = &DevCtx->TeardownEvent;
        waitTo.QuadPart = -10000LL * MAGI_WIFI_ASSOC_TIMEOUT_MS;
        wSt = KeWaitForMultipleObjects(3u, waitObjs, WaitAny, Executive, KernelMode, FALSE, &waitTo, NULL);
        if (wSt == STATUS_WAIT_0) {
            BOOLEAN assocRecv = FALSE;
            USHORT  discReason = 0u;
            KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
            connectDisconnected = DevCtx->ConnectDisconnected;
            discReason          = DevCtx->ConnectDisconnectReason;
            assocRecv           = DevCtx->AssocRespReceived;
            peerStatusCode      = DevCtx->AssocRespStatusCode;
            KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);
            if (connectDisconnected) {
                peerStatusCode = discReason;
                wdiAssocStatus = WDI_ASSOC_STATUS_PEER_DEAUTHENTICATED;
            } else if (!assocRecv) {
                wdiAssocStatus = WDI_ASSOC_STATUS_ABORTED;
            } else if (peerStatusCode == 0u) {
                assocOk        = TRUE;
                wdiAssocStatus = WDI_ASSOC_STATUS_SUCCESS;
            } else {
                wdiAssocStatus = WDI_ASSOC_STATUS_ASSOC_FAILED_BY_PEER;
            }
        } else if (wSt == STATUS_WAIT_1 || wSt == STATUS_WAIT_2) {
            wdiAssocStatus = WDI_ASSOC_STATUS_ABORTED;
        } else {
            /* Firmware accepted CMD_ASSOC synchronously; treat timeout as no assoc resp. */
            wdiAssocStatus = WDI_ASSOC_STATUS_NO_ASSOC_RESPONSE;
        }
    }

indicate_result:
    {
        UCHAR                 arpBuf[64];
        magiwifi_tlv_writer_t w;
        SIZE_T                resOff = 0u;
        USHORT                authRespSnapLen = 0u;
        USHORT                assocRespSnapLen = 0u;
        BOOLEAN               haveValidBssid = FALSE;
        BOOLEAN               committedConnect = FALSE;
        BOOLEAN               deferredDisassoc = FALSE;
        UCHAR                 deferredBssid[6];
        KIRQL                 oldIrql;

        RtlZeroMemory(deferredBssid, sizeof(deferredBssid));

        /* Atomically verify no disconnect arrived during Window A before committing Connected = TRUE. */
        KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
        if (assocOk && DevCtx->ConnectDisconnected) {
            assocOk             = FALSE;
            connectDisconnected = TRUE;
            peerStatusCode      = DevCtx->ConnectDisconnectReason;
            wdiAssocStatus      = WDI_ASSOC_STATUS_PEER_DEAUTHENTICATED;
        }
        DevCtx->Connecting            = FALSE;
        DevCtx->ConnectingTargetReady = FALSE;
        if (assocOk) {
            DevCtx->PeerIdx                 = joinAck.peer_idx;
            DevCtx->LmacId                  = joinAck.lmac_id;
            DevCtx->BcMcPeerIdx             = joinAck.bc_mc_peer_idx;
            DevCtx->Connected               = TRUE;
            DevCtx->PairwiseKeyInstalled    = FALSE;
            DevCtx->ConnectIndicating       = TRUE;
            DevCtx->DeferredDisassocPending = FALSE;
            DevCtx->ConnectedPortId         = PortId;
            DevCtx->ConnectedChannel        = bss->Channel;
            DevCtx->ConnectedBand           = bss->SkwBand;
            RtlCopyMemory(DevCtx->ConnectedBssid, bss->Bssid, 6u);
            committedConnect                = TRUE;
        }
        if (DevCtx->AuthRespLen > 0u &&
            DevCtx->AuthRespLen <= sizeof(DevCtx->Scratch->AuthSnapBuf)) {
            authRespSnapLen = DevCtx->AuthRespLen;
            RtlCopyMemory(DevCtx->Scratch->AuthSnapBuf, DevCtx->Scratch->AuthRespFrame, authRespSnapLen);
        }
        if (DevCtx->AssocRespLen > 0u &&
            DevCtx->AssocRespLen <= sizeof(DevCtx->Scratch->AssocSnapBuf)) {
            assocRespSnapLen = DevCtx->AssocRespLen;
            RtlCopyMemory(DevCtx->Scratch->AssocSnapBuf, DevCtx->Scratch->AssocRespFrame, assocRespSnapLen);
        }
        KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);

        /* Release CP peer slot on failed/aborted connect, or cleanly disconnect prior roam AP. */
        if (!assocOk && ((joined && !connectDisconnected) || (isRoam && clearedOldConn))) {
            USHORT discSeq = MagiWifiAllocSeq(DevCtx);
            SIZE_T discLen = skw_encode_disconnect(
                cmdBuf, sizeof(DevCtx->Scratch->ConnectCmdBuf), 0u, discSeq, 0u, 3u);
            if (discLen > 0u) {
                (VOID)MagiWifiSendSkwCmdSync(
                    DevCtx, SKW_CMD_DISCONNECT, cmdBuf, (ULONG)discLen, discSeq, NULL, NULL, 0u, NULL);
            }
        }

        if (committedConnect) {
            MagiWifiUpdateLinkState(DevCtx, TRUE);
        } else if (clearedOldConn) {
            MagiWifiUpdateLinkState(DevCtx, FALSE);
        }

        if (haveBss && !MagiWifiIsZeroMac(bss->Bssid)) {
            haveValidBssid = TRUE;
        } else if (chosenHint.Valid && !MagiWifiIsZeroMac(chosenHint.Bssid)) {
            RtlCopyMemory(bss->Bssid, chosenHint.Bssid, 6u);
            if (chosenHint.HaveChannel) {
                bss->SkwBand = chosenHint.SkwBand;
            }
            haveValidBssid = TRUE;
        }

        if (haveValidBssid) {
            UINT32 activePhyType;
            UINT32 beaconPhyType = (bss->BeaconBodyLen > 12u)
                                       ? magiwifi_derive_wdi_phy_type(
                                             bss->BeaconBody + 12u,
                                             (size_t)(bss->BeaconBodyLen - 12u),
                                             bss->SkwBand)
                                       : magiwifi_derive_wdi_phy_type(NULL, 0u, bss->SkwBand);
            activePhyType = beaconPhyType;
            if (assocOk && assocRespSnapLen > 30u) {
                UINT32 assocPhyType = magiwifi_derive_wdi_phy_type(
                    DevCtx->Scratch->AssocSnapBuf + 30u,
                    (size_t)(assocRespSnapLen - 30u),
                    bss->SkwBand);
                if (assocPhyType >= (UINT32)WDI_PHY_TYPE_HT) {
                    activePhyType = assocPhyType;
                }
            }

            /* Build packed WDI_ASSOCIATION_RESULT_PARAMETERS (48 bytes). */
            RtlZeroMemory(arpBuf, sizeof(arpBuf));
            magiwifi_wr32_le(arpBuf + 0u, (uint32_t)wdiAssocStatus);
            magiwifi_wr32_le(arpBuf + 4u, peerStatusCode);
            arpBuf[8u] = (isRoam && wasConnected) ? 1u : 0u;
            magiwifi_wr32_le(arpBuf + 9u, authAlgo);
            magiwifi_wr32_le(arpBuf + 13u, ucCipher);
            magiwifi_wr32_le(arpBuf + 17u, mcCipher);
            magiwifi_wr32_le(arpBuf + 21u, mgmtCipher);
            arpBuf[25u] = 0u; /* FourAddressSupported */
            arpBuf[26u] = (ucCipher == (UINT32)WDI_CIPHER_ALGO_NONE ||
                           ucCipher == (UINT32)WDI_CIPHER_ALGO_WEP40 ||
                           ucCipher == (UINT32)WDI_CIPHER_ALGO_WEP104) ? 1u : 0u; /* PortAuthorized */
            arpBuf[27u] = 1u; /* WMMQoSEnabled */
            magiwifi_wr32_le(arpBuf + 28u, (uint32_t)WDI_DS_UNKNOWN);
            magiwifi_wr32_le(arpBuf + 32u, 0u); /* AssociationComebackTime */
            magiwifi_wr32_le(arpBuf + 36u, magiwifi_skw_band_to_wdi(bss->SkwBand));
            magiwifi_wr32_le(arpBuf + 40u, 0u); /* IHVAssociationStatus */
            magiwifi_wr32_le(arpBuf + 44u, 0u); /* DisableDataPathOffloadsScenario */

            magiwifi_tlv_writer_init(&w, DevCtx->Scratch->AssocIndBuf, sizeof(DevCtx->Scratch->AssocIndBuf));
            if (magiwifi_tlv_begin_container(&w, MAGI_WDI_TLV_ASSOCIATION_RESULT, &resOff)) {
                (VOID)magiwifi_tlv_put_raw(&w, MAGI_WDI_TLV_BSSID, bss->Bssid, 6u);
                (VOID)magiwifi_tlv_put_raw(&w, MAGI_WDI_TLV_ASSOCIATION_RESULT_PARAMETERS, arpBuf, 48u);
                if (assocReqBodyLen > 0u) {
                    (VOID)magiwifi_tlv_put_raw(
                        &w,
                        MAGI_WDI_TLV_ASSOCIATION_REQUEST_FRAME,
                        DevCtx->Scratch->AssocReqBodyBuf,
                        (uint16_t)assocReqBodyLen);
                }
                if (assocRespSnapLen > 24u) {
                    (VOID)magiwifi_tlv_put_raw(
                        &w,
                        MAGI_WDI_TLV_ASSOCIATION_RESPONSE_FRAME,
                        DevCtx->Scratch->AssocSnapBuf + 24u,
                        (uint16_t)(assocRespSnapLen - 24u));
                }
                if (authRespSnapLen > 24u) {
                    (VOID)magiwifi_tlv_put_raw(
                        &w,
                        MAGI_WDI_TLV_AUTHENTICATION_RESPONSE_FRAME,
                        DevCtx->Scratch->AuthSnapBuf + 24u,
                        (uint16_t)(authRespSnapLen - 24u));
                }
                if (bss->BeaconBodyLen >= 12u) {
                    (VOID)magiwifi_tlv_put_raw(
                        &w,
                        MAGI_WDI_TLV_BEACON_PROBE_RESPONSE,
                        bss->BeaconBody,
                        bss->BeaconBodyLen);
                }
                /* Mandatory WDI_TLV_PHY_TYPE_LIST (0x0019) inside WDI_ASSOCIATION_RESULT_CONTAINER. */
                (VOID)magiwifi_tlv_put_u32(&w, MAGI_WDI_TLV_PHY_TYPE_LIST, activePhyType);
                (VOID)magiwifi_tlv_end_container(&w, resOff);
            }

            if (!w.overflowed && w.len > 0u) {
                MagiWifiSendIndication(
                    DevCtx,
                    WDI_INDICATION_ASSOCIATION_RESULT,
                    PortId,
                    WDI_TRANSACTION_ID_UNSOLICIT,
                    NDIS_STATUS_SUCCESS,
                    DevCtx->Scratch->AssocIndBuf,
                    (ULONG)w.len);
            }
        }

        MagiWifiSendIndication(
            DevCtx,
            isRoam ? WDI_INDICATION_ROAM_COMPLETE : WDI_INDICATION_CONNECT_COMPLETE,
            PortId,
            TransId,
            assocOk ? NDIS_STATUS_SUCCESS : connectFailStatus,
            NULL,
            0u);

        /* Close Window B: emit any deferred SKW_EVT_DISCONNECT strictly after CONNECT_COMPLETE. */
        if (committedConnect) {
            KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
            DevCtx->ConnectIndicating = FALSE;
            if (DevCtx->DeferredDisassocPending) {
                deferredDisassoc                = TRUE;
                DevCtx->DeferredDisassocPending = FALSE;
                RtlCopyMemory(deferredBssid, DevCtx->DeferredDisassocBssid, 6u);
            }
            KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);

            if (deferredDisassoc) {
                MagiWifiUpdateLinkState(DevCtx, FALSE);
                MagiWifiSendDisassocIndication(
                    DevCtx,
                    PortId,
                    deferredBssid,
                    WDI_ASSOC_STATUS_PEER_DEAUTHENTICATED);
            }
        } else if (isRoam && clearedOldConn && !MagiWifiIsZeroMac(prevBssid)) {
            MagiWifiSendDisassocIndication(
                DevCtx,
                prevConnPortId,
                prevBssid,
                WDI_ASSOC_STATUS_DISASSOCIATE_UNABLE_TO_MAINTAIN);
        }
    }
}

static NDIS_STATUS MagiWifiHandleCipherKeys(
    _In_ PMAGI_WIFI_DEVICE_CTX DevCtx,
    _In_ BOOLEAN IsAdd,
    _In_reads_bytes_opt_(InTlvLen) const UCHAR * InTlv,
    _In_ ULONG InTlvLen)
{
    magiwifi_tlv_reader_t r;
    magiwifi_tlv_view_t   tlv;
    uint16_t              expectedOuter = IsAdd ? MAGI_WDI_TLV_SET_CIPHER_KEY_INFO
                                                : MAGI_WDI_TLV_DELETE_CIPHER_KEY_INFO;
    NDIS_STATUS           overallStatus = NDIS_STATUS_SUCCESS;

    if (!InTlv || InTlvLen == 0u) {
        return NDIS_STATUS_SUCCESS;
    }

    magiwifi_tlv_reader_init(&r, InTlv, InTlvLen);
    while (magiwifi_tlv_next(&r, &tlv)) {
        magiwifi_tlv_reader_t ir;
        magiwifi_tlv_view_t   itlv;
        skw_key_params_t      kp;
        UCHAR                 cmdBuf[96];
        UINT32                wdiDir = (UINT32)WDI_CIPHER_KEY_DIRECTION_BOTH;
        const UCHAR *         tkipKey = NULL;
        USHORT                tkipKeyLen = 0u;
        const UCHAR *         tkipMic = NULL;
        USHORT                tkipMicLen = 0u;
        BOOLEAN               haveTkipInfo = FALSE;
        USHORT                seq;
        USHORT                ackStatus = 0u;
        SIZE_T                cmdLen;

        if (tlv.type != expectedOuter) {
            continue;
        }

        RtlZeroMemory(&kp, sizeof(kp));
        RtlZeroMemory(cmdBuf, sizeof(cmdBuf));
        kp.swap_tkip_mic = true;

        magiwifi_tlv_reader_init(&ir, tlv.value, tlv.length);
        while (magiwifi_tlv_next(&ir, &itlv)) {
            if (itlv.type == MAGI_WDI_TLV_PEER_MAC_ADDRESS && itlv.length >= 6u) {
                RtlCopyMemory(kp.mac, itlv.value, 6u);
                kp.has_mac = true;
            } else if (itlv.type == MAGI_WDI_TLV_CIPHER_KEY_ID && itlv.length >= 4u) {
                kp.key_id = (UCHAR)(magiwifi_rd32_le(itlv.value) & 0xFFu);
            } else if (itlv.type == MAGI_WDI_TLV_CIPHER_KEY_TYPE_INFO && itlv.length >= 13u) {
                UINT32 wdiCipher = magiwifi_rd32_le(itlv.value + 0u);
                UINT32 wdiType   = magiwifi_rd32_le(itlv.value + 9u);
                wdiDir           = magiwifi_rd32_le(itlv.value + 4u);
                kp.cipher_type   = magiwifi_wdi_cipher_to_skw(wdiCipher);
                if (wdiType == (UINT32)WDI_CIPHER_KEY_TYPE_PAIRWISE_KEY) {
                    kp.key_type = SKW_KEY_TYPE_PTK;
                } else if (wdiType == (UINT32)WDI_CIPHER_KEY_TYPE_IGTK) {
                    kp.key_type = SKW_KEY_TYPE_IGTK;
                } else if (wdiType == (UINT32)WDI_CIPHER_KEY_TYPE_BIGTK) {
                    kp.key_type = SKW_KEY_TYPE_BIGTK;
                } else {
                    kp.key_type = SKW_KEY_TYPE_GTK;
                }
            } else if (itlv.type == MAGI_WDI_TLV_CIPHER_KEY_RSC && itlv.length >= 6u) {
                RtlCopyMemory(kp.pn, itlv.value, 6u);
                kp.has_pn = true;
            } else if (itlv.type == MAGI_WDI_TLV_CIPHER_KEY_CCMP_KEY ||
                       itlv.type == MAGI_WDI_TLV_CIPHER_KEY_GCMP_KEY ||
                       itlv.type == MAGI_WDI_TLV_CIPHER_KEY_GCMP_256_KEY ||
                       itlv.type == MAGI_WDI_TLV_CIPHER_KEY_WEP_KEY ||
                       itlv.type == MAGI_WDI_TLV_CIPHER_KEY_BIP_KEY ||
                       itlv.type == MAGI_WDI_TLV_CIPHER_KEY_BIP_GMAC_256_KEY) {
                if (itlv.length > 0u && itlv.length <= 32u) {
                    RtlCopyMemory(kp.key, itlv.value, itlv.length);
                    kp.key_len = (UCHAR)itlv.length;
                }
            } else if (itlv.type == MAGI_WDI_TLV_CIPHER_KEY_TKIP_INFO) {
                magiwifi_tlv_reader_t tr;
                magiwifi_tlv_view_t   ttlv;
                haveTkipInfo = TRUE;
                magiwifi_tlv_reader_init(&tr, itlv.value, itlv.length);
                while (magiwifi_tlv_next(&tr, &ttlv)) {
                    if (ttlv.type == MAGI_WDI_TLV_CIPHER_KEY_TKIP_KEY) {
                        tkipKey    = ttlv.value;
                        tkipKeyLen = ttlv.length;
                    } else if (ttlv.type == MAGI_WDI_TLV_CIPHER_KEY_TKIP_MIC) {
                        tkipMic    = ttlv.value;
                        tkipMicLen = ttlv.length;
                    }
                }
            }
        }

        if (IsAdd && (kp.cipher_type == SKW_CIPHER_TKIP || haveTkipInfo)) {
            if (!magiwifi_assemble_tkip_key(&kp, tkipKey, tkipKeyLen, tkipMic, tkipMicLen, wdiDir)) {
                kp.key_len = 0u;
            }
        }

        if (IsAdd && (kp.cipher_type == SKW_CIPHER_NONE || kp.key_len == 0u)) {
            MAGI_LOG("add_key rejected invalid cipher=%u len=%u", kp.cipher_type, kp.key_len);
            overallStatus = NDIS_STATUS_INVALID_DATA;
            RtlSecureZeroMemory(&kp, sizeof(kp));
            RtlSecureZeroMemory(cmdBuf, sizeof(cmdBuf));
            continue;
        }

        seq    = MagiWifiAllocSeq(DevCtx);
        cmdLen = IsAdd ? skw_encode_add_key(cmdBuf, sizeof(cmdBuf), 0u, seq, &kp)
                       : skw_encode_del_key(cmdBuf, sizeof(cmdBuf), 0u, seq, &kp);
        if (cmdLen > 0u) {
            NTSTATUS st = MagiWifiSendSkwCmdSync(
                DevCtx,
                IsAdd ? SKW_CMD_ADD_KEY : SKW_CMD_DEL_KEY,
                cmdBuf,
                (ULONG)cmdLen,
                seq,
                &ackStatus,
                NULL,
                0u,
                NULL);
            MAGI_LOG("%s_key cipher=%u type=%u id=%u len=%u st=0x%x ack=%u",
                     IsAdd ? "add" : "del",
                     kp.cipher_type, kp.key_type, kp.key_id, kp.key_len, st, ackStatus);
            if (!NT_SUCCESS(st) || ackStatus != 0u) {
                overallStatus = NDIS_STATUS_FAILURE;
            } else if (kp.key_type == SKW_KEY_TYPE_PTK) {
                KIRQL oldIrql;
                KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
                DevCtx->PairwiseKeyInstalled = IsAdd ? TRUE : FALSE;
                KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);
            }
        } else {
            overallStatus = NDIS_STATUS_FAILURE;
        }
        RtlSecureZeroMemory(&kp, sizeof(kp));
        RtlSecureZeroMemory(cmdBuf, sizeof(cmdBuf));
    }
    return overallStatus;
}

static VOID MagiWifiDisconnectHardware(_In_ PMAGI_WIFI_DEVICE_CTX DevCtx, _In_ USHORT ReasonCode)
{
    UCHAR  cmdBuf[32];
    USHORT seq;
    USHORT ackStatus = 0u;
    SIZE_T cmdLen;
    KIRQL  oldIrql;

    KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
    DevCtx->Connected            = FALSE;
    DevCtx->PairwiseKeyInstalled = FALSE;
    KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);

    MagiWifiUpdateLinkState(DevCtx, FALSE);

    seq    = MagiWifiAllocSeq(DevCtx);
    cmdLen = skw_encode_disconnect(cmdBuf, sizeof(cmdBuf), 0u, seq, 0u, ReasonCode);
    if (cmdLen > 0u) {
        (VOID)MagiWifiSendSkwCmdSync(DevCtx, SKW_CMD_DISCONNECT, cmdBuf, (ULONG)cmdLen, seq,
                                     &ackStatus, NULL, 0u, NULL);
    }
}

static BOOLEAN MagiWifiIsConnectedLocked(_In_ PMAGI_WIFI_DEVICE_CTX DevCtx)
{
    KIRQL   oldIrql;
    BOOLEAN conn;

    KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
    conn = DevCtx->Connected;
    KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);
    return conn;
}

static VOID MagiWifiHandleAbortTaskFast(
    _In_ PMAGI_WIFI_DEVICE_CTX DevCtx,
    _In_ WIFIREQUEST Request)
{
    UINT                inLen = 0u;
    UINT                outLen = 0u;
    PUCHAR              buf;
    PWDI_MESSAGE_HEADER hdr;
    const UCHAR *       inTlv = NULL;
    ULONG               inTlvLen = 0u;
    BOOLEAN             haveCancel = FALSE;
    UINT32              origOid = 0u;
    UINT32              origTransId = 0u;
    USHORT              origPortId = 0u;
    ULONG               scanTargetTransId = 0u;
    BOOLEAN             abortScan = FALSE;
    KIRQL               oldIrql;

    buf = (PUCHAR)WifiRequestGetInOutBuffer(Request, &inLen, &outLen);
    if (!buf || inLen < sizeof(WDI_MESSAGE_HEADER)) {
        WifiRequestComplete(Request, STATUS_INVALID_PARAMETER, 0u);
        return;
    }
    if (outLen < sizeof(WDI_MESSAGE_HEADER)) {
        WifiRequestSetBytesNeeded(Request, (UINT)sizeof(WDI_MESSAGE_HEADER));
        WifiRequestComplete(Request, STATUS_BUFFER_TOO_SMALL, 0u);
        return;
    }

    if (inLen > sizeof(WDI_MESSAGE_HEADER)) {
        magiwifi_tlv_view_t ctlv;
        inTlv    = buf + sizeof(WDI_MESSAGE_HEADER);
        inTlvLen = inLen - (ULONG)sizeof(WDI_MESSAGE_HEADER);
        if (magiwifi_tlv_find(inTlv, inTlvLen, MAGI_WDI_TLV_CANCEL_PARAMETERS, &ctlv) &&
            ctlv.length >= 10u) {
            origOid     = magiwifi_rd32_le(ctlv.value + 0u);
            origTransId = magiwifi_rd32_le(ctlv.value + 4u);
            origPortId  = magiwifi_rd16_le(ctlv.value + 8u);
            haveCancel  = TRUE;
        }
    }

    KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
    if (DevCtx->ScanActive &&
        (!haveCancel ||
         (origOid == OID_WDI_TASK_SCAN &&
          DevCtx->ScanTransId == origTransId &&
          DevCtx->ScanPortId == origPortId))) {
        scanTargetTransId             = DevCtx->ScanTransId;
        DevCtx->StopScanTargetTransId = scanTargetTransId;
        abortScan                     = TRUE;
    }
    if (DevCtx->Connecting &&
        (!haveCancel ||
         ((origOid == OID_WDI_TASK_CONNECT || origOid == OID_WDI_TASK_ROAM) &&
          DevCtx->ConnectTransId == origTransId &&
          DevCtx->ConnectPortId == origPortId))) {
        DevCtx->ConnectAborted = TRUE;
        KeSetEvent(&DevCtx->TaskCancelEvent, IO_NO_INCREMENT, FALSE);
    }
    KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);

    hdr         = (PWDI_MESSAGE_HEADER)buf;
    hdr->Status = NDIS_STATUS_SUCCESS;
    WifiRequestComplete(Request, STATUS_SUCCESS, (UINT)sizeof(WDI_MESSAGE_HEADER));

    if (abortScan) {
        if (DevCtx->StopScanWorkItem &&
            InterlockedCompareExchange(&DevCtx->HardwareReady, 1, 1) != 0) {
            WdfWorkItemEnqueue(DevCtx->StopScanWorkItem);
        } else {
            MagiWifiCompleteScanForTrans(DevCtx, scanTargetTransId, TRUE, NDIS_STATUS_SUCCESS);
        }
    }
}

static VOID MagiWifiProcessWdiRequest(_In_ PMAGI_WIFI_DEVICE_CTX DevCtx, _In_ WIFIREQUEST Request)
{
    UINT16              msgId;
    UINT                inLen = 0u;
    UINT                outLen = 0u;
    PUCHAR              buf;
    PWDI_MESSAGE_HEADER hdr;
    const UCHAR *       inTlv = NULL;
    ULONG               inTlvLen = 0u;
    USHORT              portId;
    ULONG               transId;
    UINT                bytesWritten = (UINT)sizeof(WDI_MESSAGE_HEADER);

    msgId = WifiRequestGetMessageId(Request);
    buf   = (PUCHAR)WifiRequestGetInOutBuffer(Request, &inLen, &outLen);
    if (!buf || inLen < sizeof(WDI_MESSAGE_HEADER)) {
        WifiRequestComplete(Request, STATUS_INVALID_PARAMETER, 0u);
        return;
    }
    if (outLen < sizeof(WDI_MESSAGE_HEADER)) {
        WifiRequestSetBytesNeeded(Request, (UINT)sizeof(WDI_MESSAGE_HEADER));
        WifiRequestComplete(Request, STATUS_BUFFER_TOO_SMALL, 0u);
        return;
    }

    hdr     = (PWDI_MESSAGE_HEADER)buf;
    portId  = hdr->PortId;
    transId = hdr->TransactionId;
    if (inLen > sizeof(WDI_MESSAGE_HEADER)) {
        inTlv    = buf + sizeof(WDI_MESSAGE_HEADER);
        inTlvLen = inLen - (ULONG)sizeof(WDI_MESSAGE_HEADER);
    }

    /* Default command ACK header status to success before handling. */
    hdr->Status = NDIS_STATUS_SUCCESS;

    switch (msgId) {
        case WDI_TASK_OPEN:
            WifiRequestComplete(Request, STATUS_SUCCESS, bytesWritten);
            MagiWifiSendIndication(DevCtx, WDI_INDICATION_OPEN_COMPLETE, portId, transId, NDIS_STATUS_SUCCESS, NULL, 0u);
            return;

        case WDI_TASK_CLOSE:
            MagiWifiStopActiveScanAndComplete(DevCtx, NDIS_STATUS_REQUEST_ABORTED);
            if (MagiWifiIsConnectedLocked(DevCtx)) {
                MagiWifiDisconnectHardware(DevCtx, 3u);
            }
            WifiRequestComplete(Request, STATUS_SUCCESS, bytesWritten);
            MagiWifiSendIndication(DevCtx, WDI_INDICATION_CLOSE_COMPLETE, portId, transId, NDIS_STATUS_SUCCESS, NULL, 0u);
            return;

        case WDI_TASK_CREATE_PORT:
        {
            UCHAR                 indBuf[32];
            UCHAR                 attrBuf[8];
            UCHAR                 reqMac[6];
            UCHAR                 prevMac[6];
            UCHAR                 assignedMac[6];
            USHORT                assignedPortId = 0u;
            BOOLEAN               haveReqMac = FALSE;
            BOOLEAN               macChanged = FALSE;
            BOOLEAN               opModeOk = TRUE;
            BOOLEAN               duplicate = FALSE;
            magiwifi_tlv_view_t   tlv;
            magiwifi_tlv_writer_t w;
            KIRQL                 oldIrql;

            RtlZeroMemory(reqMac, sizeof(reqMac));
            RtlZeroMemory(prevMac, sizeof(prevMac));
            if (inTlv && inTlvLen > 0u) {
                if (magiwifi_tlv_find(inTlv, inTlvLen, MAGI_WDI_TLV_CREATE_PORT_PARAMETERS, &tlv) &&
                    tlv.length >= 2u) {
                    USHORT opModeMask = magiwifi_rd16_le(tlv.value);
                    if ((opModeMask & (USHORT)WDI_OPERATION_MODE_STA) == 0u) {
                        opModeOk = FALSE;
                    }
                }
                if (magiwifi_tlv_find(inTlv, inTlvLen, MAGI_WDI_TLV_CREATE_PORT_MAC_ADDRESS, &tlv) &&
                    tlv.length >= 6u && magiwifi_mac_is_valid_unicast(tlv.value)) {
                    RtlCopyMemory(reqMac, tlv.value, 6u);
                    haveReqMac = TRUE;
                }
            }

            if (!opModeOk) {
                WifiRequestComplete(Request, STATUS_SUCCESS, bytesWritten);
                MagiWifiSendIndication(DevCtx, WDI_INDICATION_CREATE_PORT_COMPLETE, portId, transId,
                                       NDIS_STATUS_NOT_SUPPORTED, NULL, 0u);
                return;
            }

            KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
            if (DevCtx->PortCreated) {
                duplicate = TRUE;
            } else {
                UCHAR desiredMac[6];
                RtlCopyMemory(prevMac, DevCtx->MacAddr, 6u);
                if (haveReqMac) {
                    RtlCopyMemory(desiredMac, reqMac, 6u);
                } else if (DevCtx->HasFwMac) {
                    RtlCopyMemory(desiredMac, DevCtx->FwMac, 6u);
                } else {
                    RtlCopyMemory(desiredMac, DevCtx->MacAddr, 6u);
                }
                if (!RtlEqualMemory(prevMac, desiredMac, 6u)) {
                    RtlCopyMemory(DevCtx->MacAddr, desiredMac, 6u);
                    macChanged = TRUE;
                }
                RtlCopyMemory(DevCtx->PortMac, desiredMac, 6u);
                DevCtx->HasPortMac   = TRUE;
                DevCtx->ActivePortId = 0u;
                DevCtx->PortCreated  = TRUE;
                assignedPortId       = DevCtx->ActivePortId;
                RtlCopyMemory(assignedMac, DevCtx->MacAddr, 6u);
            }
            KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);

            WifiRequestComplete(Request, STATUS_SUCCESS, bytesWritten);
            if (duplicate) {
                MagiWifiSendIndication(DevCtx, WDI_INDICATION_CREATE_PORT_COMPLETE, portId, transId,
                                       NDIS_STATUS_RESOURCES, NULL, 0u);
                return;
            }

            /* Re-open CP STA instance 0 if MAC changed or interface is not open. */
            if ((macChanged || !DevCtx->DevOpened) && DevCtx->SdioDetected && DevCtx->FirmwareLoaded &&
                InterlockedCompareExchange(&DevCtx->HardwareReady, 1, 1) != 0) {
                UCHAR   cmdBuf[32];
                USHORT  ackSt = 0u;
                USHORT  seq;
                SIZE_T  cmdLen;
                BOOLEAN reopenOk = FALSE;

                if (DevCtx->DevOpened) {
                    seq    = MagiWifiAllocSeq(DevCtx);
                    cmdLen = skw_encode_close_dev(cmdBuf, sizeof(cmdBuf), 0u, seq);
                    if (cmdLen > 0u) {
                        (VOID)MagiWifiSendSkwCmdSync(
                            DevCtx, SKW_CMD_CLOSE_DEV, cmdBuf, (ULONG)cmdLen, seq, &ackSt, NULL, 0u, NULL);
                        DevCtx->DevOpened = FALSE;
                    }
                }
                seq    = MagiWifiAllocSeq(DevCtx);
                cmdLen = skw_encode_open_dev(cmdBuf, sizeof(cmdBuf), 0u, seq, SKW_DEV_MODE_STA, 0u, assignedMac);
                if (cmdLen > 0u) {
                    NTSTATUS openSt = MagiWifiSendSkwCmdSync(
                        DevCtx, SKW_CMD_OPEN_DEV, cmdBuf, (ULONG)cmdLen, seq, &ackSt, NULL, 0u, NULL);
                    if (NT_SUCCESS(openSt) && ackSt == 0u) {
                        DevCtx->DevOpened = TRUE;
                        reopenOk          = TRUE;
                    }
                    MAGI_LOG("create_port reopen mac st=0x%x ack=%u", openSt, ackSt);
                }
                if (!reopenOk) {
                    KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
                    DevCtx->PortCreated = FALSE;
                    DevCtx->HasPortMac  = FALSE;
                    RtlCopyMemory(DevCtx->MacAddr, prevMac, 6u);
                    KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);
                    MagiWifiSendIndication(DevCtx, WDI_INDICATION_CREATE_PORT_COMPLETE, portId, transId,
                                           NDIS_STATUS_FAILURE, NULL, 0u);
                    return;
                }
            }

            if (macChanged) {
                NETADAPTER adapter = NULL;
                BOOLEAN    rundownAcquired = FALSE;
                KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
                adapter = DevCtx->Adapter;
                if (adapter != NULL) {
                    rundownAcquired = ExAcquireRundownProtection(&DevCtx->AdapterRundown);
                }
                KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);
                if (rundownAcquired && adapter) {
                    NET_ADAPTER_LINK_LAYER_ADDRESS macAddr;
                    NET_ADAPTER_LINK_LAYER_ADDRESS_INIT(&macAddr, 6u, assignedMac);
                    NetAdapterSetCurrentLinkLayerAddress(adapter, &macAddr);
                    ExReleaseRundownProtection(&DevCtx->AdapterRundown);
                }
            }

            RtlCopyMemory(attrBuf, assignedMac, 6u);
            magiwifi_wr16_le(attrBuf + 6u, assignedPortId);
            magiwifi_tlv_writer_init(&w, indBuf, sizeof(indBuf));
            (VOID)magiwifi_tlv_put_raw(&w, MAGI_WDI_TLV_PORT_ATTRIBUTES, attrBuf, sizeof(attrBuf));
            MagiWifiSendIndication(DevCtx, WDI_INDICATION_CREATE_PORT_COMPLETE, portId, transId,
                                   NDIS_STATUS_SUCCESS, indBuf, (ULONG)w.len);
            return;
        }

        case WDI_TASK_DELETE_PORT:
        {
            KIRQL oldIrql;
            MagiWifiStopActiveScanAndComplete(DevCtx, NDIS_STATUS_REQUEST_ABORTED);
            if (MagiWifiIsConnectedLocked(DevCtx)) {
                MagiWifiDisconnectHardware(DevCtx, 3u);
            }
            KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
            DevCtx->PortCreated           = FALSE;
            DevCtx->HasPortMac            = FALSE;
            DevCtx->PrivacyExemptionCount = 0u;
            RtlZeroMemory(DevCtx->PrivacyExemptions, sizeof(DevCtx->PrivacyExemptions));
            KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);
            WifiRequestComplete(Request, STATUS_SUCCESS, bytesWritten);
            MagiWifiSendIndication(DevCtx, WDI_INDICATION_DELETE_PORT_COMPLETE, portId, transId, NDIS_STATUS_SUCCESS, NULL, 0u);
            return;
        }

        case WDI_TASK_SET_RADIO_STATE:
        {
            magiwifi_tlv_view_t   tlv;
            UCHAR                 indBuf[16];
            UCHAR                 rsBuf[2];
            magiwifi_tlv_writer_t w;
            BOOLEAN               newRadioOn = TRUE;
            BOOLEAN               hwRadioOn;
            KIRQL                 oldIrql;

            if (inTlv && magiwifi_tlv_find(inTlv, inTlvLen, MAGI_WDI_TLV_RADIO_STATE_PARAMETERS, &tlv) && tlv.length >= 1u) {
                newRadioOn = (tlv.value[0] != 0u) ? TRUE : FALSE;
            }
            KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
            DevCtx->SoftwareRadioOn = newRadioOn;
            hwRadioOn               = DevCtx->HardwareRadioOn;
            KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);

            WifiRequestComplete(Request, STATUS_SUCCESS, bytesWritten);

            if (!newRadioOn) {
                MagiWifiStopActiveScanAndComplete(DevCtx, NDIS_STATUS_REQUEST_ABORTED);
                if (MagiWifiIsConnectedLocked(DevCtx)) {
                    MagiWifiDisconnectHardware(DevCtx, 3u);
                }
            }

            /* WDI_RADIO_STATUS: byte 0 = HardwareState, byte 1 = SoftwareState. */
            rsBuf[0] = hwRadioOn ? 1u : 0u;
            rsBuf[1] = newRadioOn ? 1u : 0u;
            magiwifi_tlv_writer_init(&w, indBuf, sizeof(indBuf));
            (VOID)magiwifi_tlv_put_raw(&w, MAGI_WDI_TLV_RADIO_STATE, rsBuf, sizeof(rsBuf));
            MagiWifiSendIndication(DevCtx, WDI_INDICATION_RADIO_STATUS, WDI_PORT_ID_ADAPTER,
                                   WDI_TRANSACTION_ID_UNSOLICIT, NDIS_STATUS_SUCCESS, indBuf, (ULONG)w.len);
            MagiWifiSendIndication(DevCtx, WDI_INDICATION_SET_RADIO_STATE_COMPLETE, portId, transId,
                                   NDIS_STATUS_SUCCESS, NULL, 0u);
            return;
        }

        case WDI_TASK_SCAN:
        {
            /* Copy input TLVs before completing the task-init command to avoid UAF. */
            UCHAR * copyBuf = NULL;
            KIRQL   oldIrql;
            if (inTlv && inTlvLen > 0u) {
                copyBuf = (UCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, inTlvLen, MAGI_WIFI_POOL_TAG);
                if (!copyBuf) {
                    hdr->Status = NDIS_STATUS_RESOURCES;
                    WifiRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES, bytesWritten);
                    return;
                }
                RtlCopyMemory(copyBuf, inTlv, inTlvLen);
            }
            /* Publish active scan metadata before WifiRequestComplete so WDI_ABORT_TASK sees it immediately. */
            KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
            DevCtx->ScanActive      = TRUE;
            DevCtx->ScanPortId      = portId;
            DevCtx->ScanTransId     = transId;
            DevCtx->ScanReportCount = 0u;
            KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);

            WifiRequestComplete(Request, STATUS_SUCCESS, bytesWritten);
            MagiWifiHandleScanTask(DevCtx, portId, transId, copyBuf, copyBuf ? inTlvLen : 0u);
            if (copyBuf) {
                ExFreePoolWithTag(copyBuf, MAGI_WIFI_POOL_TAG);
            }
            return;
        }

        case WDI_TASK_CONNECT:
        case WDI_TASK_ROAM:
        {
            UCHAR * copyBuf = NULL;
            KIRQL   oldIrql;
            if (inTlv && inTlvLen > 0u) {
                copyBuf = (UCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, inTlvLen, MAGI_WIFI_POOL_TAG);
                if (!copyBuf) {
                    hdr->Status = NDIS_STATUS_RESOURCES;
                    WifiRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES, bytesWritten);
                    return;
                }
                RtlCopyMemory(copyBuf, inTlv, inTlvLen);
            }
            /* Publish active connect metadata before WifiRequestComplete so WDI_ABORT_TASK sees it immediately. */
            KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
            DevCtx->Connecting              = TRUE;
            DevCtx->ConnectingTargetReady   = FALSE;
            DevCtx->ConnectAborted          = FALSE;
            DevCtx->ConnectIndicating       = FALSE;
            DevCtx->ConnectDisconnected     = FALSE;
            DevCtx->ConnectDisconnectReason = 0u;
            DevCtx->DeferredDisassocPending = FALSE;
            DevCtx->ConnectTransId          = transId;
            DevCtx->ConnectPortId           = portId;
            RtlZeroMemory(DevCtx->ConnectingBssid, sizeof(DevCtx->ConnectingBssid));
            DevCtx->AuthRespReceived        = FALSE;
            DevCtx->AuthRespStatusCode      = 0u;
            DevCtx->AuthRespLen             = 0u;
            DevCtx->AssocRespReceived       = FALSE;
            DevCtx->AssocRespStatusCode     = 0u;
            DevCtx->AssocRespLen            = 0u;
            KeClearEvent(&DevCtx->AuthRespEvent);
            KeClearEvent(&DevCtx->AssocRespEvent);
            KeClearEvent(&DevCtx->TaskCancelEvent);
            KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);

            WifiRequestComplete(Request, STATUS_SUCCESS, bytesWritten);
            MagiWifiHandleConnectTask(DevCtx, msgId, portId, transId, copyBuf, copyBuf ? inTlvLen : 0u);
            if (copyBuf) {
                ExFreePoolWithTag(copyBuf, MAGI_WIFI_POOL_TAG);
            }
            return;
        }

        case WDI_TASK_DISCONNECT:
        {
            USHORT reason = 3u;
            magiwifi_tlv_view_t tlv;
            if (inTlv && magiwifi_tlv_find(inTlv, inTlvLen, MAGI_WDI_TLV_DISCONNECT_PARAMETERS, &tlv) && tlv.length >= 8u) {
                reason = magiwifi_rd16_le(tlv.value + 6u);
            }
            WifiRequestComplete(Request, STATUS_SUCCESS, bytesWritten);
            MagiWifiDisconnectHardware(DevCtx, reason);
            MagiWifiSendIndication(DevCtx, WDI_INDICATION_DISCONNECT_COMPLETE, portId, transId, NDIS_STATUS_SUCCESS, NULL, 0u);
            return;
        }

        case WDI_TASK_DOT11_RESET:
        {
            KIRQL oldIrql;
            WifiRequestComplete(Request, STATUS_SUCCESS, bytesWritten);
            MagiWifiStopActiveScanAndComplete(DevCtx, NDIS_STATUS_REQUEST_ABORTED);
            if (MagiWifiIsConnectedLocked(DevCtx)) {
                MagiWifiDisconnectHardware(DevCtx, 3u);
            }
            KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
            DevCtx->PrivacyExemptionCount = 0u;
            RtlZeroMemory(DevCtx->PrivacyExemptions, sizeof(DevCtx->PrivacyExemptions));
            KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);
            MagiWifiClearBssCache(DevCtx);
            MagiWifiSendIndication(DevCtx, WDI_INDICATION_DOT11_RESET_COMPLETE, portId, transId, NDIS_STATUS_SUCCESS, NULL, 0u);
            return;
        }

        case WDI_TASK_CHANGE_OPERATION_MODE:
            WifiRequestComplete(Request, STATUS_SUCCESS, bytesWritten);
            MagiWifiSendIndication(DevCtx, WDI_INDICATION_CHANGE_OPERATION_MODE_COMPLETE, portId, transId, NDIS_STATUS_SUCCESS, NULL, 0u);
            return;

        case WDI_TASK_SET_READY_TO_RECEIVE_INDICATIONS:
            WifiRequestComplete(Request, STATUS_SUCCESS, bytesWritten);
            MagiWifiSendIndication(DevCtx, WDI_INDICATION_SET_READY_TO_RECEIVE_INDICATIONS_COMPLETE, portId, transId, NDIS_STATUS_SUCCESS, NULL, 0u);
            return;

        case WDI_SET_ADD_CIPHER_KEYS:
            hdr->Status = MagiWifiHandleCipherKeys(DevCtx, TRUE, inTlv, inTlvLen);
            WifiRequestComplete(Request, STATUS_SUCCESS, bytesWritten);
            return;

        case WDI_SET_DELETE_CIPHER_KEYS:
            hdr->Status = MagiWifiHandleCipherKeys(DevCtx, FALSE, inTlv, inTlvLen);
            WifiRequestComplete(Request, STATUS_SUCCESS, bytesWritten);
            return;

        case WDI_ABORT_TASK:
            MagiWifiHandleAbortTaskFast(DevCtx, Request);
            return;

        case WDI_SET_FLUSH_BSS_ENTRY:
            MagiWifiClearBssCache(DevCtx);
            WifiRequestComplete(Request, STATUS_SUCCESS, bytesWritten);
            return;

        case WDI_SET_PRIVACY_EXEMPTION_LIST: {
            magiwifi_tlv_reader_t pr;
            magiwifi_tlv_view_t   ptlv;
            KIRQL                 oldIrql;
            ULONG                 cnt = 0u;
            struct {
                USHORT EtherType;
                ULONG  ActionType;
                ULONG  PacketType;
            } tmp[8];

            RtlZeroMemory(tmp, sizeof(tmp));
            if (inTlv && inTlvLen > 0u) {
                magiwifi_tlv_reader_init(&pr, inTlv, inTlvLen);
                while (magiwifi_tlv_next(&pr, &ptlv) && cnt < 8u) {
                    if (ptlv.type == MAGI_WDI_TLV_PRIVACY_EXEMPTION_ENTRY && ptlv.length >= 10u) {
                        /* WDI_TLV_PRIVACY_EXEMPTION_ENTRY: USHORT EtherType (BE), UINT32 ActionType (LE), UINT32 PacketType (LE) */
                        tmp[cnt].EtherType  = (USHORT)(((USHORT)ptlv.value[0] << 8) | (USHORT)ptlv.value[1]);
                        tmp[cnt].ActionType = magiwifi_rd32_le(ptlv.value + 2u);
                        tmp[cnt].PacketType = magiwifi_rd32_le(ptlv.value + 6u);
                        cnt++;
                    }
                }
            }
            KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
            DevCtx->PrivacyExemptionCount = cnt;
            for (ULONG i = 0u; i < cnt; i++) {
                DevCtx->PrivacyExemptions[i].EtherType  = tmp[i].EtherType;
                DevCtx->PrivacyExemptions[i].ActionType = tmp[i].ActionType;
                DevCtx->PrivacyExemptions[i].PacketType = tmp[i].PacketType;
            }
            KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);
            WifiRequestComplete(Request, STATUS_SUCCESS, bytesWritten);
            return;
        }

        case WDI_SET_POWER_STATE:
        case WDI_SET_RECEIVE_PACKET_FILTER:
        case WDI_SET_MULTICAST_LIST:
        case WDI_SET_DEFAULT_KEY_ID:
        case WDI_SET_NETWORK_LIST_OFFLOAD:
        case WDI_SET_END_DWELL_TIME:
        case WDI_SET_AUTO_POWER_SAVE:
        case WDI_SET_ADAPTER_CONFIGURATION:
        case WDI_SET_CONNECTION_QUALITY:
        case WDI_SET_OPERATION_MODE:
        case WDI_SET_RECEIVE_COALESCING:
        case WDI_SET_CLEAR_RECEIVE_COALESCING:
        case WDI_SET_ENCAPSULATION_OFFLOAD:
        case WDI_SET_LOCATION_PRIVACY:
            WifiRequestComplete(Request, STATUS_SUCCESS, bytesWritten);
            return;

        default:
            hdr->Status = NDIS_STATUS_NOT_SUPPORTED;
            MAGI_LOG("unsupported WDI msgId=%u -> STATUS_NOT_SUPPORTED", msgId);
            WifiRequestComplete(Request, STATUS_NOT_SUPPORTED, bytesWritten);
            return;
    }
}

static VOID MagiWifiWdiWorkItem(_In_ WDFWORKITEM WorkItem)
{
    WDFDEVICE             dev = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PMAGI_WIFI_DEVICE_CTX devCtx = MagiWifiGetDeviceCtx(dev);

    if (!devCtx) {
        return;
    }

    (VOID)KeWaitForSingleObject(&devCtx->WdiWorkLock, Executive, KernelMode, FALSE, NULL);
    for (;;) {
        WIFIREQUEST req = NULL;
        KIRQL       oldIrql;

        KeAcquireSpinLock(&devCtx->WdiQueueLock, &oldIrql);
        if (devCtx->WdiQueueCount > 0u) {
            req = devCtx->WdiQueue[devCtx->WdiQueueHead];
            devCtx->WdiQueue[devCtx->WdiQueueHead] = NULL;
            devCtx->WdiQueueHead = (devCtx->WdiQueueHead + 1u) % MAGI_WIFI_WDI_QUEUE_SLOTS;
            devCtx->WdiQueueCount--;
        }
        KeReleaseSpinLock(&devCtx->WdiQueueLock, oldIrql);

        if (!req) {
            break;
        }
        MagiWifiProcessWdiRequest(devCtx, req);
    }
    KeReleaseMutex(&devCtx->WdiWorkLock, FALSE);
}

static VOID MagiWifiEvtSendCommand(_In_ WDFDEVICE Device, _In_ WIFIREQUEST SendRequest)
{
    PMAGI_WIFI_DEVICE_CTX devCtx = MagiWifiGetDeviceCtx(Device);
    KIRQL                 oldIrql;
    BOOLEAN               queued = FALSE;

    if (!devCtx || !devCtx->WdiWorkItem) {
        WifiRequestComplete(SendRequest, STATUS_INVALID_DEVICE_STATE, 0u);
        return;
    }

    /* Fast-path WDI_ABORT_TASK so it is never blocked behind an in-flight scan/connect on WdiWorkItem. */
    if (WifiRequestGetMessageId(SendRequest) == WDI_ABORT_TASK) {
        MagiWifiHandleAbortTaskFast(devCtx, SendRequest);
        return;
    }

    KeAcquireSpinLock(&devCtx->WdiQueueLock, &oldIrql);
    if (devCtx->WdiQueueCount < MAGI_WIFI_WDI_QUEUE_SLOTS) {
        devCtx->WdiQueue[devCtx->WdiQueueTail] = SendRequest;
        devCtx->WdiQueueTail = (devCtx->WdiQueueTail + 1u) % MAGI_WIFI_WDI_QUEUE_SLOTS;
        devCtx->WdiQueueCount++;
        queued = TRUE;
    }
    KeReleaseSpinLock(&devCtx->WdiQueueLock, oldIrql);

    if (!queued) {
        WifiRequestComplete(SendRequest, STATUS_INSUFFICIENT_RESOURCES, 0u);
        return;
    }
    WdfWorkItemEnqueue(devCtx->WdiWorkItem);
}

/* ==================== NetAdapterCx 2.5 TX / RX Packet Queues ==================== */

static VOID MagiWifiEvtTxAdvance(_In_ NETPACKETQUEUE PacketQueue)
{
    PMAGI_WIFI_QUEUE_CTX  qCtx   = MagiWifiGetQueueCtx(PacketQueue);
    PMAGI_WIFI_DEVICE_CTX devCtx = qCtx ? qCtx->DevCtx : NULL;
    NET_RING *            pr;
    NET_RING *            fr;
    UINT32                pi;
    BOOLEAN               isConnected;
    BOOLEAN               pairwiseKeyInstalled;
    UCHAR                 peerIdx;
    UCHAR                 bcMcPeerIdx;
    UCHAR                 lmacId;
    KIRQL                 oldIrql;

    if (!qCtx || !devCtx || !qCtx->Rings) {
        return;
    }

    pr = NetRingCollectionGetPacketRing(qCtx->Rings);
    fr = NetRingCollectionGetFragmentRing(qCtx->Rings);
    pi = pr->BeginIndex;

    KeAcquireSpinLock(&devCtx->StateLock, &oldIrql);
    isConnected          = devCtx->Connected;
    pairwiseKeyInstalled = devCtx->PairwiseKeyInstalled;
    peerIdx              = devCtx->PeerIdx;
    bcMcPeerIdx          = devCtx->BcMcPeerIdx;
    lmacId               = devCtx->LmacId;
    KeReleaseSpinLock(&devCtx->StateLock, oldIrql);

    while (pi != pr->EndIndex) {
        NET_PACKET * pkt = NetRingGetPacketAtIndex(pr, pi);
        if (!pkt->Ignore && pkt->FragmentCount > 0u &&
            qCtx->VaExtension.Enabled && isConnected &&
            devCtx->IfaceBound && devCtx->SdioDetected && devCtx->FirmwareLoaded &&
            InterlockedCompareExchange(&devCtx->HardwareReady, 1, 1) != 0) {
            UCHAR * ethBuf = qCtx->EthScratch;
            UCHAR * txBuf  = qCtx->TxScratch;
            SIZE_T  ethLen = 0u;
            UINT16  fi;
            UINT32  fidx = pkt->FragmentIndex;
            BOOLEAN tooLarge = FALSE;

            for (fi = 0u; fi < pkt->FragmentCount; fi++) {
                NET_FRAGMENT *                 frag  = NetRingGetFragmentAtIndex(fr, fidx);
                NET_FRAGMENT_VIRTUAL_ADDRESS * vaExt = NetExtensionGetFragmentVirtualAddress(
                    &qCtx->VaExtension, fidx);
                const UCHAR *                  va    = (vaExt && vaExt->VirtualAddress)
                                                           ? ((const UCHAR *)vaExt->VirtualAddress + frag->Offset)
                                                           : NULL;
                SIZE_T                         vlen  = (SIZE_T)frag->ValidLength;

                if (vlen > 0u) {
                    if (!va || frag->Offset > frag->Capacity ||
                        vlen > (SIZE_T)(frag->Capacity - frag->Offset) ||
                        vlen > SKW_ETH_MAX_FRAME_BYTES - ethLen) {
                        tooLarge = TRUE;
                        break;
                    }
                    RtlCopyMemory(ethBuf + ethLen, va, vlen);
                    ethLen += vlen;
                }
                fidx = NetRingIncrementIndex(fr, fidx);
            }

            if (!tooLarge && ethLen >= SKW_ETH_HDR_BYTES) {
                skw_tx_desc_meta_t meta;
                SIZE_T             wrappedLen;
                BOOLEAN            encryDis = FALSE;

                USHORT ethType = (USHORT)(((USHORT)ethBuf[12u] << 8) | (USHORT)ethBuf[13u]);
                BOOLEAN useCmdChan = skw_tx_needs_cmd_channel(ethBuf, ethLen) ? TRUE : FALSE;

                if (qCtx->ExemptionActionExtension.Enabled) {
                    const NET_PACKET_WIFI_EXEMPTION_ACTION * ex = WifiExtensionGetExemptionAction(
                        &qCtx->ExemptionActionExtension, pi);
                    if (ex) {
                        if (ex->ExemptionAction == (UINT8)WDI_EXEMPT_ALWAYS) {
                            encryDis = TRUE;
                        } else if (ex->ExemptionAction == (UINT8)WDI_EXEMPT_ON_KEY_MAPPING_KEY_UNAVAILABLE &&
                                   !pairwiseKeyInstalled) {
                            encryDis = TRUE;
                        }
                    }
                } else {
                    BOOLEAN matchedEx = FALSE;
                    BOOLEAN isMcast   = ((ethBuf[0u] & 0x01u) != 0u) ? TRUE : FALSE;
                    KIRQL   exIrql;
                    KeAcquireSpinLock(&devCtx->StateLock, &exIrql);
                    for (ULONG ei = 0u; ei < devCtx->PrivacyExemptionCount && ei < 8u; ei++) {
                        if (devCtx->PrivacyExemptions[ei].EtherType == ethType) {
                            ULONG pt = devCtx->PrivacyExemptions[ei].PacketType;
                            BOOLEAN ptOk = (pt == (ULONG)WDI_EXEMPT_PACKET_TYPE_BOTH) ||
                                           (pt == (ULONG)WDI_EXEMPT_PACKET_TYPE_UNICAST && !isMcast) ||
                                           (pt == (ULONG)WDI_EXEMPT_PACKET_TYPE_MULTICAST && isMcast);
                            if (ptOk) {
                                ULONG act = devCtx->PrivacyExemptions[ei].ActionType;
                                if (act == (ULONG)WDI_EXEMPT_ALWAYS ||
                                    (act == (ULONG)WDI_EXEMPT_ON_KEY_MAPPING_KEY_UNAVAILABLE && !pairwiseKeyInstalled)) {
                                    encryDis = TRUE;
                                }
                                matchedEx = TRUE;
                                break;
                            }
                        }
                    }
                    KeReleaseSpinLock(&devCtx->StateLock, exIrql);
                    if (!matchedEx && ethType == 0x888Eu && !pairwiseKeyInstalled) {
                        encryDis = TRUE;
                    }
                }

                RtlZeroMemory(&meta, sizeof(meta));
                meta.inst_id   = 0u;
                meta.lmac_id   = lmacId;
                /*
                 * Verified SWT6621S STA TX descriptor contract (skw_join + skw_ndo_xmit):
                 * peer_lut uses CMD_JOIN ACK peer_idx for unicast and multicast_idx (< 32)
                 * for multicast/broadcast (falling back to peer_idx if invalid); encry_dis
                 * (word0 bit 14) disables HW encryption for WDI-exempt frames; fix_rate
                 * (word0 bit 15) is set only for STA ARP frames (EtherType 0x0806).
                 * EAPOL/WAPI/TDLS/DHCP/802.3 route via Port 6 SKW_CMD_TX_DATA_FRAME (0x0F).
                 */
                meta.peer_idx  = skw_sta_tx_peer_idx(peerIdx, bcMcPeerIdx, ethBuf, ethLen);
                meta.encry_dis = encryDis ? true : false;
                meta.fix_rate  = skw_sta_tx_needs_fix_rate(ethBuf, ethLen);
                meta.tid       = 0u;

                if (useCmdChan) {
                    USHORT txSeq = MagiWifiAllocSeq(devCtx);
                    wrappedLen = skw_encode_tx_data_frame(
                        txBuf, sizeof(qCtx->TxScratch), 0u, txSeq, &meta, ethBuf, ethLen);
                } else {
                    wrappedLen = skw_tx_wrap_eth_frame(txBuf, sizeof(qCtx->TxScratch), &meta, ethBuf, ethLen);
                }
                if (wrappedLen > 0u && wrappedLen <= MAGI_SDIO_MAX_PACKET_BYTES) {
                    if (ExAcquireRundownProtection(&devCtx->SdioIfaceRundown)) {
                        NTSTATUS qSt = devCtx->SdioIface.QueuePortPacket(
                            devCtx->SdioIface.Header.Context,
                            useCmdChan ? MAGI_SDIO_PORT_WIFI_CMD : MAGI_SDIO_PORT_WIFI_DATA0,
                            txBuf,
                            (ULONG)wrappedLen);
                        ExReleaseRundownProtection(&devCtx->SdioIfaceRundown);
                        if (NT_SUCCESS(qSt)) {
                            InterlockedIncrement64((volatile LONG64 *)&devCtx->TxPackets);
                        } else {
                            InterlockedIncrement64((volatile LONG64 *)&devCtx->TxErrors);
                        }
                    } else {
                        InterlockedIncrement64((volatile LONG64 *)&devCtx->TxErrors);
                    }
                } else {
                    InterlockedIncrement64((volatile LONG64 *)&devCtx->TxErrors);
                }
            } else if (tooLarge) {
                InterlockedIncrement64((volatile LONG64 *)&devCtx->TxErrors);
            }
        }
        pi = NetRingIncrementIndex(pr, pi);
    }

    pr->BeginIndex = pi;
    pr->NextIndex  = pi;
    fr->BeginIndex = fr->EndIndex;
    fr->NextIndex  = fr->EndIndex;
}

static VOID MagiWifiEvtTxSetNotificationEnabled(_In_ NETPACKETQUEUE PacketQueue, _In_ BOOLEAN NotificationEnabled)
{
    UNREFERENCED_PARAMETER(PacketQueue);
    UNREFERENCED_PARAMETER(NotificationEnabled);
}

static VOID MagiWifiEvtTxCancel(_In_ NETPACKETQUEUE PacketQueue)
{
    PMAGI_WIFI_QUEUE_CTX qCtx = MagiWifiGetQueueCtx(PacketQueue);
    if (qCtx && qCtx->Rings) {
        NET_RING * pr = NetRingCollectionGetPacketRing(qCtx->Rings);
        NET_RING * fr = NetRingCollectionGetFragmentRing(qCtx->Rings);
        pr->BeginIndex = pr->EndIndex;
        pr->NextIndex  = pr->EndIndex;
        fr->BeginIndex = fr->EndIndex;
        fr->NextIndex  = fr->EndIndex;
    }
}

static NTSTATUS MagiWifiEvtCreateTxQueue(_In_ NETADAPTER Adapter, _Inout_ NETTXQUEUE_INIT * TxQueueInit)
{
    PMAGI_WIFI_ADAPTER_CTX  aCtx = MagiWifiGetAdapterCtx(Adapter);
    NET_PACKET_QUEUE_CONFIG cfg;
    WDF_OBJECT_ATTRIBUTES   attr;
    NETPACKETQUEUE          queue = NULL;
    PMAGI_WIFI_QUEUE_CTX    qCtx;
    NET_EXTENSION_QUERY     extQuery;
    NTSTATUS                st;

    NET_PACKET_QUEUE_CONFIG_INIT(
        &cfg,
        MagiWifiEvtTxAdvance,
        MagiWifiEvtTxSetNotificationEnabled,
        MagiWifiEvtTxCancel);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, MAGI_WIFI_QUEUE_CTX);
    st = NetTxQueueCreate(TxQueueInit, &attr, &cfg, &queue);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    qCtx         = MagiWifiGetQueueCtx(queue);
    qCtx->DevCtx = aCtx ? aCtx->DevCtx : NULL;
    qCtx->Rings  = NetTxQueueGetRingCollection(queue);

    NET_EXTENSION_QUERY_INIT(
        &extQuery,
        NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME,
        NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1,
        NetExtensionTypeFragment);
    NetTxQueueGetExtension(queue, &extQuery, &qCtx->VaExtension);
    if (!qCtx->VaExtension.Enabled) {
        MAGI_LOG("TX queue virtual address extension not enabled");
        return STATUS_NOT_SUPPORTED;
    }

    NET_EXTENSION_QUERY_INIT(
        &extQuery,
        NET_PACKET_EXTENSION_WIFI_EXEMPTION_ACTION_NAME,
        NET_PACKET_EXTENSION_WIFI_EXEMPTION_ACTION_VERSION_1,
        NetExtensionTypePacket);
    NetTxQueueGetExtension(queue, &extQuery, &qCtx->ExemptionActionExtension);
    return STATUS_SUCCESS;
}

static VOID MagiWifiDrainRxQueue(_In_ PMAGI_WIFI_DEVICE_CTX DevCtx, _In_ NETPACKETQUEUE PacketQueue)
{
    KIRQL   oldIrql;
    BOOLEAN needDrain = FALSE;

    if (!DevCtx) {
        return;
    }
    KeAcquireSpinLock(&DevCtx->RxRingLock, &oldIrql);
    DevCtx->RxNotifyEnabled = FALSE;
    if (DevCtx->RxQueue == PacketQueue && !DevCtx->RxQueueStopped) {
        DevCtx->RxQueueStopped = TRUE;
        DevCtx->RxQueue        = NULL;
        needDrain              = TRUE;
    }
    KeReleaseSpinLock(&DevCtx->RxRingLock, oldIrql);

    if (needDrain) {
        ExWaitForRundownProtectionRelease(&DevCtx->RxQueueRundown);
    }
}

static VOID MagiWifiEvtRxStart(_In_ NETPACKETQUEUE PacketQueue)
{
    PMAGI_WIFI_QUEUE_CTX  qCtx   = MagiWifiGetQueueCtx(PacketQueue);
    PMAGI_WIFI_DEVICE_CTX devCtx = qCtx ? qCtx->DevCtx : NULL;
    KIRQL                 oldIrql;

    if (!devCtx) {
        return;
    }
    KeAcquireSpinLock(&devCtx->RxRingLock, &oldIrql);
    if (devCtx->RxQueueStopped) {
        ExReInitializeRundownProtection(&devCtx->RxQueueRundown);
        devCtx->RxQueueStopped = FALSE;
    }
    devCtx->RxQueue = PacketQueue;
    KeReleaseSpinLock(&devCtx->RxRingLock, oldIrql);
}

static VOID MagiWifiEvtRxStop(_In_ NETPACKETQUEUE PacketQueue)
{
    PMAGI_WIFI_QUEUE_CTX  qCtx   = MagiWifiGetQueueCtx(PacketQueue);
    PMAGI_WIFI_DEVICE_CTX devCtx = qCtx ? qCtx->DevCtx : NULL;

    MagiWifiDrainRxQueue(devCtx, PacketQueue);
}

static VOID MagiWifiEvtRxAdvance(_In_ NETPACKETQUEUE PacketQueue)
{
    PMAGI_WIFI_QUEUE_CTX  qCtx   = MagiWifiGetQueueCtx(PacketQueue);
    PMAGI_WIFI_DEVICE_CTX devCtx = qCtx ? qCtx->DevCtx : NULL;
    NET_RING *            pr;
    NET_RING *            fr;

    if (!qCtx || !devCtx || !qCtx->Rings || !devCtx->RxRing || !qCtx->VaExtension.Enabled) {
        return;
    }

    pr = NetRingCollectionGetPacketRing(qCtx->Rings);
    fr = NetRingCollectionGetFragmentRing(qCtx->Rings);

    while (pr->BeginIndex != pr->EndIndex && fr->BeginIndex != fr->EndIndex) {
        UCHAR * frameBuf  = qCtx->EthScratch;
        ULONG   frameLen  = 0u;
        BOOLEAN popped    = FALSE;
        BOOLEAN haveFrame = FALSE;
        KIRQL   oldIrql;

        KeAcquireSpinLock(&devCtx->RxRingLock, &oldIrql);
        if (devCtx->RxRing && devCtx->RxRing->Count > 0u) {
            MAGI_RX_FRAME_SLOT * slot = &devCtx->RxRing->Slots[devCtx->RxRing->Head];
            popped   = TRUE;
            frameLen = slot->Length;
            if (frameLen >= SKW_ETH_HDR_BYTES && frameLen <= sizeof(qCtx->EthScratch)) {
                RtlCopyMemory(frameBuf, slot->Data, frameLen);
                haveFrame = TRUE;
            }
            devCtx->RxRing->Head = (devCtx->RxRing->Head + 1u) % MAGI_WIFI_RX_RING_SLOTS;
            devCtx->RxRing->Count--;
        }
        KeReleaseSpinLock(&devCtx->RxRingLock, oldIrql);

        if (!popped) {
            break;
        }
        if (!haveFrame) {
            InterlockedIncrement64((volatile LONG64 *)&devCtx->RxDropped);
            continue;
        }

        {
            NET_PACKET *                   pkt  = NetRingGetPacketAtIndex(pr, pr->BeginIndex);
            NET_FRAGMENT *                 frag = NetRingGetFragmentAtIndex(fr, fr->BeginIndex);
            NET_FRAGMENT_VIRTUAL_ADDRESS * va   = NetExtensionGetFragmentVirtualAddress(
                &qCtx->VaExtension, fr->BeginIndex);

            if (!va || !va->VirtualAddress) {
                InterlockedIncrement64((volatile LONG64 *)&devCtx->RxDropped);
                break;
            }
            if (frag->Capacity < frameLen) {
                InterlockedIncrement64((volatile LONG64 *)&devCtx->RxDropped);
                continue;
            }
            RtlCopyMemory(va->VirtualAddress, frameBuf, frameLen);
            frag->ValidLength              = frameLen;
            frag->Offset                   = 0u;
            pkt->FragmentIndex             = fr->BeginIndex;
            pkt->FragmentCount             = 1u;
            pkt->Ignore                    = 0u;
            RtlZeroMemory(&pkt->Layout, sizeof(pkt->Layout));
            pkt->Layout.Layer2Type         = NetPacketLayer2TypeEthernet;
            pkt->Layout.Layer2HeaderLength = SKW_ETH_HDR_BYTES;
            fr->BeginIndex                 = NetRingIncrementIndex(fr, fr->BeginIndex);
            fr->NextIndex                  = fr->BeginIndex;
            pr->BeginIndex                 = NetRingIncrementIndex(pr, pr->BeginIndex);
            pr->NextIndex                  = pr->BeginIndex;
        }
    }
}

static VOID MagiWifiEvtRxSetNotificationEnabled(_In_ NETPACKETQUEUE PacketQueue, _In_ BOOLEAN NotificationEnabled)
{
    PMAGI_WIFI_QUEUE_CTX  qCtx   = MagiWifiGetQueueCtx(PacketQueue);
    PMAGI_WIFI_DEVICE_CTX devCtx = qCtx ? qCtx->DevCtx : NULL;
    KIRQL                 oldIrql;
    BOOLEAN               haveMore = FALSE;

    if (!devCtx) {
        return;
    }

    KeAcquireSpinLock(&devCtx->RxRingLock, &oldIrql);
    devCtx->RxNotifyEnabled = NotificationEnabled;
    if (NotificationEnabled && devCtx->RxRing && devCtx->RxRing->Count > 0u) {
        haveMore = TRUE;
    }
    KeReleaseSpinLock(&devCtx->RxRingLock, oldIrql);

    if (haveMore) {
        NetRxQueueNotifyMoreReceivedPacketsAvailable(PacketQueue);
    }
}

static VOID MagiWifiEvtRxCancel(_In_ NETPACKETQUEUE PacketQueue)
{
    PMAGI_WIFI_QUEUE_CTX  qCtx   = MagiWifiGetQueueCtx(PacketQueue);
    PMAGI_WIFI_DEVICE_CTX devCtx = qCtx ? qCtx->DevCtx : NULL;

    MagiWifiDrainRxQueue(devCtx, PacketQueue);

    if (qCtx && qCtx->Rings) {
        NET_RING * pr = NetRingCollectionGetPacketRing(qCtx->Rings);
        NET_RING * fr = NetRingCollectionGetFragmentRing(qCtx->Rings);
        while (pr->BeginIndex != pr->EndIndex) {
            NET_PACKET * pkt = NetRingGetPacketAtIndex(pr, pr->BeginIndex);
            pkt->Ignore        = 1u;
            pkt->FragmentCount = 0u;
            pr->BeginIndex     = NetRingIncrementIndex(pr, pr->BeginIndex);
        }
        pr->NextIndex  = pr->EndIndex;
        fr->BeginIndex = fr->EndIndex;
        fr->NextIndex  = fr->EndIndex;
    }
}

static NTSTATUS MagiWifiEvtCreateRxQueue(_In_ NETADAPTER Adapter, _Inout_ NETRXQUEUE_INIT * RxQueueInit)
{
    PMAGI_WIFI_ADAPTER_CTX  aCtx = MagiWifiGetAdapterCtx(Adapter);
    PMAGI_WIFI_DEVICE_CTX   devCtx = aCtx ? aCtx->DevCtx : NULL;
    NET_PACKET_QUEUE_CONFIG cfg;
    WDF_OBJECT_ATTRIBUTES   attr;
    NETPACKETQUEUE          queue = NULL;
    PMAGI_WIFI_QUEUE_CTX    qCtx;
    NET_EXTENSION_QUERY     extQuery;
    KIRQL                   oldIrql;
    NTSTATUS                st;

    NET_PACKET_QUEUE_CONFIG_INIT(
        &cfg,
        MagiWifiEvtRxAdvance,
        MagiWifiEvtRxSetNotificationEnabled,
        MagiWifiEvtRxCancel);
    cfg.EvtStart = MagiWifiEvtRxStart;
    cfg.EvtStop  = MagiWifiEvtRxStop;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, MAGI_WIFI_QUEUE_CTX);
    st = NetRxQueueCreate(RxQueueInit, &attr, &cfg, &queue);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    qCtx         = MagiWifiGetQueueCtx(queue);
    qCtx->DevCtx = devCtx;
    qCtx->Rings  = NetRxQueueGetRingCollection(queue);

    NET_EXTENSION_QUERY_INIT(
        &extQuery,
        NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME,
        NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1,
        NetExtensionTypeFragment);
    NetRxQueueGetExtension(queue, &extQuery, &qCtx->VaExtension);
    if (!qCtx->VaExtension.Enabled) {
        MAGI_LOG("RX queue virtual address extension not enabled");
        return STATUS_NOT_SUPPORTED;
    }

    if (devCtx) {
        KeAcquireSpinLock(&devCtx->RxRingLock, &oldIrql);
        ExReInitializeRundownProtection(&devCtx->RxQueueRundown);
        devCtx->RxQueueStopped  = FALSE;
        devCtx->RxNotifyEnabled = FALSE;
        devCtx->RxQueue         = queue;
        KeReleaseSpinLock(&devCtx->RxRingLock, oldIrql);
    }
    return STATUS_SUCCESS;
}

/* ==================== WiFiCx Capabilities & Adapter Creation ==================== */

static NTSTATUS MagiWifiConfigureDeviceCapabilities(_In_ PMAGI_WIFI_DEVICE_CTX DevCtx)
{
    WIFI_DEVICE_CAPABILITIES  devCaps;
    WIFI_STATION_CAPABILITIES staCaps;
    WIFI_BAND_INFO            bands[2];
    WIFI_BAND_CAPABILITIES    bandCaps;
    WIFI_PHY_CAPABILITIES     phyCaps;
    NTSTATUS                  st;

    /* 1. Device capabilities */
    WIFI_DEVICE_CAPABILITIES_INIT(&devCaps);
    devCaps.HardwareRadioState = DevCtx->HardwareRadioOn;
    devCaps.SoftwareRadioState = DevCtx->SoftwareRadioOn;
    RtlCopyMemory(devCaps.FirmwareVersion, "SWT6621S-SDIO", 14u);
    devCaps.NumRxStreams = 1u;
    devCaps.NumTxStreams = 1u;
    devCaps.NumRadios    = 1u;
    devCaps.BluetoothCoexistenceSupport = WDI_BLUETOOTH_COEXISTENCE_PERFORMANCE_MAINTAINED;

    st = WifiDeviceSetDeviceCapabilities(DevCtx->Device, &devCaps);
    if (!NT_SUCCESS(st)) {
        MAGI_LOG("WifiDeviceSetDeviceCapabilities failed st=0x%x", st);
        return st;
    }

    /* 2. Station capabilities */
    WIFI_STATION_CAPABILITIES_INIT(&staCaps);
    staCaps.ScanSSIDListSize              = 8u;
    staCaps.DesiredSSIDListSize           = 4u;
    staCaps.PrivacyExemptionListSize      = 8u;
    staCaps.KeyMappingTableSize           = 16u;
    staCaps.DefaultKeyTableSize           = 4u;
    staCaps.WEPKeyValueMaxLength          = 13u;
    staCaps.MaxNumPerSTA                  = 4u;
    staCaps.SupportedQOSFlags             = 1u;
    staCaps.MFPCapable                    = 1u;
    staCaps.AutoPowerSaveMode             = FALSE;
    staCaps.BSSListCachemanagement        = FALSE;
    staCaps.ConnectBSSSelectionOverride   = FALSE;
    staCaps.MaxNetworkOffloadListSize     = 0u;
    staCaps.NumSupportedUnicastAlgorithms       = RTL_NUMBER_OF(g_MagiUnicastAlgos);
    staCaps.UnicastAlgorithmsList               = g_MagiUnicastAlgos;
    staCaps.NumSupportedMulticastDataAlgorithms = RTL_NUMBER_OF(g_MagiMulticastAlgos);
    staCaps.MulticastDataAlgorithmsList         = g_MagiMulticastAlgos;
    staCaps.NumSupportedMulticastMgmtAlgorithms = RTL_NUMBER_OF(g_MagiMulticastMgmtAlgos);
    staCaps.MulticastMgmtAlgorithmsList         = g_MagiMulticastMgmtAlgos;

    st = WifiDeviceSetStationCapabilities(DevCtx->Device, &staCaps);
    if (!NT_SUCCESS(st)) {
        MAGI_LOG("WifiDeviceSetStationCapabilities failed st=0x%x", st);
        return st;
    }

    /* 3. Band capabilities (2.4 GHz + 5 GHz) */
    RtlZeroMemory(bands, sizeof(bands));
    bands[0].BandID               = WDI_BAND_ID_2400;
    bands[0].BandState            = TRUE;
    bands[0].NumValidPhyTypes     = RTL_NUMBER_OF(g_MagiPhyTypes2G);
    bands[0].ValidPhyTypeList     = g_MagiPhyTypes2G;
    bands[0].NumValidChannelTypes = RTL_NUMBER_OF(g_MagiChannels2G);
    bands[0].ValidChannelTypes    = g_MagiChannels2G;
    bands[0].NumChannelWidths     = RTL_NUMBER_OF(g_MagiChannelWidths2G);
    bands[0].ChannelWidthList     = g_MagiChannelWidths2G;

    bands[1].BandID               = WDI_BAND_ID_5000;
    bands[1].BandState            = TRUE;
    bands[1].NumValidPhyTypes     = RTL_NUMBER_OF(g_MagiPhyTypes5G);
    bands[1].ValidPhyTypeList     = g_MagiPhyTypes5G;
    bands[1].NumValidChannelTypes = RTL_NUMBER_OF(g_MagiChannels5G);
    bands[1].ValidChannelTypes    = g_MagiChannels5G;
    bands[1].NumChannelWidths     = RTL_NUMBER_OF(g_MagiChannelWidths5G);
    bands[1].ChannelWidthList     = g_MagiChannelWidths5G;

    WIFI_BAND_CAPABILITIES_INIT(&bandCaps);
    bandCaps.NumBands     = RTL_NUMBER_OF(bands);
    bandCaps.BandInfoList = bands;

    st = WifiDeviceSetBandCapabilities(DevCtx->Device, &bandCaps);
    if (!NT_SUCCESS(st)) {
        MAGI_LOG("WifiDeviceSetBandCapabilities failed st=0x%x", st);
        return st;
    }

    /* 4. PHY capabilities (11b, 11a, 11g, 11n, 11ac, 11ax from static const table) */
    WIFI_PHY_CAPABILITIES_INIT(&phyCaps);
    phyCaps.NumPhyTypes = RTL_NUMBER_OF(g_MagiPhyInfos);
    phyCaps.PhyInfoList = (WIFI_PHY_INFO *)g_MagiPhyInfos;

    st = WifiDeviceSetPhyCapabilities(DevCtx->Device, &phyCaps);
    if (!NT_SUCCESS(st)) {
        MAGI_LOG("WifiDeviceSetPhyCapabilities failed st=0x%x", st);
        return st;
    }

    return STATUS_SUCCESS;
}

static VOID MagiWifiEvtAdapterCleanup(_In_ WDFOBJECT AdapterObject)
{
    PMAGI_WIFI_ADAPTER_CTX aCtx = MagiWifiGetAdapterCtx((NETADAPTER)AdapterObject);
    PMAGI_WIFI_DEVICE_CTX  devCtx = aCtx ? aCtx->DevCtx : NULL;
    KIRQL                  oldIrql;
    BOOLEAN                cleared = FALSE;

    if (!devCtx) {
        return;
    }

    KeAcquireSpinLock(&devCtx->StateLock, &oldIrql);
    if (devCtx->Adapter == (NETADAPTER)AdapterObject) {
        devCtx->Adapter = NULL;
        cleared         = TRUE;
    }
    KeReleaseSpinLock(&devCtx->StateLock, oldIrql);

    if (cleared) {
        /* NETADAPTER cleanup runs at PASSIVE_LEVEL during PnP stop/delete. */
        NT_ASSERT(KeGetCurrentIrql() <= APC_LEVEL);
        if (KeGetCurrentIrql() <= APC_LEVEL) {
            ExWaitForRundownProtectionRelease(&devCtx->AdapterRundown);
        }
    }
}

static NTSTATUS MagiWifiEvtCreateAdapter(_In_ WDFDEVICE Device, _Inout_ NETADAPTER_INIT * AdapterInit)
{
    PMAGI_WIFI_DEVICE_CTX              devCtx = MagiWifiGetDeviceCtx(Device);
    NET_ADAPTER_DATAPATH_CALLBACKS     dpCallbacks;
    WDF_OBJECT_ATTRIBUTES              attr;
    NETADAPTER                         adapter = NULL;
    PMAGI_WIFI_ADAPTER_CTX             aCtx;
    NET_ADAPTER_LINK_LAYER_ADDRESS     macAddr;
    NET_ADAPTER_LINK_LAYER_CAPABILITIES linkCaps;
    NET_ADAPTER_TX_CAPABILITIES        txCaps;
    NET_ADAPTER_RX_CAPABILITIES        rxCaps;
    WIFI_ADAPTER_WAKE_CAPABILITIES     wakeCaps;
    UCHAR                              permMac[6];
    UCHAR                              currMac[6];
    NTSTATUS                           st;

    if (!devCtx) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (WifiAdapterInitGetType(AdapterInit) != WIFI_ADAPTER_EXTENSIBLE_STATION) {
        MAGI_LOG("unsupported adapter type %u", (UINT)WifiAdapterInitGetType(AdapterInit));
        return STATUS_NOT_SUPPORTED;
    }

    NET_ADAPTER_DATAPATH_CALLBACKS_INIT(
        &dpCallbacks,
        MagiWifiEvtCreateTxQueue,
        MagiWifiEvtCreateRxQueue);
    NetAdapterInitSetDatapathCallbacks(AdapterInit, &dpCallbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, MAGI_WIFI_ADAPTER_CTX);
    attr.EvtCleanupCallback = MagiWifiEvtAdapterCleanup;
    st = NetAdapterCreate(AdapterInit, &attr, &adapter);
    if (!NT_SUCCESS(st)) {
        MAGI_LOG("NetAdapterCreate failed st=0x%x", st);
        return st;
    }

    aCtx         = MagiWifiGetAdapterCtx(adapter);
    aCtx->DevCtx = devCtx;

    st = WifiAdapterInitialize(adapter);
    if (!NT_SUCCESS(st)) {
        MAGI_LOG("WifiAdapterInitialize failed st=0x%x", st);
        return st;
    }

    {
        KIRQL oldIrql;

        KeAcquireSpinLock(&devCtx->StateLock, &oldIrql);
        RtlCopyMemory(permMac, devCtx->HasFwMac ? devCtx->FwMac : devCtx->MacAddr, 6u);
        RtlCopyMemory(currMac, devCtx->MacAddr, 6u);
        KeReleaseSpinLock(&devCtx->StateLock, oldIrql);

        NET_ADAPTER_LINK_LAYER_ADDRESS_INIT(&macAddr, 6u, permMac);
        NetAdapterSetPermanentLinkLayerAddress(adapter, &macAddr);
        NET_ADAPTER_LINK_LAYER_ADDRESS_INIT(&macAddr, 6u, currMac);
        NetAdapterSetCurrentLinkLayerAddress(adapter, &macAddr);
    }
    NetAdapterSetLinkLayerMtuSize(adapter, SKW_ETH_MTU_BYTES);

    NET_ADAPTER_LINK_LAYER_CAPABILITIES_INIT(&linkCaps, MAGI_WIFI_LINK_SPEED_BPS, MAGI_WIFI_LINK_SPEED_BPS);
    NetAdapterSetLinkLayerCapabilities(adapter, &linkCaps);

    NET_ADAPTER_TX_CAPABILITIES_INIT(&txCaps, 1u);
    NET_ADAPTER_RX_CAPABILITIES_INIT_SYSTEM_MANAGED(&rxCaps, SKW_ETH_MAX_FRAME_BYTES, 1u);
    NetAdapterSetDataPathCapabilities(adapter, &txCaps, &rxCaps);

    WIFI_ADAPTER_WAKE_CAPABILITIES_INIT(&wakeCaps);
    WifiAdapterSetWakeCapabilities(adapter, &wakeCaps);

    {
        KIRQL oldIrql;
        KeAcquireSpinLock(&devCtx->StateLock, &oldIrql);
        devCtx->Adapter = adapter;
        ExReInitializeRundownProtection(&devCtx->AdapterRundown);
        KeReleaseSpinLock(&devCtx->StateLock, oldIrql);
    }
    MagiWifiUpdateLinkState(devCtx, FALSE);

    st = NetAdapterStart(adapter);
    if (!NT_SUCCESS(st)) {
        KIRQL   oldIrql;
        BOOLEAN cleared = FALSE;
        MAGI_LOG("NetAdapterStart failed st=0x%x", st);
        KeAcquireSpinLock(&devCtx->StateLock, &oldIrql);
        if (devCtx->Adapter == adapter) {
            devCtx->Adapter = NULL;
            cleared         = TRUE;
        }
        KeReleaseSpinLock(&devCtx->StateLock, oldIrql);
        if (cleared) {
            ExWaitForRundownProtectionRelease(&devCtx->AdapterRundown);
        }
        return st;
    }

    MAGI_LOG("adapter started mac=%02x:%02x:%02x:%02x:%02x:%02x",
             currMac[0], currMac[1], currMac[2],
             currMac[3], currMac[4], currMac[5]);
    return STATUS_SUCCESS;
}

static NTSTATUS MagiWifiEvtCreateWifiDirectDevice(
    _In_ WDFDEVICE Device,
    _Inout_ WIFIDIRECT_DEVICE_INIT * WifiDirectDeviceInit)
{
    WIFIDIRECTDEVICE wfdDev = NULL;
    NTSTATUS         st;

    UNREFERENCED_PARAMETER(Device);
    st = WifiDirectDeviceCreate(WifiDirectDeviceInit, WDF_NO_OBJECT_ATTRIBUTES, &wfdDev);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    return WifiDirectDeviceInitialize(wfdDev);
}

/* ==================== SDIO Teardown & PnP / Power Callbacks ==================== */

static VOID MagiWifiSignalAllWaiters(_Inout_ PMAGI_WIFI_DEVICE_CTX DevCtx)
{
    KIRQL oldIrql;

    KeSetEvent(&DevCtx->TeardownEvent, IO_NO_INCREMENT, FALSE);
    KeSetEvent(&DevCtx->TaskCancelEvent, IO_NO_INCREMENT, FALSE);

    KeAcquireSpinLock(&DevCtx->AckLock, &oldIrql);
    DevCtx->AckPending  = FALSE;
    DevCtx->AckReceived = FALSE;
    KeReleaseSpinLock(&DevCtx->AckLock, oldIrql);

    KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
    KeSetEvent(&DevCtx->AuthRespEvent, IO_NO_INCREMENT, FALSE);
    KeSetEvent(&DevCtx->AssocRespEvent, IO_NO_INCREMENT, FALSE);
    KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);
}

/*
 * Strict causal flush order (called after HardwareReady = 0 + SignalAllWaiters):
 *   1. WdiWorkItem      (drains any ScanTask that might start ScanTimer)
 *   2. ScanTimer        (drains any timer DPC that might enqueue StopScanWorkItem)
 *   3. StopScanWorkItem (drains any queued stop-scan worker)
 */
static VOID MagiWifiFlushAsyncWork(_Inout_ PMAGI_WIFI_DEVICE_CTX DevCtx)
{
    if (!DevCtx) {
        return;
    }
    if (DevCtx->WdiWorkItem) {
        WdfWorkItemFlush(DevCtx->WdiWorkItem);
    }
    if (DevCtx->ScanTimer) {
        (VOID)WdfTimerStop(DevCtx->ScanTimer, TRUE);
    }
    if (DevCtx->StopScanWorkItem) {
        WdfWorkItemFlush(DevCtx->StopScanWorkItem);
    }
}

static VOID MagiWifiReleaseSdioBinding(_Inout_ PMAGI_WIFI_DEVICE_CTX DevCtx)
{
    KIRQL oldIrql;

    if (!DevCtx) {
        return;
    }
    InterlockedExchange(&DevCtx->HardwareReady, 0);
    InterlockedExchange(&DevCtx->BringUpActive, 0);
    MagiWifiSignalAllWaiters(DevCtx);
    MagiWifiFlushAsyncWork(DevCtx);

    if (DevCtx->IfaceBound) {
        /* Drain all in-flight SdioIface callers (TX/CMD) before closing/dereferencing the bus interface. */
        ExWaitForRundownProtectionRelease(&DevCtx->SdioIfaceRundown);

        if (DevCtx->DevOpened) {
            UCHAR  cmdBuf[16];
            USHORT seq = MagiWifiAllocSeq(DevCtx);
            SIZE_T cmdLen = skw_encode_close_dev(cmdBuf, sizeof(cmdBuf), 0u, seq);
            if (cmdLen > 0u) {
                (VOID)DevCtx->SdioIface.SendPortPacket(
                    DevCtx->SdioIface.Header.Context,
                    MAGI_SDIO_PORT_WIFI_CMD,
                    cmdBuf,
                    (ULONG)cmdLen);
            }
            DevCtx->DevOpened = FALSE;
        }

        if (DevCtx->CmdPortReg) {
            DevCtx->SdioIface.UnregisterPort(DevCtx->SdioIface.Header.Context, MAGI_SDIO_PORT_WIFI_CMD);
            DevCtx->CmdPortReg = FALSE;
        }
        if (DevCtx->Data0PortReg) {
            DevCtx->SdioIface.UnregisterPort(DevCtx->SdioIface.Header.Context, MAGI_SDIO_PORT_WIFI_DATA0);
            DevCtx->Data0PortReg = FALSE;
        }
        if (DevCtx->Data1PortReg) {
            DevCtx->SdioIface.UnregisterPort(DevCtx->SdioIface.Header.Context, MAGI_SDIO_PORT_WIFI_DATA1);
            DevCtx->Data1PortReg = FALSE;
        }
        if (DevCtx->ServiceEnabled) {
            (VOID)DevCtx->SdioIface.SetServiceState(
                DevCtx->SdioIface.Header.Context, MagiSdioServiceWifi, FALSE);
            DevCtx->ServiceEnabled = FALSE;
        }
        if (DevCtx->SdioIface.Header.InterfaceDereference) {
            DevCtx->SdioIface.Header.InterfaceDereference(DevCtx->SdioIface.Header.Context);
        }
        RtlZeroMemory(&DevCtx->SdioIface, sizeof(DevCtx->SdioIface));
        DevCtx->IfaceBound = FALSE;
    }

    /* Reset connection, scan, and RX ring state cleanly on teardown. */
    KeAcquireSpinLock(&DevCtx->StateLock, &oldIrql);
    DevCtx->Connected               = FALSE;
    DevCtx->PairwiseKeyInstalled    = FALSE;
    DevCtx->PrivacyExemptionCount   = 0u;
    RtlZeroMemory(DevCtx->PrivacyExemptions, sizeof(DevCtx->PrivacyExemptions));
    DevCtx->Connecting              = FALSE;
    DevCtx->ConnectingTargetReady   = FALSE;
    DevCtx->ConnectAborted          = FALSE;
    DevCtx->ConnectIndicating       = FALSE;
    DevCtx->ConnectDisconnected     = FALSE;
    DevCtx->ConnectDisconnectReason = 0u;
    DevCtx->DeferredDisassocPending = FALSE;
    DevCtx->ScanActive              = FALSE;
    DevCtx->AuthRespReceived        = FALSE;
    DevCtx->AuthRespLen             = 0u;
    DevCtx->AssocRespReceived       = FALSE;
    DevCtx->AssocRespLen            = 0u;
    KeReleaseSpinLock(&DevCtx->StateLock, oldIrql);

    KeAcquireSpinLock(&DevCtx->RxRingLock, &oldIrql);
    if (DevCtx->RxRing) {
        DevCtx->RxRing->Head  = 0u;
        DevCtx->RxRing->Tail  = 0u;
        DevCtx->RxRing->Count = 0u;
    }
    KeReleaseSpinLock(&DevCtx->RxRingLock, oldIrql);
}

static NTSTATUS MagiWifiEvtPrepareHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated)
{
    PMAGI_WIFI_DEVICE_CTX devCtx = MagiWifiGetDeviceCtx(Device);
    MAGI_SDIO_BUS_INFO    busInfo;
    NTSTATUS              st;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    if (!devCtx) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    KeClearEvent(&devCtx->TeardownEvent);
    KeClearEvent(&devCtx->TaskCancelEvent);

    RtlZeroMemory(&devCtx->SdioIface, sizeof(devCtx->SdioIface));
    st = WdfFdoQueryForInterface(
        Device,
        &GUID_MAGI_SDIO_INTERFACE,
        (PINTERFACE)&devCtx->SdioIface,
        (USHORT)sizeof(MAGI_SDIO_INTERFACE_V1),
        MAGI_SDIO_IFACE_VERSION_1,
        NULL);
    if (!NT_SUCCESS(st)) {
        MAGI_LOG("WdfFdoQueryForInterface(GUID_MAGI_SDIO_INTERFACE) failed st=0x%x", st);
        return st;
    }

    if (devCtx->SdioIface.Header.Size < sizeof(MAGI_SDIO_INTERFACE_V1) ||
        devCtx->SdioIface.Header.Version != MAGI_SDIO_IFACE_VERSION_1 ||
        !devCtx->SdioIface.Header.InterfaceDereference ||
        !devCtx->SdioIface.RegisterPort ||
        !devCtx->SdioIface.UnregisterPort ||
        !devCtx->SdioIface.SetServiceState ||
        !devCtx->SdioIface.SendPortPacket ||
        !devCtx->SdioIface.QueuePortPacket ||
        !devCtx->SdioIface.QueryBusInfo) {
        if (devCtx->SdioIface.Header.InterfaceDereference) {
            devCtx->SdioIface.Header.InterfaceDereference(devCtx->SdioIface.Header.Context);
        }
        RtlZeroMemory(&devCtx->SdioIface, sizeof(devCtx->SdioIface));
        return STATUS_REVISION_MISMATCH;
    }
    ExReInitializeRundownProtection(&devCtx->SdioIfaceRundown);
    devCtx->IfaceBound = TRUE;

    RtlZeroMemory(&busInfo, sizeof(busInfo));
    busInfo.Size = sizeof(busInfo);
    if (NT_SUCCESS(devCtx->SdioIface.QueryBusInfo(devCtx->SdioIface.Header.Context, &busInfo))) {
        KIRQL oldIrql;
        devCtx->SdioDetected   = busInfo.SdioDetected;
        devCtx->FirmwareLoaded = busInfo.FirmwareLoaded;
        KeAcquireSpinLock(&devCtx->StateLock, &oldIrql);
        if (!devCtx->HasFwMac && !devCtx->HasPortMac && magiwifi_mac_is_valid_unicast(busInfo.MacAddr)) {
            RtlCopyMemory(devCtx->MacAddr, busInfo.MacAddr, 6u);
        }
        KeReleaseSpinLock(&devCtx->StateLock, oldIrql);
    }

    st = devCtx->SdioIface.RegisterPort(
        devCtx->SdioIface.Header.Context, MAGI_SDIO_PORT_WIFI_CMD, MagiWifiSdioRxCallback, devCtx);
    if (!NT_SUCCESS(st)) {
        goto fail;
    }
    devCtx->CmdPortReg = TRUE;

    st = devCtx->SdioIface.RegisterPort(
        devCtx->SdioIface.Header.Context, MAGI_SDIO_PORT_WIFI_DATA0, MagiWifiSdioRxCallback, devCtx);
    if (!NT_SUCCESS(st)) {
        goto fail;
    }
    devCtx->Data0PortReg = TRUE;

    st = devCtx->SdioIface.RegisterPort(
        devCtx->SdioIface.Header.Context, MAGI_SDIO_PORT_WIFI_DATA1, MagiWifiSdioRxCallback, devCtx);
    if (!NT_SUCCESS(st)) {
        goto fail;
    }
    devCtx->Data1PortReg = TRUE;

    st = devCtx->SdioIface.SetServiceState(
        devCtx->SdioIface.Header.Context, MagiSdioServiceWifi, TRUE);
    if (NT_SUCCESS(st)) {
        devCtx->ServiceEnabled = TRUE;
    } else {
        MAGI_LOG("SetServiceState(Wifi, TRUE) returned st=0x%x", st);
    }

    (VOID)MagiWifiBringUpFirmware(devCtx);

    st = MagiWifiConfigureDeviceCapabilities(devCtx);
    if (!NT_SUCCESS(st)) {
        goto fail;
    }

    InterlockedExchange(&devCtx->HardwareReady, 1);

    MAGI_LOG("PrepareHardware ok sdio=%u fw=%u open=%u",
             devCtx->SdioDetected ? 1u : 0u,
             devCtx->FirmwareLoaded ? 1u : 0u,
             devCtx->DevOpened ? 1u : 0u);
    return STATUS_SUCCESS;

fail:
    MagiWifiReleaseSdioBinding(devCtx);
    return st;
}

static NTSTATUS MagiWifiEvtReleaseHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesTranslated)
{
    PMAGI_WIFI_DEVICE_CTX devCtx = MagiWifiGetDeviceCtx(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    MAGI_LOG("ReleaseHardware");
    if (devCtx) {
        MagiWifiReleaseSdioBinding(devCtx);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS MagiWifiEvtD0Entry(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState)
{
    PMAGI_WIFI_DEVICE_CTX devCtx = MagiWifiGetDeviceCtx(Device);

    if (devCtx && devCtx->IfaceBound) {
        KeClearEvent(&devCtx->TeardownEvent);
        KeClearEvent(&devCtx->TaskCancelEvent);

        if (PreviousState != WdfPowerDeviceD3Final) {
            NTSTATUS svcSt = STATUS_SUCCESS;
            NTSTATUS fwSt;
            BOOLEAN  enabledHere = FALSE;

            if (!ExAcquireRundownProtection(&devCtx->SdioIfaceRundown)) {
                InterlockedExchange(&devCtx->HardwareReady, 0);
                InterlockedExchange(&devCtx->BringUpActive, 0);
                KeSetEvent(&devCtx->TeardownEvent, IO_NO_INCREMENT, FALSE);
                return STATUS_DEVICE_NOT_READY;
            }

            {
                MAGI_SDIO_BUS_INFO busInfo;
                KIRQL              oldIrql;

                RtlZeroMemory(&busInfo, sizeof(busInfo));
                busInfo.Size = sizeof(busInfo);
                if (NT_SUCCESS(devCtx->SdioIface.QueryBusInfo(devCtx->SdioIface.Header.Context, &busInfo))) {
                    devCtx->SdioDetected   = busInfo.SdioDetected;
                    devCtx->FirmwareLoaded = busInfo.FirmwareLoaded;
                    KeAcquireSpinLock(&devCtx->StateLock, &oldIrql);
                    if (!devCtx->HasFwMac && !devCtx->HasPortMac &&
                        magiwifi_mac_is_valid_unicast(busInfo.MacAddr)) {
                        RtlCopyMemory(devCtx->MacAddr, busInfo.MacAddr, 6u);
                    }
                    KeReleaseSpinLock(&devCtx->StateLock, oldIrql);
                }
                if (!devCtx->ServiceEnabled) {
                    svcSt = devCtx->SdioIface.SetServiceState(
                        devCtx->SdioIface.Header.Context, MagiSdioServiceWifi, TRUE);
                    if (NT_SUCCESS(svcSt)) {
                        devCtx->ServiceEnabled = TRUE;
                        enabledHere            = TRUE;
                    } else {
                        MAGI_LOG("D0Entry SetServiceState(Wifi, TRUE) st=0x%x", svcSt);
                    }
                }
            }
            ExReleaseRundownProtection(&devCtx->SdioIfaceRundown);

            if (!NT_SUCCESS(svcSt) && devCtx->SdioDetected && devCtx->FirmwareLoaded) {
                InterlockedExchange(&devCtx->HardwareReady, 0);
                InterlockedExchange(&devCtx->BringUpActive, 0);
                KeSetEvent(&devCtx->TeardownEvent, IO_NO_INCREMENT, FALSE);
                return svcSt;
            }

            fwSt = MagiWifiBringUpFirmware(devCtx);
            if (!NT_SUCCESS(fwSt)) {
                MAGI_LOG("D0Entry MagiWifiBringUpFirmware failed st=0x%x", fwSt);
                InterlockedExchange(&devCtx->HardwareReady, 0);
                InterlockedExchange(&devCtx->BringUpActive, 0);
                KeSetEvent(&devCtx->TeardownEvent, IO_NO_INCREMENT, FALSE);
                if (enabledHere && ExAcquireRundownProtection(&devCtx->SdioIfaceRundown)) {
                    (VOID)devCtx->SdioIface.SetServiceState(
                        devCtx->SdioIface.Header.Context, MagiSdioServiceWifi, FALSE);
                    devCtx->ServiceEnabled = FALSE;
                    ExReleaseRundownProtection(&devCtx->SdioIfaceRundown);
                }
                return fwSt;
            }
        }

        /* Publish HardwareReady = 1 strictly after CP bring-up completes cleanly. */
        InterlockedExchange(&devCtx->HardwareReady, 1);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS MagiWifiEvtD0Exit(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    PMAGI_WIFI_DEVICE_CTX devCtx = MagiWifiGetDeviceCtx(Device);
    KIRQL                 oldIrql;
    BOOLEAN               wasConnected = FALSE;
    USHORT                connPortId = 0u;
    UCHAR                 connBssid[6];

    UNREFERENCED_PARAMETER(TargetState);
    RtlZeroMemory(connBssid, sizeof(connBssid));

    if (devCtx) {
        InterlockedExchange(&devCtx->HardwareReady, 0);
        InterlockedExchange(&devCtx->BringUpActive, 0);
        MagiWifiSignalAllWaiters(devCtx);
        MagiWifiFlushAsyncWork(devCtx);
        MagiWifiCompleteScan(devCtx, NDIS_STATUS_SUCCESS);

        KeAcquireSpinLock(&devCtx->StateLock, &oldIrql);
        wasConnected                    = devCtx->Connected;
        connPortId                      = devCtx->ConnectedPortId;
        RtlCopyMemory(connBssid, devCtx->ConnectedBssid, 6u);
        devCtx->Connected               = FALSE;
        devCtx->PairwiseKeyInstalled    = FALSE;
        devCtx->Connecting              = FALSE;
        devCtx->ConnectingTargetReady   = FALSE;
        devCtx->ConnectAborted          = FALSE;
        devCtx->ConnectIndicating       = FALSE;
        devCtx->ConnectDisconnected     = FALSE;
        devCtx->ConnectDisconnectReason = 0u;
        devCtx->DeferredDisassocPending = FALSE;
        devCtx->ScanActive              = FALSE;
        devCtx->AuthRespReceived        = FALSE;
        devCtx->AuthRespLen             = 0u;
        devCtx->AssocRespReceived       = FALSE;
        devCtx->AssocRespLen            = 0u;
        KeReleaseSpinLock(&devCtx->StateLock, oldIrql);

        KeAcquireSpinLock(&devCtx->RxRingLock, &oldIrql);
        if (devCtx->RxRing) {
            devCtx->RxRing->Head  = 0u;
            devCtx->RxRing->Tail  = 0u;
            devCtx->RxRing->Count = 0u;
        }
        KeReleaseSpinLock(&devCtx->RxRingLock, oldIrql);

        /*
         * Cleanly disconnect, close STA instance 0, and release the Wi-Fi CP service
         * refcount so D3->D0 resume works whether magisdio.sys stayed in D0 (e.g. BT
         * active / selective suspend) or power-cycled the SDIO bus.
         */
        if (devCtx->IfaceBound && ExAcquireRundownProtection(&devCtx->SdioIfaceRundown)) {
            (VOID)KeWaitForSingleObject(&devCtx->CmdMutex, Executive, KernelMode, FALSE, NULL);
            if (wasConnected && devCtx->SdioDetected && devCtx->FirmwareLoaded) {
                UCHAR  discBuf[32];
                USHORT discSeq = MagiWifiAllocSeq(devCtx);
                SIZE_T discLen = skw_encode_disconnect(discBuf, sizeof(discBuf), 0u, discSeq, 0u, 3u);
                if (discLen > 0u) {
                    (VOID)devCtx->SdioIface.SendPortPacket(
                        devCtx->SdioIface.Header.Context,
                        MAGI_SDIO_PORT_WIFI_CMD,
                        discBuf,
                        (ULONG)discLen);
                }
            }
            if (devCtx->DevOpened) {
                if (devCtx->SdioDetected && devCtx->FirmwareLoaded) {
                    UCHAR  closeBuf[16];
                    USHORT closeSeq = MagiWifiAllocSeq(devCtx);
                    SIZE_T closeLen = skw_encode_close_dev(closeBuf, sizeof(closeBuf), 0u, closeSeq);
                    if (closeLen > 0u) {
                        (VOID)devCtx->SdioIface.SendPortPacket(
                            devCtx->SdioIface.Header.Context,
                            MAGI_SDIO_PORT_WIFI_CMD,
                            closeBuf,
                            (ULONG)closeLen);
                    }
                }
                devCtx->DevOpened = FALSE;
            }
            if (devCtx->ServiceEnabled) {
                (VOID)devCtx->SdioIface.SetServiceState(
                    devCtx->SdioIface.Header.Context, MagiSdioServiceWifi, FALSE);
                devCtx->ServiceEnabled = FALSE;
            }
            KeReleaseMutex(&devCtx->CmdMutex, FALSE);
            ExReleaseRundownProtection(&devCtx->SdioIfaceRundown);
        } else {
            devCtx->DevOpened      = FALSE;
            devCtx->ServiceEnabled = FALSE;
        }

        if (wasConnected) {
            MagiWifiUpdateLinkState(devCtx, FALSE);
            MagiWifiSendDisassocIndication(
                devCtx,
                connPortId,
                connBssid,
                WDI_ASSOC_STATUS_DISASSOCIATE_UNABLE_TO_MAINTAIN);
        }
    }
    return STATUS_SUCCESS;
}

static VOID MagiWifiEvtDeviceCleanup(_In_ WDFOBJECT DeviceObject)
{
    PMAGI_WIFI_DEVICE_CTX devCtx = MagiWifiGetDeviceCtx((WDFDEVICE)DeviceObject);
    if (!devCtx) {
        return;
    }
    InterlockedExchange(&devCtx->HardwareReady, 0);
    InterlockedExchange(&devCtx->BringUpActive, 0);
    MagiWifiSignalAllWaiters(devCtx);
    /* EvtReleaseHardware owns synchronous SDIO teardown at PASSIVE_LEVEL. */
    NT_ASSERT(!devCtx->IfaceBound);
    if (devCtx->IfaceBound && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        MagiWifiReleaseSdioBinding(devCtx);
    } else if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        MagiWifiFlushAsyncWork(devCtx);
    } else if (devCtx->ScanTimer) {
        (VOID)WdfTimerStop(devCtx->ScanTimer, FALSE);
    }
}

static VOID MagiWifiEvtDeviceDestroy(_In_ WDFOBJECT DeviceObject)
{
    PMAGI_WIFI_DEVICE_CTX devCtx = MagiWifiGetDeviceCtx((WDFDEVICE)DeviceObject);
    if (!devCtx) {
        return;
    }
    if (devCtx->BssCache) {
        ExFreePoolWithTag(devCtx->BssCache, MAGI_WIFI_POOL_TAG);
        devCtx->BssCache = NULL;
    }
    if (devCtx->RxRing) {
        ExFreePoolWithTag(devCtx->RxRing, MAGI_WIFI_POOL_TAG);
        devCtx->RxRing = NULL;
    }
    if (devCtx->Scratch) {
        ExFreePoolWithTag(devCtx->Scratch, MAGI_WIFI_POOL_TAG);
        devCtx->Scratch = NULL;
    }
}

/* ==================== WDF DeviceAdd & DriverEntry ==================== */

static NTSTATUS MagiWifiEvtDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnpCallbacks;
    WDF_OBJECT_ATTRIBUTES        devAttr;
    WDFDEVICE                    device = NULL;
    PMAGI_WIFI_DEVICE_CTX        devCtx;
    WIFI_DEVICE_CONFIG           wifiCfg;
    WDF_WORKITEM_CONFIG          wiCfg;
    WDF_OBJECT_ATTRIBUTES        wiAttr;
    WDF_TIMER_CONFIG             tmCfg;
    WDF_OBJECT_ATTRIBUTES        tmAttr;
    NTSTATUS                     st;

    UNREFERENCED_PARAMETER(Driver);

    st = NetDeviceInitConfig(DeviceInit);
    if (!NT_SUCCESS(st)) {
        MAGI_LOG("NetDeviceInitConfig failed st=0x%x", st);
        return st;
    }

    st = WifiDeviceInitConfig(DeviceInit);
    if (!NT_SUCCESS(st)) {
        MAGI_LOG("WifiDeviceInitConfig failed st=0x%x", st);
        return st;
    }

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCallbacks);
    pnpCallbacks.EvtDevicePrepareHardware = MagiWifiEvtPrepareHardware;
    pnpCallbacks.EvtDeviceReleaseHardware = MagiWifiEvtReleaseHardware;
    pnpCallbacks.EvtDeviceD0Entry         = MagiWifiEvtD0Entry;
    pnpCallbacks.EvtDeviceD0Exit          = MagiWifiEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpCallbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&devAttr, MAGI_WIFI_DEVICE_CTX);
    devAttr.EvtCleanupCallback = MagiWifiEvtDeviceCleanup;
    devAttr.EvtDestroyCallback = MagiWifiEvtDeviceDestroy;
    st = WdfDeviceCreate(&DeviceInit, &devAttr, &device);
    if (!NT_SUCCESS(st)) {
        MAGI_LOG("WdfDeviceCreate failed st=0x%x", st);
        return st;
    }

    devCtx                  = MagiWifiGetDeviceCtx(device);
    devCtx->Device          = device;
    devCtx->SoftwareRadioOn = TRUE;
    devCtx->HardwareRadioOn = TRUE;
    devCtx->MacAddr[0]      = 0x02u;
    devCtx->MacAddr[1]      = 0x4Du;
    devCtx->MacAddr[2]      = 0x41u;
    devCtx->MacAddr[3]      = 0x47u;
    devCtx->MacAddr[4]      = 0x49u;
    devCtx->MacAddr[5]      = 0x01u;

    KeInitializeMutex(&devCtx->CmdMutex, 0u);
    KeInitializeMutex(&devCtx->WdiWorkLock, 0u);
    KeInitializeMutex(&devCtx->ScanCmdLock, 0u);
    KeInitializeSpinLock(&devCtx->AckLock);
    KeInitializeEvent(&devCtx->AckEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&devCtx->TeardownEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&devCtx->TaskCancelEvent, NotificationEvent, FALSE);
    KeInitializeSpinLock(&devCtx->WdiQueueLock);
    KeInitializeSpinLock(&devCtx->StateLock);
    KeInitializeEvent(&devCtx->AuthRespEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&devCtx->AssocRespEvent, NotificationEvent, FALSE);
    KeInitializeSpinLock(&devCtx->RxRingLock);
    ExInitializeRundownProtection(&devCtx->AdapterRundown);
    ExWaitForRundownProtectionRelease(&devCtx->AdapterRundown);
    ExInitializeRundownProtection(&devCtx->SdioIfaceRundown);
    ExInitializeRundownProtection(&devCtx->RxQueueRundown);
    devCtx->RxQueueStopped = TRUE;

    devCtx->BssCache = (MAGI_BSS_CACHE_ENTRY *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        sizeof(MAGI_BSS_CACHE_ENTRY) * MAGI_WIFI_MAX_BSS_CACHE,
        MAGI_WIFI_POOL_TAG);
    devCtx->RxRing = (MAGI_RX_FRAME_RING *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        sizeof(MAGI_RX_FRAME_RING),
        MAGI_WIFI_POOL_TAG);
    devCtx->Scratch = (MAGI_WIFI_SCRATCH *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        sizeof(MAGI_WIFI_SCRATCH),
        MAGI_WIFI_POOL_TAG);
    if (!devCtx->BssCache || !devCtx->RxRing || !devCtx->Scratch) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    WDF_WORKITEM_CONFIG_INIT(&wiCfg, MagiWifiWdiWorkItem);
    wiCfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&wiAttr);
    wiAttr.ParentObject = device;
    st = WdfWorkItemCreate(&wiCfg, &wiAttr, &devCtx->WdiWorkItem);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    WDF_WORKITEM_CONFIG_INIT(&wiCfg, MagiWifiStopScanWorkItem);
    wiCfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&wiAttr);
    wiAttr.ParentObject = device;
    st = WdfWorkItemCreate(&wiCfg, &wiAttr, &devCtx->StopScanWorkItem);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    WDF_TIMER_CONFIG_INIT(&tmCfg, MagiWifiScanTimeoutTimer);
    tmCfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&tmAttr);
    tmAttr.ParentObject = device;
    st = WdfTimerCreate(&tmCfg, &tmAttr, &devCtx->ScanTimer);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    WIFI_DEVICE_CONFIG_INIT(
        &wifiCfg,
        WDI_VERSION_LATEST,
        MagiWifiEvtSendCommand,
        MagiWifiEvtCreateAdapter,
        MagiWifiEvtCreateWifiDirectDevice);

    st = WifiDeviceInitialize(device, &wifiCfg);
    if (!NT_SUCCESS(st)) {
        MAGI_LOG("WifiDeviceInitialize failed st=0x%x", st);
        return st;
    }

    MAGI_LOG("EvtDeviceAdd ok");
    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;
    NTSTATUS          st;

    WDF_DRIVER_CONFIG_INIT(&cfg, MagiWifiEvtDeviceAdd);
    st = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
    MAGI_LOG("DriverEntry st=0x%x", st);
    return st;
}
