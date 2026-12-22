# Third-party code and references

This repository tracks third-party provenance explicitly.

## Planned MIT / permissive imports

- **Mesa 3D (`src/panfrost/lib/genxml`, `src/panfrost/lib/kmod`)**: MIT License. Used as the primary
  permissive source for Mali hardware descriptor layouts and user-mode Vulkan/OpenGL stacks.
- **TianoCore EDK II**: BSD-2-Clause-Patent License. Used for the ARM64 UEFI firmware payload in
  `firmware/rk3562-edk2/` (kept separate from `driver/`).

## Prohibited imports in `driver/`

- **Linux `drivers/gpu/drm/panfrost` and `drivers/gpu/drm/panthor`** (GPL-2.0): never copied or
  translated into `driver/`. Used only as external runtime behavioral references when capturing
  black-box measurements on target hardware.
