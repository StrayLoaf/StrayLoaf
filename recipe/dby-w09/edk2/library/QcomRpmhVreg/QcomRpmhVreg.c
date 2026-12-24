/* SPDX-License-Identifier: GPL-2.0-only */

#include "QcomRpmhVreg.h"

#include <Pi/PiDxeCis.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/IoLib.h>
#include <Library/UefiBootServicesTableLib.h>

/* CMD DB 由前级固件填充于固定物理地址，本阶段仅读取 */
#define CMD_DB_BASE  0x0000000080860000ULL
#define CMD_DB_SIZE  0x0000000000020000ULL

#define RSC_DRV_BASE  QCOM_RPMH_RSC_BASE
#define RSC_DRV_SIZE  0x0000000000010000ULL

#define RSC_DRV_ID                0x00U
#define RSC_DRV_PRNT_CHLD_CONFIG  0x0CU
#define RSC_DRV_IRQ_ENABLE        0x00U
#define RSC_DRV_IRQ_CLEAR         0x08U

#define DRV_NCPT_SHIFT  27U
#define DRV_NCPT_MASK   0x1FU

#define RSC_ACTIVE_TCS_FIRST  0U
#define RSC_ACTIVE_TCS_MASK   0x3U

#define TCS_AMC_MODE_ENABLE   BIT16
#define TCS_AMC_MODE_TRIGGER  BIT24

#define CMD_MSGID_LEN        8U
#define CMD_MSGID_RESP_REQ   BIT8
#define CMD_MSGID_WRITE      BIT16

#define CMD_STATUS_COMPL  BIT16

#define RPMH_VREG_REG_ENABLE  0x4U
#define RPMH_VREG_ENABLE_MASK 0x1U

#define RPMH_MAX_CMDS  16U

#define RSC_SYNC_POLL_MAX   1000U
#define RSC_COMPL_POLL_MAX  2000000U

typedef struct {
  UINT32  Address;
  UINT32  Data;
} RPMH_TCS_CMD;

typedef struct {
  UINT32  WaitForCmpl;
  UINT32  Control;
  UINT32  Status;
  UINT32  CmdEnable;
  UINT32  CmdStride;
  UINT32  CmdMsgId;
  UINT32  CmdAddr;
  UINT32  CmdData;
  UINT32  CmdStatus;
  UINT32  CmdRespData;
} RSC_DRV_REGS;

/* 两组偏移对应 RSC v2.7 与 v3.0 寄存器布局 */
STATIC CONST RSC_DRV_REGS  mRscRegsV27 = {
  0x10U, 0x14U, 0x18U, 0x1CU, 20U, 0x30U, 0x34U, 0x38U, 0x3CU, 0x40U
};

STATIC CONST RSC_DRV_REGS  mRscRegsV30 = {
  0x20U, 0x24U, 0x28U, 0x2CU, 24U, 0x34U, 0x38U, 0x3CU, 0x40U, 0x44U
};

#define CMD_DB_MAX_SLAVES  8U
#define CMD_DB_ID_LEN      8U

typedef struct {
  UINT8   Id[CMD_DB_ID_LEN];
  UINT32  Priority[2];
  UINT32  Address;
  UINT16  Length;
  UINT16  Offset;
} CMD_DB_ENTRY;

typedef struct {
  UINT16  SlaveId;
  UINT16  HeaderOffset;
  UINT16  DataOffset;
  UINT16  Count;
  UINT16  Version;
  UINT16  Reserved[3];
} CMD_DB_RSC;

typedef struct {
  UINT32      Version;
  UINT8       Magic[4];
  CMD_DB_RSC  Rsc[CMD_DB_MAX_SLAVES];
  UINT32      Checksum;
  UINT32      Reserved;
} CMD_DB_HEADER;

STATIC CONST UINT8  mCmdDbMagic[4] = { 0xDB, 0x30, 0x03, 0x0C };

STATIC CONST RSC_DRV_REGS  *mRscRegs;
STATIC UINTN               mTcsBase;
STATIC UINT32              mRscNcpt;
STATIC BOOLEAN             mMapped;
STATIC BOOLEAN             mInfoReady;
STATIC BOOLEAN             mIrqEnabled;

/* 两处窗口依赖 DXE GCD 设置 UC 属性，避免缓存隐藏硬件写入 */
STATIC
EFI_STATUS
RpmhMapWindow (
  IN EFI_PHYSICAL_ADDRESS  Base,
  IN UINT64                Length
  )
{
  EFI_STATUS  Status;

  Status = gDS->SetMemorySpaceAttributes (Base, Length, EFI_MEMORY_UC);
  if (!EFI_ERROR (Status)) {
    return EFI_SUCCESS;
  }

  Status = gDS->AddMemorySpace (EfiGcdMemoryTypeMemoryMappedIo, Base, Length, EFI_MEMORY_UC);
  if (EFI_ERROR (Status) && (Status != EFI_ALREADY_STARTED)) {
    DEBUG ((
      DEBUG_ERROR,
      "QcomRpmh: AddMemorySpace 0x%lx + 0x%lx failed: %r\n",
      (UINT64)Base,
      Length,
      Status
      ));
    return Status;
  }

  return gDS->SetMemorySpaceAttributes (Base, Length, EFI_MEMORY_UC);
}

EFI_STATUS
QcomRpmhMap (
  VOID
  )
{
  EFI_STATUS  Status;

  if (mMapped) {
    return EFI_SUCCESS;
  }

  Status = RpmhMapWindow ((EFI_PHYSICAL_ADDRESS)CMD_DB_BASE, CMD_DB_SIZE);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = RpmhMapWindow ((EFI_PHYSICAL_ADDRESS)RSC_DRV_BASE, RSC_DRV_SIZE);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  mMapped = TRUE;
  return EFI_SUCCESS;
}

EFI_STATUS
QcomRpmhInfo (
  OUT UINT32  *Version,
  OUT UINT32  *Ncpt
  )
{
  EFI_STATUS  Status;
  UINT32      Value;
  UINT32      Major;
  UINT32      Config;

  Status = QcomRpmhMap ();
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Value    = MmioRead32 ((UINTN)RSC_DRV_BASE + RSC_DRV_ID);
  Major    = (Value >> 16) & 0xFFU;
  mRscRegs = (Major == 3U) ? &mRscRegsV30 : &mRscRegsV27;
  mTcsBase = (UINTN)QCOM_RPMH_TCS_BASE;

  Config   = MmioRead32 ((UINTN)RSC_DRV_BASE + RSC_DRV_PRNT_CHLD_CONFIG);
  mRscNcpt = (Config >> DRV_NCPT_SHIFT) & DRV_NCPT_MASK;
  mInfoReady = TRUE;

  if (Version != NULL) {
    *Version = Value;
  }

  if (Ncpt != NULL) {
    *Ncpt = mRscNcpt;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
QcomRpmhLookup (
  IN  CONST CHAR8  *Resource,
  OUT UINT32       *Address
  )
{
  CONST CMD_DB_HEADER  *Table;
  CONST CMD_DB_ENTRY   *Entry;
  CONST CMD_DB_RSC     *Rsc;
  CONST UINT8          *Data;
  UINT8                Key[CMD_DB_ID_LEN];
  UINTN                IdLength;
  UINTN                RscIndex;
  UINTN                EntryIndex;
  EFI_STATUS           Status;

  Status = QcomRpmhMap ();
  if (EFI_ERROR (Status)) {
    return Status;
  }

  IdLength = AsciiStrLen (Resource);
  if (IdLength > CMD_DB_ID_LEN) {
    return EFI_INVALID_PARAMETER;
  }

  Table = (CONST CMD_DB_HEADER *)(UINTN)CMD_DB_BASE;
  if (CompareMem (Table->Magic, mCmdDbMagic, sizeof (mCmdDbMagic)) != 0) {
    return EFI_NOT_FOUND;
  }

  ZeroMem (Key, sizeof (Key));
  CopyMem (Key, Resource, IdLength);
  /* HeaderOffset 相对于 CMD_DB_HEADER 末尾的数据区定位条目表 */
  Data = (CONST UINT8 *)Table + sizeof (*Table);

  for (RscIndex = 0; RscIndex < CMD_DB_MAX_SLAVES; RscIndex++) {
    Rsc = &Table->Rsc[RscIndex];
    if (Rsc->SlaveId == 0) {
      break;
    }

    Entry = (CONST CMD_DB_ENTRY *)(Data + Rsc->HeaderOffset);
    for (EntryIndex = 0; EntryIndex < Rsc->Count; EntryIndex++, Entry++) {
      if (CompareMem (Entry->Id, Key, sizeof (Key)) == 0) {
        *Address = Entry->Address;
        return EFI_SUCCESS;
      }
    }
  }

  return EFI_NOT_FOUND;
}

STATIC
EFI_STATUS
RpmhWriteControl (
  IN UINTN   TcsBase,
  IN UINT32  Value
  )
{
  UINT32  Loop;

  MmioWrite32 (TcsBase + mRscRegs->Control, Value);
  for (Loop = 0; Loop < RSC_SYNC_POLL_MAX; Loop++) {
    if (MmioRead32 (TcsBase + mRscRegs->Control) == Value) {
      return EFI_SUCCESS;
    }

    gBS->Stall (1);
  }

  DEBUG ((
    DEBUG_ERROR,
    "QcomRpmh: CONTROL did not take 0x%08x, reads 0x%08x\n",
    Value,
    MmioRead32 (TcsBase + mRscRegs->Control)
    ));
  return EFI_TIMEOUT;
}

STATIC
VOID
RpmhUntrigger (
  IN UINTN  TcsBase
  )
{
  UINT32  Value;

  Value  = MmioRead32 (TcsBase + mRscRegs->Control);
  Value &= ~(UINT32)TCS_AMC_MODE_TRIGGER;
  RpmhWriteControl (TcsBase, Value);
  Value &= ~(UINT32)TCS_AMC_MODE_ENABLE;
  RpmhWriteControl (TcsBase, Value);
}

STATIC
VOID
RpmhEnableIrq (
  VOID
  )
{
  if (mIrqEnabled) {
    return;
  }

  MmioWrite32 (mTcsBase + RSC_DRV_IRQ_ENABLE, RSC_ACTIVE_TCS_MASK);
  mIrqEnabled = TRUE;
}

/* 单一 TCS 由调用方串行占用，完成判定采用轮询 */
/* AMC 触发序列要求 CONTROL 逐次同步，轮询步长对应 1 微秒 Stall */
STATIC
EFI_STATUS
RpmhRscSend (
  IN  CONST RPMH_TCS_CMD  *Cmds,
  IN  UINTN               Count,
  IN  BOOLEAN             IsRead,
  OUT UINT32              *Response OPTIONAL
  )
{
  EFI_STATUS  Status;
  UINTN       Base;
  UINTN       Index;
  UINTN       CmdBase;
  UINT32      MsgId;
  UINT32      CmdEnable;
  UINT32      WaitForCmpl;
  UINT32      Loop;
  UINT32      Value;

  RpmhEnableIrq ();

  Base = mTcsBase + RSC_ACTIVE_TCS_FIRST * QCOM_RPMH_TCS_STRIDE;

  if ((MmioRead32 (Base + mRscRegs->Status) & BIT0) == 0) {
    DEBUG ((DEBUG_ERROR, "QcomRpmh: TCS %u is busy\n", RSC_ACTIVE_TCS_FIRST));
    return EFI_DEVICE_ERROR;
  }

  MsgId = CMD_MSGID_LEN | CMD_MSGID_RESP_REQ;
  if (!IsRead) {
    MsgId |= CMD_MSGID_WRITE;
  }

  CmdEnable   = 0;
  WaitForCmpl = MmioRead32 (Base + mRscRegs->WaitForCmpl);
  for (Index = 0; Index < Count; Index++) {
    CmdBase = Base + mRscRegs->CmdStride * Index;
    MmioWrite32 (CmdBase + mRscRegs->CmdMsgId, MsgId);
    MmioWrite32 (CmdBase + mRscRegs->CmdAddr, Cmds[Index].Address);
    if (!IsRead) {
      MmioWrite32 (CmdBase + mRscRegs->CmdData, Cmds[Index].Data);
    }

    CmdEnable |= (UINT32)(1U << Index);
  }

  MmioWrite32 (Base + mRscRegs->CmdEnable, CmdEnable);
  MmioWrite32 (Base + mRscRegs->WaitForCmpl, WaitForCmpl | CmdEnable);

  Value  = MmioRead32 (Base + mRscRegs->Control);
  Value &= ~(UINT32)TCS_AMC_MODE_TRIGGER;
  Status = RpmhWriteControl (Base, Value);
  if (EFI_ERROR (Status)) {
    RpmhUntrigger (Base);
    return Status;
  }

  Value &= ~(UINT32)TCS_AMC_MODE_ENABLE;
  Status = RpmhWriteControl (Base, Value);
  if (EFI_ERROR (Status)) {
    RpmhUntrigger (Base);
    return Status;
  }

  Status = RpmhWriteControl (Base, TCS_AMC_MODE_ENABLE);
  if (EFI_ERROR (Status)) {
    RpmhUntrigger (Base);
    return Status;
  }

  MmioWrite32 (Base + mRscRegs->Control, TCS_AMC_MODE_ENABLE | TCS_AMC_MODE_TRIGGER);

  Status = EFI_TIMEOUT;
  for (Loop = 0; Loop < RSC_COMPL_POLL_MAX; Loop++) {
    if ((MmioRead32 (Base + mRscRegs->CmdStatus) & CMD_STATUS_COMPL) != 0) {
      Status = EFI_SUCCESS;
      break;
    }

    gBS->Stall (1);
  }

  if (IsRead && !EFI_ERROR (Status) && (Response != NULL)) {
    *Response = MmioRead32 (Base + mRscRegs->CmdRespData);
  }

  RpmhUntrigger (Base);
  MmioWrite32 (Base + mRscRegs->CmdEnable, 0);
  MmioWrite32 (mTcsBase + RSC_DRV_IRQ_CLEAR, (UINT32)(1U << RSC_ACTIVE_TCS_FIRST));

  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_ERROR,
      "QcomRpmh: command 0x%08x did not complete, CMD_STATUS 0x%08x\n",
      Cmds[0].Address,
      MmioRead32 (Base + mRscRegs->CmdStatus)
      ));
  }

  return Status;
}

STATIC
EFI_STATUS
RpmhEnsureInfo (
  VOID
  )
{
  if (mInfoReady) {
    return EFI_SUCCESS;
  }

  return QcomRpmhInfo (NULL, NULL);
}

EFI_STATUS
QcomRpmhSetEnable (
  IN CONST CHAR8 * CONST  *Resources,
  IN UINTN                Count,
  IN BOOLEAN              Enable
  )
{
  EFI_STATUS    Status;
  RPMH_TCS_CMD  Cmds[RPMH_MAX_CMDS];
  UINT32        Address;
  UINTN         Index;

  if ((Resources == NULL) || (Count == 0) || (Count > RPMH_MAX_CMDS)) {
    return EFI_INVALID_PARAMETER;
  }

  Status = RpmhEnsureInfo ();
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if ((mRscNcpt == 0) || (Count > mRscNcpt)) {
    DEBUG ((DEBUG_ERROR, "QcomRpmh: %u commands do not fit %u per TCS\n", Count, mRscNcpt));
    return EFI_UNSUPPORTED;
  }

  for (Index = 0; Index < Count; Index++) {
    Status = QcomRpmhLookup (Resources[Index], &Address);
    if (EFI_ERROR (Status)) {
      DEBUG ((
        DEBUG_ERROR,
        "QcomRpmh: cmd-db lookup for %a failed: %r\n",
        Resources[Index],
        Status
        ));
      return Status;
    }

    Cmds[Index].Address = Address + RPMH_VREG_REG_ENABLE;
    Cmds[Index].Data    = Enable ? RPMH_VREG_ENABLE_MASK : 0;
  }

  return RpmhRscSend (Cmds, Count, FALSE, NULL);
}

EFI_STATUS
QcomRpmhReadEnable (
  IN  CONST CHAR8  *Resource,
  OUT UINT32       *Value
  )
{
  EFI_STATUS    Status;
  RPMH_TCS_CMD  Cmd;
  UINT32        Address;

  Status = RpmhEnsureInfo ();
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = QcomRpmhLookup (Resource, &Address);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Cmd.Address = Address + RPMH_VREG_REG_ENABLE;
  Cmd.Data    = 0;
  return RpmhRscSend (&Cmd, 1, TRUE, Value);
}
