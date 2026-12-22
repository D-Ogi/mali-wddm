/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Rk3562AcpiDxe: verifies and installs the board's compiled ACPI 6.5 tables (FADT, MADT, GTDT,
 * SPCR, PPTT, DSDT) from firmware volume storage using EFI_ACPI_TABLE_PROTOCOL.
 */

#include <Uefi.h>
#include <IndustryStandard/Acpi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DxeServicesLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/AcpiTable.h>

STATIC
BOOLEAN
ValidateAcpiTableHeader (
  IN CONST VOID  *Buffer,
  IN UINTN       BufferSize
  )
{
  CONST EFI_ACPI_DESCRIPTION_HEADER  *Hdr;
  CONST UINT8                        *Bytes;
  UINT8                              Sum;
  UINTN                              Idx;

  if ((Buffer == NULL) || (BufferSize < sizeof (EFI_ACPI_DESCRIPTION_HEADER))) {
    return FALSE;
  }

  Hdr = (CONST EFI_ACPI_DESCRIPTION_HEADER *)Buffer;
  if ((Hdr->Length < sizeof (EFI_ACPI_DESCRIPTION_HEADER)) || (Hdr->Length > BufferSize)) {
    return FALSE;
  }

  Bytes = (CONST UINT8 *)Buffer;
  Sum   = 0;
  for (Idx = 0; Idx < Hdr->Length; Idx++) {
    Sum = (UINT8)(Sum + Bytes[Idx]);
  }
  return (Sum == 0);
}

EFI_STATUS
EFIAPI
Rk3562AcpiDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS               Status;
  EFI_ACPI_TABLE_PROTOCOL  *AcpiProtocol;
  UINTN                    Instance;
  VOID                     *TableBuffer;
  UINTN                    TableSize;
  UINTN                    TableKey;
  UINTN                    InstalledCount;

  (VOID)ImageHandle;
  (VOID)SystemTable;

  Status = gBS->LocateProtocol (&gEfiAcpiTableProtocolGuid, NULL, (VOID **)&AcpiProtocol);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  InstalledCount = 0;
  for (Instance = 0; ; Instance++) {
    TableBuffer = NULL;
    TableSize   = 0;
    Status = GetSectionFromFv (
               &gRk3562AcpiTableStorageGuid,
               EFI_SECTION_RAW,
               Instance,
               &TableBuffer,
               &TableSize
               );
    if (EFI_ERROR (Status)) {
      break;
    }

    if (!ValidateAcpiTableHeader (TableBuffer, TableSize)) {
      DEBUG ((DEBUG_ERROR, "Rk3562AcpiDxe: ACPI section %u failed checksum/length check\n", (UINT32)Instance));
      FreePool (TableBuffer);
      return EFI_CRC_ERROR;
    }

    TableKey = 0;
    Status   = AcpiProtocol->InstallAcpiTable (AcpiProtocol, TableBuffer, TableSize, &TableKey);
    FreePool (TableBuffer);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "Rk3562AcpiDxe: InstallAcpiTable failed on section %u: %r\n", (UINT32)Instance, Status));
      return Status;
    }
    InstalledCount++;
  }

  DEBUG ((DEBUG_INFO, "Rk3562AcpiDxe: installed %u ACPI tables\n", (UINT32)InstalledCount));
  return (InstalledCount > 0) ? EFI_SUCCESS : EFI_NOT_FOUND;
}
