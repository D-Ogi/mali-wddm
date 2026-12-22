/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Portable UEFI chainloader for ARMv8.0/ARMv8.2+ Windows 11 24H2+ ARM64 ESPs:
 *   1. Loads \EFI\MAGI\MagiArmv8CompatDxe.efi (installs ARMv8.1-8.4 trap shim on ARMv8.0).
 *   2. Chainloads \EFI\Microsoft\Boot\bootmgfw.efi from the same boot volume.
 */

#include <Uefi.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Protocol/LoadedImage.h>

STATIC
EFI_STATUS
LoadAndStartFromVolume (
  IN EFI_HANDLE    ParentImage,
  IN EFI_HANDLE    DeviceHandle,
  IN CONST CHAR16  *RelPath
  )
{
  EFI_STATUS                Status;
  EFI_DEVICE_PATH_PROTOCOL  *Path;
  EFI_HANDLE                Child;

  Path = FileDevicePath (DeviceHandle, RelPath);
  if (Path == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Child  = NULL;
  Status = gBS->LoadImage (FALSE, ParentImage, Path, NULL, 0, &Child);
  FreePool (Path);
  if (EFI_ERROR (Status)) {
    Print (L"MagiChainBoot: LoadImage(%s) failed: %r\n", RelPath, Status);
    return Status;
  }

  Status = gBS->StartImage (Child, NULL, NULL);
  if (EFI_ERROR (Status)) {
    Print (L"MagiChainBoot: StartImage(%s) returned: %r\n", RelPath, Status);
  }
  return Status;
}

EFI_STATUS
EFIAPI
MagiChainBootMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                 Status;
  EFI_LOADED_IMAGE_PROTOCOL  *Loaded;

  (VOID)SystemTable;

  Status = gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Loaded);
  if (EFI_ERROR (Status) || (Loaded == NULL)) {
    Print (L"MagiChainBoot: LoadedImage protocol unavailable (%r)\n", Status);
    return Status;
  }

  Print (L"MagiChainBoot: loading ARMv8 compatibility layer...\n");
  (VOID)LoadAndStartFromVolume (ImageHandle, Loaded->DeviceHandle, L"\\EFI\\MAGI\\MagiArmv8CompatDxe.efi");

  Print (L"MagiChainBoot: starting Windows Boot Manager...\n");
  return LoadAndStartFromVolume (ImageHandle, Loaded->DeviceHandle, L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi");
}
