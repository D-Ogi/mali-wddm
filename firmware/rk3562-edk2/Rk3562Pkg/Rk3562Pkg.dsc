# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#
# TianoCore EDK II platform DSC for Rockchip RK3562 (DOOGEE U10) Windows 11 ARM64 bring-up.
# Designed for U-Boot booti chainload (slot B boot_b) with ACPI 6.5 + UEFI GOP handoff.

[Defines]
  PLATFORM_NAME                  = Rk3562Pkg
  PLATFORM_GUID                  = 4B2F9A10-3562-4C8E-B712-4D414749524B
  PLATFORM_VERSION               = 0.1
  DSC_SPECIFICATION              = 0x0001001B
  OUTPUT_DIRECTORY               = Build/Rk3562Pkg
  SUPPORTED_ARCHITECTURES        = AARCH64
  BUILD_TARGETS                  = DEBUG|RELEASE
  SKUID_IDENTIFIER               = DEFAULT
  FLASH_DEFINITION               = Rk3562Pkg/Rk3562Pkg.fdf

[LibraryClasses.common]
  ArmLib|ArmPkg/Library/ArmLib/ArmBaseLib.inf
  ArmMmuLib|ArmPkg/Library/ArmMmuLib/ArmMmuBaseLib.inf
  ArmPlatformLib|Rk3562Pkg/Library/Rk3562Lib/Rk3562Lib.inf
  BaseLib|MdePkg/Library/BaseLib/BaseLib.inf
  BaseMemoryLib|MdePkg/Library/BaseMemoryLib/BaseMemoryLib.inf
  CacheMaintenanceLib|ArmPkg/Library/ArmCacheMaintenanceLib/ArmCacheMaintenanceLib.inf
  DebugLib|MdePkg/Library/BaseDebugLibSerialPort/BaseDebugLibSerialPort.inf
  FdtLib|EmbeddedPkg/Library/FdtLib/FdtLib.inf
  IoLib|MdePkg/Library/BaseIoLibIntrinsic/BaseIoLibIntrinsic.inf
  MemoryAllocationLib|MdeModulePkg/Library/DxeCoreMemoryAllocationLib/DxeCoreMemoryAllocationLib.inf
  PcdLib|MdePkg/Library/BasePcdLibNull/BasePcdLibNull.inf
  PrintLib|MdePkg/Library/BasePrintLib/BasePrintLib.inf
  SerialPortLib|MdeModulePkg/Library/BaseSerialPortLib16550/BaseSerialPortLib16550.inf
  UefiBootServicesTableLib|MdePkg/Library/UefiBootServicesTableLib/UefiBootServicesTableLib.inf
  UefiDriverEntryPoint|MdePkg/Library/UefiDriverEntryPoint/UefiDriverEntryPoint.inf
  UefiLib|MdePkg/Library/UefiLib/UefiLib.inf
  UefiRuntimeServicesTableLib|MdePkg/Library/UefiRuntimeServicesTableLib/UefiRuntimeServicesTableLib.inf

[PcdsFixedAtBuild.common]
  gEfiMdePkgTokenSpaceGuid.PcdMaximumUnicodeStringLength|1000000
  gEfiMdePkgTokenSpaceGuid.PcdMaximumAsciiStringLength|1000000
  gEfiMdePkgTokenSpaceGuid.PcdDefaultTerminalType|4

  # 4 GB RAM base (E01a: 3995580 kB total RAM; ATF BL31 at 0x00040000, OP-TEE at 0x08400000).
  gArmTokenSpaceGuid.PcdSystemMemoryBase|0x00000000
  gArmTokenSpaceGuid.PcdSystemMemorySize|0xFC000000

  # UEFI FD load address in DRAM (safely above OP-TEE 0x08400000..0x0A400000).
  gArmTokenSpaceGuid.PcdFdBaseAddress|0x10000000
  gArmTokenSpaceGuid.PcdFdSize|0x00400000

  # GIC-400 (GICv2) measured in E00 M2.
  gArmTokenSpaceGuid.PcdGicDistributorBase|0xFE901000
  gArmTokenSpaceGuid.PcdGicInterruptInterfaceBase|0xFE902000

  # ARMv8 Generic Timer PPI GSIVs (E00 M2).
  gArmTokenSpaceGuid.PcdArmArchTimerSecIntrNum|29
  gArmTokenSpaceGuid.PcdArmArchTimerIntrNum|30
  gArmTokenSpaceGuid.PcdArmArchTimerVirtIntrNum|27
  gArmTokenSpaceGuid.PcdArmArchTimerHypIntrNum|26

  # PSCI 1.0 uses SMC conduit (E00 M2, ATF BL31).
  gArmTokenSpaceGuid.PcdMonitorConduitHvc|FALSE

  # DW-APB-UART0 MMIO32 serial console (E00 M6).
  gEfiMdeModulePkgTokenSpaceGuid.PcdSerialUseMmio|TRUE
  gEfiMdeModulePkgTokenSpaceGuid.PcdSerialRegisterBase|0xFF210000
  gEfiMdeModulePkgTokenSpaceGuid.PcdSerialRegisterStride|4
  gEfiMdeModulePkgTokenSpaceGuid.PcdSerialClockRate|24000000
  gEfiMdeModulePkgTokenSpaceGuid.PcdSerialBaudRate|1500000

  # ACPI OEM identifiers matching firmware/rk3562-edk2/AcpiTables/board_rk3562.json.
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiDefaultOemId|"MAGI  "
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiDefaultOemTableId|0x2055323635334B52
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiDefaultOemRevision|0x00000001

[Components.common]
  # Core ARM64 SEC/PEI/DXE scaffolding (from upstream EDK II).
  ArmPlatformPkg/PrePi/PeiUniCore.inf
  MdeModulePkg/Core/Dxe/DxeMain.inf
  ArmPkg/Drivers/CpuDxe/CpuDxe.inf
  ArmPkg/Drivers/ArmGic/ArmGicDxe.inf
  ArmPkg/Drivers/TimerDxe/TimerDxe.inf
  MdeModulePkg/Universal/Acpi/AcpiTableDxe/AcpiTableDxe.inf
  MdeModulePkg/Universal/BdsDxe/BdsDxe.inf
  MdeModulePkg/Universal/Disk/DiskIoDxe/DiskIoDxe.inf
  MdeModulePkg/Universal/Disk/PartitionDxe/PartitionDxe.inf
  FatPkg/EnhancedFatDxe/Fat.inf

  # Magi RK3562 platform drivers.
  Rk3562Pkg/Drivers/FdtDrmLogoGopDxe/FdtDrmLogoGopDxe.inf
  Rk3562Pkg/Drivers/Rk3562AcpiDxe/Rk3562AcpiDxe.inf
