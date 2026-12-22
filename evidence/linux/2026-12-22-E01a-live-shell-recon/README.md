# Evidence E01a - Live Unit A (DOOGEE U10) non-root shell recon

- **Date:** 2026-12-22
- **Unit / Target:** Unit A (DOOGEE U10, Rockchip RK3562, Android 14 / Linux 6.1.141)
- **Method:** Read-only ADB shell (`uid=2000`, non-root, SELinux enforcing).
- **Files:**
  - `live-shell-recon.txt` - unedited read-only capture of `ro.boot.*`, CPU/memory, Mali `gpuinfo`
    and devlink suppliers, Device Tree firmware/reserved-memory node listings, SDIO/I2C buses,
    eMMC `by-name` partitions, SurfaceFlinger mode, and kernel logcat Wi-Fi/SDIO sample.
- **Privacy scrubbing:** No private identifiers (serial numbers, MAC addresses, or SSIDs) were
  captured or included.
- **Remaining for E01b (privileged / U-Boot capture):** `rockchip-otp0/nvmem`, `drm-logo@0/reg`
  bytes, and early boot `CurrentEL` line require root or serial/U-Boot access because `uid=2000`
  shell is blocked by SELinux on those nodes.
