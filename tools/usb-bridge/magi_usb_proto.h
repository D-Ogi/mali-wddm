/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Shared framing protocol and USB descriptors for Magi USB-C Emergency Bridge
 * (inbox ufxsynopsys.sys + genericusbfn.sys on DOOGEE U10, WinUSB on host PC).
 */
#ifndef MAGI_USB_PROTO_H
#define MAGI_USB_PROTO_H

#include <stdint.h>

#define MAGI_USB_MAGIC            0x4255474Du /* 'MGUB' */
#define MAGI_USB_VERSION          1u
#define MAGI_USB_MAX_PAYLOAD      (64u * 1024u)
#define MAGI_USB_VID              0x1209u
#define MAGI_USB_PID              0x5236u
#define MAGI_USB_AUTH_LEN         32u

/* {7B61D6E0-4D62-4F6B-9E93-8A74C5205236} */
#define MAGI_USBFN_GUID_STR_W     L"{7B61D6E0-4D62-4F6B-9E93-8A74C5205236}"
#define MAGI_USBFN_GUID_INIT      { 0x7B61D6E0u, 0x4D62u, 0x4F6Bu, { 0x9Eu, 0x93u, 0x8Au, 0x74u, 0xC5u, 0x20u, 0x52u, 0x36u } }

typedef enum magi_usb_op {
    MAGI_USB_OP_PING           = 0x01u,
    MAGI_USB_OP_EXEC           = 0x02u,
    MAGI_USB_OP_GET_FILE       = 0x03u,
    MAGI_USB_OP_PUT_FILE       = 0x04u,
    MAGI_USB_OP_AUTH_CHALLENGE = 0x05u,
    MAGI_USB_OP_AUTH_VERIFY    = 0x06u,
    MAGI_USB_OP_TCP_OPEN       = 0x10u,
    MAGI_USB_OP_TCP_DATA       = 0x11u,
    MAGI_USB_OP_TCP_CLOSE      = 0x12u,
    MAGI_USB_OP_REPLY_FLAG     = 0x80u,
} magi_usb_op_t;

#pragma pack(push, 1)
typedef struct magi_usb_hdr {
    uint32_t magic;
    uint16_t version;
    uint16_t op;
    uint32_t seq;
    uint32_t payload_len;
} magi_usb_hdr_t;

typedef struct magi_usb_get_file_req {
    uint64_t offset;
    uint32_t max_len;
    /* Followed by UTF-8 path (not necessarily NUL-terminated) */
} magi_usb_get_file_req_t;

typedef struct magi_usb_get_file_rsp {
    int32_t  win32_err;
    uint64_t total_size;
    /* Followed by raw bytes */
} magi_usb_get_file_rsp_t;

typedef struct magi_usb_put_file_req {
    uint64_t offset;
    uint32_t path_len;
    /* Followed by UTF-8 path (path_len bytes), then raw chunk bytes */
} magi_usb_put_file_req_t;

typedef struct magi_usb_put_file_rsp {
    int32_t  win32_err;
    uint32_t bytes_written;
} magi_usb_put_file_rsp_t;

typedef struct magi_usb_tcp_open_req {
    uint16_t port;
    uint16_t reserved;
} magi_usb_tcp_open_req_t;

typedef struct magi_usb_tcp_open_rsp {
    int32_t  win32_err;
    uint32_t conn_id;
} magi_usb_tcp_open_rsp_t;

#define MAGI_USB_TCP_FLAG_FIN     0x80000000u /* Bit 31 of tcp_data_req.max_recv: half-close TX (SD_SEND) */

typedef struct magi_usb_tcp_data_req {
    uint32_t conn_id;
    uint32_t max_recv; /* Low 31 bits: RX byte cap; bit 31: MAGI_USB_TCP_FLAG_FIN */
    /* Followed by TX bytes */
} magi_usb_tcp_data_req_t;

typedef struct magi_usb_tcp_data_rsp {
    int32_t  win32_err;
    uint32_t conn_id;
    /* Followed by RX bytes */
} magi_usb_tcp_data_rsp_t;

typedef struct magi_usb_tcp_close_req {
    uint32_t conn_id;
} magi_usb_tcp_close_req_t;

typedef struct magi_usb_tcp_close_rsp {
    int32_t  win32_err;
} magi_usb_tcp_close_rsp_t;
#pragma pack(pop)

typedef char magi_usb_hdr_size_check[sizeof(magi_usb_hdr_t) == 16u ? 1 : -1];

#endif /* MAGI_USB_PROTO_H */
