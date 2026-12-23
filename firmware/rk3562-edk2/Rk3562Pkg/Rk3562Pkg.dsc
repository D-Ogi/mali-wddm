# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#
# TianoCore EDK II platform DSC for Rockchip RK3562 (DOOGEE U10) Windows 11 ARM64 bring-up.
# Built on ArmVirtPrePiUniCoreRelocatable (AArch64 Linux Image header) for direct U-Boot
# booti/fastboot-boot RAM chainloading or slot B (boot_b) deployment.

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

  DEFINE SECURE_BOOT_ENABLE      = FALSE
  DEFINE NETWORK_ENABLE          = FALSE
  DEFINE NETWORK_IP6_ENABLE      = FALSE
  DEFINE NETWORK_HTTP_BOOT_ENABLE = FALSE
  DEFINE NETWORK_TLS_ENABLE      = FALSE
  DEFINE NETWORK_ISCSI_ENABLE    = FALSE
  DEFINE TTY_TERMINAL            = TRUE
  DEFINE FD_SIZE_IN_MB           = 3
  DEFINE MAGI_ACPI_DIR           = P:/Magi/build/acpi-rk3562

!include MdePkg/MdeLibs.dsc.inc
!include ArmVirtPkg/ArmVirt.dsc.inc

[LibraryClasses.common]
  ArmLib|ArmPkg/Library/ArmLib/ArmBaseLib.inf
  ArmMmuLib|ArmPkg/Library/ArmMmuLib/ArmMmuBaseLib.inf
  ArmGicArchLib|ArmPkg/Library/ArmGicArchLib/ArmGicArchLib.inf
  ArmVirtMemInfoLib|Rk3562Pkg/Library/Rk3562VirtMemInfoLib/Rk3562VirtMemInfoLib.inf
  ArmMonitorLib|ArmPkg/Library/ArmMonitorLib/ArmMonitorLib.inf

  # Non-blocking serial stub during bring-up without hardware UART cable (prevents LSR TXRDY hang).
  PlatformHookLib|MdeModulePkg/Library/BasePlatformHookLibNull/BasePlatformHookLibNull.inf
  PciExpressLib|MdePkg/Library/BasePciExpressLib/BasePciExpressLib.inf
  SerialPortLib|MdePkg/Library/BaseSerialPortLibNull/BaseSerialPortLibNull.inf

  # Virtual RTC (no PL031 on RK3562) and ARMv8 Generic Timer (24 MHz verified in E01b).
  RealTimeClockLib|EmbeddedPkg/Library/TemplateRealTimeClockLib/TemplateRealTimeClockLib.inf
  TimerLib|ArmPkg/Library/ArmArchTimerLib/ArmArchTimerLib.inf

  # BDS / UI / Storage / Non-discoverable MMIO bus helpers.
  CapsuleLib|MdeModulePkg/Library/DxeCapsuleLibNull/DxeCapsuleLibNull.inf
  BootLogoLib|MdeModulePkg/Library/BootLogoLib/BootLogoLib.inf
  PlatformBootManagerLib|ArmPkg/Library/PlatformBootManagerLib/PlatformBootManagerLib.inf
  CustomizedDisplayLib|MdeModulePkg/Library/CustomizedDisplayLib/CustomizedDisplayLib.inf
  FrameBufferBltLib|MdeModulePkg/Library/FrameBufferBltLib/FrameBufferBltLib.inf
  FileExplorerLib|MdeModulePkg/Library/FileExplorerLib/FileExplorerLib.inf
  NonDiscoverableDeviceRegistrationLib|MdeModulePkg/Library/NonDiscoverableDeviceRegistrationLib/NonDiscoverableDeviceRegistrationLib.inf
  TpmMeasurementLib|MdeModulePkg/Library/TpmMeasurementLibNull/TpmMeasurementLibNull.inf
  AuthVariableLib|MdeModulePkg/Library/AuthVariableLibNull/AuthVariableLibNull.inf
  FdtLib|EmbeddedPkg/Library/FdtLib/FdtLib.inf
  PcdLib|MdePkg/Library/DxePcdLib/DxePcdLib.inf

[LibraryClasses.common.SEC]
  PcdLib|MdePkg/Library/BasePcdLibNull/BasePcdLibNull.inf
  BaseMemoryLib|MdePkg/Library/BaseMemoryLib/BaseMemoryLib.inf
  SerialPortLib|MdePkg/Library/BaseSerialPortLibNull/BaseSerialPortLibNull.inf
  DebugLib|MdePkg/Library/BaseDebugLibNull/BaseDebugLibNull.inf

[LibraryClasses.common.DXE_DRIVER]
  ReportStatusCodeLib|MdeModulePkg/Library/DxeReportStatusCodeLib/DxeReportStatusCodeLib.inf
  SecurityManagementLib|MdeModulePkg/Library/DxeSecurityManagementLib/DxeSecurityManagementLib.inf

[LibraryClasses.common.UEFI_DRIVER]
  UefiScsiLib|MdePkg/Library/UefiScsiLib/UefiScsiLib.inf
  UefiUsbLib|MdePkg/Library/UefiUsbLib/UefiUsbLib.inf

[BuildOptions]
  GCC:*_*_*_CC_FLAGS = -fno-jump-tables -Wno-unused-but-set-variable -Wno-unused-const-variable
  CLANGDWARF:*_*_*_CC_FLAGS = -fno-jump-tables -Wno-unused-but-set-variable -Wno-unused-const-variable -Wno-tautological-compare -Wno-deprecated-non-prototype

[PcdsFeatureFlag.common]
  gEfiMdeModulePkgTokenSpaceGuid.PcdConOutGopSupport|TRUE
  gEfiMdeModulePkgTokenSpaceGuid.PcdConOutUgaSupport|FALSE
  gEfiMdeModulePkgTokenSpaceGuid.PcdTurnOffUsbLegacySupport|TRUE
  gEfiMdePkgTokenSpaceGuid.PcdUgaConsumeSupport|FALSE

[PcdsFixedAtBuild.common]
  gArmTokenSpaceGuid.PcdVFPEnabled|1
  gArmPlatformTokenSpaceGuid.PcdCPUCorePrimaryStackSize|0x8000
  gArmPlatformTokenSpaceGuid.PcdSystemMemoryUefiRegionSize|0x04000000
  gEmbeddedTokenSpaceGuid.PcdPrePiCpuIoSize|16

  # RAM-backed UEFI variable store (zero NOR flash dependency).
  gEfiMdeModulePkgTokenSpaceGuid.PcdEmuVariableNvModeEnable|TRUE
  gEfiMdeModulePkgTokenSpaceGuid.PcdMaxVariableSize|0x2000
  gEfiMdeModulePkgTokenSpaceGuid.PcdMaxAuthVariableSize|0x2800
  gEfiMdeModulePkgTokenSpaceGuid.PcdVariableStoreSize|0x40000
  gEfiMdeModulePkgTokenSpaceGuid.PcdMaxVolatileVariableSize|0x20000
  gEfiMdeModulePkgTokenSpaceGuid.PcdFlashNvStorageVariableSize|0x40000
  gEfiMdeModulePkgTokenSpaceGuid.PcdFlashNvStorageFtwWorkingSize|0x40000
  gEfiMdeModulePkgTokenSpaceGuid.PcdFlashNvStorageFtwSpareSize|0x40000

  # GIC-400 (GICv2) measured in E00 M2.
  gArmTokenSpaceGuid.PcdGicDistributorBase|0xFE901000
  gArmTokenSpaceGuid.PcdGicInterruptInterfaceBase|0xFE902000

  # ARMv8 Generic Timer PPI GSIVs (E00 M2, 24 MHz verified in E01b M20).
  gArmTokenSpaceGuid.PcdArmArchTimerSecIntrNum|29
  gArmTokenSpaceGuid.PcdArmArchTimerIntrNum|30
  gArmTokenSpaceGuid.PcdArmArchTimerVirtIntrNum|27
  gArmTokenSpaceGuid.PcdArmArchTimerHypIntrNum|26

  # PSCI 1.1 uses SMC conduit (verified live in E01b M20: PSCI_VER=0x00010001).
  gArmTokenSpaceGuid.PcdMonitorConduitHvc|FALSE

  # DW-APB-UART0 MMIO32 serial console (E00 M6).
  gEfiMdeModulePkgTokenSpaceGuid.PcdSerialUseMmio|TRUE
  gEfiMdeModulePkgTokenSpaceGuid.PcdSerialRegisterBase|0xFF210000
  gEfiMdeModulePkgTokenSpaceGuid.PcdSerialRegisterStride|4
  gEfiMdeModulePkgTokenSpaceGuid.PcdSerialRegisterAccessWidth|32
  gEfiMdeModulePkgTokenSpaceGuid.PcdSerialUseHardwareFlowControl|FALSE
  gEfiMdeModulePkgTokenSpaceGuid.PcdSerialClockRate|24000000
  gEfiMdeModulePkgTokenSpaceGuid.PcdSerialBaudRate|1500000
  gEfiMdePkgTokenSpaceGuid.PcdUartDefaultBaudRate|1500000
  gEfiMdePkgTokenSpaceGuid.PcdDefaultTerminalType|4

  # Boot Manager & Shell defaults.
  gArmTokenSpaceGuid.PcdUefiShellDefaultBootEnable|TRUE
  gEfiMdeModulePkgTokenSpaceGuid.PcdFirmwareVendor|L"Magi (mali-wddm)"
  gEfiMdeModulePkgTokenSpaceGuid.PcdFirmwareVersionString|L"Magi RK3562 EDK II v0.1"
  gEfiMdeModulePkgTokenSpaceGuid.PcdResetOnMemoryTypeInformationChange|FALSE
  gEfiMdeModulePkgTokenSpaceGuid.PcdBootManagerMenuFile|{ 0x21, 0xaa, 0x2c, 0x46, 0x14, 0x76, 0x03, 0x45, 0x83, 0x6e, 0x8a, 0xb6, 0xf4, 0x66, 0x23, 0x31 }
  gEfiMdePkgTokenSpaceGuid.PcdReportStatusCodePropertyMask|0
  gEfiShellPkgTokenSpaceGuid.PcdShellFileOperationSize|0x20000

  # Relax strict DXE NX/W^X and stack guard for initial silicon + Windows bootmgfw.efi bring-up.
  gEfiMdeModulePkgTokenSpaceGuid.PcdDxeNxMemoryProtectionPolicy|0x0
  gEfiMdeModulePkgTokenSpaceGuid.PcdImageProtectionPolicy|0x0
  gEfiMdeModulePkgTokenSpaceGuid.PcdCpuStackGuard|FALSE

  # ACPI OEM identifiers matching firmware/rk3562-edk2/AcpiTables/board_rk3562.json.
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiDefaultOemId|"MAGI  "
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiDefaultOemTableId|0x2055323635334B52
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiDefaultOemRevision|0x00000001

[PcdsPatchableInModule.common]
  gEfiSecurityPkgTokenSpaceGuid.PcdTpmBaseAddress|0x0
  gArmTokenSpaceGuid.PcdSystemMemoryBase|0x00200000
  gArmTokenSpaceGuid.PcdSystemMemorySize|0x08200000
  gUefiOvmfPkgTokenSpaceGuid.PcdDeviceTreeInitialBaseAddress|0x08300000
  gArmTokenSpaceGuid.PcdFdBaseAddress|0x0
  gArmTokenSpaceGuid.PcdFvBaseAddress|0x0

[PcdsDynamicDefault.common]
  gEfiMdePkgTokenSpaceGuid.PcdPlatformBootTimeOut|0
  gEfiMdeModulePkgTokenSpaceGuid.PcdVideoHorizontalResolution|800
  gEfiMdeModulePkgTokenSpaceGuid.PcdVideoVerticalResolution|1280
  gEfiMdeModulePkgTokenSpaceGuid.PcdSetupVideoHorizontalResolution|800
  gEfiMdeModulePkgTokenSpaceGuid.PcdSetupVideoVerticalResolution|1280
  gEfiMdeModulePkgTokenSpaceGuid.PcdConOutRow|0
  gEfiMdeModulePkgTokenSpaceGuid.PcdConOutColumn|0
  gEfiMdeModulePkgTokenSpaceGuid.PcdBootDiscoveryPolicy|2
  gEfiMdeModulePkgTokenSpaceGuid.PcdSmbiosVersion|0x0300
  gEfiMdeModulePkgTokenSpaceGuid.PcdSmbiosDocRev|0x0
  gEfiMdePkgTokenSpaceGuid.PcdPciExpressBaseAddress|0xFFFFFFFFFFFFFFFF

[Components.common]
  # Relocatable AArch64 PrePi (reads live FDT in x0 from stock U-Boot booti/bootm).
  ArmVirtPkg/PrePi/ArmVirtPrePiUniCoreRelocatable.inf {
    <LibraryClasses>
      ExtractGuidedSectionLib|EmbeddedPkg/Library/PrePiExtractGuidedSectionLib/PrePiExtractGuidedSectionLib.inf
      NULL|MdeModulePkg/Library/LzmaCustomDecompressLib/LzmaCustomDecompressLib.inf
      PrePiLib|EmbeddedPkg/Library/PrePiLib/PrePiLib.inf
      HobLib|EmbeddedPkg/Library/PrePiHobLib/PrePiHobLib.inf
      PrePiHobListPointerLib|ArmPlatformPkg/Library/PrePiHobListPointerLib/PrePiHobListPointerLib.inf
      MemoryAllocationLib|EmbeddedPkg/Library/PrePiMemoryAllocationLib/PrePiMemoryAllocationLib.inf
  }

  # Core DXE + Architectural Protocols.
  MdeModulePkg/Core/Dxe/DxeMain.inf {
    <LibraryClasses>
      NULL|MdeModulePkg/Library/DxeCrc32GuidedSectionExtractLib/DxeCrc32GuidedSectionExtractLib.inf
      DevicePathLib|MdePkg/Library/UefiDevicePathLib/UefiDevicePathLib.inf
  }
  MdeModulePkg/Universal/PCD/Dxe/Pcd.inf {
    <LibraryClasses>
      PcdLib|MdePkg/Library/BasePcdLibNull/BasePcdLibNull.inf
  }
  EmbeddedPkg/Drivers/FdtClientDxe/FdtClientDxe.inf
  ArmPkg/Drivers/CpuDxe/CpuDxe.inf
  MdeModulePkg/Core/RuntimeDxe/RuntimeDxe.inf
  MdeModulePkg/Universal/Variable/RuntimeDxe/VariableRuntimeDxe.inf {
    <LibraryClasses>
      NULL|MdeModulePkg/Library/VarCheckUefiLib/VarCheckUefiLib.inf
      BaseMemoryLib|MdePkg/Library/BaseMemoryLib/BaseMemoryLib.inf
  }
  MdeModulePkg/Universal/SecurityStubDxe/SecurityStubDxe.inf
  MdeModulePkg/Universal/CapsuleRuntimeDxe/CapsuleRuntimeDxe.inf
  MdeModulePkg/Universal/MonotonicCounterRuntimeDxe/MonotonicCounterRuntimeDxe.inf
  MdeModulePkg/Universal/ResetSystemRuntimeDxe/ResetSystemRuntimeDxe.inf
  EmbeddedPkg/RealTimeClockRuntimeDxe/RealTimeClockRuntimeDxe.inf
  EmbeddedPkg/MetronomeDxe/MetronomeDxe.inf
  MdeModulePkg/Universal/HiiDatabaseDxe/HiiDatabaseDxe.inf
  MdeModulePkg/Universal/WatchdogTimerDxe/WatchdogTimer.inf
  MdeModulePkg/Universal/ReportStatusCodeRouter/RuntimeDxe/ReportStatusCodeRouterRuntimeDxe.inf
  ArmPkg/Drivers/ArmGic/ArmGicDxe.inf
  ArmPkg/Drivers/TimerDxe/TimerDxe.inf

  # Magi RK3562 Platform Drivers (HighMem + drm-logo GOP + ACPI 6.5 + SDHCI storage + ARMv8.1-8.4 compat).
  Rk3562Pkg/Drivers/Rk3562HighMemDxe/Rk3562HighMemDxe.inf
  Rk3562Pkg/Drivers/FdtDrmLogoGopDxe/FdtDrmLogoGopDxe.inf
  MdeModulePkg/Universal/Acpi/AcpiTableDxe/AcpiTableDxe.inf
  Rk3562Pkg/Drivers/Rk3562AcpiDxe/Rk3562AcpiDxe.inf
  Rk3562Pkg/Drivers/MagiArmv8CompatDxe/MagiArmv8CompatDxe.inf {
    <LibraryClasses>
!ifdef $(MAGI_PORTABLE_DEBUG)
      DebugLib|MdePkg/Library/UefiDebugLibConOut/UefiDebugLibConOut.inf
!else
      DebugLib|Rk3562Pkg/Library/Rk3562FbDebugLib/Rk3562FbDebugLib.inf
!endif
    <BuildOptions>
!ifdef $(MAGI_PORTABLE_DEBUG)
      GCC:RELEASE_*_*_CC_FLAGS = -UMDEPKG_NDEBUG -DMAGI_PORTABLE_DEBUG
      CLANGDWARF:RELEASE_*_*_CC_FLAGS = -UMDEPKG_NDEBUG -DMAGI_PORTABLE_DEBUG
!else
      GCC:RELEASE_*_*_CC_FLAGS = -UMDEPKG_NDEBUG
      CLANGDWARF:RELEASE_*_*_CC_FLAGS = -UMDEPKG_NDEBUG
!endif
    <PcdsFixedAtBuild>
      gEfiMdePkgTokenSpaceGuid.PcdDebugPropertyMask|0x02
      gEfiMdePkgTokenSpaceGuid.PcdDebugPrintErrorLevel|0x80000047
  }
  Rk3562Pkg/Drivers/MagiRamoopsRtDxe/MagiRamoopsRtDxe.inf
  Rk3562Pkg/Drivers/Rk3562DevicesDxe/Rk3562DevicesDxe.inf {
    <LibraryClasses>
      DebugLib|Rk3562Pkg/Library/Rk3562FbDebugLib/Rk3562FbDebugLib.inf
    <BuildOptions>
!ifdef $(MAGI_PORTABLE_DEBUG)
      GCC:RELEASE_*_*_CC_FLAGS = -UMDEPKG_NDEBUG -DMAGI_PORTABLE_DEBUG
      CLANGDWARF:RELEASE_*_*_CC_FLAGS = -UMDEPKG_NDEBUG -DMAGI_PORTABLE_DEBUG
!else
      GCC:RELEASE_*_*_CC_FLAGS = -UMDEPKG_NDEBUG
      CLANGDWARF:RELEASE_*_*_CC_FLAGS = -UMDEPKG_NDEBUG
!endif
    <PcdsFixedAtBuild>
      gEfiMdePkgTokenSpaceGuid.PcdDebugPropertyMask|0x02
      gEfiMdePkgTokenSpaceGuid.PcdDebugPrintErrorLevel|0x80000047
  }

  # Console (GraphicsConsole on 800x1280 MIPI-DSI + Serial UART0).
  MdeModulePkg/Universal/Console/ConPlatformDxe/ConPlatformDxe.inf
  MdeModulePkg/Universal/Console/ConSplitterDxe/ConSplitterDxe.inf
  MdeModulePkg/Universal/Console/GraphicsConsoleDxe/GraphicsConsoleDxe.inf
  MdeModulePkg/Universal/Console/TerminalDxe/TerminalDxe.inf
  MdeModulePkg/Universal/SerialDxe/SerialDxe.inf

  # Non-discoverable MMIO storage/USB + GPT/FAT32 + RamDisk.
  MdeModulePkg/Bus/Pci/NonDiscoverablePciDeviceDxe/NonDiscoverablePciDeviceDxe.inf {
    <LibraryClasses>
      DebugLib|Rk3562Pkg/Library/Rk3562FbDebugLib/Rk3562FbDebugLib.inf
    <BuildOptions>
!ifdef $(MAGI_PORTABLE_DEBUG)
      GCC:RELEASE_*_*_CC_FLAGS = -UMDEPKG_NDEBUG -DMAGI_PORTABLE_DEBUG
      CLANGDWARF:RELEASE_*_*_CC_FLAGS = -UMDEPKG_NDEBUG -DMAGI_PORTABLE_DEBUG
!else
      GCC:RELEASE_*_*_CC_FLAGS = -UMDEPKG_NDEBUG
      CLANGDWARF:RELEASE_*_*_CC_FLAGS = -UMDEPKG_NDEBUG
!endif
    <PcdsFixedAtBuild>
      gEfiMdePkgTokenSpaceGuid.PcdDebugPropertyMask|0x02
      gEfiMdePkgTokenSpaceGuid.PcdDebugPrintErrorLevel|0x80000047
  }
  MdeModulePkg/Bus/Pci/SdMmcPciHcDxe/SdMmcPciHcDxe.inf {
    <LibraryClasses>
      DebugLib|Rk3562Pkg/Library/Rk3562FbDebugLib/Rk3562FbDebugLib.inf
    <BuildOptions>
!ifdef $(MAGI_PORTABLE_DEBUG)
      GCC:RELEASE_*_*_CC_FLAGS = -UMDEPKG_NDEBUG -DMAGI_PORTABLE_DEBUG
      CLANGDWARF:RELEASE_*_*_CC_FLAGS = -UMDEPKG_NDEBUG -DMAGI_PORTABLE_DEBUG
!else
      GCC:RELEASE_*_*_CC_FLAGS = -UMDEPKG_NDEBUG
      CLANGDWARF:RELEASE_*_*_CC_FLAGS = -UMDEPKG_NDEBUG
!endif
    <PcdsFixedAtBuild>
      gEfiMdePkgTokenSpaceGuid.PcdDebugPropertyMask|0x02
      gEfiMdePkgTokenSpaceGuid.PcdDebugPrintErrorLevel|0x80000047
  }
  MdeModulePkg/Bus/Sd/EmmcDxe/EmmcDxe.inf {
    <LibraryClasses>
      DebugLib|Rk3562Pkg/Library/Rk3562FbDebugLib/Rk3562FbDebugLib.inf
    <BuildOptions>
!ifdef $(MAGI_PORTABLE_DEBUG)
      GCC:RELEASE_*_*_CC_FLAGS = -UMDEPKG_NDEBUG -DMAGI_PORTABLE_DEBUG
      CLANGDWARF:RELEASE_*_*_CC_FLAGS = -UMDEPKG_NDEBUG -DMAGI_PORTABLE_DEBUG
!else
      GCC:RELEASE_*_*_CC_FLAGS = -UMDEPKG_NDEBUG
      CLANGDWARF:RELEASE_*_*_CC_FLAGS = -UMDEPKG_NDEBUG
!endif
    <PcdsFixedAtBuild>
      gEfiMdePkgTokenSpaceGuid.PcdDebugPropertyMask|0x02
      gEfiMdePkgTokenSpaceGuid.PcdDebugPrintErrorLevel|0x80000047
  }
  MdeModulePkg/Bus/Sd/SdDxe/SdDxe.inf
  MdeModulePkg/Bus/Pci/XhciDxe/XhciDxe.inf
  MdeModulePkg/Bus/Usb/UsbBusDxe/UsbBusDxe.inf
  MdeModulePkg/Bus/Usb/UsbKbDxe/UsbKbDxe.inf
  MdeModulePkg/Bus/Usb/UsbMassStorageDxe/UsbMassStorageDxe.inf
  MdeModulePkg/Universal/Disk/DiskIoDxe/DiskIoDxe.inf
  MdeModulePkg/Universal/Disk/PartitionDxe/PartitionDxe.inf
  MdeModulePkg/Universal/Disk/UnicodeCollation/EnglishDxe/EnglishDxe.inf
  FatPkg/EnhancedFatDxe/Fat.inf
  MdeModulePkg/Universal/Disk/RamDiskDxe/RamDiskDxe.inf

  # BDS + Boot Manager UI + UEFI Shell + TianoCore Logo.
  MdeModulePkg/Universal/DevicePathDxe/DevicePathDxe.inf {
    <LibraryClasses>
      DevicePathLib|MdePkg/Library/UefiDevicePathLib/UefiDevicePathLib.inf
      PcdLib|MdePkg/Library/BasePcdLibNull/BasePcdLibNull.inf
  }
  MdeModulePkg/Universal/DisplayEngineDxe/DisplayEngineDxe.inf
  MdeModulePkg/Universal/SetupBrowserDxe/SetupBrowserDxe.inf
  MdeModulePkg/Universal/DriverHealthManagerDxe/DriverHealthManagerDxe.inf
  MdeModulePkg/Universal/BootManagerPolicyDxe/BootManagerPolicyDxe.inf
  MdeModulePkg/Universal/BdsDxe/BdsDxe.inf
  MdeModulePkg/Logo/LogoDxe.inf
  Rk3562Pkg/Applications/MagiChainBootApp/MagiChainBootApp.inf
  MdeModulePkg/Application/UiApp/UiApp.inf {
    <LibraryClasses>
      NULL|MdeModulePkg/Library/DeviceManagerUiLib/DeviceManagerUiLib.inf
      NULL|MdeModulePkg/Library/BootManagerUiLib/BootManagerUiLib.inf
      NULL|MdeModulePkg/Library/BootMaintenanceManagerUiLib/BootMaintenanceManagerUiLib.inf
  }
  ShellPkg/Application/Shell/Shell.inf {
    <LibraryClasses>
      ShellCommandLib|ShellPkg/Library/UefiShellCommandLib/UefiShellCommandLib.inf
      NULL|ShellPkg/Library/UefiShellLevel2CommandsLib/UefiShellLevel2CommandsLib.inf
      NULL|ShellPkg/Library/UefiShellLevel1CommandsLib/UefiShellLevel1CommandsLib.inf
      NULL|ShellPkg/Library/UefiShellLevel3CommandsLib/UefiShellLevel3CommandsLib.inf
      NULL|ShellPkg/Library/UefiShellDriver1CommandsLib/UefiShellDriver1CommandsLib.inf
      NULL|ShellPkg/Library/UefiShellDebug1CommandsLib/UefiShellDebug1CommandsLib.inf
      NULL|ShellPkg/Library/UefiShellInstall1CommandsLib/UefiShellInstall1CommandsLib.inf
      HandleParsingLib|ShellPkg/Library/UefiHandleParsingLib/UefiHandleParsingLib.inf
      BcfgCommandLib|ShellPkg/Library/UefiShellBcfgCommandLib/UefiShellBcfgCommandLib.inf
    <PcdsFixedAtBuild>
      gEfiMdePkgTokenSpaceGuid.PcdDebugPropertyMask|0xFF
      gEfiShellPkgTokenSpaceGuid.PcdShellLibAutoInitialize|FALSE
      gEfiMdePkgTokenSpaceGuid.PcdUefiLibMaxPrintBufferSize|8000
  }
