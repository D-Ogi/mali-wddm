# Security policy

## Scope

Magi includes a Windows kernel-mode WDDM driver (`magikmd.sys`) and ARM64 UEFI/ACPI bring-up code.
Security vulnerabilities in privilege boundaries, KMD escape validation, GPU virtual memory
isolation (ARM LPAE page tables), or UEFI image verification are treated as high priority.

## Reporting

Report vulnerabilities privately to the repository maintainer (D-Ogi) rather than opening a public
issue with an active exploit. Include the commit hash, target board, reproduction steps, and expected
versus observed behavior.

## Build integrity

- Release builds (`MAGI_WDDM_LAB_FLAVOUR` unset) must compile out all raw MMIO and diagnostic write escapes.
- Never commit private keys, signing certificates, Wi-Fi credentials, or stock vendor firmware blobs.
