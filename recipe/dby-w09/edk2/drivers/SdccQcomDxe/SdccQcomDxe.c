/* SPDX-License-Identifier: GPL-2.0-only */

#include <Uefi.h>
#include <Pi/PiDxeCis.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/NonDiscoverableDeviceRegistrationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiLib.h>

#include <Protocol/EFIClock.h>
#include <Protocol/SdMmcOverride.h>

#include "QcomRpmhVreg.h"

STATIC CONST CHAR8  * CONST  mSdRails[] = { "ldoc9", "ldoc6" };

#define SDCC2_HC_BASE  0x0000000008804000ULL
#define SDCC2_HC_SIZE  0x0000000000001000ULL

#define TLMM_NORTH_BASE  0x000000000F900000ULL
#define SDCC2_PINGROUP   0x00000000000B7000ULL

#define SDCC2_PINGROUP_VALUE  ((7U << 6) | (7U << 3) | (7U << 0) | (3U << 11) | (3U << 9))
#define SDCC2_PINGROUP_MASK   0x0000FFFFU

#define SDCC2_IDLE_CLOCK_HZ  19200000ULL

/* SD 识别阶段时钟上限 400 kHz */
#define SDCC2_INIT_CLOCK_HZ  400000ULL

#define SDCC2_MAX_CLOCK_HZ   202000000ULL

#define SDCC2_MAX_CLOCK_MHZ  (SDCC2_MAX_CLOCK_HZ / 1000000)

#define SDCC5_MCI_VERSION        0x0318
#define SDCC5_DLL_CONFIG         0x0200
#define SDCC5_VENDOR_SPEC        0x020C
#define SDCC5_VENDOR_SPEC_CAPS0  0x021C
#define SDCC5_VENDOR_SPEC_POR    0xA9C

#define SDCC5_DLL_RST  BIT30
#define SDCC5_DLL_PDN  BIT29

#define SDCC5_CAPABILITIES  0x0040
#define SDCC5_CAN_VDD_300   BIT25
#define SDCC5_CAN_DO_8BIT   BIT18

#define SDCC_CAP_SLOT_TYPE_MASK  (3ULL << 30)
#define SDCC_CAP_SLOT_EMBEDDED   (1ULL << 30)
#define SDCC_CAP_VOLTAGE_30      (1ULL << 25)
#define SDCC_CAP_VOLTAGE_18      (1ULL << 26)
#define SDCC_CAP_SDR50           (1ULL << 32)
#define SDCC_CAP_SDR104          (1ULL << 33)
#define SDCC_CAP_DDR50           (1ULL << 34)
#define SDCC_CAP_HS400           (1ULL << 63)
#define SDCC_CAP_SYSBUS64_V4     (1ULL << 27)
#define SDCC_CAP_SYSBUS64_V3     (1ULL << 28)

typedef struct {
  EFI_CLOCK_PROTOCOL        *Clock;
  UINTN                     AhbClockId;
  UINTN                     AppsClockId;
  EFI_HANDLE                ControllerHandle;
  EDKII_SD_MMC_OVERRIDE     Override;
} SDCC_QCOM_PRIVATE;

STATIC SDCC_QCOM_PRIVATE  *mPrivate;

STATIC BOOLEAN  mRailsOn;

#define SDHCI_POWER_CONTROL  0x0029U
#define SDHCI_POWER_300      0x000DU

#define SDHCI_CLOCK_CONTROL  0x002CU

STATIC
EFI_STATUS
SdccQcomMapMmioWindow (
  IN EFI_PHYSICAL_ADDRESS  Base,
  IN UINT64                Length
  )
{
  EFI_STATUS                       Status;
  EFI_GCD_MEMORY_SPACE_DESCRIPTOR  Descriptor;

  Status = gDS->GetMemorySpaceDescriptor (Base, &Descriptor);
  if (!EFI_ERROR (Status) && (Descriptor.GcdMemoryType == EfiGcdMemoryTypeMemoryMappedIo)) {
    if ((Descriptor.Attributes & (EFI_MEMORY_UC | EFI_MEMORY_WC)) != 0) {
      return EFI_SUCCESS;
    }

    return gDS->SetMemorySpaceAttributes (Base, Length, EFI_MEMORY_UC);
  }

  Status = gDS->AddMemorySpace (EfiGcdMemoryTypeMemoryMappedIo, Base, Length, EFI_MEMORY_UC);
  if (EFI_ERROR (Status) && (Status != EFI_ALREADY_STARTED)) {
    DEBUG ((
      DEBUG_ERROR,
      "SdccQcom: AddMemorySpace 0x%lx + 0x%lx failed: %r\n",
      (UINT64)Base,
      Length,
      Status
      ));
    return Status;
  }

  return gDS->SetMemorySpaceAttributes (Base, Length, EFI_MEMORY_UC);
}

STATIC
EFI_STATUS
SdccQcomPowerOn (
  IN OUT SDCC_QCOM_PRIVATE  *Private
  )
{
  EFI_STATUS  Status;
  UINT32      ResultHz;

  Status = Private->Clock->GetClockID (Private->Clock, "gcc_sdcc2_ahb_clk", &Private->AhbClockId);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "SdccQcom: clock gcc_sdcc2_ahb_clk not found: %r\n", Status));
    return Status;
  }

  Status = Private->Clock->EnableClock (Private->Clock, Private->AhbClockId);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "SdccQcom: enabling gcc_sdcc2_ahb_clk failed: %r\n", Status));
    return Status;
  }

  Status = Private->Clock->GetClockID (Private->Clock, "gcc_sdcc2_apps_clk", &Private->AppsClockId);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "SdccQcom: clock gcc_sdcc2_apps_clk not found: %r\n", Status));
    return Status;
  }

  ResultHz = 0;
  Status   = Private->Clock->SetClockFreqHz (
                                 Private->Clock,
                                 Private->AppsClockId,
                                 (UINT32)SDCC2_IDLE_CLOCK_HZ,
                                 EFI_CLOCK_FREQUENCY_HZ_CLOSEST,
                                 &ResultHz
                                 );
  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_ERROR,
      "SdccQcom: setting gcc_sdcc2_apps_clk to %lu Hz failed: %r\n",
      SDCC2_IDLE_CLOCK_HZ,
      Status
      ));
    return Status;
  }

  if (ResultHz != SDCC2_IDLE_CLOCK_HZ) {
    DEBUG ((
      DEBUG_WARN,
      "SdccQcom: gcc_sdcc2_apps_clk runs at %u Hz, asked for %lu Hz\n",
      ResultHz,
      SDCC2_IDLE_CLOCK_HZ
      ));
  }

  Status = Private->Clock->EnableClock (Private->Clock, Private->AppsClockId);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "SdccQcom: enabling gcc_sdcc2_apps_clk failed: %r\n", Status));
    return Status;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
SdccQcomSetClock (
  IN UINT64  FrequencyHz
  )
{
  EFI_STATUS  Status;
  UINT32      ResultHz;

  ResultHz = 0;
  Status   = mPrivate->Clock->SetClockFreqHz (
                                      mPrivate->Clock,
                                      mPrivate->AppsClockId,
                                      (UINT32)FrequencyHz,
                                      EFI_CLOCK_FREQUENCY_HZ_CLOSEST,
                                      &ResultHz
                                      );
  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_ERROR,
      "SdccQcom: setting gcc_sdcc2_apps_clk to %lu Hz failed: %r\n",
      FrequencyHz,
      Status
      ));
    return Status;
  }

  if (ResultHz != FrequencyHz) {
    DEBUG ((
      DEBUG_WARN,
      "SdccQcom: gcc_sdcc2_apps_clk runs at %u Hz, asked for %lu Hz\n",
      ResultHz,
      FrequencyHz
      ));
  }

  return EFI_SUCCESS;
}

STATIC
VOID
SdccQcomConfigurePins (
  VOID
  )
{
  UINT32  Value;

  Value  = MmioRead32 ((UINTN)(TLMM_NORTH_BASE + SDCC2_PINGROUP));
  Value &= ~SDCC2_PINGROUP_MASK;
  Value |= SDCC2_PINGROUP_VALUE;
  MmioWrite32 ((UINTN)(TLMM_NORTH_BASE + SDCC2_PINGROUP), Value);

  DEBUG ((DEBUG_INFO, "SdccQcom: SDC2 pads set to 0x%08x\n", Value));
}

STATIC
VOID
SdccQcomInitVendorRegisters (
  VOID
  )
{
  UINT32  Version;
  UINT32  Minor;
  UINT32  Major;
  UINT32  Caps;

  MmioWrite32 ((UINTN)(SDCC2_HC_BASE + SDCC5_VENDOR_SPEC), SDCC5_VENDOR_SPEC_POR);

  Version = MmioRead32 ((UINTN)(SDCC2_HC_BASE + SDCC5_MCI_VERSION));
  Major   = (Version >> 28) & 0xF;
  Minor   = Version & 0xFF;
  if ((Major >= 1) && (Minor != 0x11) && (Minor != 0x12)) {
    Caps  = MmioRead32 ((UINTN)(SDCC2_HC_BASE + SDCC5_CAPABILITIES));
    Caps |= SDCC5_CAN_VDD_300 | SDCC5_CAN_DO_8BIT;
    MmioWrite32 ((UINTN)(SDCC2_HC_BASE + SDCC5_VENDOR_SPEC_CAPS0), Caps);
  }

  MmioOr32 ((UINTN)(SDCC2_HC_BASE + SDCC5_DLL_CONFIG), SDCC5_DLL_RST);
  MmioOr32 ((UINTN)(SDCC2_HC_BASE + SDCC5_DLL_CONFIG), SDCC5_DLL_PDN);

  DEBUG ((
    DEBUG_INFO,
    "SdccQcom: core version 0x%08x (major %u minor 0x%02x), vendor registers set\n",
    Version,
    Major,
    Minor
    ));
}

STATIC
EFI_STATUS
SdccQcomEnsureRails (
  VOID
  )
{
  EFI_STATUS  Status;

  if (mRailsOn) {
    return EFI_SUCCESS;
  }

  Status = QcomRpmhSetEnable (mSdRails, ARRAY_SIZE (mSdRails), TRUE);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "SdccQcom: enabling the SD rails failed: %r\n", Status));
    return Status;
  }

  mRailsOn = TRUE;

  /* RPMh 电源轨请求后等待 10 ms 建立时间，再访问控制器 */
  gBS->Stall (10000);

  DEBUG ((DEBUG_INFO, "SdccQcom: ldoc9 and ldoc6 enabled through RPMh\n"));
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
SdccQcomCapability (
  IN      EFI_HANDLE  ControllerHandle,
  IN      UINT8       Slot,
  IN OUT  VOID        *SdMmcHcSlotCapability,
  IN OUT  UINT32      *BaseClkFreq
  )
{
  UINT64  Capability;

  if (ControllerHandle != mPrivate->ControllerHandle) {
    return EFI_SUCCESS;
  }

  if (SdMmcHcSlotCapability == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (Slot != 0) {
    return EFI_NOT_FOUND;
  }

  Capability  = ReadUnaligned64 (SdMmcHcSlotCapability);
  Capability &= ~(SDCC_CAP_SLOT_TYPE_MASK | SDCC_CAP_SDR50 | SDCC_CAP_SDR104 |
                  SDCC_CAP_DDR50 | SDCC_CAP_HS400);
  Capability |= SDCC_CAP_SLOT_EMBEDDED;
  Capability &= ~SDCC_CAP_VOLTAGE_18;
  Capability |= SDCC_CAP_VOLTAGE_30;
  Capability &= ~(SDCC_CAP_SYSBUS64_V3 | SDCC_CAP_SYSBUS64_V4);
  WriteUnaligned64 (SdMmcHcSlotCapability, Capability);

  *BaseClkFreq = SDCC2_MAX_CLOCK_MHZ;

  DEBUG ((
    DEBUG_INFO,
    "SdccQcom: capability 0x%016lx, base clock %u MHz\n",
    Capability,
    *BaseClkFreq
    ));

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
SdccQcomNotifyPhase (
  IN      EFI_HANDLE                ControllerHandle,
  IN      UINT8                     Slot,
  IN      EDKII_SD_MMC_PHASE_TYPE   PhaseType,
  IN OUT  VOID                      *PhaseData
  )
{
  EDKII_SD_MMC_CLOCK_SETTING  *ClockSetting;
  EFI_STATUS                  Status;

  if (ControllerHandle != mPrivate->ControllerHandle) {
    return EFI_SUCCESS;
  }

  if (Slot != 0) {
    return EFI_NOT_FOUND;
  }

  switch (PhaseType) {
    case EdkiiSdMmcResetPre:
      MmioWrite8 ((UINTN)(SDCC2_HC_BASE + SDHCI_POWER_CONTROL), SDHCI_POWER_300);
      Status = SdccQcomSetClock (SDCC2_INIT_CLOCK_HZ);
      if (EFI_ERROR (Status)) {
        return Status;
      }

      DEBUG ((
        DEBUG_INFO,
        "SdccQcom: bus power 0x%02x, clock control 0x%04x before reset\n",
        MmioRead8 ((UINTN)(SDCC2_HC_BASE + SDHCI_POWER_CONTROL)),
        MmioRead16 ((UINTN)(SDCC2_HC_BASE + SDHCI_CLOCK_CONTROL))
        ));
      return EFI_SUCCESS;

    case EdkiiSdMmcInitHostPre:
      Status = SdccQcomEnsureRails ();
      if (EFI_ERROR (Status)) {
        return Status;
      }

      SdccQcomInitVendorRegisters ();
      return EFI_SUCCESS;

    case EdkiiSdMmcSetClockPre:
      if (PhaseData == NULL) {
        return EFI_INVALID_PARAMETER;
      }

      ClockSetting = (EDKII_SD_MMC_CLOCK_SETTING *)PhaseData;
      Status       = SdccQcomSetClock (ClockSetting->ClockFreq);
      if (EFI_ERROR (Status)) {
        return Status;
      }

      /* PlatformClock 通知 SDMMC 主机驱动平台接管时钟配置 */
      ClockSetting->PlatformClock = TRUE;
      return EFI_SUCCESS;

    default:
      return EFI_SUCCESS;
  }
}

EFI_STATUS
EFIAPI
SdccQcomEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;

  mPrivate = AllocateZeroPool (sizeof (*mPrivate));
  if (mPrivate == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = gBS->LocateProtocol (&gEfiClockProtocolGuid, NULL, (VOID **)&mPrivate->Clock);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "SdccQcom: EFI_CLOCK_PROTOCOL not found: %r\n", Status));
    return Status;
  }

  Status = SdccQcomPowerOn (mPrivate);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  SdccQcomConfigurePins ();

  Status = SdccQcomMapMmioWindow (SDCC2_HC_BASE, SDCC2_HC_SIZE);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  DEBUG ((
    DEBUG_INFO,
    "SdccQcom: leaving XBL registers: power 0x%02x, clock 0x%04x\n",
    MmioRead8 ((UINTN)(SDCC2_HC_BASE + SDHCI_POWER_CONTROL)),
    MmioRead16 ((UINTN)(SDCC2_HC_BASE + SDHCI_CLOCK_CONTROL))
    ));

  mPrivate->Override.Version     = EDKII_SD_MMC_OVERRIDE_PROTOCOL_VERSION;
  mPrivate->Override.Capability  = SdccQcomCapability;
  mPrivate->Override.NotifyPhase = SdccQcomNotifyPhase;

  Status = gBS->InstallProtocolInterface (
                  &ImageHandle,
                  &gEdkiiSdMmcOverrideProtocolGuid,
                  EFI_NATIVE_INTERFACE,
                  &mPrivate->Override
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "SdccQcom: installing the override protocol failed: %r\n", Status));
    return Status;
  }

  Status = RegisterNonDiscoverableMmioDevice (
             NonDiscoverableDeviceTypeSdhci,
             NonDiscoverableDeviceDmaTypeNonCoherent,
             NULL,
             &mPrivate->ControllerHandle,
             1,
             (UINTN)SDCC2_HC_BASE,
             (UINTN)SDCC2_HC_SIZE
             );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "SdccQcom: registering the controller failed: %r\n", Status));
    return Status;
  }

  DEBUG ((
    DEBUG_INFO,
    "SdccQcom: controller at 0x%lx ready (handle 0x%lx)\n",
    SDCC2_HC_BASE,
    (UINT64)(UINTN)mPrivate->ControllerHandle
    ));

  return EFI_SUCCESS;
}
