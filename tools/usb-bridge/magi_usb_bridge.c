/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Magi USB-C Emergency & Permanent Connectivity Bridge (ARM64 Windows user-mode).
 *
 * Uses inbox ufxsynopsys.sys + genericusbfn.sys (zero custom kernel driver).
 * Runs either in foreground (--console, for WinPE) or as a Windows Service (--service).
 * All operational opcodes (EXEC, GET_FILE, PUT_FILE, TCP_*) require HMAC-SHA256
 * challenge-response authentication against a 32-byte key stored in
 * HKLM\SYSTEM\CurrentControlSet\Services\MagiUsbBridge\Parameters\AuthKey (REG_BINARY).
 */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winioctl.h>
#include <cfgmgr32.h>
#include <bcrypt.h>
#include <shellapi.h>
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

#define MAGI_MAX_TCP_CONNS     8u
#define MAGI_TCP_PENDING_CAP   MAGI_USB_MAX_PAYLOAD
#define MAGI_EXEC_MAX_OUT      (60u * 1024u)
#define MAGI_SVC_NAME          L"MagiUsbBridge"
#define MAGI_AUTH_REG_PATH     L"SYSTEM\\CurrentControlSet\\Services\\MagiUsbBridge\\Parameters"
#define MAGI_AUTH_REG_VALUE    L"AuthKey"
#define MAGI_SINGLETON_MUTEX   L"Global\\MagiUsbBridgeSingleton"
#define MAGI_USB_TX_TIMEOUT_MS 10000u
#define MAGI_USB_RX_CHUNK_SIZE 4096u

static const GUID kMagiUsbfnGuid = MAGI_USBFN_GUID_INIT;

static volatile LONG gStopFlag = 0;
static volatile LONG gSessionStop = 0;
static volatile LONG gBusConfigured = 0;
static volatile LONG gNeedTcpCleanup = 0;
static volatile LONG gBusSpeed = (LONG)UsbfnBusSpeedHigh;
static volatile LONG gNeedPipeRefresh = 0;
static volatile LONG gSessionAuth = 0;
static volatile LONG gNeedAuthReset = 0;
static volatile LONG gBusGen = 0;

static HANDLE gStopEvent = NULL;
static SRWLOCK gStopEventLock = SRWLOCK_INIT;
static SRWLOCK gSvcLock = SRWLOCK_INIT;
static SERVICE_STATUS_HANDLE gSvcStatusHandle = NULL;
static SERVICE_STATUS gSvcStatus;
static DWORD gSvcCheckPoint = 1u;

/* Main-thread-only auth nonce state (bus_event_thread only toggles gSessionAuth/gNeedAuthReset). */
static uint8_t gAuthNonce[MAGI_USB_AUTH_LEN];
static int gAuthNonceValid = 0;

typedef struct magi_tcp_slot {
    SOCKET sock;
    uint32_t conn_id;
    int in_use;
    int fin_pending;
    int fin_sent;
    int peer_eof;
    uint32_t pending_off;
    uint32_t pending_len;
    uint8_t pending_tx[MAGI_TCP_PENDING_CAP];
} magi_tcp_slot_t;

static magi_tcp_slot_t gTcpSlots[MAGI_MAX_TCP_CONNS];
static uint32_t gNextConnId = 1u;

/* ---- Minimal freestanding helpers ---- */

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
    while (n--) *d++ = *s++;
}

static void m_memset(void *dst, int v, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    while (n--) *d++ = (uint8_t)v;
}

static size_t m_u64_to_dec(uint64_t val, char *buf, size_t cap) {
    char tmp[24];
    size_t n = 0;
    if (cap == 0) return 0;
    if (val == 0) {
        buf[0] = '0';
        return 1;
    }
    while (val > 0 && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (val % 10u));
        val /= 10u;
    }
    size_t out = 0;
    while (n > 0 && out < cap) {
        buf[out++] = tmp[--n];
    }
    return out;
}

static void log_str(const char *s) {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h && h != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(h, s, (DWORD)m_strlen(s), &written, NULL);
    }
}

static void log_u32_line(const char *prefix, uint32_t v) {
    char num[24];
    size_t n = m_u64_to_dec(v, num, sizeof(num));
    log_str(prefix);
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h && h != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(h, num, (DWORD)n, &written, NULL);
        WriteFile(h, "\r\n", 2, &written, NULL);
    }
}

static int is_stopping(void) {
    return (InterlockedCompareExchange(&gStopFlag, 0, 0) != 0);
}

static int is_session_aborted(void) {
    return (InterlockedCompareExchange(&gStopFlag, 0, 0) != 0 ||
            InterlockedCompareExchange(&gSessionStop, 0, 0) != 0 ||
            InterlockedCompareExchange(&gBusConfigured, 0, 0) == 0);
}

static void wait_stoppable(DWORD ms) {
    HANDLE ev = gStopEvent;
    if (ev) {
        WaitForSingleObject(ev, ms);
    } else {
        Sleep(ms);
    }
}

static void signal_stop(void) {
    InterlockedExchange(&gStopFlag, 1);
    AcquireSRWLockExclusive(&gStopEventLock);
    if (gStopEvent) {
        SetEvent(gStopEvent);
    }
    ReleaseSRWLockExclusive(&gStopEventLock);
}

static void close_stop_event(void) {
    HANDLE ev = NULL;
    AcquireSRWLockExclusive(&gStopEventLock);
    ev = gStopEvent;
    gStopEvent = NULL;
    ReleaseSRWLockExclusive(&gStopEventLock);
    if (ev) {
        CloseHandle(ev);
    }
}

/* ---- USBFn registry provisioning (--install-reg) ---- */

static int reg_set_sz(HKEY hKey, const wchar_t *name, const wchar_t *val) {
    DWORD cb = (DWORD)((m_wcslen(val) + 1u) * sizeof(wchar_t));
    LSTATUS st = RegSetValueExW(hKey, name, 0, REG_SZ, (const BYTE *)val, cb);
    if (st != ERROR_SUCCESS) SetLastError((DWORD)st);
    return (st == ERROR_SUCCESS);
}

static int reg_set_dword(HKEY hKey, const wchar_t *name, DWORD val) {
    LSTATUS st = RegSetValueExW(hKey, name, 0, REG_DWORD, (const BYTE *)&val, (DWORD)sizeof(val));
    if (st != ERROR_SUCCESS) SetLastError((DWORD)st);
    return (st == ERROR_SUCCESS);
}

static int reg_set_bin(HKEY hKey, const wchar_t *name, const uint8_t *data, DWORD len) {
    LSTATUS st = RegSetValueExW(hKey, name, 0, REG_BINARY, (const BYTE *)data, len);
    if (st != ERROR_SUCCESS) SetLastError((DWORD)st);
    return (st == ERROR_SUCCESS);
}

static int write_device_desc_values(HKEY hKey) {
    int ok = 1;
    ok = ok && reg_set_dword(hKey, L"idVendor", MAGI_USB_VID);
    ok = ok && reg_set_dword(hKey, L"idProduct", MAGI_USB_PID);
    ok = ok && reg_set_dword(hKey, L"bcdDevice", 0x0100u);
    ok = ok && reg_set_dword(hKey, L"bDeviceClass", 0u);
    ok = ok && reg_set_dword(hKey, L"bDeviceSubclass", 0u);
    ok = ok && reg_set_dword(hKey, L"bDeviceProtocol", 0u);
    ok = ok && reg_set_sz(hKey, L"ManufacturerString", L"Magi Project");
    ok = ok && reg_set_sz(hKey, L"ProductString", L"DOOGEE U10 Magi USB Bridge");
    return ok;
}

static int install_usbfn_registry(void) {
    /* Interface descriptor (9 bytes) + Bulk IN 0x81 (7 bytes) + Bulk OUT 0x01 (7 bytes) */
    static const uint8_t kIfaceDesc[23] = {
        0x09, 0x04, 0x00, 0x00, 0x02, 0xFF, 0x4D, 0x47, 0x00,
        0x07, 0x05, 0x81, 0x02, 0x00, 0x02, 0x00,
        0x07, 0x05, 0x01, 0x02, 0x00, 0x02, 0x00
    };
    /* MS OS 1.0 Extended Compat ID descriptor ("WINUSB") */
    static const uint8_t kMsOsCompat[40] = {
        0x28, 0x00, 0x00, 0x00, 0x00, 0x01, 0x04, 0x00,
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x01, 'W',  'I',  'N',  'U',  'S',  'B',
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    /* MS OS 1.0 Extended Property descriptor: DeviceInterfaceGUIDs = MAGI_USBFN_GUID_STR_W */
    static const wchar_t kPropName[] = L"DeviceInterfaceGUIDs";
    static const wchar_t kPropVal[] = MAGI_USBFN_GUID_STR_W L"\0";
    _Static_assert(sizeof(kPropName) == 42u, "DeviceInterfaceGUIDs length");
    _Static_assert(sizeof(kPropVal) == 80u, "GUID MULTI_SZ length");

    uint8_t msos_prop[146];
    m_memset(msos_prop, 0, sizeof(msos_prop));
    msos_prop[0]  = 0x92u; /* dwLength = 146 */
    msos_prop[5]  = 0x01u; /* bcdVersion = 0x0100 */
    msos_prop[6]  = 0x05u; /* wIndex = 0x0005 (Extended Properties) */
    msos_prop[8]  = 0x01u; /* wCount = 1 */
    msos_prop[10] = 0x88u; /* dwSize = 136 */
    msos_prop[14] = 0x07u; /* dwPropertyDataType = REG_MULTI_SZ */
    msos_prop[18] = 0x2Au; /* wPropertyNameLength = 42 */
    m_memcpy(msos_prop + 20, kPropName, sizeof(kPropName));
    msos_prop[62] = 0x50u; /* dwPropertyDataLength = 80 */
    m_memcpy(msos_prop + 66, kPropVal, sizeof(kPropVal));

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

    /* Write device descriptor values directly under Control\USBFN (overrides Default)
     * and use Configurations\Default with IncludeDefaultCfg=0 (ufx01000.sys requires Default).
     * Omit SerialNumberString so ufx01000.sys synthesizes a unique per-device serial. */
    ok = ok && reg_set_sz(hRoot, L"CurrentConfiguration", L"Default");
    ok = ok && reg_set_dword(hRoot, L"IncludeDefaultCfg", 0u);
    ok = ok && write_device_desc_values(hRoot);
    if (!ok) failErr = GetLastError();

    if (ok) {
        st = RegCreateKeyExW(hRoot, L"Default", 0, NULL, 0, KEY_WRITE, NULL, &hDef, NULL);
        if (st == ERROR_SUCCESS) {
            ok = ok && write_device_desc_values(hDef);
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
            /* 0xFF = dynamic assignment sentinel in ufx01000.sys (0x00..0x1F is rejected). */
            ok = ok && reg_set_dword(hIfc, L"Disabled", 0u);
            ok = ok && reg_set_dword(hIfc, L"InterfaceNumber", 0xFFu);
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

static BOOL ioctl_sync_gen(HANDLE hDev, DWORD code,
                           void *inBuf, DWORD inLen,
                           void *outBuf, DWORD outLen,
                           DWORD *bytesOut,
                           DWORD timeoutMs,
                           BOOL ignoreStop,
                           BOOL checkGen,
                           LONG expectedGen) {
    if (checkGen &&
        (InterlockedCompareExchange(&gBusGen, 0, 0) != expectedGen ||
         InterlockedCompareExchange(&gBusConfigured, 0, 0) == 0)) {
        if (bytesOut) *bytesOut = 0;
        SetLastError(ERROR_OPERATION_ABORTED);
        return FALSE;
    }
    OVERLAPPED ov;
    m_memset(&ov, 0, sizeof(ov));
    ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ov.hEvent) return FALSE;

    DWORD xfer = 0;
    DWORD lastErr = ERROR_SUCCESS;
    /* Per MSDN DeviceIoControl contract, pass NULL for lpBytesReturned when lpOverlapped is non-NULL. */
    BOOL ok = DeviceIoControl(hDev, code, inBuf, inLen, outBuf, outLen, NULL, &ov);
    if (ok) {
        ok = GetOverlappedResult(hDev, &ov, &xfer, FALSE);
        if (!ok) lastErr = GetLastError();
    } else {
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
                            DWORD cancelErr = GetLastError();
                            ok = FALSE;
                            lastErr = (cancelErr == ERROR_OPERATION_ABORTED) ? ERROR_TIMEOUT : cancelErr;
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
                if (wr == WAIT_FAILED) {
                    lastErr = GetLastError();
                    CancelIoEx(hDev, &ov);
                    GetOverlappedResult(hDev, &ov, &xfer, TRUE);
                    ok = FALSE;
                    break;
                }
                if ((!ignoreStop &&
                     (InterlockedCompareExchange(&gStopFlag, 0, 0) != 0 ||
                      InterlockedCompareExchange(&gSessionStop, 0, 0) != 0)) ||
                    (checkGen &&
                     (InterlockedCompareExchange(&gBusGen, 0, 0) != expectedGen ||
                      InterlockedCompareExchange(&gBusConfigured, 0, 0) == 0))) {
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

static BOOL ioctl_sync_ex(HANDLE hDev, DWORD code,
                          void *inBuf, DWORD inLen,
                          void *outBuf, DWORD outLen,
                          DWORD *bytesOut,
                          DWORD timeoutMs,
                          BOOL ignoreStop) {
    return ioctl_sync_gen(hDev, code, inBuf, inLen, outBuf, outLen, bytesOut, timeoutMs, ignoreStop, FALSE, 0);
}

static BOOL ioctl_sync(HANDLE hDev, DWORD code,
                       void *inBuf, DWORD inLen,
                       void *outBuf, DWORD outLen,
                       DWORD *bytesOut) {
    return ioctl_sync_gen(hDev, code, inBuf, inLen, outBuf, outLen, bytesOut, INFINITE, FALSE, FALSE, 0);
}

static BOOL is_fatal_usb_err(DWORD err) {
    /* ERROR_OPERATION_ABORTED during USB reset/unconfigure is non-fatal when gBusConfigured == 0. */
    if (err == ERROR_OPERATION_ABORTED) {
        return (InterlockedCompareExchange(&gSessionStop, 0, 0) != 0 ||
                InterlockedCompareExchange(&gStopFlag, 0, 0) != 0);
    }
    return (err == ERROR_DEVICE_NOT_CONNECTED ||
            err == ERROR_GEN_FAILURE ||
            err == ERROR_INVALID_HANDLE ||
            err == ERROR_NO_SUCH_DEVICE);
}

static BOOL usb_send_all(HANDLE hDev, USBFNPIPEID pipeIn, LONG expectedGen,
                         const uint8_t *buf, uint32_t len,
                         BOOL *partialOut) {
    /* Protocol frames are length-prefixed (hdr.payload_len) and WinUsbClient reads exact
     * byte counts without draining a trailing ZLP. Always use TRANSFER_IN (never
     * TRANSFER_IN_APPEND_ZERO_PKT) so maxPkt-multiple replies never deadlock waiting on ZLP. */
    uint32_t sent = 0u;
    if (partialOut) *partialOut = FALSE;
    while (sent < len) {
        uint32_t rem = len - sent;
        DWORD written = 0;
        if (!ioctl_sync_gen(hDev,
                            IOCTL_GENERICUSBFN_TRANSFER_IN,
                            &pipeIn, (DWORD)sizeof(pipeIn),
                            (void *)(buf + sent), rem,
                            &written,
                            MAGI_USB_TX_TIMEOUT_MS,
                            FALSE,
                            TRUE,
                            expectedGen)) {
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

typedef struct usb_rx_stream {
    uint8_t  buf[MAGI_USB_RX_CHUNK_SIZE];
    uint32_t pos;
    uint32_t len;
} usb_rx_stream_t;

static BOOL usb_recv_exact(HANDLE hDev, USBFNPIPEID pipeOut, uint32_t maxPktOut, LONG expectedGen,
                           usb_rx_stream_t *rx, uint8_t *buf, uint32_t want) {
    uint32_t got = 0;
    if (maxPktOut != 64u && maxPktOut != 512u && maxPktOut != 1024u) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    uint32_t maxAligned = (MAGI_USB_RX_CHUNK_SIZE / maxPktOut) * maxPktOut;
    while (got < want) {
        if (rx->pos < rx->len) {
            uint32_t avail = rx->len - rx->pos;
            uint32_t take = (want - got) < avail ? (want - got) : avail;
            m_memcpy(buf + got, rx->buf + rx->pos, take);
            rx->pos += take;
            got += take;
            continue;
        }
        if (is_session_aborted() ||
            InterlockedCompareExchange(&gBusGen, 0, 0) != expectedGen) {
            SetLastError(ERROR_OPERATION_ABORTED);
            return FALSE;
        }
        /* Round remaining bytes up to the Bulk OUT endpoint wMaxPacketSize (capped to
         * maxAligned <= MAGI_USB_RX_CHUNK_SIZE) so exact wMaxPacketSize-multiple frames
         * complete on their final packet without requiring a ZLP and without USB Babble. */
        uint32_t need = want - got;
        uint32_t xferLen = ((need + maxPktOut - 1u) / maxPktOut) * maxPktOut;
        if (xferLen > maxAligned) xferLen = maxAligned;
        DWORD chunk = 0;
        if (!ioctl_sync_gen(hDev, IOCTL_GENERICUSBFN_TRANSFER_OUT,
                            &pipeOut, (DWORD)sizeof(pipeOut),
                            rx->buf, (DWORD)xferLen, &chunk,
                            INFINITE, FALSE, TRUE, expectedGen)) {
            rx->pos = 0;
            rx->len = 0;
            return FALSE;
        }
        if (chunk > xferLen) {
            rx->pos = 0;
            rx->len = 0;
            SetLastError(ERROR_READ_FAULT);
            return FALSE;
        }
        if (chunk == 0) {
            if (is_session_aborted()) {
                SetLastError(ERROR_OPERATION_ABORTED);
                return FALSE;
            }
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
                is_fatal_usb_err(err) ||
                err == ERROR_OPERATION_ABORTED) {
                /* Signal main loop to reopen cleanly instead of deadlocking with gBusConfigured==0.
                 * Only cancel I/O if this thread initiated teardown so we never cancel main's DEACTIVATE_USB_BUS. */
                InterlockedIncrement(&gBusGen);
                InterlockedExchange(&gBusConfigured, 0);
                InterlockedExchange(&gSessionAuth, 0);
                InterlockedExchange(&gNeedAuthReset, 1);
                if (InterlockedExchange(&gSessionStop, 1) == 0) {
                    CancelIoEx(hDev, NULL);
                }
                break;
            }
            wait_stoppable(50u);
            continue;
        }

        switch (notif.Event) {
        case UsbfnEventConfigured:
            /* USB 2.0 9.4.7 allows SET_CONFIGURATION while already configured without bus reset;
             * publish all reset/refresh flags BEFORE bumping gBusGen and gBusConfigured. */
            InterlockedExchange(&gSessionAuth, 0);
            InterlockedExchange(&gNeedAuthReset, 1);
            InterlockedExchange(&gNeedTcpCleanup, 1);
            InterlockedExchange(&gNeedPipeRefresh, 1);
            InterlockedIncrement(&gBusGen);
            InterlockedExchange(&gBusConfigured, 1);
            log_str("[usb-bridge] USB configured by host\r\n");
            break;
        case UsbfnEventSetInterface:
            InterlockedExchange(&gNeedPipeRefresh, 1);
            InterlockedIncrement(&gBusGen);
            break;
        case UsbfnEventReset:
            if (notif.u.BusSpeed > UsbfnBusSpeedLow && notif.u.BusSpeed < UsbfnBusSpeedMaximum) {
                InterlockedExchange(&gBusSpeed, (LONG)notif.u.BusSpeed);
            }
            InterlockedExchange(&gBusConfigured, 0);
            InterlockedExchange(&gSessionAuth, 0);
            InterlockedExchange(&gNeedAuthReset, 1);
            InterlockedExchange(&gNeedTcpCleanup, 1);
            InterlockedIncrement(&gBusGen);
            break;
        case UsbfnEventDetach:
        case UsbfnEventUnConfigured:
            InterlockedExchange(&gBusConfigured, 0);
            InterlockedExchange(&gSessionAuth, 0);
            InterlockedExchange(&gNeedAuthReset, 1);
            InterlockedExchange(&gNeedTcpCleanup, 1);
            InterlockedIncrement(&gBusGen);
            break;
        case UsbfnEventSetupPacket: {
            /* Per USB 2.0 9.2.7, stall EP0 on all unknown class/vendor setup requests regardless of wLength. */
            DWORD dummy = 0;
            USBFNPIPEID pipe0 = 0u;
            BOOLEAN stall = TRUE;
            ioctl_sync_ex(hDev, IOCTL_GENERICUSBFN_SET_PIPE_STATE,
                          &pipe0, (DWORD)sizeof(pipe0),
                          &stall, (DWORD)sizeof(stall),
                          &dummy, 500u, FALSE);
            break;
        }
        default:
            break;
        }
    }
    return 0;
}

/* ---- Session HMAC-SHA256 Challenge-Response Authentication ---- */

static void reset_auth_state_main(void) {
    InterlockedExchange(&gSessionAuth, 0);
    gAuthNonceValid = 0;
    SecureZeroMemory(gAuthNonce, sizeof(gAuthNonce));
}

static int load_auth_key(uint8_t keyOut[MAGI_USB_AUTH_LEN]) {
    DWORD cb = MAGI_USB_AUTH_LEN;
    LSTATUS st = RegGetValueW(
        HKEY_LOCAL_MACHINE,
        MAGI_AUTH_REG_PATH,
        MAGI_AUTH_REG_VALUE,
        RRF_RT_REG_BINARY,
        NULL,
        keyOut,
        &cb);
    if (st != ERROR_SUCCESS || cb != MAGI_USB_AUTH_LEN) {
        SecureZeroMemory(keyOut, MAGI_USB_AUTH_LEN);
        return 0;
    }
    return 1;
}

static int compute_hmac_sha256(const uint8_t *key, ULONG keyLen,
                               const uint8_t *msg, ULONG msgLen,
                               uint8_t outMac[MAGI_USB_AUTH_LEN]) {
    BCRYPT_ALG_HANDLE hAlg = NULL;
    BCRYPT_HASH_HANDLE hHash = NULL;
    DWORD objLen = 0, got = 0;
    uint8_t *objBuf = NULL;
    int ok = 0;

    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, NULL,
                                    BCRYPT_ALG_HANDLE_HMAC_FLAG) != 0) {
        return 0;
    }
    if (BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, (PUCHAR)&objLen,
                          (ULONG)sizeof(objLen), &got, 0) != 0 || objLen == 0u || objLen > 65536u) {
        BCryptCloseAlgorithmProvider(hAlg, 0);
        return 0;
    }
    objBuf = (uint8_t *)HeapAlloc(GetProcessHeap(), 0, objLen);
    if (objBuf) {
        if (BCryptCreateHash(hAlg, &hHash, objBuf, objLen, (PUCHAR)key, keyLen, 0) == 0) {
            if (BCryptHashData(hHash, (PUCHAR)msg, msgLen, 0) == 0 &&
                BCryptFinishHash(hHash, outMac, MAGI_USB_AUTH_LEN, 0) == 0) {
                ok = 1;
            }
            BCryptDestroyHash(hHash);
        }
        SecureZeroMemory(objBuf, objLen);
        HeapFree(GetProcessHeap(), 0, objBuf);
    }
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

static uint32_t handle_auth_challenge(uint8_t *rsp, uint32_t rspCap) {
    reset_auth_state_main();
    if (rspCap < MAGI_USB_AUTH_LEN) return 0;
    if (BCryptGenRandom(NULL, gAuthNonce, MAGI_USB_AUTH_LEN,
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        SecureZeroMemory(gAuthNonce, sizeof(gAuthNonce));
        return 0;
    }
    gAuthNonceValid = 1;
    m_memcpy(rsp, gAuthNonce, MAGI_USB_AUTH_LEN);
    return MAGI_USB_AUTH_LEN;
}

static uint32_t handle_auth_verify(const uint8_t *req, uint32_t reqLen,
                                   uint8_t *rsp, uint32_t rspCap) {
    uint32_t status = ERROR_ACCESS_DENIED;
    if (rspCap < 4u) return 0;

    if (gAuthNonceValid && reqLen == MAGI_USB_AUTH_LEN) {
        uint8_t key[MAGI_USB_AUTH_LEN];
        uint8_t expected[MAGI_USB_AUTH_LEN];
        if (load_auth_key(key) &&
            compute_hmac_sha256(key, MAGI_USB_AUTH_LEN, gAuthNonce, MAGI_USB_AUTH_LEN, expected)) {
            volatile uint8_t diff = 0u;
            for (uint32_t i = 0; i < MAGI_USB_AUTH_LEN; ++i) {
                diff = (uint8_t)(diff | (uint8_t)(req[i] ^ expected[i]));
            }
            if (diff == 0u) {
                InterlockedExchange(&gSessionAuth, 1);
                status = ERROR_SUCCESS;
            }
        }
        SecureZeroMemory(key, sizeof(key));
        SecureZeroMemory(expected, sizeof(expected));
    }

    /* Single-use nonce: always clear after verification attempt. */
    gAuthNonceValid = 0;
    SecureZeroMemory(gAuthNonce, sizeof(gAuthNonce));

    m_memcpy(rsp, &status, 4u);
    return 4u;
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
    static const char kMid[] = " auth=1 uptime_ms=";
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

static int has_embedded_nul(const uint8_t *buf, uint32_t len) {
    for (uint32_t i = 0; i < len; ++i) {
        if (buf[i] == 0u) return 1;
    }
    return 0;
}

static uint32_t handle_exec(const uint8_t *req, uint32_t reqLen,
                            uint8_t *rsp, uint32_t rspCap) {
    if (rspCap < 4u) return 0;
    uint32_t exitCode = 1u;

    if (reqLen == 0u || reqLen > 4096u || has_embedded_nul(req, reqLen)) {
        exitCode = ERROR_INVALID_PARAMETER;
        m_memcpy(rsp, &exitCode, 4u);
        return 4u;
    }
    int wCmdLen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                      (const char *)req, (int)reqLen, NULL, 0);
    if (wCmdLen <= 0 || wCmdLen > 4096) {
        exitCode = ERROR_INVALID_PARAMETER;
        m_memcpy(rsp, &exitCode, 4u);
        return 4u;
    }

    /* Resolve %SystemRoot%\System32\cmd.exe explicitly to prevent CWD/app-dir binary hijacking. */
    wchar_t sysDir[MAX_PATH];
    UINT sysLen = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (sysLen == 0u || sysLen >= (MAX_PATH - 16u)) {
        exitCode = ERROR_PATH_NOT_FOUND;
        m_memcpy(rsp, &exitCode, 4u);
        return 4u;
    }
    static const wchar_t kCmdSuffix[] = L"\\cmd.exe";
    wchar_t cmdExePath[MAX_PATH];
    m_memcpy(cmdExePath, sysDir, (size_t)sysLen * sizeof(wchar_t));
    m_memcpy(cmdExePath + sysLen, kCmdSuffix, sizeof(kCmdSuffix));

    static const wchar_t kPrefix[] = L"cmd.exe /c ";
    size_t pfxChars = (sizeof(kPrefix) / sizeof(wchar_t)) - 1u;
    size_t totalChars = pfxChars + (size_t)wCmdLen + 1u;
    wchar_t *cmdLine = (wchar_t *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                            totalChars * sizeof(wchar_t));
    if (!cmdLine) {
        exitCode = ERROR_OUTOFMEMORY;
        m_memcpy(rsp, &exitCode, 4u);
        return 4u;
    }
    m_memcpy(cmdLine, kPrefix, pfxChars * sizeof(wchar_t));
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                            (const char *)req, (int)reqLen,
                            cmdLine + pfxChars, wCmdLen) != wCmdLen) {
        HeapFree(GetProcessHeap(), 0, cmdLine);
        exitCode = ERROR_INVALID_PARAMETER;
        m_memcpy(rsp, &exitCode, 4u);
        return 4u;
    }
    cmdLine[pfxChars + (size_t)wCmdLen] = L'\0';

    SECURITY_ATTRIBUTES sa;
    m_memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE hRead = NULL, hWrite = NULL;
    if (!CreatePipe(&hRead, &hWrite, &sa, 0)) {
        HeapFree(GetProcessHeap(), 0, cmdLine);
        exitCode = (uint32_t)GetLastError();
        m_memcpy(rsp, &exitCode, 4u);
        return 4u;
    }
    if (!SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0)) {
        exitCode = (uint32_t)GetLastError();
        CloseHandle(hWrite);
        CloseHandle(hRead);
        HeapFree(GetProcessHeap(), 0, cmdLine);
        m_memcpy(rsp, &exitCode, 4u);
        return 4u;
    }

    HANDLE hNul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              &sa, OPEN_EXISTING, 0, NULL);
    if (hNul == INVALID_HANDLE_VALUE) {
        exitCode = (uint32_t)GetLastError();
        CloseHandle(hWrite);
        CloseHandle(hRead);
        HeapFree(GetProcessHeap(), 0, cmdLine);
        m_memcpy(rsp, &exitCode, 4u);
        return 4u;
    }

    /* Strictly limit inherited handles via PROC_THREAD_ATTRIBUTE_HANDLE_LIST to {hWrite, hNul}. */
    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(NULL, 1u, 0u, &attrSize);
    LPPROC_THREAD_ATTRIBUTE_LIST attrList = NULL;
    HANDLE inheritList[2] = { hWrite, hNul };
    int attrReady = 0;
    if (attrSize > 0) {
        attrList = (LPPROC_THREAD_ATTRIBUTE_LIST)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, attrSize);
        if (attrList &&
            InitializeProcThreadAttributeList(attrList, 1u, 0u, &attrSize)) {
            if (UpdateProcThreadAttribute(attrList, 0u, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                          inheritList, sizeof(inheritList), NULL, NULL)) {
                attrReady = 1;
            } else {
                DeleteProcThreadAttributeList(attrList);
            }
        }
    }
    if (!attrReady) {
        if (attrList) HeapFree(GetProcessHeap(), 0, attrList);
        CloseHandle(hNul);
        CloseHandle(hWrite);
        CloseHandle(hRead);
        HeapFree(GetProcessHeap(), 0, cmdLine);
        exitCode = ERROR_OUTOFMEMORY;
        m_memcpy(rsp, &exitCode, 4u);
        return 4u;
    }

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

    STARTUPINFOEXW siEx;
    PROCESS_INFORMATION pi;
    m_memset(&siEx, 0, sizeof(siEx));
    m_memset(&pi, 0, sizeof(pi));
    siEx.StartupInfo.cb = sizeof(siEx);
    siEx.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    siEx.StartupInfo.wShowWindow = SW_HIDE;
    siEx.StartupInfo.hStdInput = hNul;
    siEx.StartupInfo.hStdOutput = hWrite;
    siEx.StartupInfo.hStdError = hWrite;
    siEx.lpAttributeList = attrList;

    uint32_t outPos = 4u;
    uint32_t maxOut = (rspCap < (4u + MAGI_EXEC_MAX_OUT)) ? rspCap : (4u + MAGI_EXEC_MAX_OUT);

    DWORD createFlags = CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | (hJob ? CREATE_SUSPENDED : 0u);
    if (CreateProcessW(cmdExePath, cmdLine, NULL, NULL, TRUE, createFlags,
                       NULL, NULL, &siEx.StartupInfo, &pi)) {
        if (hJob) {
            if (!AssignProcessToJobObject(hJob, pi.hProcess)) {
                CloseHandle(hJob);
                hJob = NULL;
            }
            ResumeThread(pi.hThread);
        }
        CloseHandle(hWrite);
        hWrite = NULL;

        uint64_t deadline = GetTickCount64() + 30000ull; /* 30s bounded exec timeout */
        for (;;) {
            if (is_session_aborted()) {
                if (hJob) TerminateJobObject(hJob, 1u);
                else TerminateProcess(pi.hProcess, 1u);
                SecureZeroMemory(rsp, outPos);
                outPos = 4u;
                exitCode = ERROR_OPERATION_ABORTED;
                break;
            }
            if (GetTickCount64() >= deadline) {
                if (hJob) TerminateJobObject(hJob, 1u);
                else TerminateProcess(pi.hProcess, 1u);
                exitCode = ERROR_TIMEOUT;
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
                uint64_t drainDeadline = GetTickCount64() + 500ull;
                if (drainDeadline > deadline) drainDeadline = deadline;
                for (;;) {
                    if (is_session_aborted()) break;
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
                {
                    DWORD procExit = 1u;
                    if (GetExitCodeProcess(pi.hProcess, &procExit)) {
                        exitCode = (uint32_t)procExit;
                    } else {
                        exitCode = (uint32_t)GetLastError();
                    }
                }
                break;
            }
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        exitCode = (uint32_t)GetLastError();
    }

    DeleteProcThreadAttributeList(attrList);
    HeapFree(GetProcessHeap(), 0, attrList);
    if (hJob) CloseHandle(hJob);
    CloseHandle(hNul);
    if (hWrite) CloseHandle(hWrite);
    CloseHandle(hRead);
    HeapFree(GetProcessHeap(), 0, cmdLine);

    m_memcpy(rsp, &exitCode, 4u);
    return outPos;
}

static wchar_t w_to_upper(wchar_t c) {
    if (c >= L'a' && c <= L'z') return (wchar_t)(c - (L'a' - L'A'));
    return c;
}

static int is_reserved_dos_device_component(const wchar_t *seg, size_t len) {
    /* Strip trailing spaces/dots and optional extension before comparing reserved names. */
    size_t baseLen = 0;
    while (baseLen < len && seg[baseLen] != L'.' && seg[baseLen] != L':') {
        baseLen++;
    }
    while (baseLen > 0 && seg[baseLen - 1] == L' ') {
        baseLen--;
    }
    if (baseLen == 3u) {
        wchar_t a = w_to_upper(seg[0]);
        wchar_t b = w_to_upper(seg[1]);
        wchar_t c = w_to_upper(seg[2]);
        if ((a == L'C' && b == L'O' && c == L'N') ||
            (a == L'P' && b == L'R' && c == L'N') ||
            (a == L'A' && b == L'U' && c == L'X') ||
            (a == L'N' && b == L'U' && c == L'L')) {
            return 1;
        }
    } else if (baseLen == 4u) {
        wchar_t a = w_to_upper(seg[0]);
        wchar_t b = w_to_upper(seg[1]);
        wchar_t c = w_to_upper(seg[2]);
        wchar_t d = seg[3];
        if (((a == L'C' && b == L'O' && c == L'M') ||
             (a == L'L' && b == L'P' && c == L'T')) &&
            ((d >= L'0' && d <= L'9') ||
             d == (wchar_t)0x00B2u || d == (wchar_t)0x00B3u || d == (wchar_t)0x00B9u)) {
            return 1;
        }
    } else if (baseLen == 6u) {
        if (w_to_upper(seg[0]) == L'C' && w_to_upper(seg[1]) == L'O' &&
            w_to_upper(seg[2]) == L'N' && w_to_upper(seg[3]) == L'I' &&
            w_to_upper(seg[4]) == L'N' && seg[5] == L'$') {
            return 1;
        }
    } else if (baseLen == 7u) {
        if (w_to_upper(seg[0]) == L'C' && w_to_upper(seg[1]) == L'O' &&
            w_to_upper(seg[2]) == L'N' && w_to_upper(seg[3]) == L'O' &&
            w_to_upper(seg[4]) == L'U' && w_to_upper(seg[5]) == L'T' &&
            seg[6] == L'$') {
            return 1;
        }
    }
    return 0;
}

static int is_safe_disk_path(const wchar_t *wpath) {
    if (!wpath || wpath[0] == L'\0') return 0;
    /* Reject UNC, device namespace (\\.\, \\?\), and leading double-slash paths. */
    if ((wpath[0] == L'\\' || wpath[0] == L'/') &&
        (wpath[1] == L'\\' || wpath[1] == L'/')) {
        return 0;
    }
    /* Strip optional leading drive prefix [A-Za-z]: so drive-relative DOS devices (C:CON, C:NUL)
     * are inspected as normal path components instead of stopping at ':'. */
    const wchar_t *p = wpath;
    if (((p[0] >= L'A' && p[0] <= L'Z') || (p[0] >= L'a' && p[0] <= L'z')) && p[1] == L':') {
        p += 2;
    }
    /* Walk each path component and reject reserved DOS device names (CON, NUL, COM1, CONIN$, etc.). */
    while (*p != L'\0') {
        while (*p == L'\\' || *p == L'/') ++p;
        if (*p == L'\0') break;
        const wchar_t *start = p;
        while (*p != L'\0' && *p != L'\\' && *p != L'/') ++p;
        if (is_reserved_dos_device_component(start, (size_t)(p - start))) {
            return 0;
        }
    }
    return 1;
}

static wchar_t *utf8_to_wide_path(const uint8_t *src, uint32_t len) {
    if (len == 0u || len > 2048u || has_embedded_nul(src, len)) return NULL;
    int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                   (const char *)src, (int)len, NULL, 0);
    if (need <= 0 || need > 2048) return NULL;
    wchar_t *w = (wchar_t *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                      ((size_t)need + 1u) * sizeof(wchar_t));
    if (!w) return NULL;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                            (const char *)src, (int)len, w, need) != need) {
        HeapFree(GetProcessHeap(), 0, w);
        return NULL;
    }
    w[need] = L'\0';
    if (!is_safe_disk_path(w)) {
        HeapFree(GetProcessHeap(), 0, w);
        return NULL;
    }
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
    if (r.offset > (uint64_t)INT64_MAX) {
        hdr.win32_err = ERROR_NEGATIVE_SEEK;
        m_memcpy(rsp, &hdr, sizeof(hdr));
        return (uint32_t)sizeof(hdr);
    }

    wchar_t *wpath = utf8_to_wide_path(req + sizeof(r), reqLen - (uint32_t)sizeof(r));
    if (!wpath) {
        hdr.win32_err = ERROR_INVALID_NAME;
        m_memcpy(rsp, &hdr, sizeof(hdr));
        return (uint32_t)sizeof(hdr);
    }

    HANDLE hFile = CreateFileW(wpath, GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
                               NULL);
    HeapFree(GetProcessHeap(), 0, wpath);
    if (hFile == INVALID_HANDLE_VALUE) {
        hdr.win32_err = (int32_t)GetLastError();
        m_memcpy(rsp, &hdr, sizeof(hdr));
        return (uint32_t)sizeof(hdr);
    }

    if (GetFileType(hFile) != FILE_TYPE_DISK) {
        CloseHandle(hFile);
        hdr.win32_err = ERROR_BAD_FILE_TYPE;
        m_memcpy(rsp, &hdr, sizeof(hdr));
        return (uint32_t)sizeof(hdr);
    }

    LARGE_INTEGER fsz;
    m_memset(&fsz, 0, sizeof(fsz));
    if (!GetFileSizeEx(hFile, &fsz)) {
        hdr.win32_err = (int32_t)GetLastError();
        CloseHandle(hFile);
        m_memcpy(rsp, &hdr, sizeof(hdr));
        return (uint32_t)sizeof(hdr);
    }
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
    if (r.path_len == 0u || r.path_len > reqLen - (uint32_t)sizeof(r)) {
        out.win32_err = ERROR_INVALID_PARAMETER;
        m_memcpy(rsp, &out, sizeof(out));
        return (uint32_t)sizeof(out);
    }
    /* Validate offset BEFORE CreateFileW so invalid negative-seek requests never create stray files. */
    if (r.offset > (uint64_t)INT64_MAX) {
        out.win32_err = ERROR_NEGATIVE_SEEK;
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
                               NULL, disp,
                               FILE_ATTRIBUTE_NORMAL | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
                               NULL);
    HeapFree(GetProcessHeap(), 0, wpath);
    if (hFile == INVALID_HANDLE_VALUE) {
        out.win32_err = (int32_t)GetLastError();
        m_memcpy(rsp, &out, sizeof(out));
        return (uint32_t)sizeof(out);
    }

    if (GetFileType(hFile) != FILE_TYPE_DISK) {
        CloseHandle(hFile);
        out.win32_err = ERROR_BAD_FILE_TYPE;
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

/* ---- Local loopback TCP tunnel (127.0.0.1:<port>) ---- */

static magi_tcp_slot_t *find_tcp_slot(uint32_t connId) {
    for (uint32_t i = 0; i < MAGI_MAX_TCP_CONNS; ++i) {
        if (gTcpSlots[i].in_use && gTcpSlots[i].conn_id == connId) {
            return &gTcpSlots[i];
        }
    }
    return NULL;
}

static uint32_t alloc_conn_id(void) {
    for (uint32_t tries = 0; tries < MAGI_MAX_TCP_CONNS + 2u; ++tries) {
        uint32_t cand = gNextConnId++;
        if (gNextConnId == 0u) gNextConnId = 1u;
        if (cand != 0u && !find_tcp_slot(cand)) {
            return cand;
        }
    }
    return 0u;
}

static void close_all_tcp(void) {
    for (uint32_t i = 0; i < MAGI_MAX_TCP_CONNS; ++i) {
        if (gTcpSlots[i].in_use) {
            closesocket(gTcpSlots[i].sock);
            gTcpSlots[i].sock = INVALID_SOCKET;
            gTcpSlots[i].in_use = 0;
            gTcpSlots[i].fin_pending = 0;
            gTcpSlots[i].fin_sent = 0;
            gTcpSlots[i].peer_eof = 0;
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
    if (r.port == 0u) {
        out.win32_err = ERROR_INVALID_PARAMETER;
        m_memcpy(rsp, &out, sizeof(out));
        return (uint32_t)sizeof(out);
    }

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

    /* Non-inheritable socket so child processes in handle_exec never inherit tunnel sockets. */
    SOCKET s = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, 0u, WSA_FLAG_NO_HANDLE_INHERIT);
    if (s == INVALID_SOCKET) {
        out.win32_err = WSAGetLastError();
        m_memcpy(rsp, &out, sizeof(out));
        return (uint32_t)sizeof(out);
    }

    u_long nb = 1u;
    if (ioctlsocket(s, FIONBIO, &nb) == SOCKET_ERROR) {
        out.win32_err = WSAGetLastError();
        closesocket(s);
        m_memcpy(rsp, &out, sizeof(out));
        return (uint32_t)sizeof(out);
    }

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
        uint64_t deadline = GetTickCount64() + 2000ull;
        int connected = 0;
        while (!connected) {
            if (is_session_aborted()) {
                out.win32_err = ERROR_OPERATION_ABORTED;
                closesocket(s);
                m_memcpy(rsp, &out, sizeof(out));
                return (uint32_t)sizeof(out);
            }
            uint64_t now = GetTickCount64();
            if (now >= deadline) {
                out.win32_err = WSAETIMEDOUT;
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
            tv.tv_sec = 0;
            tv.tv_usec = 50000; /* 50 ms stoppable slices */
            int sret = select(0, NULL, &wfds, &efds, &tv);
            if (sret < 0) {
                out.win32_err = WSAGetLastError();
                closesocket(s);
                m_memcpy(rsp, &out, sizeof(out));
                return (uint32_t)sizeof(out);
            }
            if (sret > 0) {
                int soErr = 0;
                int soLen = (int)sizeof(soErr);
                int gsoRc = getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&soErr, &soLen);
                if (FD_ISSET(s, &efds) || gsoRc == SOCKET_ERROR || soErr != 0) {
                    out.win32_err = (soErr != 0) ? soErr : WSAECONNREFUSED;
                    closesocket(s);
                    m_memcpy(rsp, &out, sizeof(out));
                    return (uint32_t)sizeof(out);
                }
                connected = 1;
            }
        }
    }

    uint32_t newId = alloc_conn_id();
    if (newId == 0u) {
        out.win32_err = ERROR_NO_SYSTEM_RESOURCES;
        closesocket(s);
        m_memcpy(rsp, &out, sizeof(out));
        return (uint32_t)sizeof(out);
    }

    slot->sock = s;
    slot->conn_id = newId;
    slot->in_use = 1;
    slot->fin_pending = 0;
    slot->fin_sent = 0;
    slot->peer_eof = 0;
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
    int reqFin = ((r.max_recv & MAGI_USB_TCP_FLAG_FIN) != 0u) ? 1 : 0;

    /* Step 1: Drain any previously buffered partial TX bytes before sending new TX. */
    while (slot->pending_off < slot->pending_len) {
        if (is_session_aborted()) {
            out.win32_err = ERROR_OPERATION_ABORTED;
            m_memcpy(rsp, &out, sizeof(out));
            return (uint32_t)sizeof(out);
        }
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
                wtv.tv_usec = 10000;
                if (select(0, NULL, &wfds, NULL, &wtv) > 0) {
                    continue;
                }
                if (txLen > 0u) {
                    out.win32_err = WSAEWOULDBLOCK;
                }
                break;
            }
            out.win32_err = err;
            m_memcpy(rsp, &out, sizeof(out));
            return (uint32_t)sizeof(out);
        }
        if (rc == 0) {
            out.win32_err = WSAECONNRESET;
            m_memcpy(rsp, &out, sizeof(out));
            return (uint32_t)sizeof(out);
        }
        slot->pending_off += (uint32_t)rc;
    }
    if (slot->pending_off >= slot->pending_len) {
        slot->pending_off = 0u;
        slot->pending_len = 0u;
    }

    /* Step 2: Send incoming TX once pending buffer is empty; stash any partial remainder cleanly.
     * MAGI_TCP_PENDING_CAP == MAGI_USB_MAX_PAYLOAD guarantees any partial remainder fits cleanly. */
    int txAccepted = (txLen == 0u);
    if (slot->pending_len == 0u && txLen > 0u) {
        uint32_t sent = 0u;
        while (sent < txLen) {
            if (is_session_aborted()) {
                out.win32_err = ERROR_OPERATION_ABORTED;
                m_memcpy(rsp, &out, sizeof(out));
                return (uint32_t)sizeof(out);
            }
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
                        wtv.tv_usec = 20000;
                        if (select(0, NULL, &wfds, NULL, &wtv) > 0) {
                            continue;
                        }
                        out.win32_err = WSAEWOULDBLOCK;
                        break;
                    }
                    uint32_t rem = txLen - sent;
                    if (rem <= MAGI_TCP_PENDING_CAP) {
                        m_memcpy(slot->pending_tx, tx + sent, rem);
                        slot->pending_off = 0u;
                        slot->pending_len = rem;
                        txAccepted = 1;
                        break;
                    }
                    out.win32_err = WSAEMSGSIZE;
                    m_memcpy(rsp, &out, sizeof(out));
                    return (uint32_t)sizeof(out);
                }
                out.win32_err = err;
                m_memcpy(rsp, &out, sizeof(out));
                return (uint32_t)sizeof(out);
            }
            if (rc == 0) {
                out.win32_err = WSAECONNRESET;
                m_memcpy(rsp, &out, sizeof(out));
                return (uint32_t)sizeof(out);
            }
            sent += (uint32_t)rc;
        }
        if (sent == txLen) {
            txAccepted = 1;
        }
    }

    /* Latch FIN only once incoming TX (if any) was fully sent or accepted into pending_tx. */
    if (reqFin && txAccepted) {
        slot->fin_pending = 1;
    }

    /* Step 2b: Propagate TCP half-close (SD_SEND) once all buffered TX bytes have been sent. */
    if (slot->fin_pending && !slot->fin_sent && slot->pending_len == 0u && out.win32_err == 0) {
        shutdown(slot->sock, SD_SEND);
        slot->fin_sent = 1;
    }

    /* Step 3: Drain RX from loopback peer so full-duplex traffic always makes forward progress.
     * Defer reporting remote EOF until all buffered pending_tx and deferred FIN have drained. */
    uint32_t rxCap = rspCap - (uint32_t)sizeof(out);
    if (maxRecv < rxCap) rxCap = maxRecv;
    uint32_t rxGot = 0;

    if (rxCap > 0 && !slot->peer_eof) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(slot->sock, &rfds);
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 10000;
        if (select(0, &rfds, NULL, NULL, &tv) > 0) {
            int rc = recv(slot->sock, (char *)(rsp + sizeof(out)), (int)rxCap, 0);
            if (rc > 0) {
                rxGot = (uint32_t)rc;
            } else if (rc == 0) {
                slot->peer_eof = 1;
            } else {
                int err = WSAGetLastError();
                if (err != WSAEWOULDBLOCK && out.win32_err == 0) out.win32_err = err;
            }
        }
    }
    if (slot->peer_eof && rxGot == 0u && out.win32_err == 0 &&
        slot->pending_len == 0u && (!slot->fin_pending || slot->fin_sent)) {
        out.win32_err = ERROR_GRACEFUL_DISCONNECT;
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
            slot->peer_eof = 0;
            slot->conn_id = 0;
            slot->pending_off = 0;
            slot->pending_len = 0;
        }
    }
    m_memcpy(rsp, &out, sizeof(out));
    return (uint32_t)sizeof(out);
}

static uint32_t make_access_denied_reply(uint16_t op, uint8_t *rsp, uint32_t rspCap) {
    switch (op) {
    case MAGI_USB_OP_EXEC:
        if (rspCap >= 4u) {
            uint32_t e = ERROR_ACCESS_DENIED;
            m_memcpy(rsp, &e, 4u);
            return 4u;
        }
        return 0u;
    case MAGI_USB_OP_GET_FILE:
        if (rspCap >= sizeof(magi_usb_get_file_rsp_t)) {
            magi_usb_get_file_rsp_t r;
            m_memset(&r, 0, sizeof(r));
            r.win32_err = ERROR_ACCESS_DENIED;
            m_memcpy(rsp, &r, sizeof(r));
            return (uint32_t)sizeof(r);
        }
        return 0u;
    case MAGI_USB_OP_PUT_FILE:
        if (rspCap >= sizeof(magi_usb_put_file_rsp_t)) {
            magi_usb_put_file_rsp_t r;
            m_memset(&r, 0, sizeof(r));
            r.win32_err = ERROR_ACCESS_DENIED;
            m_memcpy(rsp, &r, sizeof(r));
            return (uint32_t)sizeof(r);
        }
        return 0u;
    case MAGI_USB_OP_TCP_OPEN:
        if (rspCap >= sizeof(magi_usb_tcp_open_rsp_t)) {
            magi_usb_tcp_open_rsp_t r;
            m_memset(&r, 0, sizeof(r));
            r.win32_err = ERROR_ACCESS_DENIED;
            m_memcpy(rsp, &r, sizeof(r));
            return (uint32_t)sizeof(r);
        }
        return 0u;
    case MAGI_USB_OP_TCP_DATA:
        if (rspCap >= sizeof(magi_usb_tcp_data_rsp_t)) {
            magi_usb_tcp_data_rsp_t r;
            m_memset(&r, 0, sizeof(r));
            r.win32_err = ERROR_ACCESS_DENIED;
            m_memcpy(rsp, &r, sizeof(r));
            return (uint32_t)sizeof(r);
        }
        return 0u;
    case MAGI_USB_OP_TCP_CLOSE:
        if (rspCap >= sizeof(magi_usb_tcp_close_rsp_t)) {
            magi_usb_tcp_close_rsp_t r;
            m_memset(&r, 0, sizeof(r));
            r.win32_err = ERROR_ACCESS_DENIED;
            m_memcpy(rsp, &r, sizeof(r));
            return (uint32_t)sizeof(r);
        }
        return 0u;
    default:
        return 0u;
    }
}

static uint32_t dispatch_request(uint16_t op, const uint8_t *req, uint32_t reqLen,
                                 uint8_t *rsp, uint32_t rspCap) {
    if (InterlockedExchange(&gNeedAuthReset, 0) != 0) {
        reset_auth_state_main();
    }
    if (op == MAGI_USB_OP_PING) {
        return handle_ping(rsp, rspCap);
    }
    if (op == MAGI_USB_OP_AUTH_CHALLENGE) {
        return handle_auth_challenge(rsp, rspCap);
    }
    if (op == MAGI_USB_OP_AUTH_VERIFY) {
        return handle_auth_verify(req, reqLen, rsp, rspCap);
    }

    if (InterlockedCompareExchange(&gSessionAuth, 0, 0) == 0) {
        return make_access_denied_reply(op, rsp, rspCap);
    }

    switch (op) {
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
        return 0u;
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
        /* Exclusive handle (dwShareMode = 0) prevents local hijacking/contention. */
        hDev = CreateFileW(buf, GENERIC_READ | GENERIC_WRITE,
                           0u, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    }

    HeapFree(GetProcessHeap(), 0, buf);
    return hDev;
}

static int query_bulk_pipes(HANDLE hDev, USBFN_BUS_SPEED speed,
                            USBFNPIPEID *outPipeIn, USBFNPIPEID *outPipeOut,
                            uint32_t *outMaxPktOut) {
    USBFN_CLASS_INFORMATION_PACKET_EX info;
    m_memset(&info, 0, sizeof(info));
    DWORD got = 0;

    /* Inbox ufx01000.sys completes IOCTL_GENERICUSBFN_GET_CLASS_INFO_EX via
     * WdfRequestComplete (IoStatus.Information == 0) after filling the
     * METHOD_OUT_DIRECT buffer, so accept got == 0 or got >= sizeof(info). */
    if (!ioctl_sync(hDev, IOCTL_GENERICUSBFN_GET_CLASS_INFO_EX,
                    NULL, 0, &info, (DWORD)sizeof(info), &got) ||
        (got != 0u && got < (DWORD)sizeof(info))) {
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
    for (UINT8 i = 0; i < ifc->PipeCount && i < MAX_NUM_USBFN_PIPES; ++i) {
        const USBFN_PIPE_INFORMATION *p = &ifc->PipeArr[i];
        uint16_t maxPkt = (uint16_t)(p->EpDesc.wMaxPacketSize & 0x07FFu);
        if ((p->EpDesc.bmAttributes & 0x03u) != USB_ENDPOINT_TYPE_BULK) continue;
        if (maxPkt != 64u && maxPkt != 512u && maxPkt != 1024u) continue;
        if (p->EpDesc.bEndpointAddress & 0x80u) {
            *outPipeIn = p->PipeId;
            foundIn = 1;
        } else {
            *outPipeOut = p->PipeId;
            if (outMaxPktOut) *outMaxPktOut = (uint32_t)maxPkt;
            foundOut = 1;
        }
    }
    return (foundIn && foundOut);
}

static void svc_report_state(DWORD state, DWORD win32Err, DWORD waitHint) {
    if (!gSvcStatusHandle) return;
    AcquireSRWLockExclusive(&gSvcLock);
    if (gSvcStatus.dwCurrentState == SERVICE_STOPPED) {
        ReleaseSRWLockExclusive(&gSvcLock);
        return;
    }
    gSvcStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    gSvcStatus.dwCurrentState = state;
    gSvcStatus.dwWin32ExitCode = win32Err;
    gSvcStatus.dwServiceSpecificExitCode = 0u;
    gSvcStatus.dwWaitHint = waitHint;
    if (state == SERVICE_RUNNING) {
        gSvcStatus.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
        gSvcStatus.dwCheckPoint = 0u;
    } else if (state == SERVICE_STOPPED) {
        gSvcStatus.dwControlsAccepted = 0u;
        gSvcStatus.dwCheckPoint = 0u;
    } else {
        gSvcStatus.dwControlsAccepted = 0u;
        gSvcStatus.dwCheckPoint = gSvcCheckPoint++;
    }
    SetServiceStatus(gSvcStatusHandle, &gSvcStatus);
    ReleaseSRWLockExclusive(&gSvcLock);
}

static DWORD run_bridge_loop(int isService) {
    HANDLE hSingleton = CreateMutexW(NULL, FALSE, MAGI_SINGLETON_MUTEX);
    if (!hSingleton) {
        return GetLastError();
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(hSingleton);
        log_str("[usb-bridge] Another MagiUsbBridge instance is already running\r\n");
        return ERROR_ALREADY_EXISTS;
    }

    HANDLE evStop = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!evStop) {
        DWORD err = GetLastError();
        CloseHandle(hSingleton);
        return err;
    }
    AcquireSRWLockExclusive(&gStopEventLock);
    gStopEvent = evStop;
    if (InterlockedCompareExchange(&gStopFlag, 0, 0) != 0) {
        SetEvent(gStopEvent);
    }
    ReleaseSRWLockExclusive(&gStopEventLock);

    WSADATA wsa;
    int wsaRc = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (wsaRc != 0) {
        log_u32_line("[usb-bridge] WSAStartup failed err=", (uint32_t)wsaRc);
        close_stop_event();
        CloseHandle(hSingleton);
        return (DWORD)wsaRc;
    }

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
        close_stop_event();
        CloseHandle(hSingleton);
        return ERROR_OUTOFMEMORY;
    }

    if (isService) {
        svc_report_state(SERVICE_RUNNING, NO_ERROR, 0u);
    }
    log_str("[usb-bridge] Starting Magi USB-C Bridge (GenericUsbFn, HMAC-SHA256 auth)\r\n");

    while (!is_stopping()) {
        HANDLE hDev = open_generic_usbfn();
        if (hDev == INVALID_HANDLE_VALUE) {
            wait_stoppable(500u);
            continue;
        }

        USBFNPIPEID pipeIn = 0, pipeOut = 0;
        InterlockedExchange(&gBusSpeed, (LONG)UsbfnBusSpeedHigh);
        InterlockedExchange(&gNeedPipeRefresh, 1);
        uint32_t maxPktOut = 512u;
        if (!query_bulk_pipes(hDev, UsbfnBusSpeedHigh, &pipeIn, &pipeOut, &maxPktOut)) {
            log_str("[usb-bridge] Failed to query GenericUsbFn bulk pipes\r\n");
            CloseHandle(hDev);
            wait_stoppable(1000u);
            continue;
        }
        rxStream->pos = 0;
        rxStream->len = 0;

        log_u32_line("[usb-bridge] Opened GenericUsbFn pipeIn=", pipeIn);
        log_u32_line("[usb-bridge] Opened GenericUsbFn pipeOut=", pipeOut);

        reset_auth_state_main();
        InterlockedExchange(&gNeedAuthReset, 0);
        InterlockedExchange(&gSessionStop, 0);
        InterlockedExchange(&gBusConfigured, 0);
        InterlockedExchange(&gNeedTcpCleanup, 0);

        DWORD dummy = 0;
        /* Force a clean D+ pull-down/pull-up re-enumeration BEFORE spawning bus_event_thread so
         * DEACTIVATE_USB_BUS never cancels a pending BUS_EVENT_NOTIFICATION IRP, and ufx01000.sys
         * queues UsbfnEventConfigured cleanly until bus_event_thread dequeues it. */
        (void)ioctl_sync_ex(hDev, IOCTL_GENERICUSBFN_DEACTIVATE_USB_BUS, NULL, 0, NULL, 0, &dummy, 500u, TRUE);
        wait_stoppable(150u);
        if (InterlockedCompareExchange(&gStopFlag, 0, 0) != 0) {
            CloseHandle(hDev);
            break;
        }
        if (!ioctl_sync(hDev, IOCTL_GENERICUSBFN_ACTIVATE_USB_BUS,
                        NULL, 0, NULL, 0, &dummy)) {
            log_u32_line("[usb-bridge] ACTIVATE_USB_BUS failed err=", GetLastError());
            CloseHandle(hDev);
            wait_stoppable(1000u);
            continue;
        }
        HANDLE hEvThread = CreateThread(NULL, 0, bus_event_thread, hDev, 0, NULL);
        if (!hEvThread) {
            log_u32_line("[usb-bridge] CreateThread(bus_event_thread) failed err=", GetLastError());
            (void)ioctl_sync_ex(hDev, IOCTL_GENERICUSBFN_DEACTIVATE_USB_BUS, NULL, 0, NULL, 0, &dummy, 1000u, TRUE);
            CloseHandle(hDev);
            wait_stoppable(1000u);
            continue;
        }
        log_str("[usb-bridge] USB bus activated; waiting for host\r\n");

        uint32_t consecutiveErrs = 0u;
        LONG lastAppliedGen = InterlockedCompareExchange(&gBusGen, 0, 0) - 1;
        while (!is_stopping() && InterlockedCompareExchange(&gSessionStop, 0, 0) == 0) {
            /* Sample generation FIRST before checking/applying cleanup and refresh flags so
             * no concurrent SET_CONFIGURATION or SET_INTERFACE can leak stale rxStream/TCP/pipe state. */
            LONG reqGen = InterlockedCompareExchange(&gBusGen, 0, 0);
            if (reqGen != lastAppliedGen) {
                rxStream->pos = 0;
                rxStream->len = 0;
                if (InterlockedExchange(&gNeedTcpCleanup, 0) != 0) {
                    close_all_tcp();
                }
                if (InterlockedExchange(&gNeedAuthReset, 0) != 0) {
                    reset_auth_state_main();
                }
                if (InterlockedCompareExchange(&gBusConfigured, 0, 0) == 0) {
                    close_all_tcp();
                    reset_auth_state_main();
                    consecutiveErrs = 0u;
                    lastAppliedGen = reqGen;
                    wait_stoppable(50u);
                    continue;
                }
                if (InterlockedExchange(&gNeedPipeRefresh, 0) != 0) {
                    USBFN_BUS_SPEED spd = (USBFN_BUS_SPEED)InterlockedCompareExchange(&gBusSpeed, 0, 0);
                    if (!query_bulk_pipes(hDev, spd, &pipeIn, &pipeOut, &maxPktOut)) {
                        log_str("[usb-bridge] Failed to refresh bulk pipes after USB configure\r\n");
                        break;
                    }
                }
                lastAppliedGen = reqGen;
                if (InterlockedCompareExchange(&gBusGen, 0, 0) != reqGen) {
                    continue;
                }
            } else {
                if (InterlockedExchange(&gNeedTcpCleanup, 0) != 0) {
                    close_all_tcp();
                }
                if (InterlockedExchange(&gNeedAuthReset, 0) != 0) {
                    reset_auth_state_main();
                }
                if (InterlockedCompareExchange(&gBusConfigured, 0, 0) == 0) {
                    close_all_tcp();
                    reset_auth_state_main();
                    rxStream->pos = 0;
                    rxStream->len = 0;
                    consecutiveErrs = 0u;
                    wait_stoppable(50u);
                    continue;
                }
                if (InterlockedExchange(&gNeedPipeRefresh, 0) != 0) {
                    USBFN_BUS_SPEED spd = (USBFN_BUS_SPEED)InterlockedCompareExchange(&gBusSpeed, 0, 0);
                    if (!query_bulk_pipes(hDev, spd, &pipeIn, &pipeOut, &maxPktOut)) {
                        log_str("[usb-bridge] Failed to refresh bulk pipes after USB configure\r\n");
                        break;
                    }
                    rxStream->pos = 0;
                    rxStream->len = 0;
                }
                if (InterlockedCompareExchange(&gBusGen, 0, 0) != reqGen) {
                    continue;
                }
            }

            magi_usb_hdr_t hdr;
            if (!usb_recv_exact(hDev, pipeOut, maxPktOut, reqGen, rxStream, (uint8_t *)&hdr, (uint32_t)sizeof(hdr))) {
                DWORD err = GetLastError();
                if (err == ERROR_OPERATION_ABORTED &&
                    (InterlockedCompareExchange(&gBusConfigured, 0, 0) == 0 ||
                     InterlockedCompareExchange(&gBusGen, 0, 0) != reqGen)) {
                    rxStream->pos = 0;
                    rxStream->len = 0;
                    continue;
                }
                if (is_fatal_usb_err(err) || ++consecutiveErrs >= 5u) {
                    log_u32_line("[usb-bridge] Fatal USB RX error, reopening handle err=", err);
                    break;
                }
                wait_stoppable(20u);
                continue;
            }

            if (hdr.magic != MAGI_USB_MAGIC || hdr.version != MAGI_USB_VERSION ||
                hdr.payload_len > MAGI_USB_MAX_PAYLOAD) {
                rxStream->pos = 0;
                rxStream->len = 0;
                continue;
            }

            if (hdr.payload_len > 0) {
                if (!usb_recv_exact(hDev, pipeOut, maxPktOut, reqGen, rxStream, reqBuf, hdr.payload_len)) {
                    DWORD err = GetLastError();
                    if (err == ERROR_OPERATION_ABORTED &&
                        (InterlockedCompareExchange(&gBusConfigured, 0, 0) == 0 ||
                         InterlockedCompareExchange(&gBusGen, 0, 0) != reqGen)) {
                        rxStream->pos = 0;
                        rxStream->len = 0;
                        continue;
                    }
                    if (is_fatal_usb_err(err) || ++consecutiveErrs >= 5u) {
                        log_u32_line("[usb-bridge] Fatal USB payload RX error, reopening handle err=", err);
                        break;
                    }
                    continue;
                }
            }

            if (InterlockedCompareExchange(&gBusGen, 0, 0) != reqGen ||
                InterlockedCompareExchange(&gBusConfigured, 0, 0) == 0) {
                SecureZeroMemory(reqBuf, hdr.payload_len);
                rxStream->pos = 0;
                rxStream->len = 0;
                continue;
            }

            uint32_t rspLen = dispatch_request(hdr.op, reqBuf, hdr.payload_len,
                                               rspBuf + sizeof(magi_usb_hdr_t),
                                               MAGI_USB_MAX_PAYLOAD);

            /* Prevent cross-session response disclosure across USB reset/re-enumeration (ABA). */
            if (InterlockedCompareExchange(&gBusGen, 0, 0) != reqGen ||
                InterlockedCompareExchange(&gBusConfigured, 0, 0) == 0) {
                SecureZeroMemory(rspBuf, sizeof(magi_usb_hdr_t) + rspLen);
                rxStream->pos = 0;
                rxStream->len = 0;
                continue;
            }

            magi_usb_hdr_t rhdr;
            rhdr.magic = MAGI_USB_MAGIC;
            rhdr.version = MAGI_USB_VERSION;
            rhdr.op = (uint16_t)(hdr.op | MAGI_USB_OP_REPLY_FLAG);
            rhdr.seq = hdr.seq;
            rhdr.payload_len = rspLen;
            m_memcpy(rspBuf, &rhdr, sizeof(rhdr));

            BOOL partialTx = FALSE;
            if (!usb_send_all(hDev, pipeIn, reqGen, rspBuf, (uint32_t)sizeof(rhdr) + rspLen, &partialTx)) {
                DWORD err = GetLastError();
                if (err == ERROR_OPERATION_ABORTED &&
                    (InterlockedCompareExchange(&gBusConfigured, 0, 0) == 0 ||
                     InterlockedCompareExchange(&gBusGen, 0, 0) != reqGen)) {
                    SecureZeroMemory(rspBuf, sizeof(magi_usb_hdr_t) + rspLen);
                    rxStream->pos = 0;
                    rxStream->len = 0;
                    continue;
                }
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
        reset_auth_state_main();
        InterlockedExchange(&gSessionStop, 1);
        ioctl_sync_ex(hDev, IOCTL_GENERICUSBFN_DEACTIVATE_USB_BUS, NULL, 0, NULL, 0, &dummy, 1000u, TRUE);
        CancelIoEx(hDev, NULL);
        WaitForSingleObject(hEvThread, INFINITE);
        CloseHandle(hEvThread);
        CloseHandle(hDev);
    }

    HeapFree(GetProcessHeap(), 0, reqBuf);
    HeapFree(GetProcessHeap(), 0, rspBuf);
    HeapFree(GetProcessHeap(), 0, rxStream);
    WSACleanup();
    close_stop_event();
    CloseHandle(hSingleton);
    return NO_ERROR;
}

/* ---- Local protocol self-test (--selftest) ---- */

static int run_selftest(void) {
    uint8_t rsp[512];
    uint32_t n = handle_ping(rsp, (uint32_t)sizeof(rsp) - 1u);
    rsp[n] = '\0';
    log_str("[selftest] PING -> ");
    log_str((const char *)rsp);
    log_str("\r\n");
    if (n < 24u) return 1;

    /* Verify unauthenticated EXEC fails closed with ERROR_ACCESS_DENIED. */
    reset_auth_state_main();
    uint8_t execReq[4] = { 'e', 'c', 'h', 'o' };
    uint32_t en = dispatch_request(MAGI_USB_OP_EXEC, execReq, 4u, rsp, (uint32_t)sizeof(rsp));
    uint32_t errCode = 0u;
    if (en != 4u) return 2;
    m_memcpy(&errCode, rsp, 4u);
    if (errCode != ERROR_ACCESS_DENIED) return 3;

    /* Verify safe disk path validator rejects device/UNC/reserved names. */
    if (is_safe_disk_path(L"\\\\.\\pipe\\test") ||
        is_safe_disk_path(L"\\\\server\\share\\x") ||
        is_safe_disk_path(L"CON") ||
        is_safe_disk_path(L"C:\\Temp\\com1.txt") ||
        !is_safe_disk_path(L"C:\\Windows\\System32\\magi_gpu_diag.exe")) {
        return 4;
    }

    log_str("MAGI_USB_BRIDGE_SELFTEST: PASS\r\n");
    return 0;
}

/* ---- Windows Service wrapper (--service) ---- */

static void WINAPI svc_ctrl_handler(DWORD ctrl) {
    if (ctrl == SERVICE_CONTROL_STOP || ctrl == SERVICE_CONTROL_SHUTDOWN) {
        svc_report_state(SERVICE_STOP_PENDING, NO_ERROR, 3000u);
        signal_stop();
    } else if (ctrl == SERVICE_CONTROL_INTERROGATE) {
        if (gSvcStatusHandle) {
            AcquireSRWLockExclusive(&gSvcLock);
            SetServiceStatus(gSvcStatusHandle, &gSvcStatus);
            ReleaseSRWLockExclusive(&gSvcLock);
        }
    }
}

static void WINAPI svc_main(DWORD argc, LPWSTR *argv) {
    (void)argc;
    (void)argv;
    AcquireSRWLockExclusive(&gSvcLock);
    m_memset(&gSvcStatus, 0, sizeof(gSvcStatus));
    gSvcStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    gSvcStatus.dwCurrentState = SERVICE_START_PENDING;
    gSvcStatus.dwWaitHint = 3000u;
    ReleaseSRWLockExclusive(&gSvcLock);

    gSvcStatusHandle = RegisterServiceCtrlHandlerW(MAGI_SVC_NAME, svc_ctrl_handler);
    if (!gSvcStatusHandle) {
        return;
    }

    svc_report_state(SERVICE_START_PENDING, NO_ERROR, 3000u);
    DWORD exitErr = run_bridge_loop(1);
    svc_report_state(SERVICE_STOPPED, exitErr, 0u);
}

static BOOL WINAPI console_ctrl_handler(DWORD type) {
    (void)type;
    signal_stop();
    return TRUE;
}

static int w_eq(const wchar_t *a, const wchar_t *b) {
    while (*a && *b) {
        if (*a != *b) return 0;
        ++a;
        ++b;
    }
    return (*a == L'\0' && *b == L'\0');
}

int magi_bridge_main(void) {
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) {
        return (int)GetLastError();
    }

    int wantService = 0, wantInstallReg = 0, wantSelftest = 0, wantConsole = 0;
    int badArgs = 0;
    for (int i = 1; i < argc; ++i) {
        if (w_eq(argv[i], L"--service")) {
            wantService = 1;
        } else if (w_eq(argv[i], L"--install-reg")) {
            wantInstallReg = 1;
        } else if (w_eq(argv[i], L"--selftest")) {
            wantSelftest = 1;
        } else if (w_eq(argv[i], L"--console")) {
            wantConsole = 1;
        } else {
            badArgs = 1;
            break;
        }
    }
    LocalFree(argv);

    int modeCount = wantService + wantInstallReg + wantSelftest + wantConsole;
    if (badArgs || modeCount > 1) {
        log_str("Usage: magi_usb_bridge.exe [--console | --service | --install-reg | --selftest]\r\n");
        return 2;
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
    DWORD rc = run_bridge_loop(0);
    SetConsoleCtrlHandler(console_ctrl_handler, FALSE);
    return (int)rc;
}

#ifdef __MINGW32__
int main(void) {
    return magi_bridge_main();
}
#endif
