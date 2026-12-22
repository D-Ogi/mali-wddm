/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * UEFI Graphics Output Protocol (GOP) driver inheriting the live U-Boot MIPI-DSI linear
 * framebuffer from FDT node /reserved-memory/drm-logo@0 (verified live on DOOGEE U10 in E01b).
 *
 * Exposes an 800x1280 32-bit BGRA linear framebuffer with D-cache clean on Blt and reserves the
 * framebuffer pages as EfiReservedMemoryType so UEFI, Windows Boot Manager (bootmgfw.efi), and
 * magikmd.sys (DxgkCbAcquirePostDisplayOwnership) display cleanly without re-training MIPI-DSI.
 */

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/HobLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Protocol/DevicePath.h>
#include <Protocol/GraphicsOutput.h>
#include <Guid/Fdt.h>
#include <Guid/FdtHob.h>
#include <libfdt.h>
#include <Rk3562Platform.h>

#pragma pack (1)
typedef struct {
  VENDOR_DEVICE_PATH          Vendor;
  EFI_DEVICE_PATH_PROTOCOL    End;
} RK3562_GOP_DEVICE_PATH;
#pragma pack ()

STATIC RK3562_GOP_DEVICE_PATH  mGopDevicePath = {
  {
    {
      HARDWARE_DEVICE_PATH,
      HW_VENDOR_DP,
      {
        (UINT8)(sizeof (VENDOR_DEVICE_PATH)),
        (UINT8)(sizeof (VENDOR_DEVICE_PATH) >> 8)
      }
    },
    { 0x8A19C030, 0x3562, 0x4D1E, { 0xA4, 0xF1, 0x4D, 0x41, 0x47, 0x49, 0x47, 0x4F } }
  },
  {
    END_DEVICE_PATH_TYPE,
    END_ENTIRE_DEVICE_PATH_SUBTYPE,
    {
      (UINT8)(sizeof (EFI_DEVICE_PATH_PROTOCOL)),
      (UINT8)(sizeof (EFI_DEVICE_PATH_PROTOCOL) >> 8)
    }
  }
};

typedef struct {
  EFI_GRAPHICS_OUTPUT_PROTOCOL          Gop;
  EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE     Mode;
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION  Info;
  EFI_PHYSICAL_ADDRESS                  FbBase;
  UINTN                                 FbSize;
} RK3562_GOP_PRIVATE;

STATIC RK3562_GOP_PRIVATE  mGopPrivate;

STATIC
EFI_STATUS
EFIAPI
Rk3562GopQueryMode (
  IN  EFI_GRAPHICS_OUTPUT_PROTOCOL          *This,
  IN  UINT32                                ModeNumber,
  OUT UINTN                                 *SizeOfInfo,
  OUT EFI_GRAPHICS_OUTPUT_MODE_INFORMATION  **Info
  )
{
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION  *Copy;

  if ((This == NULL) || (SizeOfInfo == NULL) || (Info == NULL) || (ModeNumber >= This->Mode->MaxMode)) {
    return EFI_INVALID_PARAMETER;
  }

  Copy = AllocateCopyPool (sizeof (EFI_GRAPHICS_OUTPUT_MODE_INFORMATION), This->Mode->Info);
  if (Copy == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  *SizeOfInfo = sizeof (EFI_GRAPHICS_OUTPUT_MODE_INFORMATION);
  *Info       = Copy;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
Rk3562GopSetMode (
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL  *This,
  IN UINT32                        ModeNumber
  )
{
  if ((This == NULL) || (ModeNumber >= This->Mode->MaxMode)) {
    return EFI_UNSUPPORTED;
  }
  return EFI_SUCCESS;
}

STATIC
VOID
CleanFbRows (
  IN UINT32  *Fb,
  IN UINTN   Pitch,
  IN UINTN   StartY,
  IN UINTN   Height
  )
{
  UINT8  *Start;
  UINTN  Bytes;

  Start = (UINT8 *)(Fb + StartY * Pitch);
  Bytes = Height * Pitch * sizeof (UINT32);
  WriteBackDataCacheRange (Start, Bytes);
}

STATIC
EFI_STATUS
EFIAPI
Rk3562GopBlt (
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL       *This,
  IN OUT EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *BltBuffer OPTIONAL,
  IN EFI_GRAPHICS_OUTPUT_BLT_OPERATION  BltOperation,
  IN UINTN                              SourceX,
  IN UINTN                              SourceY,
  IN UINTN                              DestinationX,
  IN UINTN                              DestinationY,
  IN UINTN                              Width,
  IN UINTN                              Height,
  IN UINTN                              Delta OPTIONAL
  )
{
  UINT32  *Fb;
  UINTN   Pitch;
  UINTN   ScreenW;
  UINTN   ScreenH;
  UINTN   SrcStride;
  UINTN   Row;
  UINTN   Col;
  UINT32  FillPixel;

  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  if ((Width == 0) || (Height == 0)) {
    return EFI_SUCCESS;
  }

  ScreenW = This->Mode->Info->HorizontalResolution;
  ScreenH = This->Mode->Info->VerticalResolution;
  Pitch   = This->Mode->Info->PixelsPerScanLine;
  Fb      = (UINT32 *)(UINTN)This->Mode->FrameBufferBase;
  if (Fb == NULL) {
    return EFI_DEVICE_ERROR;
  }

  SrcStride = (Delta != 0) ? (Delta / sizeof (EFI_GRAPHICS_OUTPUT_BLT_PIXEL)) : Width;

  switch (BltOperation) {
    case EfiBltVideoFill:
      if ((BltBuffer == NULL) || (DestinationX + Width > ScreenW) || (DestinationY + Height > ScreenH)) {
        return EFI_INVALID_PARAMETER;
      }
      /* Preserve lower-half bring-up diagnostic strip (y >= 696) when active. */
      if ((*(volatile UINT32 *)(UINTN)(This->Mode->FrameBufferBase + 0x007C0000ULL) == 0x4D414749u) &&
          (DestinationY < 696U) && (DestinationY + Height > 696U)) {
        Height = 696U - DestinationY;
      }
      CopyMem (&FillPixel, BltBuffer, sizeof (FillPixel));
      for (Row = 0; Row < Height; Row++) {
        UINT32  *Dst = Fb + (DestinationY + Row) * Pitch + DestinationX;
        for (Col = 0; Col < Width; Col++) {
          Dst[Col] = FillPixel;
        }
      }
      CleanFbRows (Fb, Pitch, DestinationY, Height);
      return EFI_SUCCESS;

    case EfiBltBufferToVideo:
      if ((BltBuffer == NULL) || (DestinationX + Width > ScreenW) || (DestinationY + Height > ScreenH)) {
        return EFI_INVALID_PARAMETER;
      }
      for (Row = 0; Row < Height; Row++) {
        CopyMem (
          Fb + (DestinationY + Row) * Pitch + DestinationX,
          BltBuffer + (SourceY + Row) * SrcStride + SourceX,
          Width * sizeof (UINT32)
          );
      }
      CleanFbRows (Fb, Pitch, DestinationY, Height);
      return EFI_SUCCESS;

    case EfiBltVideoToBltBuffer:
      if ((BltBuffer == NULL) || (SourceX + Width > ScreenW) || (SourceY + Height > ScreenH)) {
        return EFI_INVALID_PARAMETER;
      }
      for (Row = 0; Row < Height; Row++) {
        CopyMem (
          BltBuffer + (DestinationY + Row) * SrcStride + DestinationX,
          Fb + (SourceY + Row) * Pitch + SourceX,
          Width * sizeof (UINT32)
          );
      }
      return EFI_SUCCESS;

    case EfiBltVideoToVideo:
      if ((SourceX + Width > ScreenW) || (SourceY + Height > ScreenH) ||
          (DestinationX + Width > ScreenW) || (DestinationY + Height > ScreenH)) {
        return EFI_INVALID_PARAMETER;
      }
      if (DestinationY > SourceY) {
        for (Row = Height; Row > 0; Row--) {
          CopyMem (
            Fb + (DestinationY + Row - 1) * Pitch + DestinationX,
            Fb + (SourceY + Row - 1) * Pitch + SourceX,
            Width * sizeof (UINT32)
            );
        }
      } else {
        for (Row = 0; Row < Height; Row++) {
          CopyMem (
            Fb + (DestinationY + Row) * Pitch + DestinationX,
            Fb + (SourceY + Row) * Pitch + SourceX,
            Width * sizeof (UINT32)
            );
        }
      }
      CleanFbRows (Fb, Pitch, DestinationY, Height);
      return EFI_SUCCESS;

    default:
      return EFI_INVALID_PARAMETER;
  }
}

STATIC
BOOLEAN
LocateDrmLogoFromFdt (
  OUT EFI_PHYSICAL_ADDRESS  *OutBase,
  OUT UINTN                 *OutSize
  )
{
  EFI_STATUS    Status;
  VOID          *Fdt;
  VOID          *Hob;
  INT32         Node;
  CONST UINT64  *Reg;
  INT32         Len;

  Fdt = NULL;
  Status = EfiGetSystemConfigurationTable (&gFdtTableGuid, &Fdt);
  if (EFI_ERROR (Status) || (Fdt == NULL)) {
    Hob = GetFirstGuidHob (&gFdtHobGuid);
    if (Hob != NULL) {
      Fdt = (VOID *)(UINTN)(*(UINT64 *)GET_GUID_HOB_DATA (Hob));
    }
  }

  if ((Fdt == NULL) || (fdt_check_header (Fdt) != 0)) {
    return FALSE;
  }

  Node = fdt_path_offset (Fdt, RK3562_FDT_DRM_LOGO_PATH);
  if (Node < 0) {
    return FALSE;
  }

  Reg = (CONST UINT64 *)fdt_getprop (Fdt, Node, "reg", &Len);
  if ((Reg == NULL) || (Len < (INT32)(2 * sizeof (UINT64)))) {
    return FALSE;
  }

  *OutBase = (EFI_PHYSICAL_ADDRESS)SwapBytes64 (Reg[0]);
  *OutSize = (UINTN)SwapBytes64 (Reg[1]);
  return (*OutBase != 0) && (*OutSize != 0);
}

EFI_STATUS
EFIAPI
FdtDrmLogoGopInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_PHYSICAL_ADDRESS  FbBase;
  EFI_PHYSICAL_ADDRESS  ReserveAddr;
  UINTN                 FbSize;
  UINT32                Width;
  UINT32                Height;
  UINTN                 MinSize;
  EFI_HANDLE            Handle;

  (VOID)ImageHandle;
  (VOID)SystemTable;

  Width   = FixedPcdGet32 (PcdRk3562DisplayWidth);
  Height  = FixedPcdGet32 (PcdRk3562DisplayHeight);
  MinSize = (UINTN)Width * (UINTN)Height * RK3562_PANEL_BPP;
  FbBase  = 0;
  FbSize  = 0;

  if (!LocateDrmLogoFromFdt (&FbBase, &FbSize)) {
    FbBase = FixedPcdGet64 (PcdRk3562DisplayFallbackFbBase);
    FbSize = MinSize;
  }

  if ((FbBase == 0) || (FbSize < MinSize)) {
    DEBUG ((DEBUG_WARN, "FdtDrmLogoGopDxe: no valid drm-logo framebuffer (base=0x%lx size=0x%lx)\n", FbBase, (UINT64)FbSize));
    return EFI_NOT_FOUND;
  }

  /* Protect the live U-Boot scanout framebuffer from UEFI/OS DRAM allocations. */
  ReserveAddr = FbBase & ~(EFI_PHYSICAL_ADDRESS)EFI_PAGE_MASK;
  gBS->AllocatePages (
         AllocateAddress,
         EfiReservedMemoryType,
         EFI_SIZE_TO_PAGES (FbSize + (UINTN)(FbBase - ReserveAddr)),
         &ReserveAddr
         );

  ZeroMem (&mGopPrivate, sizeof (mGopPrivate));
  mGopPrivate.FbBase                      = FbBase;
  mGopPrivate.FbSize                      = FbSize;
  mGopPrivate.Info.Version                = 0;
  mGopPrivate.Info.HorizontalResolution   = Width;
  mGopPrivate.Info.VerticalResolution     = Height;
  mGopPrivate.Info.PixelFormat            = PixelBlueGreenRedReserved8BitPerColor;
  mGopPrivate.Info.PixelsPerScanLine      = Width;
  mGopPrivate.Mode.MaxMode                = 1;
  mGopPrivate.Mode.Mode                   = 0;
  mGopPrivate.Mode.Info                   = &mGopPrivate.Info;
  mGopPrivate.Mode.SizeOfInfo             = sizeof (mGopPrivate.Info);
  mGopPrivate.Mode.FrameBufferBase        = FbBase;
  mGopPrivate.Mode.FrameBufferSize        = FbSize;
  mGopPrivate.Gop.QueryMode               = Rk3562GopQueryMode;
  mGopPrivate.Gop.SetMode                 = Rk3562GopSetMode;
  mGopPrivate.Gop.Blt                     = Rk3562GopBlt;
  mGopPrivate.Gop.Mode                    = &mGopPrivate.Mode;

  /* Clear screen to deep navy and paint a top gold/cyan status bar for instant DXE confirmation. */
  SetMem32 ((VOID *)(UINTN)FbBase, MinSize, 0xFF0A192Fu);
  SetMem32 ((VOID *)(UINTN)FbBase, (UINTN)Width * 6U * RK3562_PANEL_BPP, 0xFF00D4FFu);
  WriteBackDataCacheRange ((VOID *)(UINTN)FbBase, MinSize);

  Handle = NULL;
  return gBS->InstallMultipleProtocolInterfaces (
                &Handle,
                &gEfiDevicePathProtocolGuid,
                &mGopDevicePath,
                &gEfiGraphicsOutputProtocolGuid,
                &mGopPrivate.Gop,
                NULL
                );
}
