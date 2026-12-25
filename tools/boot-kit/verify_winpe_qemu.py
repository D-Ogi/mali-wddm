#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Boot a GPT ARM64 WinPE/Windows disk image in QEMU Cortex-A53 UEFI and capture QMP screenshots."""

from __future__ import annotations

import argparse
import json
import pathlib
import socket
import subprocess
import time

from PIL import Image


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--gpt", required=True, type=pathlib.Path)
    ap.add_argument("--out-dir", required=True, type=pathlib.Path)
    ap.add_argument(
        "--qemu",
        default=r"C:\Users\desktop\scoop\apps\qemu\current\qemu-system-aarch64.exe",
    )
    ap.add_argument(
        "--fw",
        default=r"C:\Users\desktop\scoop\apps\qemu\current\share\edk2-aarch64-code.fd",
    )
    ap.add_argument("--port", type=int, default=14445)
    ap.add_argument("--cpu", default="cortex-a53")
    ap.add_argument("--gic", default="2")
    ap.add_argument("--wait", type=int, nargs="+", default=[12, 30, 55])
    args = ap.parse_args()

    args.out_dir.mkdir(parents=True, exist_ok=True)
    vars_p = args.out_dir / "qemu_vars.fd"
    vars_p.write_bytes(b"\x00" * (64 * 1024 * 1024))
    ser = args.out_dir / "qemu_winpe_serial.log"

    proc = subprocess.Popen(
        [
            args.qemu,
            "-M", f"virt,gic-version={args.gic}",
            "-cpu", args.cpu,
            "-smp", "4",
            "-m", "2048",
            "-drive", f"if=pflash,format=raw,readonly=on,file={args.fw}",
            "-drive", f"if=pflash,format=raw,file={vars_p}",
            "-device", "ramfb",
            "-device", "qemu-xhci",
            "-device", "usb-kbd",
            "-drive", f"if=none,id=hd0,format=raw,file={args.gpt}",
            "-device", "virtio-blk-pci,drive=hd0",
            "-serial", f"file:{ser}",
            "-qmp", f"tcp:127.0.0.1:{args.port},server,nowait",
            "-display", "none",
        ]
    )
    try:
        time.sleep(2)
        sock = socket.create_connection(("127.0.0.1", args.port), timeout=10)
        sock.recv(4096)
        sock.sendall(json.dumps({"execute": "qmp_capabilities"}).encode() + b"\n")
        sock.recv(4096)

        elapsed = 2
        for target_t in args.wait:
            dt = max(1, target_t - elapsed)
            time.sleep(dt)
            elapsed += dt
            ppm_path = (args.out_dir / f"winpe_{target_t}s.ppm").resolve()
            ppm_qmp = str(ppm_path).replace("\\", "/")
            sock.sendall(
                json.dumps(
                    {"execute": "screendump", "arguments": {"filename": ppm_qmp}}
                ).encode()
                + b"\n"
            )
            resp = sock.recv(4096).decode(errors="replace").strip()
            if ppm_path.exists():
                im = Image.open(ppm_path)
                png_path = ppm_path.with_suffix(".png")
                im.save(png_path)
                px = list(im.getdata())
                nonblack = sum(1 for r, g, b in px if r > 10 or g > 10 or b > 10)
                print(
                    f"t={target_t}s: {im.size} nonblack={nonblack}/{len(px)} "
                    f"({100.0 * nonblack / len(px):.2f}%) -> {png_path}"
                )
            else:
                print(f"t={target_t}s: no ppm (resp={resp})")

        sock.sendall(json.dumps({"execute": "quit"}).encode() + b"\n")
        sock.close()
    finally:
        try:
            proc.wait(timeout=5)
        except Exception:
            proc.kill()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
