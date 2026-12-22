# tools/efi/

Planned home for Nagi-style RAM-only UEFI stage modules for ARM64 (`magi-stage.efi`), modeled on
`bc250-stage.efi` in `D-Ogi/amdgpu-wddm`:

- Pure-C ACPI table verification and runtime overrides installed in RAM via `EFI_ACPI_TABLE_PROTOCOL`.
- Optional boot-image verification and `SecureBoot` state reporting (`sb.windows=off` / custom `db`
  for Custom Kernel Signers) with zero NVRAM writes.
- Host-executable pure-C unit tests for all table parsing and verification logic.
