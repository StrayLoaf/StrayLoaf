/** @file
  RPMh 的 VREG 客户端：直接从 AP 的 RSC 下发稳压器请求。

  SD 的 vmmc 与 vqmmc 是 PM8150L 的 LDO9 与 LDO6，设备树里挂在
  `qcom,pm8150l-rpmh-regulators` 下面。这两路 LDO 的使能位归 AOP 掌管：

  - AP 侧的 SPMI 仲裁器只能读。observer 窗口读寄存器正常，一写就把互连挂住；
  - 厂商 PmicDxe 的 EFI_QCOM_PMIC_VREG_PROTOCOL 走同一条路，写使能同样停住。

  因此这里走 RPMh：从 SMEM 里的 cmd-db 取资源地址，再用 AP 自己的 RSC
  （apps_rsc 的 drv-2）active TCS 下发请求。协议照这些公开源码实现：

  - U-Boot 2026.10 的 drivers/soc/qcom/rpmh-rsc.c 与 drivers/soc/qcom/cmd-db.c；
  - Linux 的 drivers/soc/qcom/rpmh-rsc.c 与 drivers/regulator/qcom-rpmh-regulator.c。

  寄存器布局、TCS 触发顺序与资源命名都取自它们，本文件不含厂商二进制里的约定。

  SPDX-License-Identifier: GPL-2.0-only
**/

#include "QcomRpmhVreg.h"

#include <Pi/PiDxeCis.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/IoLib.h>
#include <Library/UefiBootServicesTableLib.h>

// SMEM 里的 cmd-db 区域，见 sm8250.dtsi 的 memory@80860000
#define CMD_DB_BASE  0x0000000080860000ULL
#define CMD_DB_SIZE  0x0000000000020000ULL

// apps_rsc 的第三个 DRV（qcom,drv-id = <2>），见 sm8250.dtsi 的 rsc@18200000。
// drv-0 与 drv-1 在 0x18200000 与 0x18210000，三个窗口各 64 KiB
// DRV-2 窗口与 TCS 区块的基址、步长取自头文件，探针也要用同一组值
#define RSC_DRV_BASE  QCOM_RPMH_RSC_BASE
#define RSC_DRV_SIZE  0x0000000000010000ULL

// DRV 级寄存器：版本、TCS 数量与每 TCS 命令数、中断
#define RSC_DRV_ID                0x00U
#define RSC_DRV_PRNT_CHLD_CONFIG  0x0CU
#define RSC_DRV_IRQ_ENABLE        0x00U
#define RSC_DRV_IRQ_CLEAR         0x08U

#define DRV_NCPT_SHIFT  27U
#define DRV_NCPT_MASK   0x1FU

// DT 的 qcom,tcs-config 是 ACTIVE 2、SLEEP 3、WAKE 3、CONTROL 1，active 组的两个
// TCS 因此是 0 与 1。本客户端只用第一个，中断也使能这两位
#define RSC_ACTIVE_TCS_FIRST  0U
#define RSC_ACTIVE_TCS_MASK   0x3U

// CONTROL 寄存器的两位：AMC 模式的使能与触发
#define TCS_AMC_MODE_ENABLE   BIT16
#define TCS_AMC_MODE_TRIGGER  BIT24

// 命令的 msgid：低字节是数据长度，bit8 要求回执，bit16 表示写
#define CMD_MSGID_LEN        8U
#define CMD_MSGID_RESP_REQ   BIT8
#define CMD_MSGID_WRITE      BIT16

// CMD_STATUS 的完成位
#define CMD_STATUS_COMPL  BIT16

// VREG 加速器的使能寄存器与位段
#define RPMH_VREG_REG_ENABLE  0x4U
#define RPMH_VREG_ENABLE_MASK 0x1U

#define RPMH_MAX_CMDS  16U

// 轮询上限：CONTROL 的写回是同一次总线事务，1 ms 足够；命令完成要等 AOP 处理，
// 给到 2 秒，超时按失败返回，不在这里死等
#define RSC_SYNC_POLL_MAX   1000U
#define RSC_COMPL_POLL_MAX  2000000U

typedef struct {
  UINT32  Address;
  UINT32  Data;
} RPMH_TCS_CMD;

// TCS 内各寄存器的偏移。v3.0 的命令槽 24 字节、TCS 级寄存器从 0x20 起；
// v2.7 是 20 字节与 0x10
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

STATIC CONST RSC_DRV_REGS  mRscRegsV27 = {
  0x10U, 0x14U, 0x18U, 0x1CU, 20U, 0x30U, 0x34U, 0x38U, 0x3CU, 0x40U
};

STATIC CONST RSC_DRV_REGS  mRscRegsV30 = {
  0x20U, 0x24U, 0x28U, 0x2CU, 24U, 0x34U, 0x38U, 0x3CU, 0x40U, 0x44U
};

// cmd-db 的条目与从机表头。字段是小端，AArch64 上按原样读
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

/**
  把一段窗口核成设备内存。

  窗口可能已经在 GCD 里（作为 MMIO 或普通内存），那时只补上 UC 属性；缺条目时
  才登记，避免对已有描述符重复 AddMemorySpace 之后拿到 ALREADY_STARTED。

  @param[in]  Base    窗口基址
  @param[in]  Length  窗口长度

  @retval EFI_SUCCESS  窗口已可用于 MMIO
**/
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

/**
  登记 cmd-db 与 RSC 的两个窗口。

  @retval EFI_SUCCESS  两个窗口已可用于 MMIO
**/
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

/**
  读 RSC 的版本与每 TCS 命令数，选定寄存器表。

  @param[out]  Version  版本寄存器原值
  @param[out]  Ncpt     每个 TCS 能放几条命令

  @retval EFI_SUCCESS  寄存器可读
**/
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

/**
  在 cmd-db 里查一个资源名，取出 RPMh 资源地址。

  资源地址的高位带 RSC 与从机编号，VREG 的寄存器偏移直接加到它上面。

  @param[in]   Resource  资源名，最多 8 个字符
  @param[out]  Address   资源地址

  @retval EFI_SUCCESS   查到
**/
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

/**
  写 CONTROL 并等读回一致。

  硬件要求触发位与模式位的改动落地之后才能进下一步，因此这里逐次核对读回值，
  不做盲写。

  @param[in]  TcsBase  TCS 的基址
  @param[in]  Value    目标值

  @retval EFI_SUCCESS  写入已生效
**/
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

/**
  收回 TCS 的触发与模式位。

  @param[in]  TcsBase  TCS 的基址
**/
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

/**
  使能 active 组的中断位，只做一次。

  硬件要求先登记，完成状态才会回写。
**/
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

/**
  用第一个 active TCS 下发一批命令。

  @param[in]   Cmds      命令数组
  @param[in]   Count     数量，不超过每 TCS 的命令数
  @param[in]   IsRead    真为读请求
  @param[out]  Response  读请求的回执数据，可为空

  @retval EFI_SUCCESS  命令已完成
**/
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

  // STATUS 的 bit0 为 0 表示这个 TCS 还被上一次请求占着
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

  // 触发顺序照 U-Boot 的 __tcs_set_trigger：先清触发位，再清模式位，然后单独
  // 置模式位，最后连同触发位置起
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

/**
  确保 RSC 的信息已读到。

  @retval EFI_SUCCESS  可以下发命令
**/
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

/**
  打开或关闭一组 VREG 资源。

  @param[in]  Resources  资源名数组
  @param[in]  Count      数量
  @param[in]  Enable     真为打开

  @retval EFI_SUCCESS  请求已被 AOP 接受
**/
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

/**
  经 RPMh 读回一路 VREG 的使能寄存器。

  @param[in]   Resource  资源名
  @param[out]  Value     使能寄存器的值

  @retval EFI_SUCCESS  读到回执
**/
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
