#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""
Companion Windows x64 host CLI for Magi USB-C Emergency Bridge.
Zero pip dependencies: uses standard ctypes against inbox setupapi.dll + winusb.dll.

Usage:
  python magi_usb_host.py ping
  python magi_usb_host.py exec "pnputil /enum-devices /problem"
  python magi_usb_host.py pull X:\\magi_live_log.txt local.txt
  python magi_usb_host.py push local.sys C:\\Windows\\Temp\\test.sys
  python magi_usb_host.py forward 2222 22
  python magi_usb_host.py selftest
"""
from __future__ import annotations

import ctypes
from ctypes import wintypes
import hashlib
import hmac
import os
import select
import socket
import struct
import sys
import threading
import time

MAGI_USB_MAGIC = 0x4255474D
MAGI_USB_VERSION = 1
MAGI_USB_MAX_PAYLOAD = 64 * 1024

OP_PING = 0x01
OP_EXEC = 0x02
OP_GET_FILE = 0x03
OP_PUT_FILE = 0x04
OP_AUTH_CHALLENGE = 0x05
OP_AUTH_VERIFY = 0x06
OP_TCP_OPEN = 0x10
OP_TCP_DATA = 0x11
OP_TCP_CLOSE = 0x12
OP_REPLY_FLAG = 0x80

HDR_FMT = "<IHHII"
HDR_SIZE = struct.calcsize(HDR_FMT)

# {7B61D6E0-4D62-4F6B-9E93-8A74C5205236}
MAGI_GUID_STR = "{7B61D6E0-4D62-4F6B-9E93-8A74C5205236}"


class GUID(ctypes.Structure):
    _fields_ = [
        ("Data1", wintypes.DWORD),
        ("Data2", wintypes.WORD),
        ("Data3", wintypes.WORD),
        ("Data4", ctypes.c_ubyte * 8),
    ]


MAGI_USBFN_GUID = GUID(
    0x7B61D6E0,
    0x4D62,
    0x4F6B,
    (ctypes.c_ubyte * 8)(0x9E, 0x93, 0x8A, 0x74, 0xC5, 0x20, 0x52, 0x36),
)


class SP_DEVICE_INTERFACE_DATA(ctypes.Structure):
    _fields_ = [
        ("cbSize", wintypes.DWORD),
        ("InterfaceClassGuid", GUID),
        ("Flags", wintypes.DWORD),
        ("Reserved", ctypes.c_void_p),
    ]


class USB_INTERFACE_DESCRIPTOR(ctypes.Structure):
    _fields_ = [
        ("bLength", ctypes.c_ubyte),
        ("bDescriptorType", ctypes.c_ubyte),
        ("bInterfaceNumber", ctypes.c_ubyte),
        ("bAlternateSetting", ctypes.c_ubyte),
        ("bNumEndpoints", ctypes.c_ubyte),
        ("bInterfaceClass", ctypes.c_ubyte),
        ("bInterfaceSubClass", ctypes.c_ubyte),
        ("bInterfaceProtocol", ctypes.c_ubyte),
        ("iInterface", ctypes.c_ubyte),
    ]


class WINUSB_PIPE_INFORMATION(ctypes.Structure):
    _fields_ = [
        ("PipeType", ctypes.c_int),
        ("PipeId", ctypes.c_ubyte),
        ("MaximumPacketSize", ctypes.c_ushort),
        ("Interval", ctypes.c_ubyte),
    ]


def pack_frame(op: int, seq: int, payload: bytes = b"") -> bytes:
    if len(payload) > MAGI_USB_MAX_PAYLOAD:
        raise ValueError(f"payload too large: {len(payload)}")
    return struct.pack(HDR_FMT, MAGI_USB_MAGIC, MAGI_USB_VERSION, op, seq, len(payload)) + payload


def unpack_header(raw: bytes) -> tuple[int, int, int]:
    if len(raw) != HDR_SIZE:
        raise ValueError(f"short header: {len(raw)}")
    magic, version, op, seq, plen = struct.unpack(HDR_FMT, raw)
    if magic != MAGI_USB_MAGIC or version != MAGI_USB_VERSION:
        raise ValueError(f"bad frame header magic=0x{magic:08x} ver={version}")
    if plen > MAGI_USB_MAX_PAYLOAD:
        raise ValueError(f"frame payload too large: {plen}")
    return op, seq, plen


class WinUsbClient:
    DIGCF_PRESENT = 0x00000002
    DIGCF_DEVICEINTERFACE = 0x00000010
    GENERIC_READ = 0x80000000
    GENERIC_WRITE = 0x40000000
    FILE_SHARE_READ = 0x00000001
    FILE_SHARE_WRITE = 0x00000002
    OPEN_EXISTING = 3
    FILE_FLAG_OVERLAPPED = 0x40000000
    PIPE_TRANSFER_TIMEOUT = 0x03
    USBD_PIPE_TYPE_BULK = 2
    INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value

    def __init__(self) -> None:
        self.kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        self.setupapi = ctypes.WinDLL("setupapi", use_last_error=True)
        self.winusb = ctypes.WinDLL("winusb", use_last_error=True)
        self._bind_prototypes()
        self.hdev = None
        self.hwinusb = ctypes.c_void_p()
        self.pipe_in = 0
        self.pipe_out = 0
        self.max_pkt_in = 512
        self._rx_buf = bytearray()
        self.seq = 1
        self._lock = threading.Lock()

    def _bind_prototypes(self) -> None:
        self.setupapi.SetupDiGetClassDevsW.argtypes = [
            ctypes.POINTER(GUID), wintypes.LPCWSTR, wintypes.HWND, wintypes.DWORD
        ]
        self.setupapi.SetupDiGetClassDevsW.restype = ctypes.c_void_p
        self.setupapi.SetupDiEnumDeviceInterfaces.argtypes = [
            ctypes.c_void_p, ctypes.c_void_p, ctypes.POINTER(GUID),
            wintypes.DWORD, ctypes.POINTER(SP_DEVICE_INTERFACE_DATA)
        ]
        self.setupapi.SetupDiEnumDeviceInterfaces.restype = wintypes.BOOL
        self.setupapi.SetupDiGetDeviceInterfaceDetailW.argtypes = [
            ctypes.c_void_p, ctypes.POINTER(SP_DEVICE_INTERFACE_DATA),
            ctypes.c_void_p, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD), ctypes.c_void_p
        ]
        self.setupapi.SetupDiGetDeviceInterfaceDetailW.restype = wintypes.BOOL
        self.setupapi.SetupDiDestroyDeviceInfoList.argtypes = [ctypes.c_void_p]
        self.setupapi.SetupDiDestroyDeviceInfoList.restype = wintypes.BOOL

        self.kernel32.CreateFileW.argtypes = [
            wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD,
            ctypes.c_void_p, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p
        ]
        self.kernel32.CreateFileW.restype = ctypes.c_void_p
        self.kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
        self.kernel32.CloseHandle.restype = wintypes.BOOL

        self.winusb.WinUsb_Initialize.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p)]
        self.winusb.WinUsb_Initialize.restype = wintypes.BOOL
        self.winusb.WinUsb_Free.argtypes = [ctypes.c_void_p]
        self.winusb.WinUsb_Free.restype = wintypes.BOOL
        self.winusb.WinUsb_QueryInterfaceSettings.argtypes = [
            ctypes.c_void_p, ctypes.c_ubyte, ctypes.POINTER(USB_INTERFACE_DESCRIPTOR)
        ]
        self.winusb.WinUsb_QueryInterfaceSettings.restype = wintypes.BOOL
        self.winusb.WinUsb_QueryPipe.argtypes = [
            ctypes.c_void_p, ctypes.c_ubyte, ctypes.c_ubyte, ctypes.POINTER(WINUSB_PIPE_INFORMATION)
        ]
        self.winusb.WinUsb_QueryPipe.restype = wintypes.BOOL
        self.winusb.WinUsb_SetPipePolicy.argtypes = [
            ctypes.c_void_p, ctypes.c_ubyte, wintypes.ULONG, wintypes.ULONG, ctypes.c_void_p
        ]
        self.winusb.WinUsb_SetPipePolicy.restype = wintypes.BOOL
        self.winusb.WinUsb_WritePipe.argtypes = [
            ctypes.c_void_p, ctypes.c_ubyte, ctypes.c_void_p, wintypes.ULONG,
            ctypes.POINTER(wintypes.ULONG), ctypes.c_void_p
        ]
        self.winusb.WinUsb_WritePipe.restype = wintypes.BOOL
        self.winusb.WinUsb_ReadPipe.argtypes = [
            ctypes.c_void_p, ctypes.c_ubyte, ctypes.c_void_p, wintypes.ULONG,
            ctypes.POINTER(wintypes.ULONG), ctypes.c_void_p
        ]
        self.winusb.WinUsb_ReadPipe.restype = wintypes.BOOL

    def find_device_path(self) -> str:
        guid = MAGI_USBFN_GUID
        hinfo = self.setupapi.SetupDiGetClassDevsW(
            ctypes.byref(guid), None, None, self.DIGCF_PRESENT | self.DIGCF_DEVICEINTERFACE
        )
        if not hinfo or hinfo == self.INVALID_HANDLE_VALUE:
            raise OSError(ctypes.get_last_error(), "SetupDiGetClassDevsW failed")
        try:
            ifdata = SP_DEVICE_INTERFACE_DATA()
            ifdata.cbSize = ctypes.sizeof(ifdata)
            if not self.setupapi.SetupDiEnumDeviceInterfaces(
                hinfo, None, ctypes.byref(guid), 0, ctypes.byref(ifdata)
            ):
                raise FileNotFoundError(
                    f"No DOOGEE U10 Magi USB Bridge found (GUID {MAGI_GUID_STR}). "
                    "Verify ufxsynopsys.sys + genericusbfn.sys + magi_usb_bridge.exe are running."
                )

            # cbSize for SP_DEVICE_INTERFACE_DETAIL_DATA_W is 8 on 64-bit, 6 on 32-bit
            cb_detail = 8 if ctypes.sizeof(ctypes.c_void_p) == 8 else 6
            req_len = wintypes.DWORD(0)
            if not self.setupapi.SetupDiGetDeviceInterfaceDetailW(
                hinfo, ctypes.byref(ifdata), None, 0, ctypes.byref(req_len), None
            ):
                err = ctypes.get_last_error()
                if err != 122:  # ERROR_INSUFFICIENT_BUFFER
                    raise OSError(err, "SetupDiGetDeviceInterfaceDetailW(size) failed")
            if req_len.value < cb_detail + 2:
                raise RuntimeError(f"SetupDiGetDeviceInterfaceDetailW returned invalid size {req_len.value}")
            buf = ctypes.create_string_buffer(req_len.value)
            struct.pack_into("<I", buf, 0, cb_detail)
            if not self.setupapi.SetupDiGetDeviceInterfaceDetailW(
                hinfo, ctypes.byref(ifdata), buf, req_len.value, None, None
            ):
                raise OSError(ctypes.get_last_error(), "SetupDiGetDeviceInterfaceDetailW failed")
            return ctypes.wstring_at(ctypes.addressof(buf) + 4)
        finally:
            self.setupapi.SetupDiDestroyDeviceInfoList(hinfo)

    def open(self, timeout_ms: int = 35000) -> None:
        path = self.find_device_path()
        hdev = self.kernel32.CreateFileW(
            path,
            self.GENERIC_READ | self.GENERIC_WRITE,
            self.FILE_SHARE_READ | self.FILE_SHARE_WRITE,
            None,
            self.OPEN_EXISTING,
            self.FILE_FLAG_OVERLAPPED,
            None,
        )
        if not hdev or hdev == self.INVALID_HANDLE_VALUE:
            raise OSError(ctypes.get_last_error(), f"CreateFileW({path}) failed")
        self.hdev = hdev

        if not self.winusb.WinUsb_Initialize(hdev, ctypes.byref(self.hwinusb)):
            err = ctypes.get_last_error()
            self.close()
            raise OSError(err, "WinUsb_Initialize failed")

        ifc_desc = USB_INTERFACE_DESCRIPTOR()
        if not self.winusb.WinUsb_QueryInterfaceSettings(self.hwinusb, 0, ctypes.byref(ifc_desc)):
            err = ctypes.get_last_error()
            self.close()
            raise OSError(err, "WinUsb_QueryInterfaceSettings failed")

        for idx in range(ifc_desc.bNumEndpoints):
            pi = WINUSB_PIPE_INFORMATION()
            if self.winusb.WinUsb_QueryPipe(self.hwinusb, 0, idx, ctypes.byref(pi)):
                if pi.PipeType == self.USBD_PIPE_TYPE_BULK:
                    if pi.PipeId & 0x80:
                        self.pipe_in = pi.PipeId
                        if pi.MaximumPacketSize >= 64:
                            self.max_pkt_in = int(pi.MaximumPacketSize)
                    else:
                        self.pipe_out = pi.PipeId

        self._rx_buf.clear()

        if not self.pipe_in or not self.pipe_out:
            self.close()
            raise RuntimeError("Bulk IN/OUT endpoints not found on WinUSB interface")

        t = wintypes.ULONG(timeout_ms)
        self.winusb.WinUsb_SetPipePolicy(self.hwinusb, self.pipe_in, self.PIPE_TRANSFER_TIMEOUT, 4, ctypes.byref(t))
        self.winusb.WinUsb_SetPipePolicy(self.hwinusb, self.pipe_out, self.PIPE_TRANSFER_TIMEOUT, 4, ctypes.byref(t))

    def close(self) -> None:
        with self._lock:
            if self.hwinusb and self.hwinusb.value:
                self.winusb.WinUsb_Free(self.hwinusb)
                self.hwinusb = ctypes.c_void_p()
            if self.hdev and self.hdev != self.INVALID_HANDLE_VALUE:
                self.kernel32.CloseHandle(self.hdev)
                self.hdev = None

    def _write_all(self, data: bytes) -> None:
        off = 0
        while off < len(data):
            chunk = data[off:]
            written = wintypes.ULONG(0)
            buf = ctypes.create_string_buffer(chunk, len(chunk))
            if not self.winusb.WinUsb_WritePipe(
                self.hwinusb, self.pipe_out, buf, len(chunk), ctypes.byref(written), None
            ):
                raise OSError(ctypes.get_last_error(), "WinUsb_WritePipe failed")
            if written.value == 0:
                raise OSError(0, "WinUsb_WritePipe wrote 0 bytes")
            off += written.value

    def _read_exact(self, want: int) -> bytes:
        pkt = self.max_pkt_in if self.max_pkt_in >= 64 else 512
        while len(self._rx_buf) < want:
            need = want - len(self._rx_buf)
            xfer_len = ((need + pkt - 1) // pkt) * pkt
            if xfer_len < pkt:
                xfer_len = pkt
            buf = ctypes.create_string_buffer(xfer_len)
            got = wintypes.ULONG(0)
            if not self.winusb.WinUsb_ReadPipe(
                self.hwinusb, self.pipe_in, buf, xfer_len, ctypes.byref(got), None
            ):
                self._rx_buf.clear()
                raise OSError(ctypes.get_last_error(), "WinUsb_ReadPipe failed")
            if got.value == 0:
                if len(self._rx_buf) == 0:
                    continue
                self._rx_buf.clear()
                raise EOFError("Unexpected zero-length USB packet")
            self._rx_buf.extend(buf.raw[:got.value])
        out = bytes(self._rx_buf[:want])
        del self._rx_buf[:want]
        return out

    def rpc(self, op: int, payload: bytes = b"") -> bytes:
        with self._lock:
            if not self.hwinusb or not self.hwinusb.value:
                raise RuntimeError("WinUSB client is closed")
            seq = self.seq
            self.seq += 1
            self._write_all(pack_frame(op, seq, payload))
            hdr_raw = self._read_exact(HDR_SIZE)
            rop, rseq, rlen = unpack_header(hdr_raw)
            rpay = self._read_exact(rlen) if rlen > 0 else b""
            if rop != (op | OP_REPLY_FLAG) or rseq != seq:
                raise RuntimeError(f"Mismatched reply op=0x{rop:x} seq={rseq} (expected 0x{op | OP_REPLY_FLAG:x}/{seq})")
            return rpay


def load_bridge_key() -> bytes:
    env_path = os.environ.get("MAGI_USB_BRIDGE_KEY", "").strip()
    candidates = [env_path] if env_path else [
        os.path.join(os.environ.get("MAGI_ROOT", r"P:\Magi"), "secrets", "magi_usb_bridge.key"),
    ]
    for path in candidates:
        if path and os.path.isfile(path):
            with open(path, "rb") as kf:
                data = kf.read()
            if len(data) != 32:
                raise ValueError(f"Invalid bridge auth key length ({len(data)} != 32): {path}")
            return data
    raise FileNotFoundError(
        "Bridge requires HMAC-SHA256 authentication but no 32-byte key was found. "
        r"Set MAGI_USB_BRIDGE_KEY or place key at P:\Magi\secrets\magi_usb_bridge.key."
    )


def ensure_authenticated(cli: WinUsbClient) -> None:
    ping_txt = cli.rpc(OP_PING).decode("utf-8", errors="replace")
    if " auth=1 " not in f"{ping_txt} ":
        raise RuntimeError(
            f"Magi USB Bridge did not advertise required HMAC authentication (PING={ping_txt!r})"
        )
    key = load_bridge_key()
    nonce = cli.rpc(OP_AUTH_CHALLENGE)
    if len(nonce) != 32:
        raise RuntimeError(f"Invalid auth challenge length: {len(nonce)}")
    mac = hmac.new(key, nonce, hashlib.sha256).digest()
    rsp = cli.rpc(OP_AUTH_VERIFY, mac)
    if len(rsp) < 4:
        raise RuntimeError(f"Short AUTH_VERIFY reply ({len(rsp)} bytes)")
    err = struct.unpack_from("<I", rsp, 0)[0]
    if err != 0:
        raise PermissionError(f"Magi USB Bridge authentication failed (Win32 error {err})")


def cmd_ping(cli: WinUsbClient) -> int:
    rsp = cli.rpc(OP_PING)
    print(rsp.decode("utf-8", errors="replace"))
    return 0


def cmd_exec(cli: WinUsbClient, command: str) -> int:
    rsp = cli.rpc(OP_EXEC, command.encode("utf-8"))
    if len(rsp) < 4:
        print("Short EXEC reply", file=sys.stderr)
        return 1
    exit_code = struct.unpack_from("<I", rsp, 0)[0]
    output = rsp[4:].decode("utf-8", errors="replace")
    if output:
        sys.stdout.write(output)
        if not output.endswith("\n"):
            sys.stdout.write("\n")
    return int(exit_code)


def cmd_pull(cli: WinUsbClient, remote_path: str, local_path: str) -> int:
    offset = 0
    chunk_sz = 56 * 1024
    rpath_b = remote_path.encode("utf-8")
    with open(local_path, "wb") as fp:
        while True:
            req = struct.pack("<QI", offset, chunk_sz) + rpath_b
            rsp = cli.rpc(OP_GET_FILE, req)
            if len(rsp) < 12:
                print(f"Short GET_FILE reply ({len(rsp)} bytes)", file=sys.stderr)
                return 1
            err, total_size = struct.unpack_from("<iQ", rsp, 0)
            if err != 0:
                print(f"GET_FILE failed: Win32 error {err}", file=sys.stderr)
                return 1
            data = rsp[12:]
            if data:
                fp.write(data)
                offset += len(data)
            if offset >= total_size or len(data) == 0:
                break
    print(f"Pulled {offset} bytes: {remote_path} -> {local_path}")
    return 0


def cmd_push(cli: WinUsbClient, local_path: str, remote_path: str) -> int:
    rpath_b = remote_path.encode("utf-8")
    chunk_sz = 56 * 1024
    offset = 0
    with open(local_path, "rb") as fp:
        while True:
            chunk = fp.read(chunk_sz)
            if not chunk:
                if offset == 0:
                    # Empty file: issue one zero-byte PUT_FILE at offset 0 to create/truncate.
                    req = struct.pack("<QI", 0, len(rpath_b)) + rpath_b
                    rsp = cli.rpc(OP_PUT_FILE, req)
                    if len(rsp) < 8:
                        print(f"Short PUT_FILE reply ({len(rsp)} bytes)", file=sys.stderr)
                        return 1
                    err, _ = struct.unpack_from("<iI", rsp, 0)
                    if err != 0:
                        print(f"PUT_FILE failed: Win32 error {err}", file=sys.stderr)
                        return 1
                break
            pos = 0
            while pos < len(chunk):
                part = chunk[pos:]
                req = struct.pack("<QI", offset, len(rpath_b)) + rpath_b + part
                rsp = cli.rpc(OP_PUT_FILE, req)
                if len(rsp) < 8:
                    print(f"Short PUT_FILE reply ({len(rsp)} bytes)", file=sys.stderr)
                    return 1
                err, written = struct.unpack_from("<iI", rsp, 0)
                if err != 0:
                    print(f"PUT_FILE failed: Win32 error {err}", file=sys.stderr)
                    return 1
                if written == 0 or written > len(part):
                    print(f"PUT_FILE invalid write count {written} (expected 1..{len(part)})", file=sys.stderr)
                    return 1
                pos += written
                offset += written
    print(f"Pushed {offset} bytes: {local_path} -> {remote_path}")
    return 0


def cmd_forward(cli: WinUsbClient, local_port: int, remote_port: int) -> int:
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", local_port))
    srv.listen(4)
    print(f"Forwarding 127.0.0.1:{local_port} -> tablet 127.0.0.1:{remote_port} over USB-C (Ctrl+C to stop)")

    def handle_conn(conn: socket.socket) -> None:
        conn_id: int | None = None
        try:
            rsp = cli.rpc(OP_TCP_OPEN, struct.pack("<HH", remote_port, 0))
            if len(rsp) < 8:
                print(f"Short TCP_OPEN reply ({len(rsp)} bytes)", file=sys.stderr)
                return
            err, opened_id = struct.unpack_from("<iI", rsp, 0)
            if err != 0:
                print(f"TCP_OPEN failed: err={err}", file=sys.stderr)
                return
            conn_id = opened_id
            conn.setblocking(False)
            pending_tx = b""
            local_eof = False
            remote_eof = False
            fin_sent = False
            eof_last_rx = 0.0
            TCP_FLAG_FIN = 0x80000000
            ERROR_GRACEFUL_DISCONNECT = 1226
            while not stop_event.is_set():
                if not pending_tx and not local_eof:
                    rlist, _, _ = select.select([conn], [], [], 0.005)
                    if rlist:
                        try:
                            chunk = conn.recv(8192)
                        except BlockingIOError:
                            chunk = None
                        except (ConnectionResetError, BrokenPipeError, OSError):
                            break
                        if chunk is not None:
                            if not chunk:
                                local_eof = True
                                eof_last_rx = time.monotonic()
                            else:
                                pending_tx = chunk
                tx = pending_tx
                max_rx_word = 32 * 1024
                sending_fin = False
                if local_eof and not tx and not fin_sent:
                    max_rx_word |= TCP_FLAG_FIN
                    sending_fin = True
                drsp = cli.rpc(OP_TCP_DATA, struct.pack("<II", conn_id, max_rx_word) + tx)
                if len(drsp) < 8:
                    print(f"Short TCP_DATA reply ({len(drsp)} bytes)", file=sys.stderr)
                    break
                derr, _ = struct.unpack_from("<iI", drsp, 0)
                rx = drsp[8:]
                if rx:
                    eof_last_rx = time.monotonic()
                    view = memoryview(rx)
                    sent = 0
                    write_deadline = time.monotonic() + 5.0
                    while sent < len(view):
                        if stop_event.is_set():
                            derr = -1
                            break
                        rem = write_deadline - time.monotonic()
                        if rem <= 0.0:
                            raise TimeoutError("Local forwarded TCP socket write timed out")
                        _, wlist, _ = select.select([], [conn], [], min(0.1, rem))
                        if not wlist:
                            continue
                        try:
                            n = conn.send(view[sent:])
                        except BlockingIOError:
                            continue
                        except (BrokenPipeError, ConnectionResetError, OSError):
                            derr = -1
                            break
                        if n <= 0:
                            derr = -1
                            break
                        sent += n
                if derr == 10035:  # WSAEWOULDBLOCK: RX drained, retry unsent pending_tx
                    if not rx:
                        time.sleep(0.005)
                    continue
                if sending_fin:
                    fin_sent = True
                pending_tx = b""
                if derr == ERROR_GRACEFUL_DISCONNECT:
                    if not remote_eof:
                        remote_eof = True
                        try:
                            conn.shutdown(socket.SHUT_WR)
                        except OSError:
                            pass
                    if local_eof and fin_sent:
                        break
                elif derr != 0:
                    break
                if local_eof and not rx and (time.monotonic() - eof_last_rx) >= 10.0:
                    break
                if not tx and not rx:
                    time.sleep(0.005)
        finally:
            if conn_id is not None:
                try:
                    cli.rpc(OP_TCP_CLOSE, struct.pack("<I", conn_id))
                except Exception:
                    pass
            conn.close()

    stop_event = threading.Event()
    workers: list[threading.Thread] = []
    srv.settimeout(0.25)
    try:
        while True:
            try:
                conn, _ = srv.accept()
            except socket.timeout:
                workers = [w for w in workers if w.is_alive()]
                continue
            t = threading.Thread(target=handle_conn, args=(conn,), daemon=False)
            workers.append(t)
            t.start()
    except KeyboardInterrupt:
        return 0
    finally:
        stop_event.set()
        srv.close()
        join_deadline = time.monotonic() + 5.0
        for w in workers:
            rem = max(0.0, join_deadline - time.monotonic())
            w.join(timeout=rem)


def cmd_selftest() -> int:
    # 1. Framing round-trip test
    payload = b"pnputil /enum-devices /problem"
    frame = pack_frame(OP_EXEC, 42, payload)
    assert len(frame) == HDR_SIZE + len(payload)
    op, seq, plen = unpack_header(frame[:HDR_SIZE])
    assert (op, seq, plen) == (OP_EXEC, 42, len(payload))
    assert frame[HDR_SIZE:] == payload

    # 2. Verify MS OS Extended Properties descriptor bytes match magi_usbfn.reg
    prop_name = "DeviceInterfaceGUIDs\0".encode("utf-16le")
    prop_val = (MAGI_GUID_STR + "\0\0").encode("utf-16le")
    sec = struct.pack("<IIH", 4 + 4 + 2 + len(prop_name) + 4 + len(prop_val), 7, len(prop_name))
    sec += prop_name + struct.pack("<I", len(prop_val)) + prop_val
    desc = struct.pack("<IHHH", 10 + len(sec), 0x0100, 0x0005, 1) + sec
    assert len(desc) == 146, f"Expected 146 bytes, got {len(desc)}"
    assert len(prop_name) == 42 and len(prop_val) == 80

    reg_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "magi_usbfn.reg")
    if os.path.exists(reg_path):
        with open(reg_path, "r", encoding="utf-8") as rf:
            txt = rf.read()
        import re
        sections: dict[str, str] = {}
        cur_sec = ""
        for line in txt.splitlines():
            s = line.strip()
            if s.startswith("[") and s.endswith("]"):
                cur_sec = s[1:-1]
                sections[cur_sec] = ""
            elif cur_sec:
                sections[cur_sec] += line + "\n"
        root_key = r"HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Control\USBFN"
        def_key = r"HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Control\USBFN\Default"
        cfg_key = r"HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Control\USBFN\Configurations\Default"
        ifc_key = r"HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Control\USBFN\Interfaces\GenericUsbFn"
        assert root_key in sections, f"Missing section {root_key} in magi_usbfn.reg"
        assert def_key in sections, f"Missing section {def_key} in magi_usbfn.reg"
        assert cfg_key in sections, f"Missing section {cfg_key} in magi_usbfn.reg"
        assert ifc_key in sections, f"Missing section {ifc_key} in magi_usbfn.reg"
        assert '"CurrentConfiguration"="Default"' in sections[root_key], (
            "CurrentConfiguration must be Default in magi_usbfn.reg"
        )
        assert '"IncludeDefaultCfg"=dword:00000000' in sections[root_key], (
            "IncludeDefaultCfg must be 0 under Control\\USBFN root in magi_usbfn.reg"
        )
        assert '"IncludeDefaultCfg"' not in sections[def_key], (
            "IncludeDefaultCfg must not be under Control\\USBFN\\Default in magi_usbfn.reg"
        )
        assert '"SerialNumberString"' not in txt, (
            "SerialNumberString must not be hardcoded in magi_usbfn.reg"
        )
        assert '"MSOSCompatIdDescriptor"=hex:' in sections[cfg_key], (
            "MSOSCompatIdDescriptor must be under Configurations\\Default in magi_usbfn.reg"
        )
        assert '"MSOSCompatIdDescriptor"' not in sections[ifc_key], (
            "MSOSCompatIdDescriptor must not be under Interfaces\\GenericUsbFn in magi_usbfn.reg"
        )
        assert '"Disabled"=dword:00000000' in sections[ifc_key], (
            "Disabled=0 must be set under Interfaces\\GenericUsbFn in magi_usbfn.reg"
        )
        assert '"InterfaceNumber"=dword:000000ff' in sections[ifc_key], (
            "InterfaceNumber must be 0xFF under Interfaces\\GenericUsbFn in magi_usbfn.reg"
        )
        m = re.search(r'"MSOSExtendedPropertyDescriptor"=hex:([0-9a-fA-F,\\\s]+)', sections[ifc_key])
        assert m, "MSOSExtendedPropertyDescriptor missing under Interfaces\\GenericUsbFn in magi_usbfn.reg"
        reg_bytes = bytes(int(h, 16) for h in re.findall(r"[0-9a-fA-F]{2}", m.group(1)))
        assert reg_bytes == desc, f"Descriptor mismatch: reg={len(reg_bytes)} vs expected={len(desc)}"

    print("MAGI_USB_HOST_SELFTEST: PASS (framing + MS OS Compat/ExtProp registry layout verified)")
    return 0


def main(argv: list[str]) -> int:
    if len(argv) < 2:
        print(__doc__.strip())
        return 2

    sub = argv[1].lower()
    if sub == "selftest":
        return cmd_selftest()

    cli = WinUsbClient()
    cli.open()
    try:
        if sub == "ping":
            return cmd_ping(cli)
        ensure_authenticated(cli)
        if sub == "exec" and len(argv) >= 3:
            return cmd_exec(cli, " ".join(argv[2:]))
        if sub == "pull" and len(argv) == 4:
            return cmd_pull(cli, argv[2], argv[3])
        if sub == "push" and len(argv) == 4:
            return cmd_push(cli, argv[2], argv[3])
        if sub == "forward" and len(argv) == 4:
            return cmd_forward(cli, int(argv[2]), int(argv[3]))
        print(__doc__.strip(), file=sys.stderr)
        return 2
    finally:
        cli.close()


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
