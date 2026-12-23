/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Magi USB-C Emergency & Permanent Connectivity Bridge (ARM64 Windows user-mode).
 *
 * Uses inbox ufxsynopsys.sys + genericusbfn.sys (zero custom kernel driver).
 * Runs either in foreground (--console, for WinPE startnet.cmd) or as a Windows
 * Service (--service, for full Windows 11 ARM64).
 */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winioctl.h>
#include <cfgmgr32.h>
#ifndef __MINGW32__
#include <usbfnbase.h>
#include <GenericUsbFnIoctl.h>
#else
/* Clean-room ABI-exact Windows GenericUsbFn IOCTL & struct definitions for MinGW-w64. */
#define USB_ENDPOINT_TYPE_BULK    0x02u
#define BMREQUEST_DEVICE_TO_HOST  1u
#define MAX_NUM_USBFN_ENDPOINTS   15u
#define MAX_NUM_USBFN_PIPES       (MAX_NUM_USBFN_ENDPOINTS + 1u)
#define MAX_INTERFACE_NAME_LENGTH 40u
#define MAX_INTERFACE_GUID_LENGTH 39u

#define IOCTL_GENERICUSBFN_TRANSFER_IN \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x03, METHOD_IN_DIRECT, FILE_READ_DATA | FILE_WRITE_DATA)
#define IOCTL_GENERICUSBFN_TRANSFER_IN_APPEND_ZERO_PKT \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x04, METHOD_IN_DIRECT, FILE_READ_DATA | FILE_WRITE_DATA)
#define IOCTL_GENERICUSBFN_TRANSFER_OUT \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x05, METHOD_OUT_DIRECT, FILE_READ_DATA | FILE_WRITE_DATA)
#define IOCTL_GENERICUSBFN_CONTROL_STATUS_HANDSHAKE_IN \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x06, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)
#define IOCTL_GENERICUSBFN_CONTROL_STATUS_HANDSHAKE_OUT \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x07, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)
#define IOCTL_GENERICUSBFN_SET_PIPE_STATE \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x0A, METHOD_IN_DIRECT, FILE_READ_DATA | FILE_WRITE_DATA)
#define IOCTL_GENERICUSBFN_ACTIVATE_USB_BUS \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x0B, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)
#define IOCTL_GENERICUSBFN_DEACTIVATE_USB_BUS \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x0C, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)
#define IOCTL_GENERICUSBFN_BUS_EVENT_NOTIFICATION \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x0D, METHOD_OUT_DIRECT, FILE_READ_DATA | FILE_WRITE_DATA)
#define IOCTL_GENERICUSBFN_GET_CLASS_INFO_EX \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x0E, METHOD_OUT_DIRECT, FILE_READ_DATA | FILE_WRITE_DATA)

typedef enum _USBFN_EVENT {
    UsbfnEventMinimum = 0x0,
    UsbfnEventAttach,
    UsbfnEventReset,
    UsbfnEventDetach,
    UsbfnEventSuspend,
    UsbfnEventResume,
    UsbfnEventSetupPacket,
    UsbfnEventConfigured,
    UsbfnEventUnConfigured,
    UsbfnEventPortType,
    UsbfnEventBusTearDown,
    UsbfnEventSetInterface,
    UsbfnEventMaximum
} USBFN_EVENT;

typedef enum _USBFN_PORT_TYPE {
    UsbfnUnknownPort = 0,
    UsbfnStandardDownstreamPort,
    UsbfnChargingDownstreamPort,
    UsbfnDedicatedChargingPort,
    UsbfnInvalidDedicatedChargingPort,
    UsbfnProprietaryDedicatedChargingPort,
    UsbfnPortTypeMaximum
} USBFN_PORT_TYPE;

typedef enum _USBFN_BUS_SPEED {
    UsbfnBusSpeedLow,
    UsbfnBusSpeedFull,
    UsbfnBusSpeedHigh,
    UsbfnBusSpeedSuper,
    UsbfnBusSpeedMaximum
} USBFN_BUS_SPEED;

#pragma pack(push, 1)
typedef struct _USB_ENDPOINT_DESCRIPTOR {
    UCHAR  bLength;
    UCHAR  bDescriptorType;
    UCHAR  bEndpointAddress;
    UCHAR  bmAttributes;
    USHORT wMaxPacketSize;
    UCHAR  bInterval;
} USB_ENDPOINT_DESCRIPTOR;

typedef union _BM_REQUEST_TYPE {
    struct {
        UCHAR Recipient : 2;
        UCHAR Reserved  : 3;
        UCHAR Type      : 2;
        UCHAR Dir       : 1;
    };
    UCHAR B;
} BM_REQUEST_TYPE;

typedef struct _USB_DEFAULT_PIPE_SETUP_PACKET {
    BM_REQUEST_TYPE bmRequestType;
    UCHAR           bRequest;
    union {
        struct { UCHAR LowByte; UCHAR HiByte; };
        USHORT W;
    } wValue;
    union {
        struct { UCHAR LowByte; UCHAR HiByte; };
        USHORT W;
    } wIndex;
    USHORT wLength;
} USB_DEFAULT_PIPE_SETUP_PACKET;
#pragma pack(pop)

typedef struct _ALTERNATE_INTERFACE {
    USHORT InterfaceNumber;
    USHORT AlternateInterfaceNumber;
} ALTERNATE_INTERFACE;

typedef struct _USBFN_NOTIFICATION {
    USBFN_EVENT Event;
    union {
        USBFN_BUS_SPEED               BusSpeed;
        USB_DEFAULT_PIPE_SETUP_PACKET SetupPacket;
        USHORT                        ConfigurationValue;
        USBFN_PORT_TYPE               PortType;
        ALTERNATE_INTERFACE           AlternateInterface;
    } u;
} USBFN_NOTIFICATION;

typedef ULONG USBFNPIPEID;

typedef struct _USBFN_PIPE_INFORMATION {
    USB_ENDPOINT_DESCRIPTOR EpDesc;
    USBFNPIPEID             PipeId;
} USBFN_PIPE_INFORMATION;

typedef struct _USBFN_CLASS_INTERFACE_EX {
    UINT8                  BaseInterfaceNumber;
    UINT8                  InterfaceCount;
    UINT8                  PipeCount;
    USBFN_PIPE_INFORMATION PipeArr[MAX_NUM_USBFN_PIPES];
} USBFN_CLASS_INTERFACE_EX;

typedef struct _USBFN_CLASS_INFORMATION_PACKET_EX {
    USBFN_CLASS_INTERFACE_EX FullSpeedClassInterfaceEx;
    USBFN_CLASS_INTERFACE_EX HighSpeedClassInterfaceEx;
    USBFN_CLASS_INTERFACE_EX SuperSpeedClassInterfaceEx;
    WCHAR                    InterfaceName[MAX_INTERFACE_NAME_LENGTH];
    WCHAR                    InterfaceGuid[MAX_INTERFACE_GUID_LENGTH];
    BOOLEAN                  HasInterfaceGuid;
} USBFN_CLASS_INFORMATION_PACKET_EX;

_Static_assert(sizeof(USB_ENDPOINT_DESCRIPTOR) == 7, "USB_ENDPOINT_DESCRIPTOR ABI");
_Static_assert(sizeof(USB_DEFAULT_PIPE_SETUP_PACKET) == 8, "USB_DEFAULT_PIPE_SETUP_PACKET ABI");
_Static_assert(sizeof(USBFN_NOTIFICATION) == 12, "USBFN_NOTIFICATION ABI");
_Static_assert(sizeof(USBFN_PIPE_INFORMATION) == 12, "USBFN_PIPE_INFORMATION ABI");
_Static_assert(sizeof(USBFN_CLASS_INTERFACE_EX) == 196, "USBFN_CLASS_INTERFACE_EX ABI");
_Static_assert(sizeof(USBFN_CLASS_INFORMATION_PACKET_EX) == 748, "USBFN_CLASS_INFORMATION_PACKET_EX ABI");
#endif
#include <stddef.h>
#include <stdint.h>

#include "magi_usb_proto.h"

#define MAGI_MAX_TCP_CONNS    8u
#define MAGI_TCP_PENDING_CAP  16384u
#define MAGI_EXEC_MAX_OUT     (60u * 1024u)
#define MAGI_SVC_NAME         L"MagiUsbBridge"

static const GUID kMagiUsbfnGuid = MAGI_USBFN_GUID_INIT;

static volatile LONG gStopFlag = 0;
static volatile LONG gSessionStop = 0;
static volatile LONG gBusConfigured = 0;
static volatile LONG gNeedTcpCleanup = 0;
static volatile LONG gBusSpeed = (LONG)UsbfnBusSpeedHigh;
static volatile LONG gNeedPipeRefresh = 0;
static SERVICE_STATUS_HANDLE gSvcStatusHandle = NULL;
static SERVICE_STATUS gSvcStatus;

typedef struct magi_tcp_slot {
    SOCKET sock;
    uint32_t conn_id;
    int in_use;
    int fin_pending;
    int fin_sent;
    uint32_t pending_off;
    uint32_t pending_len;
    uint8_t pending_tx[MAGI_TCP_PENDING_CAP];
} magi_tcp_slot_t;

static magi_tcp_slot_t gTcpSlots[MAGI_MAX_TCP_CONNS];
static uint32_t gNextConnId = 1u;

/* ---- Minimal freestanding helpers (zero CRT DLL dependency) ---- */

static size_t m_strlen(const char *s) {
    size_t n = 0;
    while (s && s[n] != '\0') n++;
    return n;
}

static size_t m_wcslen(const wchar_t *s) {
    size_t n = 0;
    while (s && s[n] != L'\0') n++;
    return n;
}

static void m_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
}

static void m_memset(void *dst, int v, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) d[i] = (uint8_t)v;
}

static size_t m_u64_to_dec(uint64_t v, char *buf, size_t cap) {
    char tmp[24];
    size_t n = 0;
    if (cap == 0) return 0;
    if (v == 0) {
        buf[0] = '0';
        return 1;
    }
    while (v > 0 && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    size_t out = 0;
    while (n > 0 && out < cap) {
        buf[out++] = tmp[--n];
    }
    return out;
}

static void log_str(const char *s) {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD written = 0;
    if (h && h != INVALID_HANDLE_VALUE) {
        WriteFile(h, s, (DWORD)m_strlen(s), &written, NULL);
    }
}

static void log_u32_line(const char *prefix, uint32_t val) {
    char num[16];
    size_t n = m_u64_to_dec(val, num, sizeof(num) - 1);
    num[n] = '\0';
    log_str(prefix);
    log_str(num);
    log_str("\r\n");
}

/* ---- USBFn Registry provisioning (--install-reg) ---- */

static int reg_set_sz(HKEY hKey, const wchar_t *name, const wchar_t *val) {
    DWORD cb = (DWORD)((m_wcslen(val) + 1u) * sizeof(wchar_t));
    LSTATUS st = RegSetValueExW(hKey, name, 0, REG_SZ, (const BYTE *)val, cb);
    if (st != ERROR_SUCCESS) {
        SetLastError((DWORD)st);
        return 0;
    }
    return 1;
}

static int reg_set_dword(HKEY hKey, const wchar_t *name, DWORD val) {
    LSTATUS st = RegSetValueExW(hKey, name, 0, REG_DWORD, (const BYTE *)&val, sizeof(val));
    if (st != ERROR_SUCCESS) {
        SetLastError((DWORD)st);
        return 0;
    }
    return 1;
}

static int reg_set_bin(HKEY hKey, const wchar_t *name, const uint8_t *data, DWORD len) {
    LSTATUS st = RegSetValueExW(hKey, name, 0, REG_BINARY, data, len);
    if (st != ERROR_SUCCESS) {
        SetLastError((DWORD)st);
        return 0;
    }
    return 1;
}

static int install_usbfn_registry(void) {
    static const uint8_t kIfaceDesc[23] = {
        /* Interface descriptor (9 bytes): Vendor-specific, 2 endpoints */
        0x09u, 0x04u, 0x00u, 0x00u, 0x02u, 0xFFu, 0x4Du, 0x47u, 0x00u,
        /* Bulk IN EP 0x81, 512 bytes */
        0x07u, 0x05u, 0x81u, 0x02u, 0x00u, 0x02u, 0x00u,
        /* Bulk OUT EP 0x01, 512 bytes */
        0x07u, 0x05u, 0x01u, 0x02u, 0x00u, 0x02u, 0x00u,
    };

    /* MS OS 1.0 Extended Compat ID Descriptor (40 bytes -> WINUSB) */
    static const uint8_t kMsOsCompat[40] = {
        0x28u, 0x00u, 0x00u, 0x00u, 0x00u, 0x01u, 0x04u, 0x00u,
        0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x01u,
        'W', 'I', 'N', 'U', 'S', 'B', 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
    };

    /* Build MS OS 1.0 Extended Properties Descriptor (146 bytes -> DeviceInterfaceGUIDs) */
    uint8_t msos_prop[146];
    m_memset(msos_prop, 0, sizeof(msos_prop));
    msos_prop[0] = 0x92u; /* dwLength = 146 */
    msos_prop[4] = 0x00u; msos_prop[5] = 0x01u; /* bcdVersion 1.00 */
    msos_prop[6] = 0x05u; msos_prop[7] = 0x00u; /* wIndex = Extended Properties */
    msos_prop[8] = 0x01u; msos_prop[9] = 0x00u; /* wCount = 1 */
    msos_prop[10] = 0x88u; /* dwSize = 136 */
    msos_prop[14] = 0x07u; /* dwPropertyDataType = REG_MULTI_SZ */
    msos_prop[18] = 0x2Au; /* wPropertyNameLength = 42 */
    static const wchar_t kPropName[] = L"DeviceInterfaceGUIDs";
    m_memcpy(msos_prop + 20, kPropName, sizeof(kPropName)); /* 42 bytes incl NUL */
    msos_prop[62] = 0x50u; /* dwPropertyDataLength = 80 */
    static const wchar_t kPropVal[] = L"{7B61D6E0-4D62-4F6B-9E93-8A74C5205236}\0";
    m_memcpy(msos_prop + 66, kPropVal, 80u); /* 38 chars + 2 NULs = 80 bytes */

    HKEY hRoot = NULL, hDef = NULL, hCfg = NULL, hIfc = NULL;
    LSTATUS st;
    DWORD failErr = ERROR_SUCCESS;
    int ok = 1;

    st = RegCreateKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\USBFN",
                         0, NULL, 0, KEY_WRITE, NULL, &hRoot, NULL);
    if (st != ERROR_SUCCESS) {
        SetLastError((DWORD)st);
        return 0;
    }
    ok = ok && reg_set_sz(hRoot, L"CurrentConfiguration", L"Default");
    ok = ok && reg_set_dword(hRoot, L"IncludeDefaultCfg", 1u);
    if (!ok) failErr = GetLastError();

    if (ok) {
        st = RegCreateKeyExW(hRoot, L"Default", 0, NULL, 0, KEY_WRITE, NULL, &hDef, NULL);
        if (st == ERROR_SUCCESS) {
            ok = ok && reg_set_dword(hDef, L"idVendor", MAGI_USB_VID);
            ok = ok && reg_set_dword(hDef, L"idProduct", MAGI_USB_PID);
            ok = ok && reg_set_dword(hDef, L"bcdDevice", 0x0100u);
            ok = ok && reg_set_dword(hDef, L"bDeviceClass", 0u);
            ok = ok && reg_set_dword(hDef, L"bDeviceSubclass", 0u);
            ok = ok && reg_set_dword(hDef, L"bDeviceProtocol", 0u);
            ok = ok && reg_set_sz(hDef, L"ManufacturerString", L"Magi Project");
            ok = ok && reg_set_sz(hDef, L"ProductString", L"DOOGEE U10 Magi USB Bridge");
            ok = ok && reg_set_sz(hDef, L"SerialNumberString", L"MAGI-U10-0001");
            if (!ok) failErr = GetLastError();
            RegCloseKey(hDef);
        } else {
            ok = 0;
            failErr = (DWORD)st;
        }
    }

    if (ok) {
        st = RegCreateKeyExW(hRoot, L"Configurations\\Default", 0, NULL, 0, KEY_WRITE, NULL, &hCfg, NULL);
        if (st == ERROR_SUCCESS) {
            static const wchar_t kList[] = L"GenericUsbFn\0";
            st = RegSetValueExW(hCfg, L"InterfaceList", 0, REG_MULTI_SZ,
                                (const BYTE *)kList, (DWORD)sizeof(kList));
            if (st != ERROR_SUCCESS) {
                ok = 0;
                failErr = (DWORD)st;
            }
            if (ok && !reg_set_bin(hCfg, L"MSOSCompatIdDescriptor", kMsOsCompat, (DWORD)sizeof(kMsOsCompat))) {
                ok = 0;
                failErr = GetLastError();
            }
            RegCloseKey(hCfg);
        } else {
            ok = 0;
            failErr = (DWORD)st;
        }
    }

    if (ok) {
        st = RegCreateKeyExW(hRoot, L"Interfaces\\GenericUsbFn", 0, NULL, 0, KEY_WRITE, NULL, &hIfc, NULL);
        if (st == ERROR_SUCCESS) {
            ok = ok && reg_set_dword(hIfc, L"InterfaceNumber", 0u);
            ok = ok && reg_set_sz(hIfc, L"InterfaceGuid", MAGI_USBFN_GUID_STR_W);
            ok = ok && reg_set_bin(hIfc, L"InterfaceDescriptor", kIfaceDesc, (DWORD)sizeof(kIfaceDesc));
            ok = ok && reg_set_bin(hIfc, L"MSOSExtendedPropertyDescriptor", msos_prop, (DWORD)sizeof(msos_prop));
            if (!ok) failErr = GetLastError();
            RegCloseKey(hIfc);
        } else {
            ok = 0;
            failErr = (DWORD)st;
        }
    }

    RegCloseKey(hRoot);
    if (!ok) {
        SetLastError(failErr ? failErr : ERROR_GEN_FAILURE);
    }
    return ok;
}

/* ---- Overlapped GenericUsbFn I/O helpers ---- */

static BOOL ioctl_sync_ex(HANDLE hDev, DWORD code,
                          void *inBuf, DWORD inLen,
                          void *outBuf, DWORD outLen,
                          DWORD *bytesOut,
                          DWORD timeoutMs,
                          BOOL ignoreStop) {
    OVERLAPPED ov;
    m_memset(&ov, 0, sizeof(ov));
    ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ov.hEvent) return FALSE;

    DWORD xfer = 0;
    DWORD lastErr = ERROR_SUCCESS;
    BOOL ok = DeviceIoControl(hDev, code, inBuf, inLen, outBuf, outLen, &xfer, &ov);
    if (!ok) {
        lastErr = GetLastError();
        if (lastErr == ERROR_IO_PENDING) {
            uint64_t deadline = (timeoutMs == INFINITE) ? 0ull : (GetTickCount64() + (uint64_t)timeoutMs);
            for (;;) {
                DWORD slice = 250u;
                if (timeoutMs != INFINITE) {
                    uint64_t now = GetTickCount64();
                    if (now >= deadline) {
                        CancelIoEx(hDev, &ov);
                        if (GetOverlappedResult(hDev, &ov, &xfer, TRUE)) {
                            ok = TRUE;
                            lastErr = ERROR_SUCCESS;
                        } else {
                            ok = FALSE;
                            lastErr = ERROR_TIMEOUT;
                        }
                        break;
                    }
                    uint64_t rem = deadline - now;
                    if (rem < (uint64_t)slice) slice = (DWORD)rem;
                }
                DWORD wr = WaitForSingleObject(ov.hEvent, slice);
                if (wr == WAIT_OBJECT_0) {
                    ok = GetOverlappedResult(hDev, &ov, &xfer, FALSE);
                    lastErr = ok ? ERROR_SUCCESS : GetLastError();
                    break;
                }
                if (!ignoreStop &&
                    (InterlockedCompareExchange(&gStopFlag, 0, 0) != 0 ||
                     InterlockedCompareExchange(&gSessionStop, 0, 0) != 0)) {
                    CancelIoEx(hDev, &ov);
                    GetOverlappedResult(hDev, &ov, &xfer, TRUE);
                    ok = FALSE;
                    lastErr = ERROR_OPERATION_ABORTED;
                    break;
                }
            }
        }
    }

    CloseHandle(ov.hEvent);
    if (bytesOut) *bytesOut = xfer;
    if (!ok) SetLastError(lastErr);
    return ok;
}

static BOOL ioctl_sync(HANDLE hDev, DWORD code,
                       void *inBuf, DWORD inLen,
                       void *outBuf, DWORD outLen,
                       DWORD *bytesOut) {
    return ioctl_sync_ex(hDev, code, inBuf, inLen, outBuf, outLen, bytesOut, INFINITE, FALSE);
}

static BOOL is_fatal_usb_err(DWORD err) {
    return (err == ERROR_DEVICE_NOT_CONNECTED ||
            err == ERROR_GEN_FAILURE ||
            err == ERROR_INVALID_HANDLE ||
            err == ERROR_OPERATION_ABORTED ||
            err == ERROR_NO_SUCH_DEVICE);
}

#define MAGI_USB_TX_TIMEOUT_MS 10000u

static BOOL usb_send_all(HANDLE hDev, USBFNPIPEID pipeIn,
                         const uint8_t *buf, uint32_t len,
                         BOOL *partialOut) {
    /* Protocol frames are length-prefixed (hdr.payload_len) and WinUsbClient reads exact
     * byte counts without draining a trailing ZLP. Always use TRANSFER_IN (never
     * TRANSFER_IN_APPEND_ZERO_PKT) so maxPkt-multiple replies never deadlock waiting on ZLP.
     * Use a bounded TX timeout so an aborted/timed-out host never wedges the single-threaded bridge. */
    uint32_t sent = 0u;
    if (partialOut) *partialOut = FALSE;
    while (sent < len) {
        uint32_t rem = len - sent;
        DWORD written = 0;
        if (!ioctl_sync_ex(hDev,
                           IOCTL_GENERICUSBFN_TRANSFER_IN,
                           &pipeIn, (DWORD)sizeof(pipeIn),
                           (void *)(buf + sent), rem,
                           &written,
                           MAGI_USB_TX_TIMEOUT_MS,
                           FALSE)) {
            if (partialOut && (sent > 0u || written > 0u)) *partialOut = TRUE;
            return FALSE;
        }
        if (written == 0u || written > rem) {
            if (partialOut && sent > 0u) *partialOut = TRUE;
            SetLastError(ERROR_WRITE_FAULT);
            return FALSE;
        }
        sent += (uint32_t)written;
    }
    return TRUE;
}

#define MAGI_USB_RX_CHUNK_SIZE 4096u

typedef struct usb_rx_stream {
    uint8_t  buf[MAGI_USB_RX_CHUNK_SIZE];
    uint32_t pos;
    uint32_t len;
    uint32_t max_pkt;
} usb_rx_stream_t;

static BOOL usb_recv_exact(HANDLE hDev, USBFNPIPEID pipeOut, usb_rx_stream_t *rx,
                           uint8_t *buf, uint32_t want) {
    uint32_t got = 0;
    uint32_t pkt = (rx->max_pkt >= 64u && rx->max_pkt <= MAGI_USB_RX_CHUNK_SIZE) ? rx->max_pkt : 512u;
    while (got < want) {
        if (rx->pos < rx->len) {
            uint32_t avail = rx->len - rx->pos;
            uint32_t take = (want - got) < avail ? (want - got) : avail;
            m_memcpy(buf + got, rx->buf + rx->pos, take);
            rx->pos += take;
            got += take;
            continue;
        }
        if (InterlockedCompareExchange(&gStopFlag, 0, 0) != 0) {
            SetLastError(ERROR_OPERATION_ABORTED);
            return FALSE;
        }
        uint32_t need = want - got;
        uint32_t xferLen = ((need + pkt - 1u) / pkt) * pkt;
        if (xferLen > MAGI_USB_RX_CHUNK_SIZE) {
            xferLen = (MAGI_USB_RX_CHUNK_SIZE / pkt) * pkt;
        }
        DWORD chunk = 0;
        if (!ioctl_sync(hDev, IOCTL_GENERICUSBFN_TRANSFER_OUT,
                        &pipeOut, (DWORD)sizeof(pipeOut),
                        rx->buf, xferLen, &chunk)) {
            rx->pos = 0;
            rx->len = 0;
            return FALSE;
        }
        if (chunk == 0) {
            /* Short/zero-length packet while waiting for start of frame -> retry */
            if (got == 0) continue;
            rx->pos = 0;
            rx->len = 0;
            SetLastError(ERROR_HANDLE_EOF);
            return FALSE;
        }
        rx->pos = 0;
        rx->len = (uint32_t)chunk;
    }
    return TRUE;
}

static DWORD WINAPI bus_event_thread(LPVOID param) {
    HANDLE hDev = (HANDLE)param;
    USBFN_NOTIFICATION notif;

    while (InterlockedCompareExchange(&gStopFlag, 0, 0) == 0 &&
           InterlockedCompareExchange(&gSessionStop, 0, 0) == 0) {
        DWORD got = 0;
        m_memset(&notif, 0, sizeof(notif));
        if (!ioctl_sync(hDev, IOCTL_GENERICUSBFN_BUS_EVENT_NOTIFICATION,
                        NULL, 0, &notif, (DWORD)sizeof(notif), &got)) {
            DWORD err = GetLastError();
            if (InterlockedCompareExchange(&gStopFlag, 0, 0) != 0 ||
                InterlockedCompareExchange(&gSessionStop, 0, 0) != 0 ||
                err == ERROR_OPERATION_ABORTED ||
                err == ERROR_INVALID_HANDLE) {
                break;
            }
            Sleep(50u);
            continue;
        }

        switch (notif.Event) {
        case UsbfnEventConfigured:
            InterlockedExchange(&gNeedPipeRefresh, 1);
            InterlockedExchange(&gBusConfigured, 1);
            log_str("[usb-bridge] USB configured by host\r\n");
            break;
        case UsbfnEventSetInterface:
            InterlockedExchange(&gNeedPipeRefresh, 1);
            break;
        case UsbfnEventReset:
            if (notif.u.BusSpeed > UsbfnBusSpeedLow && notif.u.BusSpeed < UsbfnBusSpeedMaximum) {
                InterlockedExchange(&gBusSpeed, (LONG)notif.u.BusSpeed);
            }
            InterlockedExchange(&gBusConfigured, 0);
            InterlockedExchange(&gNeedTcpCleanup, 1);
            break;
        case UsbfnEventDetach:
        case UsbfnEventUnConfigured:
            InterlockedExchange(&gBusConfigured, 0);
            InterlockedExchange(&gNeedTcpCleanup, 1);
            break;
        case UsbfnEventSetupPacket: {
            DWORD dummy = 0;
            USBFNPIPEID pipe0 = 0u;
            if (notif.u.SetupPacket.wLength == 0u) {
                /* Per USB 2.0 8.5.3 and GenericUsbFn WDK contract: zero-data setup always ends
                 * with Status IN handshake and requires USBFNPIPEID (0) as input buffer. */
                ioctl_sync_ex(hDev, IOCTL_GENERICUSBFN_CONTROL_STATUS_HANDSHAKE_IN,
                              &pipe0, (DWORD)sizeof(pipe0), NULL, 0, &dummy, 500u, FALSE);
            } else {
                /* Unsupported data-stage setup request: stall control pipe 0 cleanly */
                BOOLEAN stall = TRUE;
                ioctl_sync_ex(hDev, IOCTL_GENERICUSBFN_SET_PIPE_STATE,
                              &pipe0, (DWORD)sizeof(pipe0),
                              &stall, (DWORD)sizeof(stall),
                              &dummy, 500u, FALSE);
            }
            break;
        }
        default:
            break;
        }
    }
    return 0;
}

/* ---- RPC command handlers ---- */

static uint32_t handle_ping(uint8_t *rsp, uint32_t rspCap) {
    char host[64];
    DWORD hostLen = (DWORD)(sizeof(host) - 1u);
    if (!GetComputerNameA(host, &hostLen)) {
        m_memcpy(host, "unknown", 8u);
        hostLen = 7u;
    }
    host[hostLen] = '\0';

    uint64_t up = GetTickCount64();
    char upStr[24];
    size_t upLen = m_u64_to_dec(up, upStr, sizeof(upStr));

    static const char kPfx[] = "MAGI-USB-BRIDGE v1 host=";
    static const char kMid[] = " uptime_ms=";
    uint32_t pos = 0;
    size_t n1 = sizeof(kPfx) - 1u;
    size_t n2 = sizeof(kMid) - 1u;
    if (n1 + hostLen + n2 + upLen > rspCap) return 0;

    m_memcpy(rsp + pos, kPfx, n1); pos += (uint32_t)n1;
    m_memcpy(rsp + pos, host, hostLen); pos += (uint32_t)hostLen;
    m_memcpy(rsp + pos, kMid, n2); pos += (uint32_t)n2;
    m_memcpy(rsp + pos, upStr, upLen); pos += (uint32_t)upLen;
    return pos;
}

static uint32_t handle_exec(const uint8_t *req, uint32_t reqLen,
                            uint8_t *rsp, uint32_t rspCap) {
    if (rspCap < 4u) return 0;
    uint32_t exitCode = 1u;

    /* Convert UTF-8 command to UTF-16: cmd.exe /c <command> */
    if (reqLen == 0u) {
        exitCode = ERROR_INVALID_PARAMETER;
        m_memcpy(rsp, &exitCode, 4u);
        return 4u;
    }
    int wCmdLen = MultiByteToWideChar(CP_UTF8, 0, (const char *)req, (int)reqLen, NULL, 0);
    if (wCmdLen <= 0 || wCmdLen > 4096) {
        exitCode = ERROR_INVALID_PARAMETER;
        m_memcpy(rsp, &exitCode, 4u);
        return 4u;
    }

    static const wchar_t kPrefix[] = L"cmd.exe /c ";
    size_t pfxChars = (sizeof(kPrefix) / sizeof(wchar_t)) - 1u;
    size_t totalChars = pfxChars + (size_t)wCmdLen + 1u;
    wchar_t *cmdLine = (wchar_t *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                            totalChars * sizeof(wchar_t));
    if (!cmdLine) {
        m_memcpy(rsp, &exitCode, 4u);
        return 4u;
    }
    m_memcpy(cmdLine, kPrefix, pfxChars * sizeof(wchar_t));
    if (wCmdLen > 0) {
        MultiByteToWideChar(CP_UTF8, 0, (const char *)req, (int)reqLen,
                            cmdLine + pfxChars, wCmdLen);
    }
    cmdLine[pfxChars + (size_t)wCmdLen] = L'\0';

    SECURITY_ATTRIBUTES sa;
    m_memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE hRead = NULL, hWrite = NULL;
    if (!CreatePipe(&hRead, &hWrite, &sa, 0)) {
        HeapFree(GetProcessHeap(), 0, cmdLine);
        m_memcpy(rsp, &exitCode, 4u);
        return 4u;
    }
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

    HANDLE hNul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              &sa, OPEN_EXISTING, 0, NULL);

    HANDLE hJob = CreateJobObjectW(NULL, NULL);
    if (hJob) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli;
        m_memset(&jeli, 0, sizeof(jeli));
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(hJob, JobObjectExtendedLimitInformation, &jeli, (DWORD)sizeof(jeli))) {
            CloseHandle(hJob);
            hJob = NULL;
        }
    }

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    m_memset(&si, 0, sizeof(si));
    m_memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = (hNul != INVALID_HANDLE_VALUE) ? hNul : NULL;
    si.hStdOutput = hWrite;
    si.hStdError = hWrite;

    uint32_t outPos = 4u;
    uint32_t maxOut = rspCap;
    if (maxOut > 4u + MAGI_EXEC_MAX_OUT) maxOut = 4u + MAGI_EXEC_MAX_OUT;

    DWORD createFlags = CREATE_NO_WINDOW | (hJob ? CREATE_SUSPENDED : 0u);
    if (CreateProcessW(NULL, cmdLine, NULL, NULL, TRUE, createFlags,
                       NULL, NULL, &si, &pi)) {
        if (hJob) {
            if (!AssignProcessToJobObject(hJob, pi.hProcess)) {
                CloseHandle(hJob);
                hJob = NULL;
            }
            ResumeThread(pi.hThread);
        }
        if (hNul != INVALID_HANDLE_VALUE) {
            CloseHandle(hNul);
            hNul = INVALID_HANDLE_VALUE;
        }
        CloseHandle(hWrite);
        hWrite = NULL;

        uint64_t deadline = GetTickCount64() + 30000ull;
        for (;;) {
            if (gStopFlag || gSessionStop) {
                if (hJob) {
                    TerminateJobObject(hJob, 125u);
                } else {
                    TerminateProcess(pi.hProcess, 125u);
                }
                exitCode = 125u;
                break;
            }
            if (GetTickCount64() >= deadline) {
                if (hJob) {
                    TerminateJobObject(hJob, 124u);
                } else {
                    TerminateProcess(pi.hProcess, 124u);
                }
                exitCode = 124u;
                break;
            }
            DWORD avail = 0;
            if (PeekNamedPipe(hRead, NULL, 0, NULL, &avail, NULL) && avail > 0) {
                uint8_t tmp[1024];
                DWORD toRead = avail < sizeof(tmp) ? avail : (DWORD)sizeof(tmp);
                DWORD got = 0;
                if (ReadFile(hRead, tmp, toRead, &got, NULL) && got > 0) {
                    if (outPos < maxOut) {
                        uint32_t copyLen = got;
                        if (outPos + copyLen > maxOut) copyLen = maxOut - outPos;
                        m_memcpy(rsp + outPos, tmp, copyLen);
                        outPos += copyLen;
                    }
                }
                continue;
            }
            DWORD wr = WaitForSingleObject(pi.hProcess, 20u);
            if (wr == WAIT_OBJECT_0) {
                /* Drain any buffered bytes without blocking if a grandchild inherited stdout */
                uint64_t drainDeadline = GetTickCount64() + 500ull;
                if (drainDeadline > deadline) drainDeadline = deadline;
                for (;;) {
                    if (gStopFlag || gSessionStop) break;
                    DWORD drainAvail = 0;
                    if (!PeekNamedPipe(hRead, NULL, 0, NULL, &drainAvail, NULL)) break;
                    if (drainAvail == 0) break;
                    if (GetTickCount64() >= drainDeadline) break;
                    DWORD got = 0;
                    uint8_t tmp[512];
                    DWORD toRead = drainAvail < sizeof(tmp) ? drainAvail : (DWORD)sizeof(tmp);
                    if (!ReadFile(hRead, tmp, toRead, &got, NULL) || got == 0) break;
                    if (outPos < maxOut) {
                        uint32_t copyLen = got;
                        if (outPos + copyLen > maxOut) copyLen = maxOut - outPos;
                        m_memcpy(rsp + outPos, tmp, copyLen);
                        outPos += copyLen;
                    }
                }
                GetExitCodeProcess(pi.hProcess, (DWORD *)&exitCode);
                break;
            }
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        exitCode = (uint32_t)GetLastError();
    }

    if (hJob) CloseHandle(hJob);
    if (hNul != INVALID_HANDLE_VALUE) CloseHandle(hNul);
    if (hWrite) CloseHandle(hWrite);
    CloseHandle(hRead);
    HeapFree(GetProcessHeap(), 0, cmdLine);

    m_memcpy(rsp, &exitCode, 4u);
    return outPos;
}

static wchar_t *utf8_to_wide_path(const uint8_t *src, uint32_t len) {
    if (len == 0 || len > 2048u) return NULL;
    int need = MultiByteToWideChar(CP_UTF8, 0, (const char *)src, (int)len, NULL, 0);
    if (need <= 0) return NULL;
    wchar_t *w = (wchar_t *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                      ((size_t)need + 1u) * sizeof(wchar_t));
    if (!w) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, (const char *)src, (int)len, w, need);
    w[need] = L'\0';
    return w;
}

static uint32_t handle_get_file(const uint8_t *req, uint32_t reqLen,
                                uint8_t *rsp, uint32_t rspCap) {
    magi_usb_get_file_rsp_t hdr;
    m_memset(&hdr, 0, sizeof(hdr));
    if (rspCap < sizeof(hdr)) return 0;

    if (reqLen <= sizeof(magi_usb_get_file_req_t)) {
        hdr.win32_err = ERROR_INVALID_PARAMETER;
        m_memcpy(rsp, &hdr, sizeof(hdr));
        return (uint32_t)sizeof(hdr);
    }

    magi_usb_get_file_req_t r;
    m_memcpy(&r, req, sizeof(r));
    wchar_t *wpath = utf8_to_wide_path(req + sizeof(r), reqLen - (uint32_t)sizeof(r));
    if (!wpath) {
        hdr.win32_err = ERROR_INVALID_NAME;
        m_memcpy(rsp, &hdr, sizeof(hdr));
        return (uint32_t)sizeof(hdr);
    }

    HANDLE hFile = CreateFileW(wpath, GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    HeapFree(GetProcessHeap(), 0, wpath);
    if (hFile == INVALID_HANDLE_VALUE) {
        hdr.win32_err = (int32_t)GetLastError();
        m_memcpy(rsp, &hdr, sizeof(hdr));
        return (uint32_t)sizeof(hdr);
    }

    LARGE_INTEGER fsz;
    m_memset(&fsz, 0, sizeof(fsz));
    GetFileSizeEx(hFile, &fsz);
    hdr.total_size = (uint64_t)fsz.QuadPart;

    uint32_t maxData = rspCap - (uint32_t)sizeof(hdr);
    if (r.max_len < maxData) maxData = r.max_len;

    LARGE_INTEGER pos;
    pos.QuadPart = (LONGLONG)r.offset;
    DWORD got = 0;
    if (!SetFilePointerEx(hFile, pos, NULL, FILE_BEGIN)) {
        hdr.win32_err = (int32_t)GetLastError();
    } else if (maxData > 0 && !ReadFile(hFile, rsp + sizeof(hdr), maxData, &got, NULL)) {
        hdr.win32_err = (int32_t)GetLastError();
        got = 0;
    } else {
        hdr.win32_err = 0;
    }

    CloseHandle(hFile);
    m_memcpy(rsp, &hdr, sizeof(hdr));
    return (uint32_t)sizeof(hdr) + got;
}

static uint32_t handle_put_file(const uint8_t *req, uint32_t reqLen,
                                uint8_t *rsp, uint32_t rspCap) {
    magi_usb_put_file_rsp_t out;
    m_memset(&out, 0, sizeof(out));
    if (rspCap < sizeof(out)) return 0;

    if (reqLen < sizeof(magi_usb_put_file_req_t)) {
        out.win32_err = ERROR_INVALID_PARAMETER;
        m_memcpy(rsp, &out, sizeof(out));
        return (uint32_t)sizeof(out);
    }

    magi_usb_put_file_req_t r;
    m_memcpy(&r, req, sizeof(r));
    if (r.path_len == 0 || sizeof(r) + r.path_len > reqLen) {
        out.win32_err = ERROR_INVALID_PARAMETER;
        m_memcpy(rsp, &out, sizeof(out));
        return (uint32_t)sizeof(out);
    }

    wchar_t *wpath = utf8_to_wide_path(req + sizeof(r), r.path_len);
    if (!wpath) {
        out.win32_err = ERROR_INVALID_NAME;
        m_memcpy(rsp, &out, sizeof(out));
        return (uint32_t)sizeof(out);
    }

    DWORD disp = (r.offset == 0) ? CREATE_ALWAYS : OPEN_ALWAYS;
    HANDLE hFile = CreateFileW(wpath, GENERIC_WRITE, FILE_SHARE_READ,
                               NULL, disp, FILE_ATTRIBUTE_NORMAL, NULL);
    HeapFree(GetProcessHeap(), 0, wpath);
    if (hFile == INVALID_HANDLE_VALUE) {
        out.win32_err = (int32_t)GetLastError();
        m_memcpy(rsp, &out, sizeof(out));
        return (uint32_t)sizeof(out);
    }

    const uint8_t *data = req + sizeof(r) + r.path_len;
    uint32_t dataLen = reqLen - (uint32_t)sizeof(r) - r.path_len;
    LARGE_INTEGER pos;
    pos.QuadPart = (LONGLONG)r.offset;
    DWORD written = 0;

    if (!SetFilePointerEx(hFile, pos, NULL, FILE_BEGIN)) {
        out.win32_err = (int32_t)GetLastError();
    } else if (dataLen > 0 && !WriteFile(hFile, data, dataLen, &written, NULL)) {
        out.win32_err = (int32_t)GetLastError();
    } else {
        out.win32_err = 0;
        out.bytes_written = written;
    }

    CloseHandle(hFile);
    m_memcpy(rsp, &out, sizeof(out));
    return (uint32_t)sizeof(out);
}

/* ---- Local loopback TCP tunnel (for SSH over USB-C: 127.0.0.1:<port>) ---- */

static magi_tcp_slot_t *find_tcp_slot(uint32_t connId) {
    for (uint32_t i = 0; i < MAGI_MAX_TCP_CONNS; ++i) {
        if (gTcpSlots[i].in_use && gTcpSlots[i].conn_id == connId) {
            return &gTcpSlots[i];
        }
    }
    return NULL;
}

static void close_all_tcp(void) {
    for (uint32_t i = 0; i < MAGI_MAX_TCP_CONNS; ++i) {
        if (gTcpSlots[i].in_use) {
            closesocket(gTcpSlots[i].sock);
            gTcpSlots[i].sock = INVALID_SOCKET;
            gTcpSlots[i].in_use = 0;
            gTcpSlots[i].fin_pending = 0;
            gTcpSlots[i].fin_sent = 0;
            gTcpSlots[i].conn_id = 0;
            gTcpSlots[i].pending_off = 0;
            gTcpSlots[i].pending_len = 0;
        }
    }
}

static uint32_t handle_tcp_open(const uint8_t *req, uint32_t reqLen,
                                uint8_t *rsp, uint32_t rspCap) {
    magi_usb_tcp_open_rsp_t out;
    m_memset(&out, 0, sizeof(out));
    if (rspCap < sizeof(out)) return 0;

    if (reqLen < sizeof(magi_usb_tcp_open_req_t)) {
        out.win32_err = ERROR_INVALID_PARAMETER;
        m_memcpy(rsp, &out, sizeof(out));
        return (uint32_t)sizeof(out);
    }

    magi_usb_tcp_open_req_t r;
    m_memcpy(&r, req, sizeof(r));

    magi_tcp_slot_t *slot = NULL;
    for (uint32_t i = 0; i < MAGI_MAX_TCP_CONNS; ++i) {
        if (!gTcpSlots[i].in_use) {
            slot = &gTcpSlots[i];
            break;
        }
    }
    if (!slot) {
        out.win32_err = ERROR_NO_SYSTEM_RESOURCES;
        m_memcpy(rsp, &out, sizeof(out));
        return (uint32_t)sizeof(out);
    }

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        out.win32_err = WSAGetLastError();
        m_memcpy(rsp, &out, sizeof(out));
        return (uint32_t)sizeof(out);
    }

    u_long nb = 1u;
    ioctlsocket(s, FIONBIO, &nb);

    struct sockaddr_in addr;
    m_memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(r.port);

    if (connect(s, (const struct sockaddr *)&addr, (int)sizeof(addr)) == SOCKET_ERROR) {
        int cerr = WSAGetLastError();
        if (cerr != WSAEWOULDBLOCK && cerr != WSAEINPROGRESS) {
            out.win32_err = cerr;
            closesocket(s);
            m_memcpy(rsp, &out, sizeof(out));
            return (uint32_t)sizeof(out);
        }
        fd_set wfds, efds;
        FD_ZERO(&wfds);
        FD_ZERO(&efds);
        FD_SET(s, &wfds);
        FD_SET(s, &efds);
        struct timeval tv;
        tv.tv_sec = 2;
        tv.tv_usec = 0;
        int sret = select(0, NULL, &wfds, &efds, &tv);
        if (sret <= 0) {
            out.win32_err = (sret == 0) ? WSAETIMEDOUT : WSAGetLastError();
            closesocket(s);
            m_memcpy(rsp, &out, sizeof(out));
            return (uint32_t)sizeof(out);
        }
        int soErr = 0;
        int soLen = (int)sizeof(soErr);
        int gsoRc = getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&soErr, &soLen);
        if (FD_ISSET(s, &efds) || gsoRc == SOCKET_ERROR || soErr != 0) {
            out.win32_err = (soErr != 0) ? soErr : WSAECONNREFUSED;
            closesocket(s);
            m_memcpy(rsp, &out, sizeof(out));
            return (uint32_t)sizeof(out);
        }
    }

    slot->sock = s;
    slot->conn_id = gNextConnId++;
    if (gNextConnId == 0) gNextConnId = 1u;
    slot->in_use = 1;
    slot->fin_pending = 0;
    slot->fin_sent = 0;
    slot->pending_off = 0;
    slot->pending_len = 0;

    out.win32_err = 0;
    out.conn_id = slot->conn_id;
    m_memcpy(rsp, &out, sizeof(out));
    return (uint32_t)sizeof(out);
}

static uint32_t handle_tcp_data(const uint8_t *req, uint32_t reqLen,
                                uint8_t *rsp, uint32_t rspCap) {
    magi_usb_tcp_data_rsp_t out;
    m_memset(&out, 0, sizeof(out));
    if (rspCap < sizeof(out)) return 0;

    if (reqLen < sizeof(magi_usb_tcp_data_req_t)) {
        out.win32_err = ERROR_INVALID_PARAMETER;
        m_memcpy(rsp, &out, sizeof(out));
        return (uint32_t)sizeof(out);
    }

    magi_usb_tcp_data_req_t r;
    m_memcpy(&r, req, sizeof(r));
    out.conn_id = r.conn_id;

    magi_tcp_slot_t *slot = find_tcp_slot(r.conn_id);
    if (!slot) {
        out.win32_err = ERROR_INVALID_HANDLE;
        m_memcpy(rsp, &out, sizeof(out));
        return (uint32_t)sizeof(out);
    }

    const uint8_t *tx = req + sizeof(r);
    uint32_t txLen = reqLen - (uint32_t)sizeof(r);
    uint32_t maxRecv = r.max_recv & ~MAGI_USB_TCP_FLAG_FIN;
    if ((r.max_recv & MAGI_USB_TCP_FLAG_FIN) != 0u) {
        slot->fin_pending = 1;
    }

    /* Step 1: Drain any previously buffered partial TX bytes before sending new TX. */
    while (slot->pending_off < slot->pending_len) {
        int rc = send(slot->sock,
                      (const char *)(slot->pending_tx + slot->pending_off),
                      (int)(slot->pending_len - slot->pending_off),
                      0);
        if (rc == SOCKET_ERROR) {
            int err = WSAGetLastError();
            if (err == WSAEWOULDBLOCK) {
                fd_set wfds;
                FD_ZERO(&wfds);
                FD_SET(slot->sock, &wfds);
                struct timeval wtv;
                wtv.tv_sec = 0;
                wtv.tv_usec = 10000; /* 10 ms short wait */
                if (select(0, NULL, &wfds, NULL, &wtv) > 0) {
                    continue;
                }
                if (txLen > 0u) {
                    /* Pending buffer still full: signal WSAEWOULDBLOCK after RX drain so host retries tx. */
                    out.win32_err = WSAEWOULDBLOCK;
                }
                break;
            }
            out.win32_err = err;
            m_memcpy(rsp, &out, sizeof(out));
            return (uint32_t)sizeof(out);
        }
        if (rc <= 0) break;
        slot->pending_off += (uint32_t)rc;
    }
    if (slot->pending_off >= slot->pending_len) {
        slot->pending_off = 0u;
        slot->pending_len = 0u;
    }

    /* Step 2: Send incoming TX once pending buffer is empty; stash any partial remainder cleanly. */
    if (slot->pending_len == 0u && txLen > 0u) {
        uint32_t sent = 0u;
        uint64_t overflowDeadline = GetTickCount64() + 200ull;
        while (sent < txLen) {
            int rc = send(slot->sock, (const char *)(tx + sent), (int)(txLen - sent), 0);
            if (rc == SOCKET_ERROR) {
                int err = WSAGetLastError();
                if (err == WSAEWOULDBLOCK) {
                    if (sent == 0u) {
                        fd_set wfds;
                        FD_ZERO(&wfds);
                        FD_SET(slot->sock, &wfds);
                        struct timeval wtv;
                        wtv.tv_sec = 0;
                        wtv.tv_usec = 20000; /* 20 ms wait for writability */
                        if (select(0, NULL, &wfds, NULL, &wtv) > 0) {
                            continue;
                        }
                        /* Zero bytes committed: return WSAEWOULDBLOCK after draining RX so host retries. */
                        out.win32_err = WSAEWOULDBLOCK;
                        break;
                    }
                    uint32_t rem = txLen - sent;
                    if (rem <= MAGI_TCP_PENDING_CAP) {
                        m_memcpy(slot->pending_tx, tx + sent, rem);
                        slot->pending_off = 0u;
                        slot->pending_len = rem;
                        break;
                    }
                    /* Remainder exceeds per-slot pending buffer: bounded wait until it fits. */
                    if (InterlockedCompareExchange(&gStopFlag, 0, 0) != 0 ||
                        GetTickCount64() >= overflowDeadline) {
                        out.win32_err = WSAETIMEDOUT;
                        m_memcpy(rsp, &out, sizeof(out));
                        return (uint32_t)sizeof(out);
                    }
                    fd_set wfds;
                    FD_ZERO(&wfds);
                    FD_SET(slot->sock, &wfds);
                    struct timeval wtv;
                    wtv.tv_sec = 0;
                    wtv.tv_usec = 20000;
                    select(0, NULL, &wfds, NULL, &wtv);
                    continue;
                }
                out.win32_err = err;
                m_memcpy(rsp, &out, sizeof(out));
                return (uint32_t)sizeof(out);
            }
            if (rc <= 0) break;
            sent += (uint32_t)rc;
        }
    }

    /* Step 2b: Propagate TCP half-close (SD_SEND) once all buffered TX bytes have been sent. */
    if (slot->fin_pending && !slot->fin_sent && slot->pending_len == 0u && out.win32_err == 0) {
        shutdown(slot->sock, SD_SEND);
        slot->fin_sent = 1;
    }

    /* Step 3: Drain RX from loopback peer so full-duplex traffic always makes forward progress. */
    uint32_t rxCap = rspCap - (uint32_t)sizeof(out);
    if (maxRecv < rxCap) rxCap = maxRecv;
    uint32_t rxGot = 0;

    if (rxCap > 0) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(slot->sock, &rfds);
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 10000; /* 10 ms short poll */
        if (select(0, &rfds, NULL, NULL, &tv) > 0) {
            int rc = recv(slot->sock, (char *)(rsp + sizeof(out)), (int)rxCap, 0);
            if (rc > 0) {
                rxGot = (uint32_t)rc;
            } else if (rc == 0) {
                if (out.win32_err == 0) out.win32_err = ERROR_GRACEFUL_DISCONNECT;
            } else {
                int err = WSAGetLastError();
                if (err != WSAEWOULDBLOCK && out.win32_err == 0) out.win32_err = err;
            }
        }
    }

    m_memcpy(rsp, &out, sizeof(out));
    return (uint32_t)sizeof(out) + rxGot;
}

static uint32_t handle_tcp_close(const uint8_t *req, uint32_t reqLen,
                                 uint8_t *rsp, uint32_t rspCap) {
    magi_usb_tcp_close_rsp_t out;
    out.win32_err = 0;
    if (rspCap < sizeof(out)) return 0;

    if (reqLen >= sizeof(magi_usb_tcp_close_req_t)) {
        magi_usb_tcp_close_req_t r;
        m_memcpy(&r, req, sizeof(r));
        magi_tcp_slot_t *slot = find_tcp_slot(r.conn_id);
        if (slot) {
            closesocket(slot->sock);
            slot->sock = INVALID_SOCKET;
            slot->in_use = 0;
            slot->fin_pending = 0;
            slot->fin_sent = 0;
            slot->conn_id = 0;
            slot->pending_off = 0;
            slot->pending_len = 0;
        }
    }
    m_memcpy(rsp, &out, sizeof(out));
    return (uint32_t)sizeof(out);
}

static uint32_t dispatch_request(uint16_t op, const uint8_t *req, uint32_t reqLen,
                                 uint8_t *rsp, uint32_t rspCap) {
    switch (op) {
    case MAGI_USB_OP_PING:
        return handle_ping(rsp, rspCap);
    case MAGI_USB_OP_EXEC:
        return handle_exec(req, reqLen, rsp, rspCap);
    case MAGI_USB_OP_GET_FILE:
        return handle_get_file(req, reqLen, rsp, rspCap);
    case MAGI_USB_OP_PUT_FILE:
        return handle_put_file(req, reqLen, rsp, rspCap);
    case MAGI_USB_OP_TCP_OPEN:
        return handle_tcp_open(req, reqLen, rsp, rspCap);
    case MAGI_USB_OP_TCP_DATA:
        return handle_tcp_data(req, reqLen, rsp, rspCap);
    case MAGI_USB_OP_TCP_CLOSE:
        return handle_tcp_close(req, reqLen, rsp, rspCap);
    default:
        return 0;
    }
}

/* ---- GenericUsbFn device discovery and main loop ---- */

static HANDLE open_generic_usbfn(void) {
    ULONG listChars = 0;
    GUID guid = kMagiUsbfnGuid;
    CONFIGRET cr = CM_Get_Device_Interface_List_SizeW(
        &listChars, &guid, NULL, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr != CR_SUCCESS || listChars <= 1u) {
        return INVALID_HANDLE_VALUE;
    }

    wchar_t *buf = (wchar_t *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                        listChars * sizeof(wchar_t));
    if (!buf) return INVALID_HANDLE_VALUE;

    HANDLE hDev = INVALID_HANDLE_VALUE;
    if (CM_Get_Device_Interface_ListW(&guid, NULL, buf, listChars,
                                      CM_GET_DEVICE_INTERFACE_LIST_PRESENT) == CR_SUCCESS &&
        buf[0] != L'\0') {
        hDev = CreateFileW(buf, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    }

    HeapFree(GetProcessHeap(), 0, buf);
    return hDev;
}

static int query_bulk_pipes(HANDLE hDev, USBFN_BUS_SPEED speed,
                            USBFNPIPEID *outPipeIn, USBFNPIPEID *outPipeOut,
                            uint32_t *outMaxPktIn, uint32_t *outMaxPktOut) {
    USBFN_CLASS_INFORMATION_PACKET_EX info;
    m_memset(&info, 0, sizeof(info));
    DWORD got = 0;

    if (!ioctl_sync(hDev, IOCTL_GENERICUSBFN_GET_CLASS_INFO_EX,
                    NULL, 0, &info, (DWORD)sizeof(info), &got)) {
        return 0;
    }

    const USBFN_CLASS_INTERFACE_EX *ifc = NULL;
    if (speed == UsbfnBusSpeedSuper && info.SuperSpeedClassInterfaceEx.PipeCount > 0) {
        ifc = &info.SuperSpeedClassInterfaceEx;
    } else if (speed == UsbfnBusSpeedFull && info.FullSpeedClassInterfaceEx.PipeCount > 0) {
        ifc = &info.FullSpeedClassInterfaceEx;
    } else if (info.HighSpeedClassInterfaceEx.PipeCount > 0) {
        ifc = &info.HighSpeedClassInterfaceEx;
    } else if (info.SuperSpeedClassInterfaceEx.PipeCount > 0) {
        ifc = &info.SuperSpeedClassInterfaceEx;
    } else {
        ifc = &info.FullSpeedClassInterfaceEx;
    }

    int foundIn = 0, foundOut = 0;
    uint32_t maxPktIn = 512u;
    uint32_t maxPktOut = 512u;
    for (UINT8 i = 0; i < ifc->PipeCount && i < MAX_NUM_USBFN_PIPES; ++i) {
        const USBFN_PIPE_INFORMATION *p = &ifc->PipeArr[i];
        if ((p->EpDesc.bmAttributes & 0x03u) != USB_ENDPOINT_TYPE_BULK) continue;
        if (p->EpDesc.bEndpointAddress & 0x80u) {
            *outPipeIn = p->PipeId;
            if (p->EpDesc.wMaxPacketSize >= 64u && p->EpDesc.wMaxPacketSize <= 4096u) {
                maxPktIn = (uint32_t)p->EpDesc.wMaxPacketSize;
            }
            foundIn = 1;
        } else {
            *outPipeOut = p->PipeId;
            if (p->EpDesc.wMaxPacketSize >= 64u && p->EpDesc.wMaxPacketSize <= MAGI_USB_RX_CHUNK_SIZE) {
                maxPktOut = (uint32_t)p->EpDesc.wMaxPacketSize;
            }
            foundOut = 1;
        }
    }
    if (outMaxPktIn) *outMaxPktIn = maxPktIn;
    if (outMaxPktOut) *outMaxPktOut = maxPktOut;
    return (foundIn && foundOut);
}

static void run_bridge_loop(void) {
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);

    uint8_t *reqBuf = (uint8_t *)HeapAlloc(GetProcessHeap(), 0,
                                           sizeof(magi_usb_hdr_t) + MAGI_USB_MAX_PAYLOAD);
    uint8_t *rspBuf = (uint8_t *)HeapAlloc(GetProcessHeap(), 0,
                                           sizeof(magi_usb_hdr_t) + MAGI_USB_MAX_PAYLOAD);
    usb_rx_stream_t *rxStream = (usb_rx_stream_t *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                                             sizeof(usb_rx_stream_t));
    if (!reqBuf || !rspBuf || !rxStream) {
        log_str("[usb-bridge] HeapAlloc failed\r\n");
        if (reqBuf) HeapFree(GetProcessHeap(), 0, reqBuf);
        if (rspBuf) HeapFree(GetProcessHeap(), 0, rspBuf);
        if (rxStream) HeapFree(GetProcessHeap(), 0, rxStream);
        WSACleanup();
        return;
    }

    log_str("[usb-bridge] Starting Magi USB-C Bridge (GenericUsbFn)\r\n");

    while (InterlockedCompareExchange(&gStopFlag, 0, 0) == 0) {
        HANDLE hDev = open_generic_usbfn();
        if (hDev == INVALID_HANDLE_VALUE) {
            Sleep(500u);
            continue;
        }

        USBFNPIPEID pipeIn = 0, pipeOut = 0;
        uint32_t maxPktIn = 512u, maxPktOut = 512u;
        InterlockedExchange(&gBusSpeed, (LONG)UsbfnBusSpeedHigh);
        InterlockedExchange(&gNeedPipeRefresh, 1);
        if (!query_bulk_pipes(hDev, UsbfnBusSpeedHigh, &pipeIn, &pipeOut, &maxPktIn, &maxPktOut)) {
            log_str("[usb-bridge] Failed to query GenericUsbFn bulk pipes\r\n");
            CloseHandle(hDev);
            Sleep(1000u);
            continue;
        }
        rxStream->pos = 0;
        rxStream->len = 0;
        rxStream->max_pkt = maxPktOut;

        log_u32_line("[usb-bridge] Opened GenericUsbFn pipeIn=", pipeIn);
        log_u32_line("[usb-bridge] Opened GenericUsbFn pipeOut=", pipeOut);

        InterlockedExchange(&gSessionStop, 0);
        InterlockedExchange(&gBusConfigured, 0);
        InterlockedExchange(&gNeedTcpCleanup, 0);

        HANDLE hEvThread = CreateThread(NULL, 0, bus_event_thread, hDev, 0, NULL);
        if (!hEvThread) {
            log_u32_line("[usb-bridge] CreateThread(bus_event_thread) failed err=", GetLastError());
            CloseHandle(hDev);
            Sleep(1000u);
            continue;
        }
        DWORD dummy = 0;
        if (!ioctl_sync(hDev, IOCTL_GENERICUSBFN_ACTIVATE_USB_BUS,
                        NULL, 0, NULL, 0, &dummy)) {
            log_u32_line("[usb-bridge] ACTIVATE_USB_BUS failed err=", GetLastError());
            InterlockedExchange(&gSessionStop, 1);
            CancelIoEx(hDev, NULL);
            if (hEvThread) {
                WaitForSingleObject(hEvThread, INFINITE);
                CloseHandle(hEvThread);
            }
            CloseHandle(hDev);
            Sleep(1000u);
            continue;
        }
        log_str("[usb-bridge] USB bus activated; waiting for host\r\n");

        uint32_t consecutiveErrs = 0u;
        while (InterlockedCompareExchange(&gStopFlag, 0, 0) == 0) {
            if (InterlockedExchange(&gNeedTcpCleanup, 0) != 0) {
                close_all_tcp();
            }
            if (InterlockedCompareExchange(&gBusConfigured, 0, 0) == 0) {
                close_all_tcp();
                rxStream->pos = 0;
                rxStream->len = 0;
                consecutiveErrs = 0u;
                Sleep(50u);
                continue;
            }
            if (InterlockedExchange(&gNeedPipeRefresh, 0) != 0) {
                USBFN_BUS_SPEED spd = (USBFN_BUS_SPEED)InterlockedCompareExchange(&gBusSpeed, 0, 0);
                if (!query_bulk_pipes(hDev, spd, &pipeIn, &pipeOut, &maxPktIn, &maxPktOut)) {
                    log_str("[usb-bridge] Failed to refresh bulk pipes after USB configure\r\n");
                    break;
                }
                rxStream->pos = 0;
                rxStream->len = 0;
                rxStream->max_pkt = maxPktOut;
            }

            magi_usb_hdr_t hdr;
            if (!usb_recv_exact(hDev, pipeOut, rxStream, (uint8_t *)&hdr, (uint32_t)sizeof(hdr))) {
                DWORD err = GetLastError();
                if (is_fatal_usb_err(err) || ++consecutiveErrs >= 5u) {
                    log_u32_line("[usb-bridge] Fatal USB RX error, reopening handle err=", err);
                    break;
                }
                Sleep(20u);
                continue;
            }

            if (hdr.magic != MAGI_USB_MAGIC || hdr.version != MAGI_USB_VERSION ||
                hdr.payload_len > MAGI_USB_MAX_PAYLOAD) {
                rxStream->pos = 0;
                rxStream->len = 0;
                continue;
            }

            if (hdr.payload_len > 0) {
                if (!usb_recv_exact(hDev, pipeOut, rxStream, reqBuf, hdr.payload_len)) {
                    DWORD err = GetLastError();
                    if (is_fatal_usb_err(err) || ++consecutiveErrs >= 5u) {
                        log_u32_line("[usb-bridge] Fatal USB payload RX error, reopening handle err=", err);
                        break;
                    }
                    continue;
                }
            }

            uint32_t rspLen = dispatch_request(hdr.op, reqBuf, hdr.payload_len,
                                               rspBuf + sizeof(magi_usb_hdr_t),
                                               MAGI_USB_MAX_PAYLOAD);

            magi_usb_hdr_t rhdr;
            rhdr.magic = MAGI_USB_MAGIC;
            rhdr.version = MAGI_USB_VERSION;
            rhdr.op = (uint16_t)(hdr.op | MAGI_USB_OP_REPLY_FLAG);
            rhdr.seq = hdr.seq;
            rhdr.payload_len = rspLen;
            m_memcpy(rspBuf, &rhdr, sizeof(rhdr));

            BOOL partialTx = FALSE;
            if (!usb_send_all(hDev, pipeIn, rspBuf, (uint32_t)sizeof(rhdr) + rspLen, &partialTx)) {
                DWORD err = GetLastError();
                if (partialTx || is_fatal_usb_err(err) || ++consecutiveErrs >= 5u) {
                    log_u32_line("[usb-bridge] Fatal/desynced USB TX error, reopening handle err=", err);
                    break;
                }
                if (err == ERROR_TIMEOUT) {
                    log_u32_line("[usb-bridge] USB TX timed out (orphaned host), resuming RX err=", err);
                }
                continue;
            }
            consecutiveErrs = 0u;
        }

        close_all_tcp();
        InterlockedExchange(&gSessionStop, 1);
        ioctl_sync_ex(hDev, IOCTL_GENERICUSBFN_DEACTIVATE_USB_BUS, NULL, 0, NULL, 0, &dummy, 1000u, TRUE);
        CancelIoEx(hDev, NULL);
        if (hEvThread) {
            WaitForSingleObject(hEvThread, INFINITE);
            CloseHandle(hEvThread);
        }
        CloseHandle(hDev);
    }

    HeapFree(GetProcessHeap(), 0, reqBuf);
    HeapFree(GetProcessHeap(), 0, rspBuf);
    HeapFree(GetProcessHeap(), 0, rxStream);
    WSACleanup();
}

/* ---- Local protocol self-test (--selftest) ---- */

static int run_selftest(void) {
    uint8_t rsp[512];
    uint32_t n = handle_ping(rsp, (uint32_t)sizeof(rsp) - 1u);
    rsp[n] = '\0';
    log_str("[selftest] PING -> ");
    log_str((const char *)rsp);
    log_str("\r\n");
    if (n < 18u) return 1;
    log_str("MAGI_USB_BRIDGE_SELFTEST: PASS\r\n");
    return 0;
}

/* ---- Windows Service wrapper (--service) ---- */

static void WINAPI svc_ctrl_handler(DWORD ctrl) {
    if (ctrl == SERVICE_CONTROL_STOP || ctrl == SERVICE_CONTROL_SHUTDOWN) {
        gSvcStatus.dwCurrentState = SERVICE_STOP_PENDING;
        SetServiceStatus(gSvcStatusHandle, &gSvcStatus);
        InterlockedExchange(&gStopFlag, 1);
    }
}

static void WINAPI svc_main(DWORD argc, LPWSTR *argv) {
    (void)argc;
    (void)argv;
    gSvcStatusHandle = RegisterServiceCtrlHandlerW(MAGI_SVC_NAME, svc_ctrl_handler);
    if (!gSvcStatusHandle) return;

    m_memset(&gSvcStatus, 0, sizeof(gSvcStatus));
    gSvcStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    gSvcStatus.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
    gSvcStatus.dwCurrentState = SERVICE_RUNNING;
    SetServiceStatus(gSvcStatusHandle, &gSvcStatus);

    run_bridge_loop();

    gSvcStatus.dwCurrentState = SERVICE_STOPPED;
    SetServiceStatus(gSvcStatusHandle, &gSvcStatus);
}

static BOOL WINAPI console_ctrl_handler(DWORD type) {
    (void)type;
    InterlockedExchange(&gStopFlag, 1);
    return TRUE;
}

static int m_tok_eq(const char *tok, size_t len, const char *lit) {
    size_t litLen = m_strlen(lit);
    if (len != litLen) return 0;
    for (size_t i = 0; i < len; ++i) {
        if (tok[i] != lit[i]) return 0;
    }
    return 1;
}

int magi_bridge_main(void) {
    const char *p = GetCommandLineA();
    int wantService = 0, wantInstallReg = 0, wantSelftest = 0;

    /* Skip argv[0] (quoted or unquoted executable path) before scanning CLI tokens. */
    if (p) {
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '"') {
            ++p;
            while (*p && *p != '"') ++p;
            if (*p == '"') ++p;
        } else {
            while (*p && *p != ' ' && *p != '\t') ++p;
        }
        while (*p) {
            while (*p == ' ' || *p == '\t') ++p;
            if (!*p) break;
            const char *start = p;
            while (*p && *p != ' ' && *p != '\t') ++p;
            size_t len = (size_t)(p - start);
            if (m_tok_eq(start, len, "--service")) {
                wantService = 1;
            } else if (m_tok_eq(start, len, "--install-reg")) {
                wantInstallReg = 1;
            } else if (m_tok_eq(start, len, "--selftest")) {
                wantSelftest = 1;
            } else if (m_tok_eq(start, len, "--console")) {
                /* Default foreground mode */
            }
        }
    }

    if (wantSelftest) {
        return run_selftest();
    }

    if (wantInstallReg) {
        if (install_usbfn_registry()) {
            log_str("[usb-bridge] Installed HKLM\\SYSTEM\\CurrentControlSet\\Control\\USBFN keys\r\n");
            return 0;
        }
        log_u32_line("[usb-bridge] install-reg failed err=", GetLastError());
        return 1;
    }

    if (wantService) {
        SERVICE_TABLE_ENTRYW table[2];
        table[0].lpServiceName = (LPWSTR)MAGI_SVC_NAME;
        table[0].lpServiceProc = svc_main;
        table[1].lpServiceName = NULL;
        table[1].lpServiceProc = NULL;
        if (!StartServiceCtrlDispatcherW(table)) {
            return (int)GetLastError();
        }
        return 0;
    }

    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
    run_bridge_loop();
    return 0;
}

#ifdef __MINGW32__
int main(void) {
    return magi_bridge_main();
}
#endif
