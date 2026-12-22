# Evidence E01b-fastboot: Live Unit A Stock U-Boot Fastboot Recon

- Date: 2026-12-22
- Target: Unit A (DOOGEE U10, Rockchip RK3562), stock U-Boot `2017.09-gf3a775a0dd-250825-dirty`
- Transport: `USB\VID_18D1&PID_4D00` (`Android Bootloader Interface`)
- Operation: Strictly read-only (`fastboot getvar all`, `fastboot getvar at-vboot-state`, `fastboot continue`). Zero flash writes.
- Key findings:
  - `at-vboot-state`: `avb-perm-attr-set=0`, `avb-locked=0`, `avb-unlock-disabled=0`, `bootloader-locked=0`, `avb-min-versions=0:0,4096:0,4097:0`
  - `at-attest-dh: dh not set`, `at-attest-uuid: dh not set`
  - `max-download-size: 0x04000000` (64 MiB)
  - `partition-size:boot_b: 0x4000000` (64 MiB), `uboot_b: 0x400000` (4 MiB), `vbmeta_b: 0x100000` (1 MiB), `userdata: 0x1b7b878000` (~110 GiB)
  - `current-slot: a` (`slot-successful:a:yes`, `slot-successful:b:no`, `slot-retry-count:b:7`)
- Raw sanitized capture: [fastboot-getvar.txt](fastboot-getvar.txt)
