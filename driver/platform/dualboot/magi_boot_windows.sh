#!/system/bin/sh
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Switch DOOGEE U10 A/B active slot from Android (_a) to Magi UEFI / Windows 11 (_b) and reboot.
# Run as root on Android (adb shell su -c /data/local/tmp/magi_boot_windows.sh).

set -eu

if command -v bootctl >/dev/null 2>&1; then
    echo "Magi Dual-Boot: switching active slot to _b (Windows 11 ARM64) via bootctl..."
    bootctl set-active-boot-slot 1
    echo "Magi Dual-Boot: active slot is now $(bootctl get-current-slot) -> next boot slot _b."
    reboot
    exit 0
fi

echo "ERROR: bootctl not found; use fastboot --set-active=b or Magi UEFI picker." >&2
exit 1
