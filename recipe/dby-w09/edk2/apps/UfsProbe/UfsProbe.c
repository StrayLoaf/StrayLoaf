/* SPDX-License-Identifier: BSD-2-Clause-Patent */

#include <Uefi.h>
#include <Pi/PiDxeCis.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DevicePathLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiApplicationEntryPoint.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>

#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/EFIClock.h>
#include <Protocol/EFIPmicVreg.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/UfsHostController.h>
#include <Protocol/UfsHostControllerPlatform.h>

#include "../../Drivers/UfsQcomDxe/UfsQcomControl.h"

EFI_GUID  gUfsQcomControlProtocolGuid = UFS_QCOM_CONTROL_PROTOCOL_GUID;

#define UFS_BASE      0x0000000001D80000ULL
#define UFS_BASE_SIZE 0x0000000000020000ULL
#define UFS_HC_BASE   0x0000000001D84000ULL
#define UFS_HC_SIZE   0x0000000000003000ULL
#define UFS_PHY_BASE  0x0000000001D87000ULL
#define UFS_PHY_SIZE  0x0000000000001000ULL

STATIC CONST CHAR8  *mGcdMemoryTypeName[] = {
  "NonExistent",
  "Reserved",
  "SystemMemory",
  "MemoryMappedIo",
  "Io"
};

#define LOG_REGION_BASE  0x9FFF7000ULL
#define LOG_REGION_SIZE  0x00008000U
#define LOG_REGION_MAGIC 0x534C4F32U

#define XBL_LOG_BASE  0x80884000ULL
#define XBL_LOG_SIZE  0x00014000U

// 日志区由另一生产者维护；Magic 与 Size 校验头部，Written 限定有效字节
typedef struct {
  UINT32    Magic;
  UINT32    Size;
  UINT64    Written;
  UINT64    CounterStart;
} LOG_REGION_HEADER;

STATIC EFI_GUID  mHwioGuid = {
  0x9e61de7c, 0x9927, 0x4f28, { 0x9f, 0x3d, 0x32, 0x07, 0x05, 0xd8, 0x18, 0x01 }
};

// HWIO 接口槽 1 与槽 2 分别存放 MapRange 与 MapRangeByAddress
typedef
EFI_STATUS
(EFIAPI *HWIO_MAP_RANGE) (
  IN VOID         *This,
  IN CONST CHAR8  *Name,
  OUT UINT64      *Base
  );

typedef
EFI_STATUS
(EFIAPI *HWIO_MAP_RANGE_BY_ADDRESS) (
  IN VOID    *This,
  IN UINT64  Phys,
  OUT UINT64 *Base
  );

STATIC
VOID
PrintHwioMap (
  VOID
  )
{
  CONST CHAR8    *Names[] = {
    "+UFS_MEM_UFS",
    "UFS_MEM_UFS",
    "SECURITY_CONTROL",
    "PRNG_CFG_PRNG_TOP",
    "CLK_CTL",
    "PSHOLD",
    "UFS_MEM_ICE"
  };
  EFI_STATUS     Status;
  VOID           *Hwio;
  HWIO_MAP_RANGE Map;
  UINT64         Base;
  UINTN          Index;

  Hwio   = NULL;
  Status = gBS->LocateProtocol (&mHwioGuid, NULL, &Hwio);
  if (EFI_ERROR (Status) || (Hwio == NULL)) {
    Print (L"HWIO protocol: %r\n", Status);
    return;
  }

  Map = *(HWIO_MAP_RANGE *)((UINT8 *)Hwio + sizeof (UINT64));
  Print (L"HWIO interface 0x%lx, map 0x%lx\n", (UINT64)(UINTN)Hwio, (UINT64)(UINTN)Map);
  for (Index = 0; Index < ARRAY_SIZE (Names); Index++) {
    Base   = 0;
    Status = Map (Hwio, Names[Index], &Base);
    Print (L"HWIO map %a: %r base 0x%lx\n", Names[Index], Status, Base);
  }
}

STATIC
VOID
PrintUfsControllerAccess (
  VOID
  )
{
  EFI_STATUS     Status;
  VOID           *Hwio;
  HWIO_MAP_RANGE Map;
  UINT64         Base;
  UINT64         Ice;
  UINT32         Value;

  Hwio   = NULL;
  Status = gBS->LocateProtocol (&mHwioGuid, NULL, &Hwio);
  if (EFI_ERROR (Status) || (Hwio == NULL)) {
    Print (L"HWIO protocol: %r\n", Status);
    return;
  }

  Map    = *(HWIO_MAP_RANGE *)((UINT8 *)Hwio + sizeof (UINT64));
  Base   = 0;
  Status = Map (Hwio, "+UFS_MEM_UFS", &Base);
  Print (L"HWIO map +UFS_MEM_UFS: %r base 0x%lx\n", Status, Base);
  if (EFI_ERROR (Status) || (Base == 0)) {
    return;
  }

  Print (L"read 0x%lx (CAP)\n", Base);
  Value = *(volatile UINT32 *)(UINTN)Base;
  Print (L"  CAP 0x%08x\n", Value);
  Print (L"read 0x%lx (VER)\n", Base + 0x08);
  Value = *(volatile UINT32 *)(UINTN)(Base + 0x08);
  Print (L"  VER 0x%08x\n", Value);
  Print (L"read 0x%lx (HCS)\n", Base + 0x30);
  Value = *(volatile UINT32 *)(UINTN)(Base + 0x30);
  Print (L"  HCS 0x%08x\n", Value);

  Ice   = 0;
  Status = Map (Hwio, "+UFS_MEM_ICE", &Ice);
  Print (L"HWIO map +UFS_MEM_ICE: %r base 0x%lx\n", Status, Ice);
  if (EFI_ERROR (Status) || (Ice == 0)) {
    return;
  }

  Print (L"read 0x%lx (ICE)\n", Ice);
  Value = *(volatile UINT32 *)(UINTN)Ice;
  Print (L"  ICE[0] 0x%08x\n", Value);
  Print (L"read 0x%lx (ICE)\n", Ice + 0x1000);
  Value = *(volatile UINT32 *)(UINTN)(Ice + 0x1000);
  Print (L"  ICE[0x1000] 0x%08x\n", Value);
}

STATIC
VOID
WriteUfsInterruptStatus (
  VOID
  )
{
  EFI_STATUS     Status;
  VOID           *Hwio;
  HWIO_MAP_RANGE Map;
  UINT64         Base;

  Hwio   = NULL;
  Status = gBS->LocateProtocol (&mHwioGuid, NULL, &Hwio);
  if (EFI_ERROR (Status) || (Hwio == NULL)) {
    Print (L"HWIO protocol: %r\n", Status);
    return;
  }

  Map    = *(HWIO_MAP_RANGE *)((UINT8 *)Hwio + sizeof (UINT64));
  Base   = 0;
  Status = Map (Hwio, "+UFS_MEM_UFS", &Base);
  Print (L"HWIO map +UFS_MEM_UFS: %r base 0x%lx\n", Status, Base);
  if (EFI_ERROR (Status) || (Base == 0)) {
    return;
  }

  Print (L"write 0 to 0x%lx (IS)\n", Base + 0x20);
  *(volatile UINT32 *)(UINTN)(Base + 0x20) = 0;
  Print (L"  wrote, IS now 0x%08x\n", *(volatile UINT32 *)(UINTN)(Base + 0x20));
}

#define UFS_HC_CAP_OFFSET      0x00
#define UFS_HC_VER_OFFSET      0x08
#define UFS_HC_IS_OFFSET       0x20
#define UFS_HC_STATUS_OFFSET   0x30
#define UFS_HC_ENABLE_OFFSET   0x34
#define UFS_HC_UIC_CMD_OFFSET  0x90
#define UFS_HC_UIC_ARG1_OFFSET 0x94
#define UFS_HC_UIC_ARG2_OFFSET 0x98
#define UFS_HC_UIC_ARG3_OFFSET 0x9c

#define UFS_HCS_DP       BIT0
#define UFS_HCS_UTRLRDY  BIT1
#define UFS_HCS_UTMRLRDY BIT2
#define UFS_HCS_UCRDY    BIT3
#define UFS_HCE_EN       BIT0
#define UFS_IS_UCCS      BIT10

#define UFS_HC_PARAM0_OFFSET  0xD0
#define UFS_HC_CFG1_OFFSET    0xDC
#define UFS_CFG1_QUNIPRO_SEL  BIT0
#define UFS_CFG1_PHY_RESET    BIT1
#define UFS_CFG1_DEV_REF_CLK  BIT26
#define UFS_PARAM0_MAX_HS_GEAR 0x70

#define UFS_PHY_SERDES_OFFSET 0x000
#define UFS_PHY_TX_OFFSET     0x400
#define UFS_PHY_RX_OFFSET     0x600
#define UFS_PHY_PCS_OFFSET    0xC00
#define UFS_PCS_READY_STATUS  0x180
#define UFS_PCS_TX_MID_TERM1  0x1D8
#define UFS_PCS_MULTI_LANE1   0x1E0

#define UFS_UIC_DME_GET          0x01
#define UFS_UIC_DME_SET          0x02
#define UFS_UIC_DME_PEER_GET     0x03
#define UFS_UIC_DME_PEER_SET     0x04
#define UFS_UIC_DME_LINK_STARTUP 0x16

#define UFS_MIB_PA_ACTIVETXDATALANES    0x1560
#define UFS_MIB_PA_CONNECTEDTXDATALANES 0x1561
#define UFS_MIB_PA_TXGEAR               0x1568
#define UFS_MIB_PA_HSSERIES             0x156A
#define UFS_MIB_PA_PWRMODE              0x1571
#define UFS_MIB_PA_RXGEAR               0x1583
#define UFS_MIB_PA_TXHSADAPTTYPE        0x15D4

#define UFS_POLL_STEP_US  100
#define UFS_POLL_MAX_COUNT 2000

typedef struct {
  CONST CHAR8    *Name;
  UINT32         Mib;
} UFS_UIC_ATTRIBUTE;

STATIC CONST UFS_UIC_ATTRIBUTE  mUicAttributes[] = {
  { "PA_TxGear",               UFS_MIB_PA_TXGEAR               },
  { "PA_TxHSAdaptType",        UFS_MIB_PA_TXHSADAPTTYPE        },
  { "PA_HSSeries",             UFS_MIB_PA_HSSERIES             },
  { "PA_RxGear",               UFS_MIB_PA_RXGEAR               },
  { "PA_PwrMode",              UFS_MIB_PA_PWRMODE              },
  { "PA_ConnectedTxDataLanes", UFS_MIB_PA_CONNECTEDTXDATALANES },
  { "PA_ActiveTxDataLanes",    UFS_MIB_PA_ACTIVETXDATALANES    },
};

STATIC
BOOLEAN
UfsControllerBase (
  OUT UINT64  *Base
  )
{
  EFI_STATUS     Status;
  VOID           *Hwio;
  HWIO_MAP_RANGE Map;

  *Base  = 0;
  Hwio   = NULL;
  Status = gBS->LocateProtocol (&mHwioGuid, NULL, &Hwio);
  if (EFI_ERROR (Status) || (Hwio == NULL)) {
    Print (L"HWIO protocol: %r\n", Status);
    return FALSE;
  }

  Map    = *(HWIO_MAP_RANGE *)((UINT8 *)Hwio + sizeof (UINT64));
  Status = Map (Hwio, "+UFS_MEM_UFS", Base);
  Print (L"HWIO map +UFS_MEM_UFS: %r base 0x%lx\n", Status, *Base);
  return (!EFI_ERROR (Status)) && (*Base != 0);
}

STATIC
BOOLEAN
UfsMapWindowBase (
  IN  UINT64  Physical,
  OUT UINT64  *Base
  )
{
  EFI_STATUS                 Status;
  VOID                       *Hwio;
  HWIO_MAP_RANGE_BY_ADDRESS  Map;

  *Base  = 0;
  Hwio   = NULL;
  Status = gBS->LocateProtocol (&mHwioGuid, NULL, &Hwio);
  if (EFI_ERROR (Status) || (Hwio == NULL)) {
    Print (L"HWIO protocol: %r\n", Status);
    return FALSE;
  }

  Map    = *(HWIO_MAP_RANGE_BY_ADDRESS *)((UINT8 *)Hwio + 2 * sizeof (UINT64));
  Status = Map (Hwio, Physical, Base);
  Print (L"HWIO map 0x%lx: %r base 0x%lx\n", Physical, Status, *Base);
  return (!EFI_ERROR (Status)) && (*Base != 0);
}

STATIC
UINT32
UfsRead32 (
  IN UINT64  Base,
  IN UINT32  Offset
  )
{
  return *(volatile UINT32 *)(UINTN)(Base + Offset);
}

STATIC
VOID
UfsWrite32 (
  IN UINT64  Base,
  IN UINT32  Offset,
  IN UINT32  Value
  )
{
  *(volatile UINT32 *)(UINTN)(Base + Offset) = Value;
}

STATIC
BOOLEAN
ArgumentToken (
  IN  EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage,
  IN  UINTN                      Index,
  OUT CHAR16                     *Buffer,
  IN  UINTN                      Size
  )
{
  CONST CHAR16  *Text;
  CONST CHAR16  *Token;
  UINTN         Current;
  UINTN         Length;

  if ((LoadedImage->LoadOptions == NULL) || (LoadedImage->LoadOptionsSize == 0)) {
    return FALSE;
  }

  Text = (CONST CHAR16 *)LoadedImage->LoadOptions;
  for (Current = 0; ; Current++) {
    while ((*Text == L' ') || (*Text == L'\t')) {
      Text++;
    }

    if (*Text == L'\0') {
      return FALSE;
    }

    Token = Text;
    while ((*Text != L'\0') && (*Text != L' ') && (*Text != L'\t')) {
      Text++;
    }

    if (Current == Index) {
      break;
    }
  }

  Length = (UINTN)(Text - Token);
  if ((Length == 0) || (Length + 1 > Size)) {
    return FALSE;
  }

  CopyMem (Buffer, Token, Length * sizeof (CHAR16));
  Buffer[Length] = L'\0';
  return TRUE;
}

STATIC
BOOLEAN
HexArgument (
  IN  EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage,
  IN  UINTN                      Index,
  OUT UINT64                     *Value
  )
{
  CHAR16        Text[20];
  CONST CHAR16  *Digits;
  UINTN         Length;
  UINTN         Position;
  CHAR16        Digit;

  if (!ArgumentToken (LoadedImage, Index, Text, ARRAY_SIZE (Text))) {
    return FALSE;
  }

  Digits = Text;
  if ((Text[0] == L'0') && ((Text[1] == L'x') || (Text[1] == L'X'))) {
    Digits = Text + 2;
  }

  Length = StrLen (Digits);
  if (Length == 0) {
    return FALSE;
  }

  *Value = 0;
  for (Position = 0; Position < Length; Position++) {
    Digit = Digits[Position];
    if ((Digit >= L'0') && (Digit <= L'9')) {
      Digit = (CHAR16)(Digit - L'0');
    } else if ((Digit >= L'a') && (Digit <= L'f')) {
      Digit = (CHAR16)(Digit - L'a' + 10);
    } else if ((Digit >= L'A') && (Digit <= L'F')) {
      Digit = (CHAR16)(Digit - L'A' + 10);
    } else {
      return FALSE;
    }

    *Value = (*Value << 4) | Digit;
  }

  return TRUE;
}

STATIC
VOID
PrintRegisterBlock (
  IN UINT64       Base,
  IN UINT32       Offset,
  IN UINT32       Count,
  IN CONST CHAR8  *Name
  )
{
  UINT32  Index;
  UINT32  Column;

  Print (L"  %a 0x%03x, %u words\n", Name, Offset, Count);
  for (Index = 0; Index < Count; Index += 4) {
    Print (L"    %04x:", Offset + Index * sizeof (UINT32));
    for (Column = 0; (Column < 4) && (Index + Column < Count); Column++) {
      Print (L" %08x", UfsRead32 (Base, Offset + (Index + Column) * sizeof (UINT32)));
    }

    Print (L"\n");
  }
}

STATIC
VOID
PrintUfsRegisters (
  VOID
  )
{
  UINT64  Hc;
  UINT64  Phy;
  UINT32  Param0;
  UINT32  Cfg1;

  if (!UfsMapWindowBase (UFS_HC_BASE, &Hc)) {
    return;
  }

  Param0 = UfsRead32 (Hc, UFS_HC_PARAM0_OFFSET);
  Cfg1   = UfsRead32 (Hc, UFS_HC_CFG1_OFFSET);
  Print (L"UFS HC 0x%lx\n", UFS_HC_BASE);
  Print (L"  IS 0x%08x  HCS 0x%08x  HCE 0x%08x\n",
    UfsRead32 (Hc, UFS_HC_IS_OFFSET),
    UfsRead32 (Hc, UFS_HC_STATUS_OFFSET),
    UfsRead32 (Hc, UFS_HC_ENABLE_OFFSET)
    );
  Print (L"  CAP 0x%08x  VER 0x%08x\n",
    UfsRead32 (Hc, UFS_HC_CAP_OFFSET),
    UfsRead32 (Hc, UFS_HC_VER_OFFSET)
    );
  Print (L"  PARAM0 0x%08x  max HS gear %u\n", Param0, (Param0 & UFS_PARAM0_MAX_HS_GEAR) >> 4);
  Print (L"  CFG1 0x%08x  QUNIPRO_SEL %u  PHY_SOFT_RESET %u  DEV_REF_CLK %u\n",
    Cfg1,
    (Cfg1 & UFS_CFG1_QUNIPRO_SEL) != 0,
    (Cfg1 & UFS_CFG1_PHY_RESET) != 0,
    (Cfg1 & UFS_CFG1_DEV_REF_CLK) != 0
    );

  if (!UfsMapWindowBase (UFS_PHY_BASE, &Phy)) {
    return;
  }

  Print (L"UFS PHY 0x%lx\n", UFS_PHY_BASE);
  PrintRegisterBlock (Phy, UFS_PHY_SERDES_OFFSET, 8, "SerDes COM low");
  PrintRegisterBlock (Phy, UFS_PHY_SERDES_OFFSET + 0x090, 40, "SerDes COM PLL");
  PrintRegisterBlock (Phy, UFS_PHY_TX_OFFSET, 8, "TX lane 0");
  PrintRegisterBlock (Phy, UFS_PHY_RX_OFFSET, 12, "RX lane 0");
  PrintRegisterBlock (Phy, UFS_PHY_PCS_OFFSET, 8, "PCS");
  Print (
    L"  PCS READY_STATUS 0x%08x  TX_MID_TERM_CTRL1 0x%08x  MULTI_LANE_CTRL1 0x%08x\n",
    UfsRead32 (Phy, UFS_PHY_PCS_OFFSET + UFS_PCS_READY_STATUS),
    UfsRead32 (Phy, UFS_PHY_PCS_OFFSET + UFS_PCS_TX_MID_TERM1),
    UfsRead32 (Phy, UFS_PHY_PCS_OFFSET + UFS_PCS_MULTI_LANE1)
    );
  Print (
    L"  TX_LANE_MODE_1 0x%08x (0x484)\n",
    UfsRead32 (Phy, UFS_PHY_TX_OFFSET + 0x084)
    );
  Print (
    L"  COM C_READY_STATUS (PLL) 0x%08x (0x178)\n",
    UfsRead32 (Phy, UFS_PHY_SERDES_OFFSET + 0x178)
    );
}

STATIC
BOOLEAN
WriteUfsRegister (
  IN EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage,
  IN UINT64                     Physical,
  IN UINT64                     Size,
  IN CONST CHAR16               *Name
  )
{
  UINT64  Base;
  UINT64  Offset;
  UINT64  Value;
  BOOLEAN HasValue;

  if (!HexArgument (LoadedImage, 2, &Offset)) {
    Print (L"usage: %s <offset> [value], both hexadecimal\n", Name);
    return FALSE;
  }

  if ((Offset + sizeof (UINT32) > Size) || ((Offset & (sizeof (UINT32) - 1)) != 0)) {
    Print (L"offset 0x%lx outside the window or not word aligned\n", Offset);
    return FALSE;
  }

  HasValue = HexArgument (LoadedImage, 3, &Value);
  if (!UfsMapWindowBase (Physical, &Base)) {
    return FALSE;
  }

  if (!HasValue) {
    Print (
      L"read 0x%lx (0x%lx + 0x%lx) = 0x%08x\n",
      Physical + Offset,
      Physical,
      Offset,
      UfsRead32 (Base, (UINT32)Offset)
      );
    return TRUE;
  }

  Print (
    L"write 0x%08x to 0x%lx (0x%lx + 0x%lx)\n",
    (UINT32)Value,
    Physical + Offset,
    Physical,
    Offset
    );
  UfsWrite32 (Base, (UINT32)Offset, (UINT32)Value);
  Print (L"  readback 0x%08x\n", UfsRead32 (Base, (UINT32)Offset));
  return TRUE;
}

STATIC
VOID
PrintUicState (
  VOID
  )
{
  UINT64  Base;
  UINT32  Cap;
  UINT32  Hcs;
  UINT32  Hce;
  UINT32  Is;

  if (!UfsControllerBase (&Base)) {
    return;
  }

  Cap = UfsRead32 (Base, UFS_HC_CAP_OFFSET);
  Hcs = UfsRead32 (Base, UFS_HC_STATUS_OFFSET);
  Hce = UfsRead32 (Base, UFS_HC_ENABLE_OFFSET);
  Is  = UfsRead32 (Base, UFS_HC_IS_OFFSET);

  Print (L"CAP 0x%08x  VER 0x%08x\n", Cap, UfsRead32 (Base, UFS_HC_VER_OFFSET));
  Print (
    L"  UTRs %u, UTMRs %u, 64-bit addressing %u\n",
    (Cap & 0x1F) + 1,
    ((Cap >> 16) & 0x7) + 1,
    (Cap >> 24) & 0x1
    );
  Print (
    L"HCS 0x%08x  DP %u  UTRLRDY %u  UTMRLRDY %u  UCRDY %u\n",
    Hcs,
    (Hcs & UFS_HCS_DP) != 0,
    (Hcs & UFS_HCS_UTRLRDY) != 0,
    (Hcs & UFS_HCS_UTMRLRDY) != 0,
    (Hcs & UFS_HCS_UCRDY) != 0
    );
  Print (L"HCE 0x%08x  HCE %u\n", Hce, (Hce & UFS_HCE_EN) != 0);
  Print (L"IS  0x%08x  UCCS %u\n", Is, (Is & UFS_IS_UCCS) != 0);
}

STATIC
BOOLEAN
UfsPollUicComplete (
  IN UINT64  Base
  )
{
  UINT32  Index;

  for (Index = 0; Index < UFS_POLL_MAX_COUNT; Index++) {
    if ((UfsRead32 (Base, UFS_HC_IS_OFFSET) & UFS_IS_UCCS) != 0) {
      return TRUE;
    }

    gBS->Stall (UFS_POLL_STEP_US);
  }

  return FALSE;
}

STATIC
BOOLEAN
UfsRunUicCommand (
  IN  UINT64  Base,
  IN  UINT32  Opcode,
  IN  UINT32  Arg1,
  IN  UINT32  Arg3,
  OUT UINT32  *Result2,
  OUT UINT32  *Result3
  )
{
  UINT32  Hcs;
  UINT32  Is;

  *Result2 = 0;
  *Result3 = 0;

  Hcs = UfsRead32 (Base, UFS_HC_STATUS_OFFSET);
  if ((Hcs & UFS_HCS_UCRDY) == 0) {
    Print (L"  HCS 0x%08x, UCRDY clear: UIC command skipped\n", Hcs);
    return FALSE;
  }

  Is = UfsRead32 (Base, UFS_HC_IS_OFFSET);
  if ((Is & UFS_IS_UCCS) != 0) {
    UfsWrite32 (Base, UFS_HC_IS_OFFSET, UFS_IS_UCCS);
  }

  Print (L"  UIC opcode 0x%02x arg1 0x%08x arg3 0x%08x\n", Opcode, Arg1, Arg3);
  UfsWrite32 (Base, UFS_HC_UIC_ARG1_OFFSET, Arg1);
  UfsWrite32 (Base, UFS_HC_UIC_ARG3_OFFSET, Arg3);
  UfsWrite32 (Base, UFS_HC_UIC_ARG2_OFFSET, 0);
  UfsWrite32 (Base, UFS_HC_UIC_CMD_OFFSET, Opcode);

  if (!UfsPollUicComplete (Base)) {
    Print (L"  UIC command did not complete, IS 0x%08x\n", UfsRead32 (Base, UFS_HC_IS_OFFSET));
    return FALSE;
  }

  *Result2 = UfsRead32 (Base, UFS_HC_UIC_ARG2_OFFSET);
  *Result3 = UfsRead32 (Base, UFS_HC_UIC_ARG3_OFFSET);
  Print (L"  result code %u, arg3 0x%08x\n", *Result2 & 0xFF, *Result3);
  return TRUE;
}

STATIC
VOID
RunUicLinkStartup (
  VOID
  )
{
  UINT64                   Base;
  UINT32                   Hcs;
  UINT32                   Hce;
  UINT32                   Arg2;
  UINT32                   Arg3;
  UINT32                   Index;
  CONST UFS_UIC_ATTRIBUTE  *Attribute;

  if (!UfsControllerBase (&Base)) {
    return;
  }

  Hce = UfsRead32 (Base, UFS_HC_ENABLE_OFFSET);
  Print (L"HCE 0x%08x\n", Hce);
  if ((Hce & UFS_HCE_EN) == 0) {
    Print (L"write HCE=1 to 0x%lx\n", Base + UFS_HC_ENABLE_OFFSET);
    UfsWrite32 (Base, UFS_HC_ENABLE_OFFSET, UFS_HCE_EN);
    Hcs = 0;
    for (Index = 0; Index < UFS_POLL_MAX_COUNT; Index++) {
      Hcs = UfsRead32 (Base, UFS_HC_STATUS_OFFSET);
      if ((Hcs & UFS_HCS_UCRDY) != 0) {
        break;
      }

      gBS->Stall (UFS_POLL_STEP_US);
    }

    Print (L"  HCS 0x%08x after enabling\n", Hcs);
    if ((Hcs & UFS_HCS_UCRDY) == 0) {
      Print (L"UCRDY never came up: clocks, power domain or register window\n");
      return;
    }
  }

  Print (L"DME_LINKSTARTUP:\n");
  if (!UfsRunUicCommand (Base, UFS_UIC_DME_LINK_STARTUP, 0, 0, &Arg2, &Arg3)) {
    return;
  }

  if ((Arg2 & 0xFF) != 0) {
    Print (L"link startup failed with code %u\n", Arg2 & 0xFF);
    return;
  }

  Print (L"DME_GET attributes:\n");
  for (Index = 0; Index < ARRAY_SIZE (mUicAttributes); Index++) {
    Attribute = &mUicAttributes[Index];
    if (!UfsRunUicCommand (Base, UFS_UIC_DME_GET, Attribute->Mib << 16, 0, &Arg2, &Arg3)) {
      return;
    }

    Print (L"    %a = %u\n", Attribute->Name, Arg3 & 0xFF);
  }
}

STATIC
VOID
PrintUicGears (
  VOID
  )
{
  UINT64                   Base;
  UINT32                   Arg2;
  UINT32                   Arg3;
  UINTN                    Index;
  CONST UFS_UIC_ATTRIBUTE  *Attribute;

  if (!UfsControllerBase (&Base)) {
    return;
  }

  Print (L"DME_GET attributes:\n");
  for (Index = 0; Index < ARRAY_SIZE (mUicAttributes); Index++) {
    Attribute = &mUicAttributes[Index];
    if (!UfsRunUicCommand (Base, UFS_UIC_DME_GET, Attribute->Mib << 16, 0, &Arg2, &Arg3)) {
      return;
    }

    Print (L"  %a = %u (result %u)\n", Attribute->Name, Arg3 & 0xFF, Arg2 & 0xFF);
  }
}

STATIC
VOID
RunDmeCommand (
  IN EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage
  )
{
  UINT64  Base;
  UINT64  Mib;
  UINT64  Value;
  UINT32  Opcode;
  UINT32  Arg2;
  UINT32  Arg3;
  CHAR16  Action[16];

  if (!ArgumentToken (LoadedImage, 2, Action, ARRAY_SIZE (Action)) ||
      !HexArgument (LoadedImage, 3, &Mib))
  {
    Print (L"dme <get|peer|set|peerset> <mib> [value]\n");
    return;
  }

  Value = 0;
  if (StrCmp (Action, L"get") == 0) {
    Opcode = UFS_UIC_DME_GET;
  } else if (StrCmp (Action, L"peer") == 0) {
    Opcode = UFS_UIC_DME_PEER_GET;
  } else if (StrCmp (Action, L"set") == 0) {
    Opcode = UFS_UIC_DME_SET;
    if (!HexArgument (LoadedImage, 4, &Value)) {
      Print (L"dme set <mib> <value>\n");
      return;
    }
  } else if (StrCmp (Action, L"peerset") == 0) {
    Opcode = UFS_UIC_DME_PEER_SET;
    if (!HexArgument (LoadedImage, 4, &Value)) {
      Print (L"dme peerset <mib> <value>\n");
      return;
    }
  } else {
    Print (L"dme <get|peer|set|peerset> <mib> [value]\n");
    return;
  }

  if (!UfsControllerBase (&Base)) {
    return;
  }

  if (!UfsRunUicCommand (Base, Opcode, (UINT32)Mib << 16, (UINT32)Value, &Arg2, &Arg3)) {
    return;
  }

  Print (
    L"  result 0x%02x UPMCRS 0x%x arg3 0x%08x\n",
    Arg2 & 0xFF,
    (UfsRead32 (Base, UFS_HC_STATUS_OFFSET) >> 8) & 0x7,
    Arg3
    );
}

STATIC
CONST CHAR16 *
TrialStepName (
  IN UINT32  Step
  )
{
  switch (Step) {
    case UfsQcomTrialStopController:
      return L"stop controller";
    case UfsQcomTrialPhyInit:
      return L"write PHY tables";
    case UfsQcomTrialStartController:
      return L"start controller";
    case UfsQcomTrialLinkStartup:
      return L"link startup";
    case UfsQcomTrialRebind:
      return L"waiting for the rebind";
    case UfsQcomTrialSwitch:
      return L"power mode change";
    case UfsQcomTrialDone:
      return L"done";
    default:
      return L"?";
  }
}

STATIC
VOID
PrintTrialReport (
  IN UFS_QCOM_TRIAL_REPORT  *Report
  )
{
  Print (
    L"  status %r, stopped at %u (%s), after %lu us\n",
    Report->Status,
    Report->Step,
    TrialStepName (Report->Step),
    Report->ElapsedMicros
    );
  Print (
    L"  caps host HS-G%u, device HS-G%u, %u lanes\n",
    Report->HostGear,
    Report->DeviceGear,
    Report->Lanes
    );
  Print (
    L"  local power mode 0x%04x, HS-G%u, %u lanes, M-TX FSM %u M-RX FSM %u\n",
    Report->LocalPwrMode,
    Report->LocalGear,
    Report->LocalLanes,
    Report->LocalTxFsm,
    Report->LocalRxFsm
    );
  if (Report->PeerAnswered) {
    Print (L"  peer power mode 0x%04x, HS-G%u\n", Report->PeerPwrMode, Report->PeerGear);
  } else {
    Print (L"  the peer does not answer\n");
  }

  Print (
    L"  IS 0x%08x HCS 0x%08x UECPA 0x%08x UECDL 0x%08x UECDME 0x%08x\n",
    Report->Is,
    Report->Hcs,
    Report->Uecpa,
    Report->Uecdl,
    Report->Uecdme
    );
}

STATIC
EFI_STATUS
LocateControlProtocol (
  OUT EFI_HANDLE                 *Handle,
  OUT UFS_QCOM_CONTROL_PROTOCOL  **Control
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  *Handles;
  UINTN       Count;

  Handles = NULL;
  Count   = 0;
  Status  = gBS->LocateHandleBuffer (
                    ByProtocol,
                    &gUfsQcomControlProtocolGuid,
                    NULL,
                    &Count,
                    &Handles
                    );
  if (EFI_ERROR (Status) || (Count == 0)) {
    return EFI_ERROR (Status) ? Status : EFI_NOT_FOUND;
  }

  Status = gBS->HandleProtocol (Handles[0], &gUfsQcomControlProtocolGuid, (VOID **)Control);
  if (!EFI_ERROR (Status)) {
    *Handle = Handles[0];
  }

  FreePool (Handles);
  return Status;
}

STATIC
VOID
RunGearTrial (
  IN EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage
  )
{
  EFI_STATUS                 Status;
  EFI_HANDLE                 Handle;
  UFS_QCOM_CONTROL_PROTOCOL  *Control;
  UFS_QCOM_GEAR_TRIAL        Trial;
  UFS_QCOM_TRIAL_REPORT      Report;
  UINT64                     Gear;
  UINT64                     Rate;
  UINT64                     Adapt;
  UINT64                     Flags;
  UINT64                     Value;

  if (!HexArgument (LoadedImage, 2, &Gear) || !HexArgument (LoadedImage, 3, &Rate)) {
    Print (L"trial <gear> <rate> [adapt] [flags] [hsband] [linecfg]\n");
    Print (L"  gear 2..4, rate 1 = Rate A, 2 = Rate B, all hexadecimal\n");
    Print (L"  flags 1 = PCS gear band 0xFF/0x1B, 2 = keep the peer PA_TACTIVATE, 4 = skip PA_PEERRXHSADAPTINITIAL\n");
    Print (L"        8 = clear PA_LOCAL_TX_LCC_ENABLE before link startup, 16 = write the core clock attributes\n");
    Print (L"        32 = leave the TX gear band at its PHY reset value\n");
    Print (L"  hsband overrides TX_HS_GEAR_BAND with a raw value, linecfg 1 = disable RX LineCfg, 2 = enable\n");
    return;
  }

  Adapt = 0;
  Flags = 0;
  (VOID)HexArgument (LoadedImage, 4, &Adapt);
  (VOID)HexArgument (LoadedImage, 5, &Flags);

  Status = LocateControlProtocol (&Handle, &Control);
  if (EFI_ERROR (Status)) {
    Print (L"UfsQcom control protocol: %r\n", Status);
    return;
  }

  ZeroMem (&Trial, sizeof (Trial));
  Trial.Gear    = (UINT32)Gear;
  Trial.Series  = (UINT32)Rate;
  Trial.Adapt   = (UINT32)Adapt;
  Trial.Flags   = (UINT32)Flags;
  Trial.Band    = UFS_QCOM_BAND_RAW_UNSET;
  Trial.LineCfg = UFS_QCOM_LINECFG_KEEP;
  if (HexArgument (LoadedImage, 6, &Value)) {
    Trial.Band = (UINT32)Value;
  }

  if (HexArgument (LoadedImage, 7, &Value)) {
    Trial.LineCfg = (UINT32)Value;
  }

  Print (
    L"trial gear HS-G%u, rate %c, adapt 0x%x, flags 0x%x, hsband 0x%x, linecfg %u\n",
    Trial.Gear,
    (Trial.Series == UFS_QCOM_HS_RATE_A) ? 'A' : 'B',
    Trial.Adapt,
    Trial.Flags,
    Trial.Band,
    Trial.LineCfg
    );

  Status = Control->ArmTrial (Control, &Trial, &Report);
  if (EFI_ERROR (Status)) {
    PrintTrialReport (&Report);
    return;
  }

  Print (L"  armed at step %u (%s), rebinding the controller\n", Report.Step, TrialStepName (Report.Step));

  Status = gBS->DisconnectController (Handle, NULL, NULL);
  Print (L"  disconnect: %r\n", Status);
  if (EFI_ERROR (Status)) {
    Print (L"  the controller was not disconnected, the trial did not run\n");
    return;
  }

  Status = gBS->ConnectController (Handle, NULL, NULL, FALSE);
  Print (L"  connect: %r\n", Status);

  Status = Control->ReadTrialReport (Control, &Report);
  if (EFI_ERROR (Status)) {
    Print (L"  report: %r, the rebind did not reach the power mode change\n", Status);
    return;
  }

  PrintTrialReport (&Report);
  Print (L"  run connect -r for the block devices, then map -r\n");
}

STATIC
VOID
RunLinkRecovery (
  IN EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage
  )
{
  EFI_STATUS                 Status;
  EFI_HANDLE                 Handle;
  UFS_QCOM_CONTROL_PROTOCOL  *Control;
  UFS_QCOM_TRIAL_REPORT      Report;
  UINT64                     Rate;
  UINT64                     Flags;

  if (!HexArgument (LoadedImage, 2, &Rate)) {
    Print (L"recover <rate> [flags]\n");
    Print (L"  rate 1 = Rate A, 2 = Rate B, both hexadecimal\n");
    Print (L"  flags 1 = PCS gear band 0xFF/0x1B, 32 = leave the TX gear band at its reset value\n");
    return;
  }

  Flags = 0;
  (VOID)HexArgument (LoadedImage, 3, &Flags);

  Status = LocateControlProtocol (&Handle, &Control);
  if (EFI_ERROR (Status)) {
    Print (L"UfsQcom control protocol: %r\n", Status);
    return;
  }

  Print (L"recover rate %c, flags 0x%x\n", (Rate == UFS_QCOM_HS_RATE_A) ? 'A' : 'B', (UINT32)Flags);

  Status = Control->RecoverLink (Control, (UINT32)Rate, (UINT32)Flags, &Report);
  PrintTrialReport (&Report);
  if (!EFI_ERROR (Status)) {
    Print (L"  the link is back in PWM-G1\n");
  }
}

STATIC
VOID
PrintXblLog (
  VOID
  )
{
  CONST UINT8  *Region;
  UINTN        Offset;
  CHAR8        Text[81];
  UINTN        Length;
  UINTN        Printed;
  UINT8        Byte;

  Region  = (CONST UINT8 *)(UINTN)XBL_LOG_BASE;
  Length  = 0;
  Printed = 0;
  for (Offset = 0; Offset < XBL_LOG_SIZE; Offset++) {
    Byte = Region[Offset];
    if ((Byte >= 0x20) && (Byte < 0x7F)) {
      if (Length < sizeof (Text) - 1) {
        Text[Length++] = (CHAR8)Byte;
      }

      continue;
    }

    if (Length >= 8) {
      Text[Length] = '\0';
      Print (L"%a\n", Text);
      Printed++;
      if (Printed >= 400) {
        Print (L"-- truncated --\n");
        return;
      }
    }

    Length = 0;
  }
}

STATIC
VOID
PrintLoadedImages (
  VOID
  )
{
  EFI_STATUS                 Status;
  EFI_HANDLE                 *Handles;
  UINTN                      Count;
  UINTN                      Index;
  EFI_LOADED_IMAGE_PROTOCOL  *Loaded;
  CHAR16                     *Text;

  Handles = NULL;
  Count   = 0;
  Status  = gBS->LocateHandleBuffer (
                   ByProtocol,
                   &gEfiLoadedImageProtocolGuid,
                   NULL,
                   &Count,
                   &Handles
                   );
  if (EFI_ERROR (Status)) {
    Print (L"LoadedImage handles: %r\n", Status);
    return;
  }

  for (Index = 0; Index < Count; Index++) {
    Loaded = NULL;
    Status = gBS->HandleProtocol (Handles[Index], &gEfiLoadedImageProtocolGuid, (VOID **)&Loaded);
    if (EFI_ERROR (Status) || (Loaded == NULL)) {
      continue;
    }

    Text = ConvertDevicePathToText (Loaded->FilePath, FALSE, FALSE);
    Print (
      L"  0x%08lx  0x%08lx  %s\n",
      (UINT64)(UINTN)Loaded->ImageBase,
      (UINT64)Loaded->ImageSize,
      Text != NULL ? Text : L"(no path)"
      );
    if (Text != NULL) {
      FreePool (Text);
    }
  }

  FreePool (Handles);
}

STATIC CONST CHAR8  *mLogKeywords[] = {
  "ufs", "phy", "scsi", "blockio", "hce", "hcs", "uic", "dme",
  "start failed", "unsupported", "error", "fail", "timeout",
  "exception", "synchronous", "esr", "elr", " pc 0x", "stack dump",
  "  x", "  v", "  sp 0x", "cdb", "ocs", "sense"
};

#define LOG_LINE_PRINT_MAX 160
#define LOG_MATCH_MAX      90
#define LOG_TAIL_SIZE      400

STATIC
CHAR8
ToLowerAscii (
  IN CHAR8  Ch
  )
{
  if ((Ch >= 'A') && (Ch <= 'Z')) {
    return (CHAR8)(Ch - 'A' + 'a');
  }

  return Ch;
}

STATIC
BOOLEAN
LogLineMatches (
  IN CONST CHAR8  *Line,
  IN UINTN        Length
  )
{
  UINTN  Key;
  UINTN  Index;
  UINTN  KeyIndex;
  UINTN  KeyLength;

  for (Key = 0; Key < ARRAY_SIZE (mLogKeywords); Key++) {
    KeyLength = AsciiStrLen (mLogKeywords[Key]);
    for (Index = 0; (Index + KeyLength) <= Length; Index++) {
      for (KeyIndex = 0; KeyIndex < KeyLength; KeyIndex++) {
        if (ToLowerAscii (Line[Index + KeyIndex]) != mLogKeywords[Key][KeyIndex]) {
          break;
        }
      }

      if (KeyIndex == KeyLength) {
        return TRUE;
      }
    }
  }

  return FALSE;
}

STATIC
VOID
PrintLogBytes (
  IN CONST UINT8  *Data,
  IN UINTN        Length,
  IN CHAR8        *Text
  )
{
  UINTN  Offset;
  UINTN  LineLength;

  Offset = 0;
  while (Offset < Length) {
    LineLength = 0;
    while ((Offset + LineLength < Length) && (Data[Offset + LineLength] != '\n')) {
      LineLength++;
    }

    if (LineLength > LOG_LINE_PRINT_MAX) {
      LineLength = LOG_LINE_PRINT_MAX;
    }

    CopyMem (Text, Data + Offset, LineLength);
    Text[LineLength]     = '\n';
    Text[LineLength + 1] = '\0';
    Print (L"%a", Text);
    gBS->Stall (2000);

    Offset += LineLength;
    while ((Offset < Length) && (Data[Offset] != '\n')) {
      Offset++;
    }

    Offset++;
  }
}

STATIC
VOID
PrintDebugLog (
  VOID
  )
{
  LOG_REGION_HEADER  *Header;
  CONST UINT8        *Data;
  UINTN              Capacity;
  UINTN              Length;
  UINTN              Offset;
  UINTN              LineStart;
  UINTN              LineLength;
  UINTN              Matches;
  UINTN              TailStart;
  CHAR8              *Text;

  Header = (LOG_REGION_HEADER *)(UINTN)LOG_REGION_BASE;
  if ((Header->Magic != LOG_REGION_MAGIC) || (Header->Size != LOG_REGION_SIZE)) {
    Print (L"debug log: no buffer (magic 0x%08x size 0x%08x)\n", Header->Magic, Header->Size);
    return;
  }

  Capacity = LOG_REGION_SIZE - sizeof (*Header);
  Length   = Header->Written < Capacity ? (UINTN)Header->Written : Capacity;
  Data     = (CONST UINT8 *)(UINTN)LOG_REGION_BASE + sizeof (*Header);
  Print (L"debug log: %u of %u bytes\n", Length, Capacity);

  Text = AllocatePool (LOG_LINE_PRINT_MAX + 4);
  if (Text == NULL) {
    return;
  }

  Print (L"matching lines:\n");
  Matches   = 0;
  LineStart = 0;
  for (Offset = 0; Offset <= Length; Offset++) {
    if ((Offset < Length) && (Data[Offset] != '\n')) {
      continue;
    }

    LineLength = Offset - LineStart;
    if ((LineLength > 0) && LogLineMatches ((CONST CHAR8 *)Data + LineStart, LineLength)) {
      Matches++;
      if (Matches <= LOG_MATCH_MAX) {
        PrintLogBytes (Data + LineStart, LineLength, Text);
      }
    }

    LineStart = Offset + 1;
  }

  if (Matches > LOG_MATCH_MAX) {
    Print (L"-- %u more matching lines\n", Matches - LOG_MATCH_MAX);
  } else if (Matches == 0) {
    Print (L"-- none\n");
  }

  TailStart = Length > LOG_TAIL_SIZE ? Length - LOG_TAIL_SIZE : 0;
  Print (L"tail from %u:\n", TailStart);
  PrintLogBytes (Data + TailStart, Length - TailStart, Text);

  FreePool (Text);
  Print (L"-- end of debug log --\n");
}

STATIC
VOID
ClearDebugLog (
  VOID
  )
{
  LOG_REGION_HEADER  *Header;

  Header = (LOG_REGION_HEADER *)(UINTN)LOG_REGION_BASE;
  if (Header->Magic != LOG_REGION_MAGIC) {
    Print (L"debug log: no buffer\n");
    return;
  }

  Header->Written = 0;
  Print (L"debug log cleared\n");
}

#define LOG_CHUNK_SIZE   64
#define LOG_CHUNK_STALL  2000

STATIC
VOID
PrintLogChunks (
  IN CONST UINT8  *Data,
  IN UINTN        Length
  )
{
  CHAR8  Text[LOG_CHUNK_SIZE + 1];
  UINTN  Offset;
  UINTN  Chunk;

  for (Offset = 0; Offset < Length; Offset += Chunk) {
    Chunk = Length - Offset;
    if (Chunk > LOG_CHUNK_SIZE) {
      Chunk = LOG_CHUNK_SIZE;
    }

    CopyMem (Text, Data + Offset, Chunk);
    Text[Chunk] = '\0';
    Print (L"%a", Text);
    gBS->Stall (LOG_CHUNK_STALL);
  }
}

STATIC
VOID
PrintDebugLogRange (
  IN EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage
  )
{
  LOG_REGION_HEADER  *Header;
  CONST UINT8        *Data;
  UINTN              Capacity;
  UINTN              Length;
  UINT64             Offset;
  UINT64             Want;

  Header = (LOG_REGION_HEADER *)(UINTN)LOG_REGION_BASE;
  if ((Header->Magic != LOG_REGION_MAGIC) || (Header->Size != LOG_REGION_SIZE)) {
    Print (L"debug log: no buffer (magic 0x%08x size 0x%08x)\n", Header->Magic, Header->Size);
    return;
  }

  if (!HexArgument (LoadedImage, 2, &Offset)) {
    Print (L"usage: lograw <offset> [length], hexadecimal, offset from the first logged byte\n");
    return;
  }

  Capacity = LOG_REGION_SIZE - sizeof (*Header);
  Length   = Header->Written < Capacity ? (UINTN)Header->Written : Capacity;
  Data     = (CONST UINT8 *)(UINTN)LOG_REGION_BASE + sizeof (*Header);
  Print (L"debug log: %u of %u bytes\n", Length, Capacity);

  if (Offset >= Length) {
    Print (L"offset 0x%lx is past the %u bytes written\n", Offset, Length);
    return;
  }

  Want = Length - Offset;
  if (HexArgument (LoadedImage, 3, &Want) && (Want > Length - Offset)) {
    Want = Length - Offset;
  }

  Print (L"range 0x%lx + 0x%lx:\n", Offset, Want);
  PrintLogChunks (Data + Offset, (UINTN)Want);
  Print (L"\n-- end of range --\n");
}

STATIC
VOID
PrintHwioMapByAddress (
  VOID
  )
{
  STATIC CONST UINT64  Addresses[] = {
    0x0000000001D84000ULL,
    0x0000000001D80000ULL,
    0x0000000000790000ULL,
    0x0000000000100000ULL
  };
  EFI_STATUS                 Status;
  VOID                       *Hwio;
  HWIO_MAP_RANGE_BY_ADDRESS  Map;
  UINT64                     Base;
  UINTN                      Index;

  Hwio   = NULL;
  Status = gBS->LocateProtocol (&mHwioGuid, NULL, &Hwio);
  if (EFI_ERROR (Status) || (Hwio == NULL)) {
    Print (L"HWIO protocol: %r\n", Status);
    return;
  }

  Map = *(HWIO_MAP_RANGE_BY_ADDRESS *)((UINT8 *)Hwio + 2 * sizeof (UINT64));
  for (Index = 0; Index < ARRAY_SIZE (Addresses); Index++) {
    Base   = 0;
    Status = Map (Hwio, Addresses[Index], &Base);
    Print (L"HWIO map by address 0x%lx: %r base 0x%lx\n", Addresses[Index], Status, Base);
  }
}

STATIC
VOID
PrintMemorySpace (
  IN UINT64  Base,
  IN UINT64  Size
  )
{
  EFI_STATUS                       Status;
  EFI_GCD_MEMORY_SPACE_DESCRIPTOR  Descriptor;
  CONST CHAR8                      *Name;

  Status = gDS->GetMemorySpaceDescriptor (Base, &Descriptor);
  if (EFI_ERROR (Status)) {
    Print (L"  0x%011lx + 0x%05lx  not in GCD (%r)\n", Base, Size, Status);
    return;
  }

  Name = "Unknown";
  if (Descriptor.GcdMemoryType < ARRAY_SIZE (mGcdMemoryTypeName)) {
    Name = mGcdMemoryTypeName[Descriptor.GcdMemoryType];
  }

  Print (
    L"  0x%011lx + 0x%05lx  type %a  attr 0x%lx  descriptor 0x%lx + 0x%lx\n",
    Base,
    Size,
    Name,
    Descriptor.Attributes,
    Descriptor.BaseAddress,
    Descriptor.Length
    );
}

STATIC
CONST CHAR16 *
DriverPath (
  IN EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage
  )
{
  CHAR16  *Text;
  CHAR16  *Last;
  UINTN   Tokens;

  if ((LoadedImage->LoadOptions == NULL) || (LoadedImage->LoadOptionsSize == 0)) {
    return NULL;
  }

  Text   = (CHAR16 *)LoadedImage->LoadOptions;
  Last   = NULL;
  Tokens = 0;
  while (*Text != L'\0') {
    while ((*Text == L' ') || (*Text == L'\t')) {
      Text++;
    }

    if (*Text == L'\0') {
      break;
    }

    Last = Text;
    Tokens++;
    while ((*Text != L'\0') && (*Text != L' ') && (*Text != L'\t')) {
      Text++;
    }
  }

  return (Tokens >= 2) ? Last : NULL;
}

STATIC
EFI_STATUS
StartImageAtPath (
  IN EFI_HANDLE                ImageHandle,
  IN EFI_DEVICE_PATH_PROTOCOL  *DevicePath
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  DriverHandle;
  UINTN       ExitDataSize;
  CHAR16      *ExitData;

  DriverHandle = NULL;
  Status       = gBS->LoadImage (FALSE, ImageHandle, DevicePath, NULL, 0, &DriverHandle);
  Print (L"  LoadImage:  %r (0x%lx)\n", Status, Status);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  ExitDataSize = 0;
  ExitData     = NULL;
  Status       = gBS->StartImage (DriverHandle, &ExitDataSize, &ExitData);
  Print (L"  StartImage: %r (0x%lx)\n", Status, Status);

  if (EFI_ERROR (Status)) {
    gBS->UnloadImage (DriverHandle);
  }

  return Status;
}

STATIC
VOID
StartDriver (
  IN EFI_HANDLE      ImageHandle,
  IN CONST CHAR16    *Path
  )
{
  EFI_DEVICE_PATH_PROTOCOL  *DevicePath;

  Print (L"== start driver %s ==\n", Path);

  DevicePath = ConvertTextToDevicePath (Path);
  if (DevicePath == NULL) {
    Print (L"  path not understood\n");
    return;
  }

  StartImageAtPath (ImageHandle, DevicePath);
  FreePool (DevicePath);
}

STATIC
VOID
StartDriverFromVolume (
  IN EFI_HANDLE      ImageHandle,
  IN CONST CHAR16    *FileName
  )
{
  EFI_STATUS                Status;
  EFI_HANDLE                *Handles;
  UINTN                     Count;
  UINTN                     Index;
  EFI_DEVICE_PATH_PROTOCOL  *FilePath;
  CHAR16                    *Text;

  Print (L"== start %s from volume ==\n", FileName);

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiSimpleFileSystemProtocolGuid,
                  NULL,
                  &Count,
                  &Handles
                  );
  if (EFI_ERROR (Status)) {
    Print (L"  no file system: %r\n", Status);
    return;
  }

  for (Index = 0; Index < Count; Index++) {
    FilePath = FileDevicePath (Handles[Index], FileName);
    if (FilePath == NULL) {
      continue;
    }

    Text = ConvertDevicePathToText (FilePath, FALSE, FALSE);
    Print (L"-- volume %u: %s\n", Index, Text != NULL ? Text : L"(unnamed)");
    if (Text != NULL) {
      FreePool (Text);
    }

    Status = StartImageAtPath (ImageHandle, FilePath);
    FreePool (FilePath);
    if (Status != EFI_NOT_FOUND) {
      break;
    }
  }

  FreePool (Handles);
}

#define TRACE_MARK_BASE  0x9FFF7F00ULL
#define TRACE_MARK_FILL  0xAA
#define TRACE_STUB_SIZE  12

typedef struct {
  UINT32    Rva;
  UINT32    Slot;
} TRACE_SITE;

// 各 RVA 对应 UFSDxe.efi 内 BL 指令；ADRP/STR WZR/BR 指令将
// 32 位标记初始化为 0xAA，用于识别命中
STATIC CONST TRACE_SITE  mTraceSites[] = {
  { 0x25C4, 0 },
  { 0x25C8, 1 },
  { 0x26C0, 2 },
  { 0x2708, 3 },
  { 0x27BC, 4 },
  { 0x28B8, 5 },
  { 0x2B74, 6 },
  { 0x2B8C, 7 }
};

STATIC
UINT32
EncodeAdrp (
  IN UINT32  Rd,
  IN UINT32  Pc,
  IN UINT32  Target
  )
{
  INT64   Delta = ((INT64)(Target & ~0xFFFU)) - (INT64)(Pc & ~0xFFFU);
  UINT32  ImmLo = (UINT32)((Delta >> 12) & 0x3);
  UINT32  ImmHi = (UINT32)((Delta >> 14) & 0x7FFFF);

  return 0x90000000U | (ImmLo << 29) | (ImmHi << 5) | Rd;
}

STATIC
UINT32
EncodeStrWzr (
  IN UINT32  Rn,
  IN UINT32  Offset
  )
{
  return 0xB9000000U | (((Offset / 4) & 0xFFF) << 10) | (Rn << 5) | 31;
}

STATIC
UINT32
EncodeBranch (
  IN BOOLEAN  Link,
  IN UINT32   Pc,
  IN UINT32   Target
  )
{
  INT64  Delta = (INT64)Target - (INT64)Pc;

  return (Link ? 0x94000000U : 0x14000000U) | (((UINT32)(Delta >> 2)) & 0x03FFFFFFU);
}

STATIC
UINT32
DecodeBranchTarget (
  IN UINT32  Insn,
  IN UINT32  Pc
  )
{
  INT64  Imm = (INT64)(Insn & 0x03FFFFFFU);

  if ((Imm & 0x02000000) != 0) {
    Imm -= 0x04000000;
  }

  return (UINT32)((INT64)Pc + (Imm << 2));
}

STATIC
EFI_STATUS
LoadDriverFromVolume (
  IN  EFI_HANDLE      ImageHandle,
  IN  CONST CHAR16    *FileName,
  OUT EFI_HANDLE      *DriverHandle
  )
{
  EFI_STATUS                Status;
  EFI_HANDLE                *Handles;
  UINTN                     Count;
  UINTN                     Index;
  EFI_DEVICE_PATH_PROTOCOL  *FilePath;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiSimpleFileSystemProtocolGuid,
                  NULL,
                  &Count,
                  &Handles
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = EFI_NOT_FOUND;
  for (Index = 0; Index < Count; Index++) {
    FilePath = FileDevicePath (Handles[Index], FileName);
    if (FilePath == NULL) {
      continue;
    }

    *DriverHandle = NULL;
    Status        = gBS->LoadImage (FALSE, ImageHandle, FilePath, NULL, 0, DriverHandle);
    FreePool (FilePath);
    if (!EFI_ERROR (Status)) {
      break;
    }
  }

  FreePool (Handles);
  return Status;
}

STATIC
VOID
TraceDriver (
  IN EFI_HANDLE      ImageHandle,
  IN CONST CHAR16    *FileName
  )
{
  EFI_STATUS                 Status;
  EFI_HANDLE                 DriverHandle;
  EFI_LOADED_IMAGE_PROTOCOL  *Loaded;
  UINT8                      *Stubs;
  UINT8                      *Marks;
  UINTN                      Site;
  UINTN                      Count;
  UINT32                     Insn;
  UINT32                     Target;
  UINT32                     StubPc;
  UINT32                     *Patch;
  UINTN                      ExitDataSize;
  CHAR16                     *ExitData;

  Print (L"== trace %s ==\n", FileName);

  Status = LoadDriverFromVolume (ImageHandle, FileName, &DriverHandle);
  if (EFI_ERROR (Status)) {
    Print (L"  LoadImage: %r\n", Status);
    return;
  }

  Loaded = NULL;
  Status = gBS->HandleProtocol (DriverHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Loaded);
  if (EFI_ERROR (Status) || (Loaded == NULL)) {
    Print (L"  LoadedImage: %r\n", Status);
    return;
  }

  Count = ARRAY_SIZE (mTraceSites);
  Stubs = AllocatePool (Count * TRACE_STUB_SIZE);
  if (Stubs == NULL) {
    Print (L"  no memory for stubs\n");
    return;
  }

  Marks = (UINT8 *)(UINTN)TRACE_MARK_BASE;
  SetMem (Marks, 64, TRACE_MARK_FILL);

  for (Site = 0; Site < Count; Site++) {
    Patch = (UINT32 *)(UINTN)((UINT8 *)(UINTN)Loaded->ImageBase + mTraceSites[Site].Rva);
    Insn  = *Patch;
    if ((Insn & 0xFC000000U) != 0x94000000U) {
      Print (L"  site %u rva 0x%x is not a bl: 0x%08x\n", Site, mTraceSites[Site].Rva, Insn);
      continue;
    }

    Target = DecodeBranchTarget (Insn, (UINT32)(UINTN)Patch);
    StubPc = (UINT32)(UINTN)(Stubs + Site * TRACE_STUB_SIZE);

    *(UINT32 *)(UINTN)StubPc       = EncodeAdrp (16, StubPc, (UINT32)TRACE_MARK_BASE);
    *(UINT32 *)(UINTN)(StubPc + 4) = EncodeStrWzr (16, mTraceSites[Site].Slot * 4);
    *(UINT32 *)(UINTN)(StubPc + 8) = EncodeBranch (FALSE, StubPc + 8, Target);

    *Patch = EncodeBranch (TRUE, (UINT32)(UINTN)Patch, StubPc);
    Print (L"  site %u rva 0x%x -> 0x%x (target 0x%x)\n", Site, mTraceSites[Site].Rva, StubPc, Target);
  }

  ExitDataSize = 0;
  ExitData     = NULL;
  Status       = gBS->StartImage (DriverHandle, &ExitDataSize, &ExitData);
  Print (L"  StartImage: %r\n", Status);
}

STATIC
VOID
TraceReport (
  VOID
  )
{
  UINTN   Site;
  UINT32  Value;

  Print (L"trace markers at 0x%lx\n", TRACE_MARK_BASE);
  for (Site = 0; Site < ARRAY_SIZE (mTraceSites); Site++) {
    Value = *(UINT32 *)(UINTN)(TRACE_MARK_BASE + mTraceSites[Site].Slot * 4);
    Print (
      L"  rva 0x%x: 0x%08x %a\n",
      mTraceSites[Site].Rva,
      Value,
      (Value == 0) ? "reached" : "not reached"
      );
  }
}

STATIC
VOID
PrintBlockIo (
  VOID
  )
{
  EFI_STATUS                Status;
  EFI_HANDLE                *Handles;
  UINTN                     Count;
  UINTN                     Index;
  EFI_BLOCK_IO_PROTOCOL     *BlockIo;
  EFI_DEVICE_PATH_PROTOCOL  *Path;
  CHAR16                    *Text;

  Handles = NULL;
  Count   = 0;
  Status  = gBS->LocateHandleBuffer (
                   ByProtocol,
                   &gEfiBlockIoProtocolGuid,
                   NULL,
                   &Count,
                   &Handles
                   );
  if (EFI_ERROR (Status)) {
    Print (L"BlockIo handles: locate failed (%r)\n", Status);
    return;
  }

  Print (L"BlockIo handles: %u\n", Count);
  for (Index = 0; Index < Count; Index++) {
    Status = gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo);
    if (EFI_ERROR (Status)) {
      continue;
    }

    if (BlockIo->Media == NULL) {
      Print (L"  [%u] handle without Media\n", Index);
      continue;
    }

    Path = NULL;
    Text = NULL;
    Status = gBS->HandleProtocol (
                    Handles[Index],
                    &gEfiDevicePathProtocolGuid,
                    (VOID **)&Path
                    );
    if (!EFI_ERROR (Status)) {
      Text = ConvertDevicePathToText (Path, FALSE, FALSE);
    }

    Print (
      L"  [%u] size 0x%lx bytes  block 0x%x  readonly %u  path %s\n",
      Index,
      MultU64x32 (BlockIo->Media->LastBlock + 1, BlockIo->Media->BlockSize),
      BlockIo->Media->BlockSize,
      BlockIo->Media->ReadOnly,
      Text == NULL ? L"(none)" : Text
      );

    if (Text != NULL) {
      FreePool (Text);
    }
  }

  FreePool (Handles);
}

#define BENCH_BLOCKS_MAX  0x4000

STATIC
VOID
BenchBlockIo (
  IN EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage
  )
{
  EFI_STATUS             Status;
  EFI_HANDLE             *Handles;
  UINTN                  Count;
  UINT64                 Index;
  UINT64                 Blocks;
  EFI_BLOCK_IO_PROTOCOL  *BlockIo;
  UINTN                  BlockSize;
  UINTN                  Size;
  UINTN                  Align;
  UINT8                  *Raw;
  UINT8                  *Buffer;
  UINT64                 Start;
  UINT64                 Nanos;
  UINT64                 Micros;
  UINT64                 Bytes;
  UINTN                  Step;
  UINTN                  Done;

  Handles = NULL;
  Count   = 0;
  Status  = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status)) {
    Print (L"bench: locate failed (%r)\n", Status);
    return;
  }

  if (!HexArgument (LoadedImage, 2, &Index) || (Index >= Count)) {
    Print (L"usage: bench <index> [blocks], index from the BlockIo listing, count hexadecimal\n");
    FreePool (Handles);
    return;
  }

  Blocks = 0x400;
  if (HexArgument (LoadedImage, 3, &Blocks) && (Blocks > BENCH_BLOCKS_MAX)) {
    Blocks = BENCH_BLOCKS_MAX;
  }

  Status = gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo);
  FreePool (Handles);
  if (EFI_ERROR (Status) || (BlockIo->Media == NULL) || !BlockIo->Media->MediaPresent) {
    Print (L"bench: handle %lu has no media\n", Index);
    return;
  }

  BlockSize = BlockIo->Media->BlockSize;
  if ((BlockSize == 0) || (Blocks == 0) || (BlockIo->Media->LastBlock + 1 < Blocks)) {
    Print (L"bench: %lu blocks of 0x%x bytes do not fit\n", Blocks, BlockSize);
    return;
  }

  Align = BlockIo->Media->IoAlign > sizeof (UINTN) ? BlockIo->Media->IoAlign : sizeof (UINTN);
  Size  = (UINTN)(Blocks * BlockSize);
  Raw   = AllocatePool (Size + Align - 1);
  if (Raw == NULL) {
    Print (L"bench: out of resources for 0x%lx bytes\n", (UINT64)Size);
    return;
  }

  Buffer = (UINT8 *)(((UINTN)Raw + Align - 1) & ~(Align - 1));
  Bytes  = Size;

  Start  = GetPerformanceCounter ();
  Status = BlockIo->ReadBlocks (BlockIo, BlockIo->Media->MediaId, 0, Size, Buffer);
  Nanos  = GetTimeInNanoSecond (GetPerformanceCounter () - Start);
  Micros = DivU64x32 (Nanos, 1000);
  Print (
    L"bulk %lu blocks of 0x%x bytes: %r in %lu us\n",
    Blocks,
    BlockSize,
    Status,
    Micros
    );
  if (!EFI_ERROR (Status) && (Micros != 0)) {
    Print (L"  %lu KiB/s\n", DivU64x32 (MultU64x32 (Bytes, 1000000), (UINT32)Micros) / 1024);
  }

  Done  = 0;
  Start = GetPerformanceCounter ();
  for (Step = 0; Step < (UINTN)Blocks; Step++) {
    Status = BlockIo->ReadBlocks (BlockIo, BlockIo->Media->MediaId, Step, BlockSize, Buffer);
    if (EFI_ERROR (Status)) {
      break;
    }

    Done++;
  }

  Nanos  = GetTimeInNanoSecond (GetPerformanceCounter () - Start);
  Micros = DivU64x32 (Nanos, 1000);
  if (Done != 0) {
    Print (
      L"single %lu x 0x%x bytes: %lu us per command, %lu commands/s, %r on block %lu\n",
      (UINT64)Done,
      BlockSize,
      DivU64x32 (Micros, (UINT32)Done),
      (Micros == 0) ? 0 : DivU64x32 (MultU64x32 ((UINT64)Done, 1000000), (UINT32)Micros),
      Status,
      (UINT64)Done
      );
  }

  FreePool (Raw);
}

STATIC
VOID
PrintUfsProtocols (
  VOID
  )
{
  VOID        *Interface;
  EFI_STATUS  Status;

  Interface = NULL;
  Status    = gBS->LocateProtocol (&gEdkiiUfsHostControllerProtocolGuid, NULL, &Interface);
  Print (
    L"UfsHostController (ebc01af5): %r  interface 0x%lx\n",
    Status,
    (UINT64)(UINTN)Interface
    );

  Interface = NULL;
  Status    = gBS->LocateProtocol (&gEdkiiUfsHcPlatformProtocolGuid, NULL, &Interface);
  Print (
    L"UfsHcPlatform (3d18ba13): %r  interface 0x%lx\n",
    Status,
    (UINT64)(UINTN)Interface
    );

  Interface = NULL;
  Status    = gBS->LocateProtocol (&gEfiClockProtocolGuid, NULL, &Interface);
  Print (L"Clock (241afae6): %r  interface 0x%lx\n", Status, (UINT64)(UINTN)Interface);
}

STATIC
VOID
PrintUsage (
  VOID
  )
{
  Print (L"pass a driver to start it: UfsProbe.efi <device path>|\\<file on volume>\n");
  Print (L"  the Shell's FSn: names do not convert; a leading backslash looks the file up\n");
  Print (L"  on every volume with SimpleFileSystem, e.g. \\UFSDxe.efi\n");
  Print (L"other commands: ufs (show the UFS protocol handles), read (touch UFS HC and ICE registers),\n");
  Print (L"  images (list loaded images), log (dump the DEBUG log kept in memory),\n");
  Print (L"  lograw <offset> [length] (dump a raw range of it, hexadecimal),\n");
  Print (L"  logclear (reset it), xbllog (dump XBL log), list (print the overview)\n");
  Print (L"  write (write 0 to the UFS interrupt status register)\n");
  Print (L"  uic (read CAP, HCS, HCE and IS), uiclink (issue DME_LINKSTARTUP, then DME_GET)\n");
  Print (L"  uicgear (read DME_GET attributes only, without a link startup)\n");
  Print (L"  dme <get|peer|set> <mib> [value] (issue one DME command on a MIB attribute)\n");
  Print (L"  trial <gear> <rate> [adapt] [flags] [hsband] [linecfg] (rebind after arming, so the switch runs after device init)\n");
  Print (L"  recover <rate> [flags] (bring the link back to PWM-G1 without rebinding)\n");
  Print (L"  regs (dump the HC vendor registers and the PHY SerDes/TX/RX/PCS windows)\n");
  Print (L"  ufsset <offset> [value], physet <offset> [value] (read or write one 32-bit register)\n");
  Print (L"  vreg (read the two PHY rails), vregon, vregoff (enable or disable them)\n");
  Print (L"  clock (read the actual rate of every UFS clock)\n");
  Print (L"  trace (start \\UFSDxe.efi with entry call markers), traceshow (read the markers)\n");
  Print (L"  bench <index> [blocks] (read timing of one BlockIo handle, count hexadecimal)\n");
}

typedef struct {
  CONST CHAR8           *Name;
  EFI_PM_VREG_ID_TYPE   Id;
  UINT32                MilliVolt;
} UFS_PMIC_RAIL;

STATIC CONST UFS_PMIC_RAIL  mUfsRails[] = {
  { "vdda-phy LDO5", EFI_PM_LDO_5, 880  },
  { "vdda-pll LDO9", EFI_PM_LDO_9, 1200 },
};

#define UFS_PMIC_INDEX  0

STATIC CONST CHAR8  *mUfsClockNames[] = {
  "gcc_ufs_phy_axi_clk",
  "gcc_aggre_ufs_phy_axi_clk",
  "gcc_ufs_phy_unipro_core_clk",
  "gcc_ufs_phy_ice_core_clk",
  "gcc_ufs_1x_clkref_en",
  "gcc_ufs_phy_phy_aux_clk",
  "gcc_ufs_phy_ahb_clk",
  "gcc_ufs_phy_tx_symbol_0_clk",
  "gcc_ufs_phy_rx_symbol_0_clk",
  "gcc_ufs_phy_rx_symbol_1_clk",
};

STATIC
VOID
PrintClockRates (
  VOID
  )
{
  EFI_CLOCK_PROTOCOL  *Clock;
  EFI_STATUS          Status;
  UINTN               ClockId;
  UINT32              FreqHz;
  UINTN               Index;

  Clock  = NULL;
  Status = gBS->LocateProtocol (&gEfiClockProtocolGuid, NULL, (VOID **)&Clock);
  Print (L"Clock: %r  interface 0x%lx\n", Status, (UINT64)(UINTN)Clock);
  if (EFI_ERROR (Status) || (Clock == NULL)) {
    return;
  }

  for (Index = 0; Index < ARRAY_SIZE (mUfsClockNames); Index++) {
    ClockId = 0;
    Status  = Clock->GetClockID (Clock, mUfsClockNames[Index], &ClockId);
    if (EFI_ERROR (Status)) {
      Print (L"  %a: GetClockID %r\n", mUfsClockNames[Index], Status);
      continue;
    }

    FreqHz = 0;
    Status = Clock->GetClockFreqHz (Clock, ClockId, &FreqHz);
    Print (L"  %a: id 0x%lx  %r  %u Hz\n", mUfsClockNames[Index], (UINT64)ClockId, Status, FreqHz);
  }
}

STATIC
VOID
ControlPmicRails (
  IN UINT32  Action
  )
{
  EFI_QCOM_PMIC_VREG_PROTOCOL  *Vreg;
  EFI_STATUS                   Status;
  EFI_PM_VREG_STATUS_TYPE      VregStatus;
  CONST UFS_PMIC_RAIL          *Rail;
  UINT32                       MilliVolt;
  UINTN                        Index;

  Vreg   = NULL;
  Status = gBS->LocateProtocol (&gQcomPmicVregProtocolGuid, NULL, (VOID **)&Vreg);
  Print (L"PMIC vreg: %r  interface 0x%lx\n", Status, (UINT64)(UINTN)Vreg);
  if (EFI_ERROR (Status) || (Vreg == NULL)) {
    return;
  }

  for (Index = 0; Index < ARRAY_SIZE (mUfsRails); Index++) {
    Rail = &mUfsRails[Index];

    if (Action == 1) {
      Status = Vreg->VregSetLevel (UFS_PMIC_INDEX, Rail->Id, Rail->MilliVolt);
      Print (L"%a: set level %u mV: %r\n", Rail->Name, Rail->MilliVolt, Status);
      Status = Vreg->VregControl (UFS_PMIC_INDEX, Rail->Id, TRUE);
      Print (L"%a: enable: %r\n", Rail->Name, Status);
    } else if (Action == 2) {
      Status = Vreg->VregControl (UFS_PMIC_INDEX, Rail->Id, FALSE);
      Print (L"%a: disable: %r\n", Rail->Name, Status);
    }

    MilliVolt = 0;
    Status    = Vreg->VregGetLevel (UFS_PMIC_INDEX, Rail->Id, &MilliVolt);
    Print (L"  %a: level %r  %u mV (expected %u)\n", Rail->Name, Status, MilliVolt, Rail->MilliVolt);

    ZeroMem (&VregStatus, sizeof (VregStatus));
    Status = Vreg->VregGetStatus (UFS_PMIC_INDEX, Rail->Id, &VregStatus);
    Print (
      L"    status %r  sw_enable %u  sw_mode %u  pin_ctrled %u  pull_down %u  ok %u\n",
      Status,
      VregStatus.SwEnable,
      VregStatus.SwMode,
      VregStatus.PinCtrled,
      VregStatus.PullDown,
      VregStatus.VregOk
      );
  }
}

STATIC
VOID
PrintOverview (
  VOID
  )
{
  Print (L"== UFS probe ==\n");
  Print (L"Register windows:\n");
  PrintMemorySpace (UFS_HC_BASE, UFS_HC_SIZE);
  PrintMemorySpace (UFS_PHY_BASE, UFS_PHY_SIZE);
  PrintMemorySpace (UFS_BASE, UFS_BASE_SIZE);
  PrintHwioMap ();
  PrintHwioMapByAddress ();
  PrintBlockIo ();
}

EFI_STATUS
EFIAPI
UfsProbeMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                 Status;
  EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage;
  CONST CHAR16               *Path;
  CHAR16                     Command[24];

  (VOID)SystemTable;

  LoadedImage = NULL;
  Status      = gBS->HandleProtocol (
                       ImageHandle,
                       &gEfiLoadedImageProtocolGuid,
                       (VOID **)&LoadedImage
                       );
  if (EFI_ERROR (Status)) {
    Print (L"LoadedImage: %r\n", Status);
    return Status;
  }

  if (ArgumentToken (LoadedImage, 1, Command, ARRAY_SIZE (Command))) {
    if (StrCmp (Command, L"list") == 0) {
      PrintOverview ();
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"ufs") == 0) {
      PrintUfsProtocols ();
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"read") == 0) {
      PrintUfsControllerAccess ();
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"images") == 0) {
      PrintLoadedImages ();
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"log") == 0) {
      PrintDebugLog ();
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"lograw") == 0) {
      PrintDebugLogRange (LoadedImage);
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"logclear") == 0) {
      ClearDebugLog ();
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"xbllog") == 0) {
      PrintXblLog ();
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"write") == 0) {
      WriteUfsInterruptStatus ();
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"uic") == 0) {
      PrintUicState ();
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"uiclink") == 0) {
      RunUicLinkStartup ();
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"uicgear") == 0) {
      PrintUicGears ();
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"dme") == 0) {
      RunDmeCommand (LoadedImage);
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"trial") == 0) {
      RunGearTrial (LoadedImage);
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"recover") == 0) {
      RunLinkRecovery (LoadedImage);
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"regs") == 0) {
      PrintUfsRegisters ();
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"ufsset") == 0) {
      WriteUfsRegister (LoadedImage, UFS_HC_BASE, UFS_HC_SIZE, L"ufsset");
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"physet") == 0) {
      WriteUfsRegister (LoadedImage, UFS_PHY_BASE, UFS_PHY_SIZE, L"physet");
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"vreg") == 0) {
      ControlPmicRails (0);
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"bench") == 0) {
      BenchBlockIo (LoadedImage);
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"vregon") == 0) {
      ControlPmicRails (1);
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"vregoff") == 0) {
      ControlPmicRails (2);
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"clock") == 0) {
      PrintClockRates ();
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"trace") == 0) {
      TraceDriver (ImageHandle, L"\\UFSDxe.efi");
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"traceshow") == 0) {
      TraceReport ();
      return EFI_SUCCESS;
    }
  } else {
    PrintOverview ();
    return EFI_SUCCESS;
  }

  Path = DriverPath (LoadedImage);
  if (Path == NULL) {
    PrintUsage ();
    return EFI_SUCCESS;
  }

  if (Path[0] == L'\\') {
    StartDriverFromVolume (ImageHandle, Path);
  } else {
    StartDriver (ImageHandle, Path);
  }

  return EFI_SUCCESS;
}
