/* SPDX-License-Identifier: GPL-2.0-only */

#include <Uefi.h>
#include <Pi/PiDxeCis.h>

#include <Library/ArmLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiLib.h>

#include <Protocol/Cpu.h>
#include <Protocol/DevicePath.h>
#include <Protocol/EFIClock.h>
#include <Protocol/UfsHostController.h>
#include <Protocol/UfsHostControllerPlatform.h>

#include "UfsQcomControl.h"
#include "UfsQcomPhy.h"

EFI_GUID  gUfsQcomControlProtocolGuid = UFS_QCOM_CONTROL_PROTOCOL_GUID;

#define UFS_QCOM_SIGNATURE  SIGNATURE_32 ('U', 'F', 'S', 'Q')

#define UFS_HC_BASE   0x0000000001D84000ULL
#define UFS_HC_SIZE   0x0000000000003000ULL
#define UFS_PHY_BASE  0x0000000001D87000ULL
#define UFS_PHY_SIZE  0x0000000000001000ULL

#define UFS_REF_CLOCK_HZ  19200000

#define UFS_HC_CFG1_OFFSET        0x00DC
#define UFS_HC_CFG1_DEV_REF_CLK   BIT26
#define UFS_HC_CFG1_QUNIPRO_SEL   BIT0
#define UFS_HC_ENABLE_OFFSET      0x0034
#define UFS_HC_HCE_EN             BIT0
#define UFS_HC_SYS1CLK_1US_OFFSET 0x00C0
#define UFS_HC_IS_OFFSET          0x0020
#define UFS_HC_STATUS_OFFSET      0x0030

#define UFS_HC_HCS_UCRDY          BIT3
#define UFS_HC_HCS_DP             BIT0

#define UFS_UIC_DME_LINK_STARTUP  0x16

#define UFS_HC_UIC_CMD_OFFSET    0x0090
#define UFS_HC_UIC_ARG1_OFFSET   0x0094
#define UFS_HC_UIC_ARG2_OFFSET   0x0098
#define UFS_HC_UIC_ARG3_OFFSET   0x009C
#define UFS_HC_IS_UCCS           BIT10
#define UFS_UIC_POLL_STEP_US     100
#define UFS_UIC_POLL_MAX_COUNT   30000

#define UFS_HC_IS_UPMS            BIT4
#define UFS_HC_HCS_UPMCRS_SHIFT   8
#define UFS_HC_HCS_UPMCRS_MASK    0x7

#define UFS_HC_UECPA_OFFSET       0x0038
#define UFS_HC_UECDL_OFFSET       0x003C
#define UFS_HC_UECDME_OFFSET      0x0048

#define UFS_UIC_DME_GET       0x01
#define UFS_UIC_DME_SET       0x02
#define UFS_UIC_DME_PEER_GET  0x03
#define UFS_UIC_DME_PEER_SET  0x04

#define UFS_PA_ACTIVETXDATALANES    0x1560
#define UFS_PA_CONNECTEDTXDATALANES 0x1561
#define UFS_PA_TXGEAR               0x1568
#define UFS_PA_TXTERMINATION        0x1569
#define UFS_PA_HSSERIES             0x156A
#define UFS_PA_PWRMODE              0x1571
#define UFS_PA_ACTIVERXDATALANES    0x1580
#define UFS_PA_CONNECTEDRXDATALANES 0x1581
#define UFS_PA_RXGEAR               0x1583
#define UFS_PA_RXTERMINATION        0x1584
#define UFS_PA_MAXRXHSGEAR          0x1587
#define UFS_PA_TXHSADAPTTYPE        0x15D4

#define UFS_PA_TACTIVATE            0x15A8
#define UFS_PA_GRANULARITY          0x15AA
#define UFS_PA_GRANULARITY_MAX      6

#define UFS_PA_PWRMODEUSERDATA0     0x15B0
#define UFS_PA_PWRMODEUSERDATA1     0x15B1
#define UFS_PA_PWRMODEUSERDATA2     0x15B2
#define UFS_PA_PWRMODEUSERDATA3     0x15B3
#define UFS_PA_PWRMODEUSERDATA4     0x15B4
#define UFS_PA_PWRMODEUSERDATA5     0x15B5
#define UFS_DME_LOCALFC0TIMEOUT     0xD041
#define UFS_DME_LOCALTC0TIMEOUT     0xD042
#define UFS_DME_LOCALAFC0TIMEOUT    0xD043

#define UFS_PA_HS_MODE_A  1
#define UFS_PA_HS_MODE_B  2

#define UFS_PA_FAST_MODE  1

#define UFS_PA_NO_ADAPT       0x03
#define UFS_PA_INITIAL_ADAPT  0x01

#define UFS_RX_HS_ADAPT_INITIAL_CAPABILITY  0x009F
#define UFS_MPHY_RX_GEN_SEL_INDEX(Lane)     (4 + (Lane))

#define UFS_PA_PEERRXHSADAPTINITIAL          0x15D3
#define UFS_PA_PEERRXHSADAPTINITIAL_DEFAULT  0x91

#define UFS_PA_LOCAL_TX_LCC_ENABLE          0x155E
#define UFS_DME_VS_CORE_CLK_CTRL            0xD002
#define UFS_DME_CORE_CLK_1US_MASK           0x0FFF0000
#define UFS_DME_CORE_CLK_1US_SHIFT          16
#define UFS_DME_CORE_CLK_DIV_EN             BIT8
#define UFS_PA_VS_CORE_CLK_40NS_CYCLES      0x9007
#define UFS_PA_VS_CORE_CLK_40NS_MASK        0x7F
#define UFS_UNIPRO_CORE_CLK_1US_CYCLES      300
#define UFS_UNIPRO_CORE_CLK_40NS_CYCLES     12

#define UFS_MPHY_TX_FSM_STATE           0x0041
#define UFS_MPHY_RX_FSM_STATE           0x00C1
#define UFS_MPHY_TX_GEN_SEL_INDEX(Lane) (0 + (Lane))

#define UFS_MAX_GEAR    4
#define UFS_BOOT_GEAR   3
#define UFS_LINK_LANES  2
#define UFS_PWRMODE_POLL_STEP_US    1000
#define UFS_PWRMODE_POLL_MAX_COUNT  1000

#define UFS_HCE_POLL_STEP_US    100
#define UFS_HCE_POLL_MAX_COUNT  1000

#define UFS_LINK_STARTUP_RETRY_COUNT  3

typedef struct {
  CONST CHAR8    *Name;
  UINT32         FrequencyHz;
} UFS_QCOM_CLOCK;

STATIC CONST UFS_QCOM_CLOCK  mUfsClocks[] = {
  { "gcc_ufs_phy_axi_clk",        300000000 },
  { "gcc_aggre_ufs_phy_axi_clk",  300000000 },
  { "gcc_ufs_phy_unipro_core_clk", 300000000 },
  { "gcc_ufs_phy_ice_core_clk",   300000000 },
  { "gcc_ufs_1x_clkref_en",       0 },
  { "gcc_ufs_phy_phy_aux_clk",    UFS_REF_CLOCK_HZ },
  { "gcc_ufs_phy_ahb_clk",        0 },
  { "gcc_ufs_phy_tx_symbol_0_clk", 0 },
  { "gcc_ufs_phy_rx_symbol_0_clk", 0 },
  { "gcc_ufs_phy_rx_symbol_1_clk", 0 },
};

#define UFS_POWER_DOMAIN_NAME  "ufs_phy_gdsc"

typedef struct {
  LIST_ENTRY                            Link;
  VOID                                  *HostAddress;
  UINTN                                 Length;
  EDKII_UFS_HOST_CONTROLLER_OPERATION   Operation;
} UFS_QCOM_MAPPING;

typedef struct {
  LIST_ENTRY             Link;
  EFI_PHYSICAL_ADDRESS   Address;
  UINTN                  Pages;
} UFS_QCOM_ALLOCATION;

typedef struct {
  UINT64    Commands;
  UINT64    AttributeMicros;
  UINT64    MapMicros;
  UINT64    UnmapMicros;
  UINT64    GapMicros;
  UINT64    LastFlush;
} UFS_QCOM_STATS;

typedef struct {
  UINT32                                Signature;
  EFI_HANDLE                            Handle;
  UINTN                                 Base;
  EFI_CLOCK_PROTOCOL                    *Clock;
  EFI_CPU_ARCH_PROTOCOL                 *Cpu;
  UINTN                                 ClockId[ARRAY_SIZE (mUfsClocks)];
  UINTN                                 PowerDomainId;
  LIST_ENTRY                            MappingList;
  LIST_ENTRY                            AllocationList;
  EDKII_UFS_HOST_CONTROLLER_PROTOCOL    Hc;
  EDKII_UFS_HC_PLATFORM_PROTOCOL        Platform;
  UFS_QCOM_CONTROL_PROTOCOL             Control;
  BOOLEAN                               TrialArmed;
  UFS_QCOM_GEAR_TRIAL                   Trial;
  UINT64                                TrialStart;
  BOOLEAN                               TrialReportValid;
  UFS_QCOM_TRIAL_REPORT                 TrialReport;
  UFS_QCOM_STATS                        Stats;
} UFS_QCOM_PRIVATE;

#define UFS_QCOM_DEVICE_PATH_GUID                        \
  {                                                      \
    0x7a3c9e14, 0x2f6b, 0x4d18,                          \
    { 0x8a, 0x05, 0x9c, 0x6e, 0x2b, 0x7f, 0x4d, 0x31 }   \
  }

typedef struct {
  VENDOR_DEVICE_PATH          Vendor;
  EFI_DEVICE_PATH_PROTOCOL    End;
} UFS_QCOM_DEVICE_PATH;

STATIC UFS_QCOM_DEVICE_PATH  mUfsDevicePath = {
  {
    {
      HARDWARE_DEVICE_PATH,
      HW_VENDOR_DP,
      { (UINT8)sizeof (VENDOR_DEVICE_PATH), (UINT8)(sizeof (VENDOR_DEVICE_PATH) >> 8) }
    },
    UFS_QCOM_DEVICE_PATH_GUID
  },
  {
    END_DEVICE_PATH_TYPE,
    END_ENTIRE_DEVICE_PATH_SUBTYPE,
    { (UINT8)sizeof (EFI_DEVICE_PATH_PROTOCOL), (UINT8)(sizeof (EFI_DEVICE_PATH_PROTOCOL) >> 8) }
  }
};

STATIC
UFS_QCOM_PRIVATE *
UfsQcomPrivateFromHc (
  IN EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This
  )
{
  UFS_QCOM_PRIVATE  *Private;

  Private = BASE_CR (This, UFS_QCOM_PRIVATE, Hc);
  ASSERT (Private->Signature == UFS_QCOM_SIGNATURE);
  return Private;
}

STATIC
UINT64
UfsQcomTicks (
  VOID
  )
{
  return GetPerformanceCounter ();
}

STATIC
UINT64
UfsQcomMicros (
  IN UINT64  Ticks
  )
{
  return DivU64x32 (GetTimeInNanoSecond (Ticks), 1000);
}

STATIC
VOID
UfsQcomReportStats (
  IN UFS_QCOM_PRIVATE  *Private
  )
{
  UFS_QCOM_STATS  *Stats;
  UINT64          Commands;

  Stats = &Private->Stats;
  if (Stats->Commands < 128) {
    return;
  }

  Commands = Stats->Commands;
  DEBUG ((
    DEBUG_INFO,
    "UfsQcom: %lu cmds, attr %lu us, map %lu us, unmap %lu us, flush gap %lu us\n",
    Commands,
    DivU64x32 (Stats->AttributeMicros, (UINT32)Commands),
    DivU64x32 (Stats->MapMicros, (UINT32)Commands),
    DivU64x32 (Stats->UnmapMicros, (UINT32)Commands),
    DivU64x32 (Stats->GapMicros, (UINT32)Commands)
    ));
  ZeroMem (Stats, sizeof (*Stats));
}

STATIC
EFI_STATUS
EFIAPI
UfsQcomGetUfsHcMmioBar (
  IN  EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This,
  OUT UINTN                              *MmioBar
  )
{
  UFS_QCOM_PRIVATE  *Private;

  if ((This == NULL) || (MmioBar == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Private  = UfsQcomPrivateFromHc (This);
  *MmioBar = Private->Base;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
UfsQcomAllocateBuffer (
  IN  EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This,
  IN  EFI_ALLOCATE_TYPE                   Type,
  IN  EFI_MEMORY_TYPE                     MemoryType,
  IN  UINTN                               Pages,
  OUT VOID                                **HostAddress,
  IN  UINT64                              Attributes
  )
{
  EFI_STATUS            Status;
  EFI_PHYSICAL_ADDRESS  Address;
  UFS_QCOM_PRIVATE      *Private;
  UFS_QCOM_ALLOCATION   *Node;
  UINT64                Start;

  if ((This == NULL) || (HostAddress == NULL) || (Pages == 0)) {
    return EFI_INVALID_PARAMETER;
  }

  if ((Attributes & ~(UINT64)(EFI_MEMORY_UC | EFI_MEMORY_WC | EFI_MEMORY_WT | EFI_MEMORY_WB)) != 0) {
    return EFI_UNSUPPORTED;
  }

  (VOID)Type;
  Private = UfsQcomPrivateFromHc (This);

  Address = MAX_UINT64;
  Status  = gBS->AllocatePages (AllocateAnyPages, MemoryType, Pages, &Address);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Start  = UfsQcomTicks ();
  Status = Private->Cpu->SetMemoryAttributes (
                            Private->Cpu,
                            Address,
                            EFI_PAGES_TO_SIZE (Pages),
                            EFI_MEMORY_WC
                            );
  Private->Stats.AttributeMicros += UfsQcomMicros (UfsQcomTicks () - Start);
  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_ERROR,
      "UfsQcom: failed to set buffer 0x%lx uncached: %r\n",
      (UINT64)Address,
      Status
      ));
    gBS->FreePages (Address, Pages);
    return EFI_DEVICE_ERROR;
  }

  Node = AllocatePool (sizeof (*Node));
  if (Node == NULL) {
    gBS->FreePages (Address, Pages);
    return EFI_OUT_OF_RESOURCES;
  }

  Node->Address = Address;
  Node->Pages   = Pages;
  InsertTailList (&Private->AllocationList, &Node->Link);

  *HostAddress = (VOID *)(UINTN)Address;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
UfsQcomFreeBuffer (
  IN EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This,
  IN UINTN                               Pages,
  IN VOID                                *HostAddress
  )
{
  UFS_QCOM_PRIVATE      *Private;
  UFS_QCOM_ALLOCATION   *Node;
  LIST_ENTRY            *Link;
  EFI_PHYSICAL_ADDRESS  Address;
  UINTN                 RecordedPages;
  UINT64                Start;

  if ((This == NULL) || (HostAddress == NULL) || (Pages == 0)) {
    return EFI_INVALID_PARAMETER;
  }

  Private = UfsQcomPrivateFromHc (This);
  for (Link = Private->AllocationList.ForwardLink;
       Link != &Private->AllocationList;
       Link = Link->ForwardLink)
  {
    Node = BASE_CR (Link, UFS_QCOM_ALLOCATION, Link);
    if (Node->Address != (EFI_PHYSICAL_ADDRESS)(UINTN)HostAddress) {
      continue;
    }

    Address       = Node->Address;
    RecordedPages = Node->Pages;
    if (Pages != RecordedPages) {
      DEBUG ((
        DEBUG_WARN,
        "UfsQcom: FreeBuffer 0x%lx called with %u pages, allocated %u\n",
        (UINT64)Address,
        (UINT32)Pages,
        (UINT32)RecordedPages
        ));
    }

    RemoveEntryList (&Node->Link);
    FreePool (Node);

    Start = UfsQcomTicks ();
    Private->Cpu->SetMemoryAttributes (
                    Private->Cpu,
                    Address,
                    EFI_PAGES_TO_SIZE (RecordedPages),
                    EFI_MEMORY_WB
                    );
    Private->Stats.AttributeMicros += UfsQcomMicros (UfsQcomTicks () - Start);
    return gBS->FreePages (Address, RecordedPages);
  }

  DEBUG ((
    DEBUG_ERROR,
    "UfsQcom: FreeBuffer 0x%lx was not allocated by this driver\n",
    (UINT64)(UINTN)HostAddress
    ));
  return EFI_INVALID_PARAMETER;
}

STATIC
EFI_STATUS
EFIAPI
UfsQcomMap (
  IN     EDKII_UFS_HOST_CONTROLLER_PROTOCOL        *This,
  IN     EDKII_UFS_HOST_CONTROLLER_OPERATION       Operation,
  IN     VOID                                      *HostAddress,
  IN OUT UINTN                                     *NumberOfBytes,
  OUT    EFI_PHYSICAL_ADDRESS                      *DeviceAddress,
  OUT    VOID                                      **Mapping
  )
{
  UFS_QCOM_PRIVATE  *Private;
  UFS_QCOM_MAPPING  *Node;
  UINT64            Start;

  if ((This == NULL) || (HostAddress == NULL) || (NumberOfBytes == NULL) ||
      (DeviceAddress == NULL) || (Mapping == NULL))
  {
    return EFI_INVALID_PARAMETER;
  }

  Private = UfsQcomPrivateFromHc (This);
  Start   = UfsQcomTicks ();

  if (*NumberOfBytes == 0) {
    *DeviceAddress = (EFI_PHYSICAL_ADDRESS)(UINTN)HostAddress;
    *Mapping       = NULL;
    return EFI_SUCCESS;
  }

  if (Operation == EdkiiUfsHcOperationBusMasterCommonBuffer) {
    *DeviceAddress = (EFI_PHYSICAL_ADDRESS)(UINTN)HostAddress;
    *Mapping       = NULL;
    return EFI_SUCCESS;
  }

  if (Operation == EdkiiUfsHcOperationBusMasterRead) {
    WriteBackDataCacheRange (HostAddress, *NumberOfBytes);
  } else if (Operation == EdkiiUfsHcOperationBusMasterWrite) {
    WriteBackInvalidateDataCacheRange (HostAddress, *NumberOfBytes);
  } else {
    return EFI_INVALID_PARAMETER;
  }

  Node = AllocatePool (sizeof (*Node));
  if (Node == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Node->HostAddress = HostAddress;
  Node->Length      = *NumberOfBytes;
  Node->Operation   = Operation;
  InsertTailList (&Private->MappingList, &Node->Link);

  *DeviceAddress = (EFI_PHYSICAL_ADDRESS)(UINTN)HostAddress;
  *Mapping       = Node;
  Private->Stats.MapMicros += UfsQcomMicros (UfsQcomTicks () - Start);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
UfsQcomUnmap (
  IN EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This,
  IN VOID                                *Mapping
  )
{
  UFS_QCOM_PRIVATE  *Private;
  UFS_QCOM_MAPPING  *Node;
  LIST_ENTRY        *Link;
  UINT64            Start;

  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (Mapping == NULL) {
    return EFI_SUCCESS;
  }

  Private = UfsQcomPrivateFromHc (This);
  Start   = UfsQcomTicks ();
  for (Link = Private->MappingList.ForwardLink;
       Link != &Private->MappingList;
       Link = Link->ForwardLink)
  {
    Node = BASE_CR (Link, UFS_QCOM_MAPPING, Link);
    if ((VOID *)Node != Mapping) {
      continue;
    }

    if (Node->Operation == EdkiiUfsHcOperationBusMasterWrite) {
      WriteBackInvalidateDataCacheRange (Node->HostAddress, Node->Length);
    }

    RemoveEntryList (&Node->Link);
    FreePool (Node);
    Private->Stats.UnmapMicros += UfsQcomMicros (UfsQcomTicks () - Start);
    return EFI_SUCCESS;
  }

  DEBUG ((
    DEBUG_WARN,
    "UfsQcom: Unmap 0x%lx is not a live mapping\n",
    (UINT64)(UINTN)Mapping
    ));
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
UfsQcomFlush (
  IN EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This
  )
{
  UFS_QCOM_PRIVATE  *Private;
  UFS_QCOM_STATS    *Stats;
  UINT64            Now;

  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Private = UfsQcomPrivateFromHc (This);
  Stats   = &Private->Stats;
  Now     = UfsQcomTicks ();
  if (Stats->LastFlush != 0) {
    Stats->GapMicros += UfsQcomMicros (Now - Stats->LastFlush);
  }

  Stats->LastFlush = Now;
  Stats->Commands++;

  ArmDataSynchronizationBarrier ();
  UfsQcomReportStats (Private);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
UfsQcomMmioAccess (
  IN     UFS_QCOM_PRIVATE                           *Private,
  IN     BOOLEAN                                    Write,
  IN     EDKII_UFS_HOST_CONTROLLER_PROTOCOL_WIDTH   Width,
  IN     UINT64                                     Offset,
  IN     UINTN                                      Count,
  IN OUT VOID                                       *Buffer
  )
{
  UINTN   Size;
  UINTN   Index;
  UINTN   Address;

  if ((Width >= EfiUfsHcWidthMaximum) || (Buffer == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  switch (Width) {
    case EfiUfsHcWidthUint8:
      Size = sizeof (UINT8);
      break;
    case EfiUfsHcWidthUint16:
      Size = sizeof (UINT16);
      break;
    case EfiUfsHcWidthUint32:
      Size = sizeof (UINT32);
      break;
    case EfiUfsHcWidthUint64:
      Size = sizeof (UINT64);
      break;
    default:
      return EFI_INVALID_PARAMETER;
  }

  if ((Offset + MultU64x32 (Size, (UINT32)Count)) > UFS_HC_SIZE) {
    return EFI_UNSUPPORTED;
  }

  Address = (UINTN)(Private->Base + Offset);
  for (Index = 0; Index < Count; Index++) {
    switch (Width) {
      case EfiUfsHcWidthUint8:
        if (Write) {
          MmioWrite8 (Address, ((UINT8 *)Buffer)[Index]);
        } else {
          ((UINT8 *)Buffer)[Index] = MmioRead8 (Address);
        }

        Address += sizeof (UINT8);
        break;
      case EfiUfsHcWidthUint16:
        if (Write) {
          MmioWrite16 (Address, ((UINT16 *)Buffer)[Index]);
        } else {
          ((UINT16 *)Buffer)[Index] = MmioRead16 (Address);
        }

        Address += sizeof (UINT16);
        break;
      case EfiUfsHcWidthUint32:
        if (Write) {
          MmioWrite32 (Address, ((UINT32 *)Buffer)[Index]);
        } else {
          ((UINT32 *)Buffer)[Index] = MmioRead32 (Address);
        }

        Address += sizeof (UINT32);
        break;
      case EfiUfsHcWidthUint64:
        if (Write) {
          MmioWrite64 (Address, ((UINT64 *)Buffer)[Index]);
        } else {
          ((UINT64 *)Buffer)[Index] = MmioRead64 (Address);
        }

        Address += sizeof (UINT64);
        break;
      default:
        return EFI_INVALID_PARAMETER;
    }
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
UfsQcomRead (
  IN     EDKII_UFS_HOST_CONTROLLER_PROTOCOL        *This,
  IN     EDKII_UFS_HOST_CONTROLLER_PROTOCOL_WIDTH  Width,
  IN     UINT64                                    Offset,
  IN     UINTN                                     Count,
  IN OUT VOID                                      *Buffer
  )
{
  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  return UfsQcomMmioAccess (UfsQcomPrivateFromHc (This), FALSE, Width, Offset, Count, Buffer);
}

STATIC
EFI_STATUS
EFIAPI
UfsQcomWrite (
  IN EDKII_UFS_HOST_CONTROLLER_PROTOCOL        *This,
  IN EDKII_UFS_HOST_CONTROLLER_PROTOCOL_WIDTH  Width,
  IN UINT64                                    Offset,
  IN UINTN                                     Count,
  IN VOID                                      *Buffer
  )
{
  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  return UfsQcomMmioAccess (UfsQcomPrivateFromHc (This), TRUE, Width, Offset, Count, Buffer);
}

STATIC
EFI_STATUS
UfsQcomMapMmioWindow (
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
      "UfsQcom: AddMemorySpace 0x%lx + 0x%lx failed: %r\n",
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
UfsQcomPowerOn (
  IN UFS_QCOM_PRIVATE  *Private
  )
{
  EFI_STATUS  Status;
  UINT32      ResultHz;
  UINTN       Index;

  Status = Private->Clock->GetClockPowerDomainID (
                                     Private->Clock,
                                     UFS_POWER_DOMAIN_NAME,
                                     &Private->PowerDomainId
                                     );
  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_ERROR,
      "UfsQcom: clock power domain %a not found: %r\n",
      UFS_POWER_DOMAIN_NAME,
      Status
      ));
    return Status;
  }

  Status = Private->Clock->EnableClockPowerDomain (Private->Clock, Private->PowerDomainId);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "UfsQcom: enabling %a failed: %r\n", UFS_POWER_DOMAIN_NAME, Status));
    return Status;
  }

  for (Index = 0; Index < ARRAY_SIZE (mUfsClocks); Index++) {
    Status = Private->Clock->GetClockID (Private->Clock, mUfsClocks[Index].Name, &Private->ClockId[Index]);
    if (EFI_ERROR (Status)) {
      DEBUG ((
        DEBUG_ERROR,
        "UfsQcom: clock %a not found: %r\n",
        mUfsClocks[Index].Name,
        Status
        ));
      return Status;
    }

    if (mUfsClocks[Index].FrequencyHz != 0) {
      ResultHz = 0;
      Status   = Private->Clock->SetClockFreqHz (
                                    Private->Clock,
                                    Private->ClockId[Index],
                                    mUfsClocks[Index].FrequencyHz,
                                    EFI_CLOCK_FREQUENCY_HZ_CLOSEST,
                                    &ResultHz
                                    );
      if (EFI_ERROR (Status)) {
        DEBUG ((
          DEBUG_ERROR,
          "UfsQcom: setting %a to %u Hz failed: %r\n",
          mUfsClocks[Index].Name,
          mUfsClocks[Index].FrequencyHz,
          Status
          ));
        return Status;
      }

      if (ResultHz != mUfsClocks[Index].FrequencyHz) {
        DEBUG ((
          DEBUG_WARN,
          "UfsQcom: %a runs at %u Hz, asked for %u Hz\n",
          mUfsClocks[Index].Name,
          ResultHz,
          mUfsClocks[Index].FrequencyHz
          ));
      }
    }

    Status = Private->Clock->EnableClock (Private->Clock, Private->ClockId[Index]);
    if (EFI_ERROR (Status)) {
      DEBUG ((
        DEBUG_ERROR,
        "UfsQcom: enabling %a failed: %r\n",
        mUfsClocks[Index].Name,
        Status
        ));
      return Status;
    }
  }

  DEBUG ((DEBUG_INFO, "UfsQcom: clocks and power domain are on\n"));
  return EFI_SUCCESS;
}

typedef struct {
  UINT32    Mib;
  UINT32    Value;
} UFS_QCOM_UIC_ATTRIBUTE;

// 13/16/15 位饱和值限制 FC0/TC0/AFC0 定时器及对端 PWRMODE 用户数据
STATIC CONST UFS_QCOM_UIC_ATTRIBUTE  mUfsLinkTimeouts[] = {
  { UFS_PA_PWRMODEUSERDATA0, 8191  },
  { UFS_PA_PWRMODEUSERDATA1, 65535 },
  { UFS_PA_PWRMODEUSERDATA2, 32767 },
  { UFS_PA_PWRMODEUSERDATA3, 8191  },
  { UFS_PA_PWRMODEUSERDATA4, 65535 },
  { UFS_PA_PWRMODEUSERDATA5, 32767 },
  { UFS_DME_LOCALFC0TIMEOUT, 8191  },
  { UFS_DME_LOCALTC0TIMEOUT, 65535 },
  { UFS_DME_LOCALAFC0TIMEOUT, 32767 }
};

STATIC
EFI_STATUS
UfsQcomUicDmeSel (
  IN  EDKII_UFS_HC_DRIVER_INTERFACE  *Interface,
  IN  UINT32                         Opcode,
  IN  UINT32                         Mib,
  IN  UINT32                         Selector,
  IN  UINT32                         Value,
  OUT UINT32                         *Result OPTIONAL
  )
{
  EDKII_UIC_COMMAND  Command;
  EFI_STATUS         Status;

  ZeroMem (&Command, sizeof (Command));
  Command.Opcode = Opcode;
  Command.Arg1 = (Mib << 16) | (Selector & 0xFFFF);
  Command.Arg3 = Value;

  Status = Interface->UfsExecUicCommand (Interface, &Command);
  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_ERROR,
      "UfsQcom: UIC opcode 0x%02x MIB 0x%04x sel 0x%x value 0x%x: %r, result code 0x%x\n",
      Opcode,
      Mib,
      Selector,
      Value,
      Status,
      Command.Arg2 & 0xFF
      ));
    return Status;
  }

  if (Result != NULL) {
    *Result = Command.Arg3;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
UfsQcomUicDme (
  IN  EDKII_UFS_HC_DRIVER_INTERFACE  *Interface,
  IN  UINT32                         Opcode,
  IN  UINT32                         Mib,
  IN  UINT32                         Value,
  OUT UINT32                         *Result OPTIONAL
  )
{
  return UfsQcomUicDmeSel (Interface, Opcode, Mib, 0, Value, Result);
}

STATIC
EFI_STATUS
EFIAPI
UfsQcomExecUicCommand (
  IN     EDKII_UFS_HC_DRIVER_INTERFACE  *This,
  IN OUT EDKII_UIC_COMMAND              *UicCommand
  )
{
  UFS_QCOM_PRIVATE  *Private;
  UINTN             Index;

  if ((This == NULL) || (UicCommand == NULL) || (This->UfsHcProtocol == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Private = UfsQcomPrivateFromHc (This->UfsHcProtocol);

  // IS 位写入 1 清零；UCRDY 控制 UIC 命令寄存器访问；UCCS 表示完成
  if ((MmioRead32 (Private->Base + UFS_HC_IS_OFFSET) & UFS_HC_IS_UCCS) != 0) {
    MmioWrite32 (Private->Base + UFS_HC_IS_OFFSET, UFS_HC_IS_UCCS);
  }

  for (Index = 0; Index < UFS_UIC_POLL_MAX_COUNT; Index++) {
    if ((MmioRead32 (Private->Base + UFS_HC_STATUS_OFFSET) & UFS_HC_HCS_UCRDY) != 0) {
      break;
    }

    MicroSecondDelay (UFS_UIC_POLL_STEP_US);
  }

  if (Index == UFS_UIC_POLL_MAX_COUNT) {
    DEBUG ((
      DEBUG_ERROR,
      "UfsQcom: UCRDY stayed clear, HCS 0x%08x\n",
      MmioRead32 (Private->Base + UFS_HC_STATUS_OFFSET)
      ));
    return EFI_TIMEOUT;
  }

  MmioWrite32 (Private->Base + UFS_HC_UIC_ARG1_OFFSET, UicCommand->Arg1);
  MmioWrite32 (Private->Base + UFS_HC_UIC_ARG2_OFFSET, UicCommand->Arg2);
  MmioWrite32 (Private->Base + UFS_HC_UIC_ARG3_OFFSET, UicCommand->Arg3);
  MmioWrite32 (Private->Base + UFS_HC_UIC_CMD_OFFSET, UicCommand->Opcode);

  for (Index = 0; Index < UFS_UIC_POLL_MAX_COUNT; Index++) {
    if ((MmioRead32 (Private->Base + UFS_HC_IS_OFFSET) & UFS_HC_IS_UCCS) != 0) {
      break;
    }

    MicroSecondDelay (UFS_UIC_POLL_STEP_US);
  }

  if (Index == UFS_UIC_POLL_MAX_COUNT) {
    DEBUG ((
      DEBUG_ERROR,
      "UfsQcom: no UCCS, IS 0x%08x\n",
      MmioRead32 (Private->Base + UFS_HC_IS_OFFSET)
      ));
    return EFI_TIMEOUT;
  }

  UicCommand->Arg2 = MmioRead32 (Private->Base + UFS_HC_UIC_ARG2_OFFSET);
  UicCommand->Arg3 = MmioRead32 (Private->Base + UFS_HC_UIC_ARG3_OFFSET);

  if ((UicCommand->Arg2 & 0xFF) != 0) {
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

STATIC EDKII_UFS_HC_DRIVER_INTERFACE  mUfsQcomInterface;

STATIC
VOID
UfsQcomTunePaTactivate (
  IN EDKII_UFS_HC_DRIVER_INTERFACE  *Interface
  )
{
  STATIC CONST UINT32  GranularityUs[] = { 1, 4, 8, 16, 32, 100 };

  EFI_STATUS  Status;
  UINT32      HostGranularity;
  UINT32      PeerGranularity;
  UINT32      HostTactivate;
  UINT32      PeerTactivate;
  UINT32      HostUs;
  UINT32      PeerUs;
  UINT32      TunedPeer;

  Status = UfsQcomUicDme (Interface, UFS_UIC_DME_GET, UFS_PA_GRANULARITY, 0, &HostGranularity);
  if (EFI_ERROR (Status)) {
    return;
  }

  Status = UfsQcomUicDme (Interface, UFS_UIC_DME_PEER_GET, UFS_PA_GRANULARITY, 0, &PeerGranularity);
  if (EFI_ERROR (Status)) {
    return;
  }

  Status = UfsQcomUicDme (Interface, UFS_UIC_DME_GET, UFS_PA_TACTIVATE, 0, &HostTactivate);
  if (EFI_ERROR (Status)) {
    return;
  }

  Status = UfsQcomUicDme (Interface, UFS_UIC_DME_PEER_GET, UFS_PA_TACTIVATE, 0, &PeerTactivate);
  if (EFI_ERROR (Status)) {
    return;
  }

  if ((HostGranularity < 1) || (HostGranularity > UFS_PA_GRANULARITY_MAX) ||
      (PeerGranularity < 1) || (PeerGranularity > UFS_PA_GRANULARITY_MAX))
  {
    DEBUG ((
      DEBUG_WARN,
      "UfsQcom: PA_GRANULARITY out of range: host %u, peer %u\n",
      HostGranularity,
      PeerGranularity
      ));
    return;
  }

  HostUs = HostTactivate * GranularityUs[HostGranularity - 1];
  PeerUs = PeerTactivate * GranularityUs[PeerGranularity - 1];
  DEBUG ((
    DEBUG_INFO,
    "UfsQcom: PA_TActivate host %u us (gran %u x %u), peer %u us (gran %u x %u)\n",
    HostUs,
    HostGranularity,
    HostTactivate,
    PeerUs,
    PeerGranularity,
    PeerTactivate
    ));

  if (HostUs <= PeerUs) {
    return;
  }

  TunedPeer = HostUs / GranularityUs[PeerGranularity - 1] + 1;
  Status    = UfsQcomUicDme (Interface, UFS_UIC_DME_PEER_SET, UFS_PA_TACTIVATE, TunedPeer, NULL);
  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_WARN,
      "UfsQcom: raising the peer PA_TACTIVATE to %u failed: %r\n",
      TunedPeer,
      Status
      ));
    return;
  }

  DEBUG ((
    DEBUG_INFO,
    "UfsQcom: peer PA_TACTIVATE raised to %u (gran %u), %u us\n",
    TunedPeer,
    PeerGranularity,
    TunedPeer * GranularityUs[PeerGranularity - 1]
    ));
}

STATIC
VOID
UfsQcomClearLinkErrors (
  IN UFS_QCOM_PRIVATE  *Private
  )
{
  MmioWrite32 (Private->Base + UFS_HC_UECPA_OFFSET, MAX_UINT32);
  MmioWrite32 (Private->Base + UFS_HC_UECDL_OFFSET, MAX_UINT32);
  MmioWrite32 (Private->Base + UFS_HC_UECDME_OFFSET, MAX_UINT32);
  (VOID)MmioRead32 (Private->Base + UFS_HC_UECPA_OFFSET);
}

STATIC
EFI_STATUS
UfsQcomSwitchLinkMode (
  IN UFS_QCOM_PRIVATE               *Private,
  IN EDKII_UFS_HC_DRIVER_INTERFACE  *Interface,
  IN UINT32                         Gear,
  IN UINT32                         Lanes,
  IN UINT32                         Series,
  IN UINT32                         Adapt,
  IN BOOLEAN                        PeerAdapt
  )
{
  UFS_QCOM_UIC_ATTRIBUTE  Attributes[] = {
    { UFS_PA_RXGEAR,            Gear   },
    { UFS_PA_ACTIVERXDATALANES, Lanes  },
    { UFS_PA_RXTERMINATION,     1      },
    { UFS_PA_TXGEAR,            Gear   },
    { UFS_PA_ACTIVETXDATALANES, Lanes  },
    { UFS_PA_TXTERMINATION,     1      },
    { UFS_PA_HSSERIES,          Series },
    { UFS_PA_TXHSADAPTTYPE,     Adapt  }
  };

  EFI_STATUS  Status;
  UINT32      Value;
  UINT32      PeerAdaptValue;
  UINTN       Index;

  UfsQcomClearLinkErrors (Private);

  if ((Adapt == UFS_PA_INITIAL_ADAPT) && PeerAdapt) {
    Status = UfsQcomUicDmeSel (
               Interface,
               UFS_UIC_DME_PEER_GET,
               UFS_RX_HS_ADAPT_INITIAL_CAPABILITY,
               UFS_MPHY_RX_GEN_SEL_INDEX (0),
               0,
               &PeerAdaptValue
               );
    if (EFI_ERROR (Status)) {
      DEBUG ((
        DEBUG_WARN,
        "UfsQcom: reading the peer initial adaptation capability failed, using the default: %r\n",
        Status
        ));
      PeerAdaptValue = UFS_PA_PEERRXHSADAPTINITIAL_DEFAULT;
    } else {
      DEBUG ((
        DEBUG_INFO,
        "UfsQcom: peer RX initial adaptation capability 0x%x\n",
        PeerAdaptValue
        ));
    }

    Status = UfsQcomUicDme (
               Interface,
               UFS_UIC_DME_SET,
               UFS_PA_PEERRXHSADAPTINITIAL,
               PeerAdaptValue,
               NULL
               );
    if (EFI_ERROR (Status)) {
      DEBUG ((
        DEBUG_WARN,
        "UfsQcom: writing PA_PEERRXHSADAPTINITIAL failed: %r\n",
        Status
        ));
    }
  }

  for (Index = 0; Index < ARRAY_SIZE (Attributes); Index++) {
    Status = UfsQcomUicDme (
               Interface,
               UFS_UIC_DME_SET,
               Attributes[Index].Mib,
               Attributes[Index].Value,
               NULL
               );
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  MmioWrite32 (Private->Base + UFS_HC_IS_OFFSET, UFS_HC_IS_UPMS);

  for (Index = 0; Index < ARRAY_SIZE (mUfsLinkTimeouts); Index++) {
    Status = UfsQcomUicDme (
               Interface,
               UFS_UIC_DME_SET,
               mUfsLinkTimeouts[Index].Mib,
               mUfsLinkTimeouts[Index].Value,
               NULL
               );
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  Status = UfsQcomUicDme (
             Interface,
             UFS_UIC_DME_SET,
             UFS_PA_PWRMODE,
             (UFS_PA_FAST_MODE << 4) | UFS_PA_FAST_MODE,
             NULL
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  for (Index = 0; Index < UFS_PWRMODE_POLL_MAX_COUNT; Index++) {
    if ((MmioRead32 (Private->Base + UFS_HC_IS_OFFSET) & UFS_HC_IS_UPMS) != 0) {
      MmioWrite32 (Private->Base + UFS_HC_IS_OFFSET, UFS_HC_IS_UPMS);
      break;
    }

    MicroSecondDelay (UFS_PWRMODE_POLL_STEP_US);
  }

  if (Index == UFS_PWRMODE_POLL_MAX_COUNT) {
    DEBUG ((
      DEBUG_ERROR,
      "UfsQcom: no UPMS after %u us\n",
      (UINT32)(UFS_PWRMODE_POLL_STEP_US * UFS_PWRMODE_POLL_MAX_COUNT)
      ));
    return EFI_TIMEOUT;
  }

  Value = (MmioRead32 (Private->Base + UFS_HC_STATUS_OFFSET) >> UFS_HC_HCS_UPMCRS_SHIFT) & UFS_HC_HCS_UPMCRS_MASK;
  if (Value > 1) {
    DEBUG ((DEBUG_ERROR, "UfsQcom: UPMCRS reports 0x%x after the power mode change\n", Value));
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

STATIC
VOID
UfsQcomLogLinkErrors (
  IN UFS_QCOM_PRIVATE  *Private
  )
{
  DEBUG ((
    DEBUG_ERROR,
    "UfsQcom: IS 0x%08x HCS 0x%08x UECPA 0x%08x UECDL 0x%08x UECDME 0x%08x\n",
    MmioRead32 (Private->Base + UFS_HC_IS_OFFSET),
    MmioRead32 (Private->Base + UFS_HC_STATUS_OFFSET),
    MmioRead32 (Private->Base + UFS_HC_UECPA_OFFSET),
    MmioRead32 (Private->Base + UFS_HC_UECDL_OFFSET),
    MmioRead32 (Private->Base + UFS_HC_UECDME_OFFSET)
    ));
}

STATIC
EFI_STATUS
UfsQcomStopController (
  IN UFS_QCOM_PRIVATE  *Private
  )
{
  UINTN  Index;

  MmioWrite32 (Private->Base + UFS_HC_ENABLE_OFFSET, 0);
  for (Index = 0; Index < UFS_HCE_POLL_MAX_COUNT; Index++) {
    if ((MmioRead32 (Private->Base + UFS_HC_ENABLE_OFFSET) & UFS_HC_HCE_EN) == 0) {
      return EFI_SUCCESS;
    }

    MicroSecondDelay (UFS_HCE_POLL_STEP_US);
  }

  DEBUG ((
    DEBUG_ERROR,
    "UfsQcom: HCE 0x%08x did not clear\n",
    MmioRead32 (Private->Base + UFS_HC_ENABLE_OFFSET)
    ));
  return EFI_DEVICE_ERROR;
}

STATIC
EFI_STATUS
UfsQcomStartController (
  IN UFS_QCOM_PRIVATE  *Private
  )
{
  UINT32  Hcs;
  UINTN   Index;

  MmioWrite32 (Private->Base + UFS_HC_ENABLE_OFFSET, UFS_HC_HCE_EN);
  for (Index = 0; Index < UFS_HCE_POLL_MAX_COUNT; Index++) {
    Hcs = MmioRead32 (Private->Base + UFS_HC_STATUS_OFFSET);
    if ((Hcs & UFS_HC_HCS_UCRDY) != 0) {
      return EFI_SUCCESS;
    }

    MicroSecondDelay (UFS_HCE_POLL_STEP_US);
  }

  DEBUG ((DEBUG_ERROR, "UfsQcom: UCRDY stayed clear, HCS 0x%08x\n", Hcs));
  return EFI_DEVICE_ERROR;
}

STATIC
EFI_STATUS
UfsQcomLinkStartup (
  IN UFS_QCOM_PRIVATE               *Private,
  IN EDKII_UFS_HC_DRIVER_INTERFACE  *Interface
  )
{
  EDKII_UIC_COMMAND  Command;
  EFI_STATUS         Status;
  UINT32             Hcs;
  UINTN              Attempt;

  Hcs = 0;
  for (Attempt = 0; Attempt < UFS_LINK_STARTUP_RETRY_COUNT; Attempt++) {
    if (Attempt != 0) {
      Status = UfsQcomStopController (Private);
      if (EFI_ERROR (Status)) {
        return Status;
      }

      Status = UfsQcomStartController (Private);
      if (EFI_ERROR (Status)) {
        return Status;
      }
    }

    ZeroMem (&Command, sizeof (Command));
    Command.Opcode = UFS_UIC_DME_LINK_STARTUP;
    Status         = Interface->UfsExecUicCommand (Interface, &Command);
    if (!EFI_ERROR (Status)) {
      break;
    }

    DEBUG ((
      DEBUG_WARN,
      "UfsQcom: DME_LINKSTARTUP attempt %u failed, result code 0x%x: %r\n",
      (UINT32)(Attempt + 1),
      Command.Arg2 & 0xFF,
      Status
      ));
  }

  if (EFI_ERROR (Status)) {
    return Status;
  }

  Hcs = MmioRead32 (Private->Base + UFS_HC_STATUS_OFFSET);
  DEBUG ((
    DEBUG_INFO,
    "UfsQcom: link started after %u attempt(s), HCS 0x%08x DP %u UCRDY %u\n",
    (UINT32)(Attempt + 1),
    Hcs,
    (Hcs & UFS_HC_HCS_DP) != 0,
    (Hcs & UFS_HC_HCS_UCRDY) != 0
    ));
  return EFI_SUCCESS;
}

STATIC
VOID
UfsQcomReportLinkState (
  IN  UFS_QCOM_PRIVATE               *Private,
  IN  EDKII_UFS_HC_DRIVER_INTERFACE  *Interface,
  IN  UINT32                         Series,
  IN  UINT64                         Start,
  OUT UFS_QCOM_TRIAL_REPORT          *Report
  )
{
  UINT32  Value;

  Report->PeerAnswered = FALSE;
  if (!EFI_ERROR (UfsQcomUicDme (Interface, UFS_UIC_DME_GET, UFS_PA_PWRMODE, 0, &Value))) {
    Report->LocalPwrMode = Value;
  }

  (VOID)UfsQcomUicDme (Interface, UFS_UIC_DME_GET, UFS_PA_ACTIVETXDATALANES, 0, &Report->LocalLanes);

  if (!EFI_ERROR (UfsQcomUicDme (Interface, UFS_UIC_DME_GET, UFS_PA_TXGEAR, 0, &Report->LocalGear))) {
    Report->LocalTxFsm = 0;
    Report->LocalRxFsm = 0;
    (VOID)UfsQcomUicDmeSel (
            Interface,
            UFS_UIC_DME_GET,
            UFS_MPHY_TX_FSM_STATE,
            UFS_MPHY_TX_GEN_SEL_INDEX (0),
            0,
            &Report->LocalTxFsm
            );
    (VOID)UfsQcomUicDmeSel (
            Interface,
            UFS_UIC_DME_GET,
            UFS_MPHY_RX_FSM_STATE,
            UFS_MPHY_RX_GEN_SEL_INDEX (0),
            0,
            &Report->LocalRxFsm
            );
    DEBUG ((
      DEBUG_INFO,
      "UfsQcom: link power mode 0x%04x, HS-G%u rate %c, %u lanes, M-TX FSM %u M-RX FSM %u, after %lu us\n",
      Report->LocalPwrMode,
      Report->LocalGear,
      (Series == UFS_PA_HS_MODE_A) ? 'A' : 'B',
      Report->LocalLanes,
      Report->LocalTxFsm,
      Report->LocalRxFsm,
      UfsQcomMicros (UfsQcomTicks () - Start)
      ));
  }

  if (EFI_ERROR (UfsQcomUicDme (Interface, UFS_UIC_DME_PEER_GET, UFS_PA_TXGEAR, 0, &Report->PeerGear))) {
    DEBUG ((DEBUG_ERROR, "UfsQcom: the peer does not answer after the power mode change\n"));
    UfsQcomLogLinkErrors (Private);
    return;
  }

  Report->PeerAnswered = TRUE;
  if (!EFI_ERROR (UfsQcomUicDme (Interface, UFS_UIC_DME_PEER_GET, UFS_PA_PWRMODE, 0, &Report->PeerPwrMode))) {
    DEBUG ((
      DEBUG_INFO,
      "UfsQcom: peer reports power mode 0x%04x and HS-G%u\n",
      Report->PeerPwrMode,
      Report->PeerGear
      ));
  }
}

STATIC
EFI_STATUS
UfsQcomNegotiateHighSpeed (
  IN  UFS_QCOM_PRIVATE               *Private,
  IN  EDKII_UFS_HC_DRIVER_INTERFACE  *Interface,
  IN  UINT32                         MaxGear,
  IN  UINT32                         Series,
  IN  BOOLEAN                        TunePeer,
  IN  BOOLEAN                        PeerAdapt,
  IN  UINT32                         AdaptOverride,
  IN  BOOLEAN                        Fallback,
  OUT UFS_QCOM_TRIAL_REPORT          *Report OPTIONAL
  )
{
  EFI_STATUS             Status;
  UINT32                 HostGear;
  UINT32                 DeviceGear;
  UINT32                 Gear;
  UINT32                 Lanes;
  UINT32                 RxLanes;
  UINT32                 TxLanes;
  UINT32                 Adapt;
  UINT64                 Start;
  UFS_QCOM_TRIAL_REPORT  Local;
  UFS_QCOM_TRIAL_REPORT  *Link;

  Link = (Report != NULL) ? Report : &Local;
  ZeroMem (Link, sizeof (*Link));

  MmioOr32 (Private->Base + UFS_HC_CFG1_OFFSET, UFS_HC_CFG1_DEV_REF_CLK);
  (VOID)MmioRead32 (Private->Base + UFS_HC_CFG1_OFFSET);

  if (TunePeer) {
    UfsQcomTunePaTactivate (Interface);
  }

  Status = UfsQcomUicDme (Interface, UFS_UIC_DME_GET, UFS_PA_MAXRXHSGEAR, 0, &HostGear);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = UfsQcomUicDme (Interface, UFS_UIC_DME_PEER_GET, UFS_PA_MAXRXHSGEAR, 0, &DeviceGear);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Link->HostGear   = HostGear;
  Link->DeviceGear = DeviceGear;
  Gear             = MIN (HostGear, DeviceGear);
  if (Gear > MaxGear) {
    Gear = MaxGear;
  }

  Status = UfsQcomUicDme (Interface, UFS_UIC_DME_GET, UFS_PA_CONNECTEDRXDATALANES, 0, &RxLanes);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = UfsQcomUicDme (Interface, UFS_UIC_DME_GET, UFS_PA_CONNECTEDTXDATALANES, 0, &TxLanes);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Lanes = MIN (RxLanes, TxLanes);
  if (Lanes > UFS_LINK_LANES) {
    Lanes = UFS_LINK_LANES;
  }

  Link->Lanes = Lanes;

  DEBUG ((
    DEBUG_INFO,
    "UfsQcom: link capabilities host HS-G%u, device HS-G%u, %u/%u connected lanes, rate %c\n",
    HostGear,
    DeviceGear,
    RxLanes,
    TxLanes,
    (Series == UFS_PA_HS_MODE_A) ? 'A' : 'B'
    ));

  Start = UfsQcomTicks ();
  if (MaxGear <= 1) {
    UfsQcomReportLinkState (Private, Interface, Series, Start, Link);
    return EFI_SUCCESS;
  }

  if ((Gear == 0) || (Lanes == 0)) {
    DEBUG ((
      DEBUG_WARN,
      "UfsQcom: link reports HS-G%u and %u lanes, staying in PWM\n",
      Gear,
      Lanes
      ));
    UfsQcomReportLinkState (Private, Interface, Series, Start, Link);
    return EFI_SUCCESS;
  }

  Adapt  = (AdaptOverride != 0) ? AdaptOverride : ((Gear >= 4) ? UFS_PA_INITIAL_ADAPT : UFS_PA_NO_ADAPT);
  Status = UfsQcomSwitchLinkMode (Private, Interface, Gear, Lanes, Series, Adapt, PeerAdapt);
  if (EFI_ERROR (Status) && Fallback && (Gear >= 4)) {
    DEBUG ((
      DEBUG_WARN,
      "UfsQcom: HS-G4 at rate %c was rejected, retrying HS-G3: %r\n",
      (Series == UFS_PA_HS_MODE_A) ? 'A' : 'B',
      Status
      ));
    Gear   = 3;
    Adapt  = UFS_PA_NO_ADAPT;
    Status = UfsQcomSwitchLinkMode (Private, Interface, Gear, Lanes, Series, Adapt, PeerAdapt);
  }

  if (EFI_ERROR (Status)) {
    return Status;
  }

  UfsQcomReportLinkState (Private, Interface, Series, Start, Link);

  if (((Link->LocalPwrMode & 0xf) != UFS_PA_FAST_MODE) ||
      (((Link->LocalPwrMode >> 4) & 0xf) != UFS_PA_FAST_MODE))
  {
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
UfsQcomSetHighSpeedMode (
  IN UFS_QCOM_PRIVATE               *Private,
  IN EDKII_UFS_HC_DRIVER_INTERFACE  *Interface
  )
{
  return UfsQcomNegotiateHighSpeed (
           Private,
           Interface,
           UFS_BOOT_GEAR,
           UFS_PA_HS_MODE_B,
           TRUE,
           TRUE,
           0,
           TRUE,
           NULL
           );
}

STATIC
VOID
UfsQcomFillLinkErrors (
  IN  UFS_QCOM_PRIVATE       *Private,
  OUT UFS_QCOM_TRIAL_REPORT  *Report
  )
{
  Report->Is     = MmioRead32 (Private->Base + UFS_HC_IS_OFFSET);
  Report->Hcs    = MmioRead32 (Private->Base + UFS_HC_STATUS_OFFSET);
  Report->Uecpa  = MmioRead32 (Private->Base + UFS_HC_UECPA_OFFSET);
  Report->Uecdl  = MmioRead32 (Private->Base + UFS_HC_UECDL_OFFSET);
  Report->Uecdme = MmioRead32 (Private->Base + UFS_HC_UECDME_OFFSET);
}

STATIC
EFI_STATUS
UfsQcomApplyPrelinkAttributes (
  IN EDKII_UFS_HC_DRIVER_INTERFACE  *Interface,
  IN UINT32                         Flags
  )
{
  EFI_STATUS  Status;
  UINT32      Value;

  if ((Flags & UFS_QCOM_TRIAL_LOCAL_TX_LCC) != 0) {
    Status = UfsQcomUicDme (Interface, UFS_UIC_DME_SET, UFS_PA_LOCAL_TX_LCC_ENABLE, 0, NULL);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    DEBUG ((DEBUG_INFO, "UfsQcom: PA_LOCAL_TX_LCC_ENABLE cleared before link startup\n"));
  }

  if ((Flags & UFS_QCOM_TRIAL_CORE_CLK_CTRL) != 0) {
    Status = UfsQcomUicDme (Interface, UFS_UIC_DME_GET, UFS_DME_VS_CORE_CLK_CTRL, 0, &Value);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    Value &= ~(UINT32)UFS_DME_CORE_CLK_1US_MASK;
    Value |= UFS_UNIPRO_CORE_CLK_1US_CYCLES << UFS_DME_CORE_CLK_1US_SHIFT;
    Value &= ~(UINT32)UFS_DME_CORE_CLK_DIV_EN;
    Status = UfsQcomUicDme (Interface, UFS_UIC_DME_SET, UFS_DME_VS_CORE_CLK_CTRL, Value, NULL);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    Status = UfsQcomUicDme (
               Interface,
               UFS_UIC_DME_GET,
               UFS_PA_VS_CORE_CLK_40NS_CYCLES,
               0,
               &Value
               );
    if (EFI_ERROR (Status)) {
      return Status;
    }

    Value &= ~(UINT32)UFS_PA_VS_CORE_CLK_40NS_MASK;
    Value |= UFS_UNIPRO_CORE_CLK_40NS_CYCLES;
    Status = UfsQcomUicDme (
               Interface,
               UFS_UIC_DME_SET,
               UFS_PA_VS_CORE_CLK_40NS_CYCLES,
               Value,
               NULL
               );
    if (EFI_ERROR (Status)) {
      return Status;
    }

    DEBUG ((
      DEBUG_INFO,
      "UfsQcom: core clock attributes set to %u cycles per us and %u per 40 ns\n",
      UFS_UNIPRO_CORE_CLK_1US_CYCLES,
      UFS_UNIPRO_CORE_CLK_40NS_CYCLES
      ));
  }

  return EFI_SUCCESS;
}

STATIC
UINT32
UfsQcomBandFromFlags (
  IN UINT32  Flags
  )
{
  if ((Flags & UFS_QCOM_TRIAL_SKIP_GEAR_BAND) != 0) {
    return UFS_QCOM_BAND_PHY_DEFAULT;
  }

  if ((Flags & UFS_QCOM_TRIAL_PCS_GEAR_BAND) != 0) {
    return UFS_QCOM_BAND_FF_1B;
  }

  return UFS_QCOM_BAND_BASE_TABLE;
}

STATIC
EFI_STATUS
UfsQcomRunArmedTrial (
  IN UFS_QCOM_PRIVATE               *Private,
  IN EDKII_UFS_HC_DRIVER_INTERFACE  *Interface
  )
{
  UFS_QCOM_TRIAL_REPORT  *Report;
  EFI_STATUS             Status;

  Report                    = &Private->TrialReport;
  Private->TrialReportValid = FALSE;

  Status = UfsQcomNegotiateHighSpeed (
             Private,
             Interface,
             Private->Trial.Gear,
             Private->Trial.Series,
             (Private->Trial.Flags & UFS_QCOM_TRIAL_KEEP_PEER_TACTIVATE) == 0,
             (Private->Trial.Flags & UFS_QCOM_TRIAL_SKIP_PEER_ADAPT) == 0,
             Private->Trial.Adapt,
             FALSE,
             Report
             );

  Report->Status = Status;
  if (EFI_ERROR (Status)) {
    Report->Step = UfsQcomTrialSwitch;
    DEBUG ((
      DEBUG_ERROR,
      "UfsQcom: trial HS-G%u rate %c failed after the device initialized: %r\n",
      Private->Trial.Gear,
      (Private->Trial.Series == UFS_PA_HS_MODE_A) ? 'A' : 'B',
      Status
      ));
  } else {
    Report->Step = UfsQcomTrialDone;
  }

  Report->ElapsedMicros    = UfsQcomMicros (UfsQcomTicks () - Private->TrialStart);
  UfsQcomFillLinkErrors (Private, Report);
  Private->TrialReportValid = TRUE;
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
UfsQcomArmTrial (
  IN  UFS_QCOM_CONTROL_PROTOCOL  *This,
  IN  CONST UFS_QCOM_GEAR_TRIAL  *Trial,
  OUT UFS_QCOM_TRIAL_REPORT      *Report
  )
{
  UFS_QCOM_PRIVATE      *Private;
  UFS_QCOM_PHY_TUNING   Tuning;
  EFI_STATUS            Status;
  UINT64                Start;

  if ((This == NULL) || (Trial == NULL) || (Report == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Private = BASE_CR (This, UFS_QCOM_PRIVATE, Control);
  ZeroMem (Report, sizeof (*Report));
  Start        = UfsQcomTicks ();
  Report->Step = UfsQcomTrialStopController;

  Private->TrialArmed       = FALSE;
  Private->TrialReportValid = FALSE;

  if ((Trial->Gear < 2) || (Trial->Gear > UFS_MAX_GEAR) ||
      ((Trial->Series != UFS_PA_HS_MODE_A) && (Trial->Series != UFS_PA_HS_MODE_B)))
  {
    DEBUG ((
      DEBUG_ERROR,
      "UfsQcom: trial gear 0x%x rate 0x%x out of range\n",
      Trial->Gear,
      Trial->Series
      ));
    Report->Status = EFI_INVALID_PARAMETER;
    goto Finish;
  }

  Status = UfsQcomStopController (Private);
  if (EFI_ERROR (Status)) {
    Report->Status = Status;
    goto Finish;
  }

  Tuning.Gear    = Trial->Gear;
  Tuning.Series  = Trial->Series;
  Tuning.Band    = UfsQcomBandFromFlags (Trial->Flags);
  Tuning.RawBand = Trial->Band;
  Tuning.LineCfg = Trial->LineCfg;

  Report->Step = UfsQcomTrialPhyInit;
  Status       = UfsQcomPhyInit ((UINTN)UFS_HC_BASE, (UINTN)UFS_PHY_BASE, &Tuning);
  if (EFI_ERROR (Status)) {
    Report->Status = Status;
    goto Finish;
  }

  Report->Step = UfsQcomTrialStartController;
  Status       = UfsQcomStartController (Private);
  if (EFI_ERROR (Status)) {
    Report->Status = Status;
    goto Finish;
  }

  Report->Step = UfsQcomTrialLinkStartup;
  Status       = UfsQcomLinkStartup (Private, &mUfsQcomInterface);
  if (EFI_ERROR (Status)) {
    Report->Status = Status;
    goto Finish;
  }

  Private->Trial      = *Trial;
  Private->TrialStart = Start;
  Private->TrialArmed = TRUE;

  Report->Step = UfsQcomTrialRebind;
  DEBUG ((
    DEBUG_INFO,
    "UfsQcom: trial HS-G%u rate %c armed, rebind the controller to run it\n",
    Trial->Gear,
    (Trial->Series == UFS_PA_HS_MODE_A) ? 'A' : 'B'
    ));

Finish:
  UfsQcomFillLinkErrors (Private, Report);
  Report->ElapsedMicros = UfsQcomMicros (UfsQcomTicks () - Start);
  return Report->Status;
}

STATIC
EFI_STATUS
EFIAPI
UfsQcomReadTrialReport (
  IN  UFS_QCOM_CONTROL_PROTOCOL  *This,
  OUT UFS_QCOM_TRIAL_REPORT      *Report
  )
{
  UFS_QCOM_PRIVATE  *Private;

  if ((This == NULL) || (Report == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Private = BASE_CR (This, UFS_QCOM_PRIVATE, Control);
  if (!Private->TrialReportValid) {
    ZeroMem (Report, sizeof (*Report));
    return EFI_NOT_READY;
  }

  CopyMem (Report, &Private->TrialReport, sizeof (*Report));
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
UfsQcomRecoverLink (
  IN  UFS_QCOM_CONTROL_PROTOCOL  *This,
  IN  UINT32                     Series,
  IN  UINT32                     Flags,
  OUT UFS_QCOM_TRIAL_REPORT      *Report
  )
{
  UFS_QCOM_PRIVATE      *Private;
  UFS_QCOM_PHY_TUNING   Tuning;
  EFI_STATUS            Status;
  UINT64                Start;

  if ((This == NULL) || (Report == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Private = BASE_CR (This, UFS_QCOM_PRIVATE, Control);
  ZeroMem (Report, sizeof (*Report));
  Start        = UfsQcomTicks ();
  Report->Step = UfsQcomTrialStopController;

  Private->TrialArmed       = FALSE;
  Private->TrialReportValid = FALSE;

  if ((Series != UFS_PA_HS_MODE_A) && (Series != UFS_PA_HS_MODE_B)) {
    Report->Status = EFI_INVALID_PARAMETER;
    goto Finish;
  }

  Status = UfsQcomStopController (Private);
  if (EFI_ERROR (Status)) {
    Report->Status = Status;
    goto Finish;
  }

  ZeroMem (&Tuning, sizeof (Tuning));
  Tuning.Gear    = UFS_BOOT_GEAR;
  Tuning.Series  = Series;
  Tuning.Band    = UfsQcomBandFromFlags (Flags);
  Tuning.RawBand = UFS_QCOM_BAND_RAW_UNSET;
  Tuning.LineCfg = UFS_QCOM_LINECFG_KEEP;

  Report->Step = UfsQcomTrialPhyInit;
  Status       = UfsQcomPhyInit ((UINTN)UFS_HC_BASE, (UINTN)UFS_PHY_BASE, &Tuning);
  if (EFI_ERROR (Status)) {
    Report->Status = Status;
    goto Finish;
  }

  Report->Step = UfsQcomTrialStartController;
  Status       = UfsQcomStartController (Private);
  if (EFI_ERROR (Status)) {
    Report->Status = Status;
    goto Finish;
  }

  Report->Step = UfsQcomTrialLinkStartup;
  Status       = UfsQcomLinkStartup (Private, &mUfsQcomInterface);
  if (EFI_ERROR (Status)) {
    Report->Status = Status;
    goto Finish;
  }

  Report->Step = UfsQcomTrialSwitch;
  Status       = UfsQcomNegotiateHighSpeed (
                   Private,
                   &mUfsQcomInterface,
                   1,
                   Series,
                   FALSE,
                   FALSE,
                   0,
                   FALSE,
                   Report
                   );
  Report->Status = Status;
  Report->Step   = EFI_ERROR (Status) ? UfsQcomTrialSwitch : UfsQcomTrialDone;

Finish:
  UfsQcomFillLinkErrors (Private, Report);
  Report->ElapsedMicros = UfsQcomMicros (UfsQcomTicks () - Start);
  return Report->Status;
}

STATIC
EFI_STATUS
UfsQcomSelectUniproMode (
  IN UFS_QCOM_PRIVATE  *Private
  )
{
  UINT32  Cfg1;
  UINT32  Frequency;
  UINT32  Cycles;
  EFI_STATUS  Status;

  Status = UfsQcomStopController (Private);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Cfg1 = MmioRead32 (Private->Base + UFS_HC_CFG1_OFFSET);
  MmioWrite32 (Private->Base + UFS_HC_CFG1_OFFSET, Cfg1 | UFS_HC_CFG1_QUNIPRO_SEL);

  Frequency = mUfsClocks[0].FrequencyHz / 1000000;
  Cycles    = MmioRead32 (Private->Base + UFS_HC_SYS1CLK_1US_OFFSET);
  if (Cycles != Frequency) {
    MmioWrite32 (Private->Base + UFS_HC_SYS1CLK_1US_OFFSET, Frequency);
    (VOID)MmioRead32 (Private->Base + UFS_HC_SYS1CLK_1US_OFFSET);
  }

  DEBUG ((
    DEBUG_INFO,
    "UfsQcom: CFG1 0x%08x -> 0x%08x with UniPro selected, SYS1CLK_1US 0x%x -> 0x%x\n",
    Cfg1,
    MmioRead32 (Private->Base + UFS_HC_CFG1_OFFSET),
    Cycles,
    MmioRead32 (Private->Base + UFS_HC_SYS1CLK_1US_OFFSET)
    ));
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
UfsQcomPlatformCallback (
  IN     EFI_HANDLE                            ControllerHandle,
  IN     EDKII_UFS_HC_PLATFORM_CALLBACK_PHASE  CallbackPhase,
  IN OUT VOID                                  *CallbackData
  )
{
  EDKII_UFS_HC_PLATFORM_PROTOCOL  *Platform;
  UFS_QCOM_PRIVATE                *Private;
  EDKII_UFS_HC_DRIVER_INTERFACE   *Interface;
  EFI_STATUS                      Status;

  if (CallbackData == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Status = gBS->HandleProtocol (
                  ControllerHandle,
                  &gEdkiiUfsHcPlatformProtocolGuid,
                  (VOID **)&Platform
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Private = BASE_CR (Platform, UFS_QCOM_PRIVATE, Platform);

  Interface = (EDKII_UFS_HC_DRIVER_INTERFACE *)CallbackData;

  if (CallbackPhase == EdkiiUfsHcPreLinkStartup) {
    if (Private->TrialArmed) {
      Status = UfsQcomApplyPrelinkAttributes (Interface, Private->Trial.Flags);
      if (EFI_ERROR (Status)) {
        DEBUG ((DEBUG_WARN, "UfsQcom: pre-link UniPro attributes not written: %r\n", Status));
      }
    }

    return EFI_SUCCESS;
  }

  if (CallbackPhase != EdkiiUfsHcPostLinkStartup) {
    return EFI_SUCCESS;
  }

  // EdkiiUfsHcPostLinkStartup 在设备初始化后触发，电源模式切换依赖该阶段
  if (Private->TrialArmed) {
    Private->TrialArmed = FALSE;
    (VOID)UfsQcomRunArmedTrial (Private, Interface);
    return EFI_SUCCESS;
  }

  Status = UfsQcomSetHighSpeedMode (Private, Interface);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "UfsQcom: staying in PWM mode: %r\n", Status));
  }

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
UfsQcomEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS            Status;
  UFS_QCOM_PRIVATE      *Private;
  UFS_QCOM_PHY_TUNING   Tuning;

  Private = AllocateZeroPool (sizeof (*Private));
  if (Private == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Private->Signature = UFS_QCOM_SIGNATURE;
  Private->Base      = (UINTN)UFS_HC_BASE;
  InitializeListHead (&Private->MappingList);
  InitializeListHead (&Private->AllocationList);

  Private->Hc.GetUfsHcMmioBar = UfsQcomGetUfsHcMmioBar;
  Private->Hc.AllocateBuffer  = UfsQcomAllocateBuffer;
  Private->Hc.FreeBuffer      = UfsQcomFreeBuffer;
  Private->Hc.Map             = UfsQcomMap;
  Private->Hc.Unmap           = UfsQcomUnmap;
  Private->Hc.Flush           = UfsQcomFlush;
  Private->Hc.Read            = UfsQcomRead;
  Private->Hc.Write           = UfsQcomWrite;

  Private->Platform.Version      = EDKII_UFS_HC_PLATFORM_PROTOCOL_VERSION;
  Private->Platform.OverrideHcInfo = NULL;
  Private->Platform.Callback     = UfsQcomPlatformCallback;
  Private->Platform.RefClkFreq   = EdkiiUfsCardRefClkFreq19p2Mhz;

  Private->Control.Version           = UFS_QCOM_CONTROL_PROTOCOL_VERSION;
  Private->Control.ArmTrial          = UfsQcomArmTrial;
  Private->Control.ReadTrialReport   = UfsQcomReadTrialReport;
  Private->Control.RecoverLink       = UfsQcomRecoverLink;

  mUfsQcomInterface.UfsHcProtocol     = &Private->Hc;
  mUfsQcomInterface.UfsExecUicCommand = UfsQcomExecUicCommand;

  Status = gBS->LocateProtocol (&gEfiClockProtocolGuid, NULL, (VOID **)&Private->Clock);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "UfsQcom: EFI_CLOCK_PROTOCOL not found: %r\n", Status));
    return Status;
  }

  Status = gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&Private->Cpu);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "UfsQcom: EFI_CPU_ARCH_PROTOCOL not found: %r\n", Status));
    return Status;
  }

  Status = UfsQcomPowerOn (Private);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = UfsQcomMapMmioWindow (UFS_HC_BASE, UFS_HC_SIZE);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = UfsQcomMapMmioWindow (UFS_PHY_BASE, UFS_PHY_SIZE);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = UfsQcomSelectUniproMode (Private);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  ZeroMem (&Tuning, sizeof (Tuning));
  Tuning.Gear    = UFS_BOOT_GEAR;
  Tuning.Series  = UFS_PA_HS_MODE_B;
  Tuning.Band    = UFS_QCOM_BAND_BASE_TABLE;
  Tuning.RawBand = UFS_QCOM_BAND_RAW_UNSET;
  Tuning.LineCfg = UFS_QCOM_LINECFG_KEEP;

  Status = UfsQcomPhyInit ((UINTN)UFS_HC_BASE, (UINTN)UFS_PHY_BASE, &Tuning);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "UfsQcom: PHY bring-up failed: %r\n", Status));
    return Status;
  }

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Private->Handle,
                  &gEfiDevicePathProtocolGuid,
                  &mUfsDevicePath,
                  &gEdkiiUfsHcPlatformProtocolGuid,
                  &Private->Platform,
                  &gEdkiiUfsHostControllerProtocolGuid,
                  &Private->Hc,
                  &gUfsQcomControlProtocolGuid,
                  &Private->Control,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_ERROR,
      "UfsQcom: installing the controller protocols failed: %r\n",
      Status
      ));
    return Status;
  }

  DEBUG (
    (DEBUG_INFO,
     "UfsQcom: controller at 0x%lx ready\n",
     (UINT64)Private->Base)
    );
  return EFI_SUCCESS;
}
