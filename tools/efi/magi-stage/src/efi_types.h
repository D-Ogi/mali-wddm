/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/* Minimal freestanding UEFI 2.10 AArch64 ABI definitions for magi-stage.efi. */
#pragma once

#include <stdint.h>

typedef uint64_t UINTN;
typedef uint64_t EFI_STATUS;
typedef void *   EFI_HANDLE;
typedef uint16_t CHAR16;
typedef uint64_t EFI_PHYSICAL_ADDRESS;

#define EFI_SUCCESS            0ULL
#define EFI_ERROR_BIT          (1ULL << 63)
#define EFI_IS_ERROR(s)        (((s) & EFI_ERROR_BIT) != 0ULL)

#define EFI_FILE_MODE_READ     0x0000000000000001ULL
#define EFI_LOADER_DATA        2U

typedef struct {
    uint32_t Data1;
    uint16_t Data2;
    uint16_t Data3;
    uint8_t  Data4[8];
} EFI_GUID;

typedef struct {
    uint64_t Signature;
    uint32_t Revision;
    uint32_t HeaderSize;
    uint32_t CRC32;
    uint32_t Reserved;
} EFI_TABLE_HEADER;

typedef struct EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL;
struct EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL {
    EFI_STATUS (*Reset)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL * This, uint8_t ExtendedVerification);
    EFI_STATUS (*OutputString)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL * This, CHAR16 * String);
};

typedef enum {
    EfiResetCold = 0,
    EfiResetWarm = 1,
    EfiResetShutdown = 2,
    EfiResetPlatformSpecific = 3
} EFI_RESET_TYPE;

typedef struct {
    EFI_TABLE_HEADER Hdr;
    void * GetTime;
    void * SetTime;
    void * GetWakeupTime;
    void * SetWakeupTime;
    void * SetVirtualAddressMap;
    void * ConvertPointer;
    void * GetVariable;
    void * GetNextVariableName;
    void * SetVariable;
    void * GetNextHighMonotonicCount;
    void (*ResetSystem)(
        EFI_RESET_TYPE ResetType,
        EFI_STATUS     ResetStatus,
        UINTN          DataSize,
        void *         ResetData);
} EFI_RUNTIME_SERVICES;

typedef struct {
    EFI_TABLE_HEADER Hdr;
    void * RaiseTPL;
    void * RestoreTPL;
    void * AllocatePages;
    void * FreePages;
    void * GetMemoryMap;
    EFI_STATUS (*AllocatePool)(uint32_t PoolType, UINTN Size, void ** Buffer);
    EFI_STATUS (*FreePool)(void * Buffer);
    void * CreateEvent;
    void * SetTimer;
    void * WaitForEvent;
    void * SignalEvent;
    void * CloseEvent;
    void * CheckEvent;
    void * InstallProtocolInterface;
    void * ReinstallProtocolInterface;
    void * UninstallProtocolInterface;
    EFI_STATUS (*HandleProtocol)(EFI_HANDLE Handle, EFI_GUID * Protocol, void ** Interface);
    void * Reserved;
    void * RegisterProtocolNotify;
    void * LocateHandle;
    void * LocateDevicePath;
    void * InstallConfigurationTable;
    void * LoadImage;
    void * StartImage;
    void * Exit;
    void * UnloadImage;
    void * ExitBootServices;
    void * GetNextMonotonicCount;
    EFI_STATUS (*Stall)(UINTN Microseconds);
    EFI_STATUS (*SetWatchdogTimer)(UINTN Timeout, uint64_t WatchdogCode, UINTN DataSize, CHAR16 * WatchdogData);
    void * ConnectController;
    void * DisconnectController;
    void * OpenProtocol;
    void * CloseProtocol;
    void * OpenProtocolInformation;
    void * ProtocolsPerHandle;
    void * LocateHandleBuffer;
    EFI_STATUS (*LocateProtocol)(EFI_GUID * Protocol, void * Registration, void ** Interface);
} EFI_BOOT_SERVICES;

typedef struct {
    EFI_TABLE_HEADER                  Hdr;
    CHAR16 *                          FirmwareVendor;
    uint32_t                          FirmwareRevision;
    uint32_t                          _pad0;
    EFI_HANDLE                        ConsoleInHandle;
    void *                            ConIn;
    EFI_HANDLE                        ConsoleOutHandle;
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL * ConOut;
    EFI_HANDLE                        StandardErrorHandle;
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL * StdErr;
    EFI_RUNTIME_SERVICES *            RuntimeServices;
    EFI_BOOT_SERVICES *               BootServices;
    UINTN                             NumberOfTableEntries;
    void *                            ConfigurationTable;
} EFI_SYSTEM_TABLE;

typedef struct {
    uint32_t           Revision;
    uint32_t           _pad0;
    EFI_HANDLE         ParentHandle;
    EFI_SYSTEM_TABLE * SystemTable;
    EFI_HANDLE         DeviceHandle;
    void *             FilePath;
} EFI_LOADED_IMAGE_PROTOCOL;

typedef struct EFI_FILE_PROTOCOL EFI_FILE_PROTOCOL;
struct EFI_FILE_PROTOCOL {
    uint64_t Revision;
    EFI_STATUS (*Open)(
        EFI_FILE_PROTOCOL *  This,
        EFI_FILE_PROTOCOL ** NewHandle,
        CHAR16 *             FileName,
        uint64_t             OpenMode,
        uint64_t             Attributes);
    EFI_STATUS (*Close)(EFI_FILE_PROTOCOL * This);
    EFI_STATUS (*Delete)(EFI_FILE_PROTOCOL * This);
    EFI_STATUS (*Read)(EFI_FILE_PROTOCOL * This, UINTN * BufferSize, void * Buffer);
    EFI_STATUS (*Write)(EFI_FILE_PROTOCOL * This, UINTN * BufferSize, void * Buffer);
    void * GetPosition;
    void * SetPosition;
    void * GetInfo;
};

typedef struct EFI_SIMPLE_FILE_SYSTEM_PROTOCOL EFI_SIMPLE_FILE_SYSTEM_PROTOCOL;
struct EFI_SIMPLE_FILE_SYSTEM_PROTOCOL {
    uint64_t Revision;
    EFI_STATUS (*OpenVolume)(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL * This, EFI_FILE_PROTOCOL ** Root);
};

typedef struct {
    uint32_t Version;
    uint32_t HorizontalResolution;
    uint32_t VerticalResolution;
    uint32_t PixelFormat;
    uint32_t PixelInformation[4];
    uint32_t PixelsPerScanLine;
} EFI_GRAPHICS_OUTPUT_MODE_INFORMATION;

typedef struct {
    uint32_t                               MaxMode;
    uint32_t                               Mode;
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION * Info;
    UINTN                                  SizeOfInfo;
    EFI_PHYSICAL_ADDRESS                   FrameBufferBase;
    UINTN                                  FrameBufferSize;
} EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE;

typedef struct EFI_GRAPHICS_OUTPUT_PROTOCOL EFI_GRAPHICS_OUTPUT_PROTOCOL;
struct EFI_GRAPHICS_OUTPUT_PROTOCOL {
    void *                              QueryMode;
    void *                              SetMode;
    void *                              Blt;
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE * Mode;
};

typedef struct EFI_ACPI_TABLE_PROTOCOL EFI_ACPI_TABLE_PROTOCOL;
struct EFI_ACPI_TABLE_PROTOCOL {
    EFI_STATUS (*InstallAcpiTable)(
        EFI_ACPI_TABLE_PROTOCOL * This,
        void *                    AcpiTableBuffer,
        UINTN                     AcpiTableBufferSize,
        UINTN *                   TableKey);
    EFI_STATUS (*UninstallAcpiTable)(
        EFI_ACPI_TABLE_PROTOCOL * This,
        UINTN                     TableKey);
};

static EFI_GUID gEfiLoadedImageProtocolGuid = {
    0x5B1B31A1u, 0x9562u, 0x11D2u, { 0x8Eu, 0x3Fu, 0x00u, 0xA0u, 0xC9u, 0x69u, 0x72u, 0x3Bu }
};
static EFI_GUID gEfiSimpleFileSystemProtocolGuid = {
    0x0964E5B22u, 0x6459u, 0x11D2u, { 0x8Eu, 0x39u, 0x00u, 0xA0u, 0xC9u, 0x69u, 0x72u, 0x3Bu }
};
static EFI_GUID gEfiGraphicsOutputProtocolGuid = {
    0x9042A9DEu, 0x23DCu, 0x4A38u, { 0x96u, 0xFBu, 0x7Au, 0xDEu, 0xD0u, 0x80u, 0x51u, 0x6Au }
};
static EFI_GUID gEfiAcpiTableProtocolGuid = {
    0xFFE06BDDu, 0x6107u, 0x46A6u, { 0x7Bu, 0xB2u, 0x5Au, 0x9Cu, 0x7Eu, 0xC5u, 0x27u, 0x5Cu }
};
