/** @file
  SD 探针：在 UEFI Shell 里观察 SM8250 SDCC2 与开源 SD 栈的状态。

  固件里的 SD 通道由四段组成：本仓库的 SdccQcomDxe 准备时钟与焊盘，
  NonDiscoverablePciDeviceDxe 把寄存器窗口装成伪 PCI 设备，SdMmcPciHcDxe 完成
  卡的枚举，SdDxe 装出块设备。任何一段断掉，Shell 里看到的都只是「没有卡」，
  所以这里把每一段的现场都打出来：

  - `status`：时钟频率、GCD 登记、SDHCI 寄存器、SDC2 焊盘、伪 PciIo 与
    SdMmcPassThru 句柄、块设备清单。不带参数时的默认动作。
  - `clk [hz]`：读两个 SDCC2 时钟的使能状态与实际频率；给出频率时改写
    gcc_sdcc2_apps_clk 并回读。
  - `pins [hex]`：读 SDC2 焊盘组寄存器；给出值时写低 16 位。
  - `vreg read|on|off [index]`：读 PM8150L（按索引逐个试）的 LDO6 与 LDO9 状态。
    `on` 与 `off` 走厂商 PMIC 协议，本机上写使能会把互连挂住，只供对照，不要在用
    电量敏感时调用。
  - `rpmh`：登记 cmd-db 与 RSC 窗口、读 RSC 版本与两个资源地址，全程只读。
    `rpmh on|off` 经 RPMh 的 active TCS 开关 SD 的两路供电（`ldoc9` 与 `ldoc6`）。
  - `reinit`：断开再连接 SD 控制器句柄，让 SdMmcPciHcDxe 重新枚举卡片；改完
    时钟或供电之后不必重烤固件。
  - `log`：打印内存日志区里与 SD 栈相关的行；`logclear` 清空它，重启前执行一次
    就能从区域开头记录下一次启动。

  伪 PciIo 由 NonDiscoverablePciDeviceDxe 装出，句柄上带 NON_DISCOVERABLE_DEVICE
  协议与 SDHCI 类型 GUID；本应用按这个 GUID 找控制器句柄。

  SPDX-License-Identifier: GPL-2.0-only
**/

#include <Uefi.h>
#include <Pi/PiDxeCis.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DevicePathLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiApplicationEntryPoint.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>

#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/EFIClock.h>
#include <Protocol/EFIPmicVreg.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/NonDiscoverableDevice.h>
#include <Protocol/PciIo.h>
#include <Protocol/SdMmcPassThru.h>

#include "QcomRpmhVreg.h"

// SD 的两路供电：LDO9 是 vmmc，LDO6 是 vqmmc。资源名按 cmd-db 的
// `ldo<pmic-id><index>` 拼法，PM8150L 的 pmic-id 是 c
STATIC CONST CHAR8  * CONST  mSdRails[] = { "ldoc9", "ldoc6" };

// 打印用的同名列表。EDK2 的 Print 对 CHAR8 字符串支持不完整，屏幕输出走这一份
STATIC CONST CHAR16  * CONST  mSdRailNames[] = { L"ldoc9", L"ldoc6" };

#define SDCC2_HC_BASE  0x0000000008804000ULL
#define SDCC2_HC_SIZE  0x0000000000001000ULL

#define TLMM_NORTH_BASE  0x000000000F900000ULL
#define SDCC2_PINGROUP   0x00000000000B7000ULL

// SDHCI 标准寄存器
#define SDHCI_PRESENT_STATE  0x0024
#define SDHCI_HOST_CONTROL   0x0028
#define SDHCI_POWER_CONTROL  0x0029
#define SDHCI_CLOCK_CONTROL  0x002C
#define SDHCI_HOST_CONTROL2  0x003E
#define SDHCI_CAPABILITIES   0x0040
#define SDHCI_HOST_VERSION   0x00FE

// SDCC5 的厂商寄存器
#define SDCC5_DLL_CONFIG        0x0200
#define SDCC5_VENDOR_SPEC       0x020C
#define SDCC5_VENDOR_SPEC_CAPS0 0x021C
#define SDCC5_MCI_VERSION       0x0318

// 内存日志区，与 MemorySerialPortLib 的 LOG_REGION_* 同界
#define LOG_REGION_BASE  0x9FFF7000ULL
#define LOG_REGION_SIZE  0x00008000U
#define LOG_REGION_MAGIC 0x534C4F32U

// PM8150L 的两路 SD 供电，按板级设备树的 vmmc / vqmmc
#define SD_VMMC_LDO   EFI_PM_LDO_9
#define SD_VQMMC_LDO  EFI_PM_LDO_6
#define SD_VREG_MV    2960

typedef struct {
  UINT32    Magic;
  UINT32    Size;
  UINT64    Written;
  UINT64    CounterStart;
} LOG_REGION_HEADER;

STATIC EFI_CLOCK_PROTOCOL  *mClock;
STATIC UINTN               mAhbClockId;
STATIC UINTN               mAppsClockId;
STATIC BOOLEAN             mClockIdsValid;

STATIC
VOID
EnsureClocks (
  VOID
  );

/**
  从 LoadedImage 的 LoadOptions 里取第 Index 个词。Shell 通过 LoadOptions 传
  命令行，应用里没有 Argc/Argv。

  @param[in]   LoadedImage  本映像
  @param[in]   Index        词序号，0 是程序名
  @param[out]  Buffer       词缓冲
  @param[in]   Size         缓冲的字符数

  @retval TRUE   已复制，缓冲区以 NUL 结尾
  @retval FALSE  序号超出命令行，或词长超过缓冲区
**/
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

/**
  取 ClockDxe 的协议与两个 SDCC2 时钟的编号，只做一次。
**/
STATIC
EFI_STATUS
LocateClocks (
  VOID
  )
{
  EFI_STATUS  Status;

  if (mClockIdsValid) {
    return EFI_SUCCESS;
  }

  Status = gBS->LocateProtocol (&gEfiClockProtocolGuid, NULL, (VOID **)&mClock);
  if (EFI_ERROR (Status)) {
    Print (L"clock: EFI_CLOCK_PROTOCOL not found (%r)\n", Status);
    return Status;
  }

  Status = mClock->GetClockID (mClock, "gcc_sdcc2_ahb_clk", &mAhbClockId);
  if (EFI_ERROR (Status)) {
    Print (L"clock: gcc_sdcc2_ahb_clk not found (%r)\n", Status);
    return Status;
  }

  Status = mClock->GetClockID (mClock, "gcc_sdcc2_apps_clk", &mAppsClockId);
  if (EFI_ERROR (Status)) {
    Print (L"clock: gcc_sdcc2_apps_clk not found (%r)\n", Status);
    return Status;
  }

  mClockIdsValid = TRUE;
  return EFI_SUCCESS;
}

/**
  找 SD 控制器句柄：带 NON_DISCOVERABLE_DEVICE 协议且类型是 SDHCI。

  @param[out]  Handle  控制器句柄，找不到时为 NULL
**/
STATIC
VOID
FindSdController (
  OUT EFI_HANDLE  *Handle
  )
{
  EFI_STATUS                 Status;
  EFI_HANDLE                 *Handles;
  UINTN                      Count;
  UINTN                      Index;
  NON_DISCOVERABLE_DEVICE    *Device;

  *Handle = NULL;
  Handles = NULL;
  Count   = 0;
  Status  = gBS->LocateHandleBuffer (
                   ByProtocol,
                   &gEdkiiNonDiscoverableDeviceProtocolGuid,
                   NULL,
                   &Count,
                   &Handles
                   );
  if (EFI_ERROR (Status)) {
    return;
  }

  for (Index = 0; Index < Count; Index++) {
    Status = gBS->HandleProtocol (
                    Handles[Index],
                    &gEdkiiNonDiscoverableDeviceProtocolGuid,
                    (VOID **)&Device
                    );
    if (EFI_ERROR (Status)) {
      continue;
    }

    if (CompareGuid (Device->Type, &gEdkiiNonDiscoverableSdhciDeviceGuid)) {
      *Handle = Handles[Index];
      break;
    }
  }

  FreePool (Handles);
}

/**
  读块设备的原始扇区并打印开头一段。

  卡上的分区没有文件系统驱动认领时，Shell 里看不到任何文件；判断分区里装的是
  什么只能读原始扇区看魔数。索引与 `status` 里的方括号编号一致，扇区从 0 起算。
  ext4 与 f2fs 的超级块都在分区内 1024 字节处，因此 `sdread <分区> 2` 正好打到
  超级块开头，ext4 的魔数在偏移 0x38，f2fs 的在偏移 0。

  @param[in]  Index  块设备序号
  @param[in]  Lba    起始扇区
  @param[in]  Count  扇区数，1 到 8，0 按 1 处理
**/
STATIC
VOID
PrintSectors (
  IN UINTN  Index,
  IN UINTN  Lba,
  IN UINTN  Count
  )
{
  EFI_STATUS             Status;
  EFI_HANDLE             *Handles;
  UINTN                  HandleCount;
  UINTN                  Row;
  UINTN                  Offset;
  UINTN                  Byte;
  UINTN                  Column;
  UINT8                  *Buffer;
  EFI_BLOCK_IO_PROTOCOL  *BlockIo;

  Handles = NULL;
  Status  = gBS->LocateHandleBuffer (
                   ByProtocol,
                   &gEfiBlockIoProtocolGuid,
                   NULL,
                   &HandleCount,
                   &Handles
                   );
  if (EFI_ERROR (Status) || (Index >= HandleCount)) {
    Print (L"sdread: no block device %u (%r)\n", Index, Status);
    return;
  }

  Status = gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo);
  if (EFI_ERROR (Status) || (BlockIo->Media == NULL)) {
    Print (L"sdread: block device %u unusable (%r)\n", Index, Status);
    return;
  }

  if ((Count == 0) || (Count > 8)) {
    Count = 1;
  }

  Buffer = AllocatePool (Count * BlockIo->Media->BlockSize);
  if (Buffer == NULL) {
    return;
  }

  Status = BlockIo->ReadBlocks (
                      BlockIo,
                      BlockIo->Media->MediaId,
                      Lba,
                      Count * BlockIo->Media->BlockSize,
                      Buffer
                      );
  if (EFI_ERROR (Status)) {
    Print (L"sdread: lba %lu failed (%r)\n", Lba, Status);
    FreePool (Buffer);
    return;
  }

  for (Row = 0; Row < Count; Row++) {
    Offset = Row * BlockIo->Media->BlockSize;
    Print (L"lba %lu, block size %u:\n", Lba + Row, BlockIo->Media->BlockSize);
    for (Byte = 0; Byte < 128; Byte += 16) {
      Print (L"  %03x ", Byte);
      for (Column = 0; Column < 16; Column++) {
        Print (L"%02x ", Buffer[Offset + Byte + Column]);
      }

      Print (L"\n");
    }
  }

  FreePool (Buffer);
}

/**
  打印一段窗口的 GCD 登记。
**/
STATIC
VOID
PrintGcd (
  IN CONST CHAR16           *Name,
  IN EFI_PHYSICAL_ADDRESS   Base,
  IN UINT64                 Length
  )
{
  EFI_STATUS                       Status;
  EFI_GCD_MEMORY_SPACE_DESCRIPTOR  Descriptor;

  ZeroMem (&Descriptor, sizeof (Descriptor));
  Status = gDS->GetMemorySpaceDescriptor (Base, &Descriptor);
  if (EFI_ERROR (Status)) {
    Print (L"  %s 0x%lx + 0x%lx: no GCD entry (%r)\n", Name, Base, Length, Status);
    return;
  }

  Print (
    L"  %s 0x%lx + 0x%lx: type %u attributes 0x%lx\n",
    Name,
    Base,
    Length,
    Descriptor.GcdMemoryType,
    Descriptor.Attributes
    );
}

/**
  打印 SDHCI 与厂商寄存器，并把能力位里的关键项解出来。
**/
STATIC
VOID
PrintRegisters (
  VOID
  )
{
  UINT64  Cap;
  UINT32  CapLow;
  UINT32  CapHigh;

  CapLow  = MmioRead32 ((UINTN)(SDCC2_HC_BASE + SDHCI_CAPABILITIES));
  CapHigh = MmioRead32 ((UINTN)(SDCC2_HC_BASE + SDHCI_CAPABILITIES + 4));
  Cap     = ((UINT64)CapHigh << 32) | CapLow;

  Print (
    L"    VERSION 0x%04x  CAP 0x%016lx  PRESENT 0x%08x\n",
    MmioRead16 ((UINTN)(SDCC2_HC_BASE + SDHCI_HOST_VERSION)),
    Cap,
    MmioRead32 ((UINTN)(SDCC2_HC_BASE + SDHCI_PRESENT_STATE))
    );
  Print (
    L"    CLOCK 0x%04x  HOST_CTRL 0x%02x  HOST_CTRL2 0x%04x  POWER 0x%02x\n",
    MmioRead16 ((UINTN)(SDCC2_HC_BASE + SDHCI_CLOCK_CONTROL)),
    MmioRead8 ((UINTN)(SDCC2_HC_BASE + SDHCI_HOST_CONTROL)),
    MmioRead16 ((UINTN)(SDCC2_HC_BASE + SDHCI_HOST_CONTROL2)),
    MmioRead8 ((UINTN)(SDCC2_HC_BASE + SDHCI_POWER_CONTROL))
    );
  Print (
    L"    VENDOR_SPEC 0x%08x  DLL_CONFIG 0x%08x  CAPS0 0x%08x  MCI_VERSION 0x%08x\n",
    MmioRead32 ((UINTN)(SDCC2_HC_BASE + SDCC5_VENDOR_SPEC)),
    MmioRead32 ((UINTN)(SDCC2_HC_BASE + SDCC5_DLL_CONFIG)),
    MmioRead32 ((UINTN)(SDCC2_HC_BASE + SDCC5_VENDOR_SPEC_CAPS0)),
    MmioRead32 ((UINTN)(SDCC2_HC_BASE + SDCC5_MCI_VERSION))
    );
  Print (
    L"    base %u MHz  slot type %u  VDD33 %u VDD30 %u VDD18 %u\n",
    (UINT32)((Cap >> 8) & 0xFF),
    (UINT32)((Cap >> 30) & 0x3),
    (UINT32)((Cap >> 24) & 0x1),
    (UINT32)((Cap >> 25) & 0x1),
    (UINT32)((Cap >> 26) & 0x1)
    );
  Print (
    L"    SDR50 %u SDR104 %u DDR50 %u ADMA2 %u HS %u  sysbus64 v3 %u v4 %u\n",
    (UINT32)((Cap >> 32) & 0x1),
    (UINT32)((Cap >> 33) & 0x1),
    (UINT32)((Cap >> 34) & 0x1),
    (UINT32)((Cap >> 19) & 0x1),
    (UINT32)((Cap >> 21) & 0x1),
    (UINT32)((Cap >> 28) & 0x1),
    (UINT32)((Cap >> 27) & 0x1)
    );
}

/**
  打印块设备清单，与 UfsProbe 的同名输出一致，便于对照。
**/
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
  UINTN                     Printed;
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
  Printed = 0;
  for (Index = 0; Index < Count; Index++) {
    Status = gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo);
    if (EFI_ERROR (Status) || (BlockIo->Media == NULL)) {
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

    // UFS 上的分区有六十多个，逐个列出会把手里的串口压满；这里只看别的块设备
    if ((Text != NULL) && (StrStr (Text, L"7A3C9E14") != NULL)) {
      FreePool (Text);
      continue;
    }

    Printed++;
    Print (
      L"  [%u] size 0x%lx bytes  block 0x%x  present %u  readonly %u  %s\n",
      Index,
      MultU64x32 (BlockIo->Media->LastBlock + 1, BlockIo->Media->BlockSize),
      BlockIo->Media->BlockSize,
      BlockIo->Media->MediaPresent,
      BlockIo->Media->ReadOnly,
      Text == NULL ? L"(no path)" : Text
      );

    if (Text != NULL) {
      FreePool (Text);
    }
  }

  if (Printed == 0) {
    Print (L"  no block device outside the UFS tree\n");
  }

  FreePool (Handles);
}

/**
  默认输出：把每一层的现场都摆出来。
**/
STATIC
VOID
PrintStatus (
  VOID
  )
{
  EFI_STATUS                 Status;
  EFI_HANDLE                 Controller;
  EFI_HANDLE                 *Handles;
  UINTN                      Count;
  UINT32                     FreqHz;
  BOOLEAN                    Enabled;
  VOID                       *PciIo;

  Print (L"== SD probe ==\n");

  EnsureClocks ();

  if (!EFI_ERROR (LocateClocks ())) {
    Enabled = FALSE;
    Status  = mClock->IsClockEnabled (mClock, mAhbClockId, &Enabled);
    FreqHz  = 0;
    mClock->GetClockFreqHz (mClock, mAhbClockId, &FreqHz);
    Print (L"clock gcc_sdcc2_ahb_clk: enabled %u freq %u Hz (%r)\n", Enabled, FreqHz, Status);

    Enabled = FALSE;
    Status  = mClock->IsClockEnabled (mClock, mAppsClockId, &Enabled);
    FreqHz  = 0;
    mClock->GetClockFreqHz (mClock, mAppsClockId, &FreqHz);
    Print (L"clock gcc_sdcc2_apps_clk: enabled %u freq %u Hz (%r)\n", Enabled, FreqHz, Status);
  }

  Print (L"GCD:\n");
  PrintGcd (L"SDCC2 ", SDCC2_HC_BASE, SDCC2_HC_SIZE);
  PrintGcd (L"SDC2 pads", TLMM_NORTH_BASE + SDCC2_PINGROUP, 4);

  Print (L"registers:\n");
  PrintRegisters ();
  Print (
    L"    SDC2 pingroup 0x%08x\n",
    MmioRead32 ((UINTN)(TLMM_NORTH_BASE + SDCC2_PINGROUP))
    );

  FindSdController (&Controller);
  Print (L"controller handle: 0x%lx\n", (UINT64)(UINTN)Controller);
  if (Controller != NULL) {
    PciIo  = NULL;
    Status = gBS->HandleProtocol (Controller, &gEfiPciIoProtocolGuid, &PciIo);
    Print (L"  PciIo %r  interface 0x%lx\n", Status, (UINT64)(UINTN)PciIo);
  }

  Handles = NULL;
  Count   = 0;
  Status  = gBS->LocateHandleBuffer (
                   ByProtocol,
                   &gEfiSdMmcPassThruProtocolGuid,
                   NULL,
                   &Count,
                   &Handles
                   );
  Print (
    L"  SdMmcPassThru handles: %r  count %u\n",
    Status,
    EFI_ERROR (Status) ? 0 : Count
    );
  if (!EFI_ERROR (Status)) {
    FreePool (Handles);
  }

  PrintBlockIo ();
}

/**
  读或改写两个 SDCC2 时钟。

  @param[in]  Set        是否改写 apps 时钟
  @param[in]  Frequency  目标频率
**/
STATIC
VOID
PrintClocks (
  IN BOOLEAN  Set,
  IN UINT64   Frequency
  )
{
  EFI_STATUS  Status;
  UINT32      FreqHz;
  UINT32      ResultHz;
  BOOLEAN     Enabled;

  if (EFI_ERROR (LocateClocks ())) {
    return;
  }

  if (Set) {
    ResultHz = 0;
    Status   = mClock->SetClockFreqHz (
                            mClock,
                            mAppsClockId,
                            (UINT32)Frequency,
                            EFI_CLOCK_FREQUENCY_HZ_CLOSEST,
                            &ResultHz
                            );
    Print (L"set gcc_sdcc2_apps_clk %lu Hz: %r, achieved %u Hz\n", Frequency, Status, ResultHz);
  }

  Enabled = FALSE;
  Status  = mClock->IsClockEnabled (mClock, mAhbClockId, &Enabled);
  FreqHz  = 0;
  mClock->GetClockFreqHz (mClock, mAhbClockId, &FreqHz);
  Print (L"gcc_sdcc2_ahb_clk : enabled %u freq %u Hz (%r)\n", Enabled, FreqHz, Status);

  Enabled = FALSE;
  Status  = mClock->IsClockEnabled (mClock, mAppsClockId, &Enabled);
  FreqHz  = 0;
  mClock->GetClockFreqHz (mClock, mAppsClockId, &FreqHz);
  Print (L"gcc_sdcc2_apps_clk: enabled %u freq %u Hz (%r)\n", Enabled, FreqHz, Status);
}

/**
  读或改写 SDC2 焊盘组。
**/
STATIC
VOID
PrintPins (
  IN BOOLEAN  Set,
  IN UINT32   Value
  )
{
  UINT32  Current;

  Current = MmioRead32 ((UINTN)(TLMM_NORTH_BASE + SDCC2_PINGROUP));
  Print (L"SDC2 pingroup: 0x%08x\n", Current);

  if (!Set) {
    Print (
      L"  clk pull %u drive %u  cmd pull %u drive %u  data pull %u drive %u\n",
      (Current >> 14) & 0x3,
      (Current >> 6) & 0x7,
      (Current >> 11) & 0x3,
      (Current >> 3) & 0x7,
      (Current >> 9) & 0x3,
      (Current >> 0) & 0x7
      );
    return;
  }

  Current &= ~0xFFFFU;
  Current |= Value & 0xFFFFU;
  MmioWrite32 ((UINTN)(TLMM_NORTH_BASE + SDCC2_PINGROUP), Current);
  Print (L"  written 0x%08x\n", MmioRead32 ((UINTN)(TLMM_NORTH_BASE + SDCC2_PINGROUP)));
}

/**
  让 USB 串口的发送缓冲排空。写寄存器这类会卡死的调用之前先停一下，
  不然最后一行提示可能停在 FIFO 里，看不出卡在哪一步。
**/
STATIC
VOID
FlushConsole (
  VOID
  )
{
  gBS->Stall (200 * 1000);
}

/**
  取 PMIC 的 vreg 协议。

  @retval NULL  协议不在
**/
STATIC
EFI_QCOM_PMIC_VREG_PROTOCOL *
LocateVreg (
  VOID
  )
{
  EFI_STATUS                   Status;
  EFI_QCOM_PMIC_VREG_PROTOCOL  *Vreg;

  Vreg   = NULL;
  Status = gBS->LocateProtocol (&gQcomPmicVregProtocolGuid, NULL, (VOID **)&Vreg);
  Print (L"PMIC vreg: %r  interface 0x%lx\n", Status, (UINT64)(UINTN)Vreg);
  return EFI_ERROR (Status) ? NULL : Vreg;
}

/**
  打一路 LDO 的电压与开关状态。
**/
STATIC
VOID
VregDump (
  IN EFI_QCOM_PMIC_VREG_PROTOCOL  *Vreg,
  IN UINT32                       Index,
  IN EFI_PM_VREG_ID_TYPE          VregId,
  IN CONST CHAR8                  *Name
  )
{
  EFI_STATUS               Status;
  EFI_PM_VREG_STATUS_TYPE  VregStatus;
  UINT32                   MilliVolt;

  MilliVolt = 0;
  Status    = Vreg->VregGetLevel (Index, VregId, &MilliVolt);
  ZeroMem (&VregStatus, sizeof (VregStatus));
  if (!EFI_ERROR (Status)) {
    Vreg->VregGetStatus (Index, VregId, &VregStatus);
  }

  Print (
    L"  %a level %r %u mV  sw_enable %u  pin_ctrled %u  ok %u\n",
    Name,
    Status,
    MilliVolt,
    VregStatus.SwEnable,
    VregStatus.PinCtrled,
    VregStatus.VregOk
    );
}

/**
  只读：把 0 到 2 号 PMIC 上 LDO9 与 LDO6 的状态都列一串。

  本机的 SD 供电在 PM8150L：LDO9 是 vmmc，LDO6 是 vqmmc。索引与 LDO 的对应
  关系由这份输出确认。
**/
STATIC
VOID
VregReadAll (
  VOID
  )
{
  EFI_QCOM_PMIC_VREG_PROTOCOL  *Vreg;
  UINT32                       Index;

  Vreg = LocateVreg ();
  if (Vreg == NULL) {
    return;
  }

  for (Index = 0; Index < 3; Index++) {
    Print (L" PMIC index %u\n", Index);
    VregDump (Vreg, Index, SD_VMMC_LDO, "LDO9 vmmc ");
    VregDump (Vreg, Index, SD_VQMMC_LDO, "LDO6 vqmmc");
  }
}

/**
  只改电压。

  @param[in]  MilliVolt  目标电压
**/
STATIC
VOID
VregSetLevelOnly (
  IN UINT32              Index,
  IN EFI_PM_VREG_ID_TYPE VregId,
  IN UINT32              MilliVolt
  )
{
  EFI_QCOM_PMIC_VREG_PROTOCOL  *Vreg;
  EFI_STATUS                   Status;

  Vreg = LocateVreg ();
  if (Vreg == NULL) {
    return;
  }

  Print (L"set level on index %u to %u mV ...\n", Index, MilliVolt);
  FlushConsole ();
  Status = Vreg->VregSetLevel (Index, VregId, MilliVolt);
  Print (L"  VregSetLevel: %r\n", Status);
  FlushConsole ();
  VregDump (Vreg, Index, VregId, VregId == SD_VMMC_LDO ? "LDO9 vmmc " : "LDO6 vqmmc");
}

/**
  只开关，不动电压。把它与改电压分开，卡住时能看出是哪一个调用。
**/
STATIC
VOID
VregControlOnly (
  IN UINT32              Index,
  IN EFI_PM_VREG_ID_TYPE VregId,
  IN BOOLEAN             Enable
  )
{
  EFI_QCOM_PMIC_VREG_PROTOCOL  *Vreg;
  EFI_STATUS                   Status;

  Vreg = LocateVreg ();
  if (Vreg == NULL) {
    return;
  }

  Print (L"%a on index %u ...\n", Enable ? "enable" : "disable", Index);
  FlushConsole ();
  Status = Vreg->VregControl (Index, VregId, Enable);
  Print (L"  VregControl: %r\n", Status);
  FlushConsole ();
  VregDump (Vreg, Index, VregId, VregId == SD_VMMC_LDO ? "LDO9 vmmc " : "LDO6 vqmmc");
}

/**
  把两路 SD 供电一起打开或关闭：先 vmmc（LDO9），再 vqmmc（LDO6）。

  每次调用之前都把上一行提示送出去，卡死时从最后一行就能看出停在哪个调用。

  @param[in]  Enable  真为打开
  @param[in]  Index   PMIC 设备索引
**/
STATIC
VOID
VregSetPair (
  IN BOOLEAN  Enable,
  IN UINT32   Index
  )
{
  EFI_QCOM_PMIC_VREG_PROTOCOL  *Vreg;
  EFI_STATUS                   Status;
  UINT32                       Step;

  Vreg = LocateVreg ();
  if (Vreg == NULL) {
    return;
  }

  for (Step = 0; Step < 2; Step++) {
    EFI_PM_VREG_ID_TYPE  VregId;
    CONST CHAR8          *Name;

    VregId = (Step == 0) ? SD_VMMC_LDO : SD_VQMMC_LDO;
    Name   = (Step == 0) ? "LDO9 vmmc " : "LDO6 vqmmc";
    Print (L"%a %a on index %u ...\n", Enable ? "enable" : "disable", Name, Index);
    FlushConsole ();
    Status = Vreg->VregControl (Index, VregId, Enable);
    Print (L"  VregControl: %r\n", Status);
    FlushConsole ();
    VregDump (Vreg, Index, VregId, Name);
  }
}

/**
  解析命令行里的 LDO 编号：只接受 6 与 9，本机 SD 的两路供电就是这两颗。
**/
STATIC
BOOLEAN
ParseLdo (
  IN  CONST CHAR16       *Text,
  OUT EFI_PM_VREG_ID_TYPE *VregId
  )
{
  UINTN  Number;

  Number = StrDecimalToUintn (Text);
  if (Number == 6) {
    *VregId = EFI_PM_LDO_6;
    return TRUE;
  }

  if (Number == 9) {
    *VregId = EFI_PM_LDO_9;
    return TRUE;
  }

  return FALSE;
}

// SPMI 仲裁器窗口，取自 sm8250.dtsi 的 spmi@c440000：core 放版本号与 APID 表，
// cnfg 放每个通道的所有者，chnls 是写通道，obsrvr 是读通道。厂商 SPMI 驱动在
// 这条总线上写过会卡死，本探针自己按 U-Boot 的 spmi-msm 序列直接操作仲裁器，
// 每次访问都带超时，失败时把状态字打出来
#define SPMI_CORE_BASE 0x000000000C440000ULL
#define SPMI_CORE_SIZE 0x0000000000001100ULL
#define SPMI_CNFG_BASE 0x000000000C40A000ULL
#define SPMI_CNFG_SIZE 0x0000000000026000ULL
#define SPMI_CHNL_BASE 0x000000000C600000ULL
#define SPMI_OBS_BASE  0x000000000E600000ULL

// 仲裁器寄存器与两代通道布局。v5 的写通道步长是 0x10000、读通道 0x80；
// 0x8000 那一组是 v1 到 v3 的布局，张冠李戴会让写落进没映射的通道，
// 总线直接挂住
#define SPMI_ARB_VERSION   0x0000
#define SPMI_ARB_FEATURES  0x0004
#define SPMI_APID_MAP_V5   0x0900
#define SPMI_APID_MAP_V7   0x2000
#define SPMI_CH_STEP_V5    0x10000
#define SPMI_CH_STEP_V7    0x01000
#define SPMI_OBS_STEP_V5   0x0080
#define SPMI_OBS_STEP_V7   0x0020
#define SPMI_CHNL_WINDOW   0x2000000ULL
#define SPMI_OBS_WINDOW    0x0100000ULL

#define SPMI_REG_CMD0    0x00
#define SPMI_REG_CONFIG  0x04
#define SPMI_REG_STATUS  0x08
#define SPMI_REG_WDATA   0x10
#define SPMI_REG_RDATA   0x18
#define SPMI_STATUS_DONE BIT0

#define SPMI_OPC_WRITE_LONG 0
#define SPMI_OPC_READ_LONG  1
#define SPMI_MAX_CHANNELS   1024

// 写命令的组成：opcode[31:27]、寄存器偏移[15:4]，最低位置 1
#define SPMI_CMD(Opcode, Offset)  (((Opcode) << 27) | ((Offset) << 4) | 1)

STATIC UINT32  mSpmiVersion;
STATIC UINT32  mSpmiChannels;
STATIC BOOLEAN mSpmiReady;

/**
  把一段窗口核成设备内存，与驱动里的同名步骤一致。

  @retval TRUE  窗口已可用于 MMIO
**/
STATIC
BOOLEAN
SpmiMapWindow (
  IN EFI_PHYSICAL_ADDRESS  Base,
  IN UINT64                Length
  )
{
  EFI_STATUS                       Status;
  EFI_GCD_MEMORY_SPACE_DESCRIPTOR  Descriptor;

  Status = gDS->GetMemorySpaceDescriptor (Base, &Descriptor);
  if (!EFI_ERROR (Status) && (Descriptor.GcdMemoryType == EfiGcdMemoryTypeMemoryMappedIo)) {
    if ((Descriptor.Attributes & (EFI_MEMORY_UC | EFI_MEMORY_WC)) != 0) {
      return TRUE;
    }

    return !EFI_ERROR (gDS->SetMemorySpaceAttributes (Base, Length, EFI_MEMORY_UC));
  }

  Status = gDS->AddMemorySpace (EfiGcdMemoryTypeMemoryMappedIo, Base, Length, EFI_MEMORY_UC);
  if (EFI_ERROR (Status) && (Status != EFI_ALREADY_STARTED)) {
    Print (L"spmi: AddMemorySpace 0x%lx + 0x%lx failed: %r\n", Base, Length, Status);
    return FALSE;
  }

  return !EFI_ERROR (gDS->SetMemorySpaceAttributes (Base, Length, EFI_MEMORY_UC));
}

/**
  登记仲裁器的窗口并读出硬件版本，只做一次。

  @retval TRUE  仲裁器可用
**/
STATIC
BOOLEAN
SpmiProbe (
  VOID
  )
{
  if (mSpmiReady) {
    return TRUE;
  }

  if (!SpmiMapWindow (SPMI_CORE_BASE, SPMI_CORE_SIZE) ||
      !SpmiMapWindow (SPMI_CNFG_BASE, SPMI_CNFG_SIZE) ||
      !SpmiMapWindow (SPMI_CHNL_BASE, SPMI_CHNL_WINDOW) ||
      !SpmiMapWindow (SPMI_OBS_BASE, SPMI_OBS_WINDOW))
  {
    return FALSE;
  }

  mSpmiVersion = MmioRead32 ((UINTN)SPMI_CORE_BASE + SPMI_ARB_VERSION);
  if (mSpmiVersion < 0x50000000U) {
    Print (L"spmi: arbiter version 0x%08x is too old\n", mSpmiVersion);
    return FALSE;
  }

  mSpmiChannels = MmioRead32 ((UINTN)SPMI_CORE_BASE + SPMI_ARB_FEATURES) & 0x7FF;
  if (mSpmiChannels > SPMI_MAX_CHANNELS) {
    mSpmiChannels = SPMI_MAX_CHANNELS;
  }

  mSpmiReady = TRUE;
  return TRUE;
}

STATIC
UINT32
SpmiMapOffset (
  VOID
  )
{
  return mSpmiVersion >= 0x70000000U ? SPMI_APID_MAP_V7 : SPMI_APID_MAP_V5;
}

/**
  按外设编号找可写的通道。Slave 为 MAX_UINT32 时先找属于本执行环境
  （owner 0）的那一个；指定从机时只看该从机。

  @param[in]   Pid      外设编号，例如 LDO 的 0x40 到 0x4F
  @param[in]   Slave    从机号，MAX_UINT32 表示不限
  @param[out]  SlaveOut 找到的从机号
  @param[out]  Owner    通道所有者

  @retval MAX_UINT32  没找到
**/
STATIC
UINT32
SpmiChannel (
  IN  UINT32  Pid,
  IN  UINT32  Slave,
  OUT UINT32  *SlaveOut,
  OUT UINT32  *Owner
  )
{
  UINTN              MapBase;
  UINTN              CnfgBase;
  UINT32             Index;
  UINT32             Entry;
  UINT32             EntrySlave;
  UINT32             EntryPid;
  UINT32             EntryOwner;
  UINT32             Fallback;
  UINT32             FallbackSlave;
  UINT32             FallbackOwner;

  MapBase  = (UINTN)SPMI_CORE_BASE + SpmiMapOffset ();
  CnfgBase = (UINTN)SPMI_CNFG_BASE;
  Fallback = MAX_UINT32;

  for (Index = 0; Index < mSpmiChannels; Index++) {
    Entry      = MmioRead32 (MapBase + 4 * Index);
    EntrySlave = (Entry >> 16) & 0xF;
    EntryPid   = (Entry >> 8) & 0xFF;
    if (EntryPid != Pid) {
      continue;
    }

    if ((Slave != MAX_UINT32) && (EntrySlave != Slave)) {
      continue;
    }

    EntryOwner = MmioRead32 (CnfgBase + 4 * Index) & 0x7;
    if (EntryOwner == 0) {
      *SlaveOut = EntrySlave;
      *Owner    = EntryOwner;
      return Index;
    }

    if (Fallback == MAX_UINT32) {
      Fallback      = Index;
      FallbackSlave = EntrySlave;
      FallbackOwner = EntryOwner;
    }
  }

  if (Fallback != MAX_UINT32) {
    *SlaveOut = FallbackSlave;
    *Owner    = FallbackOwner;
  }

  return Fallback;
}

/**
  等通道把自己标成完成。超时返回错误，不在这里死等。

  @param[in]  Base  通道寄存器基址
**/
STATIC
EFI_STATUS
SpmiWaitDone (
  IN UINTN  Base
  )
{
  UINT32  Status;
  UINT32  Loop;

  Status = 0;
  for (Loop = 0; Loop < 200000; Loop++) {
    Status = MmioRead32 (Base + SPMI_REG_STATUS);
    if ((Status & SPMI_STATUS_DONE) != 0) {
      return EFI_SUCCESS;
    }
  }

  Print (L"spmi: status 0x%08x, no completion\n", Status);
  return EFI_TIMEOUT;
}

/**
  写一个字节的外设寄存器。

  @param[in]  Channel  通道序号
  @param[in]  Offset   外设内的寄存器偏移
  @param[in]  Value    写入值，只取低 8 位
**/
STATIC
EFI_STATUS
SpmiWrite (
  IN UINT32  Channel,
  IN UINT32  Offset,
  IN UINT32  Value
  )
{
  UINTN       Base;
  EFI_STATUS  Status;

  Base = (UINTN)SPMI_CHNL_BASE +
         (UINTN)Channel * (mSpmiVersion >= 0x70000000U ? SPMI_CH_STEP_V7 : SPMI_CH_STEP_V5);
  if ((Base + 0x20) > (UINTN)(SPMI_CHNL_BASE + SPMI_CHNL_WINDOW)) {
    Print (L"spmi: channel %u lies outside the write window\n", Channel);
    return EFI_INVALID_PARAMETER;
  }

  MmioWrite32 (Base + SPMI_REG_CONFIG, 0);
  MmioWrite32 (Base + SPMI_REG_WDATA, Value & 0xFF);
  MmioWrite32 (Base + SPMI_REG_CMD0, SPMI_CMD (SPMI_OPC_WRITE_LONG, Offset));
  Status = SpmiWaitDone (Base);
  return Status;
}
/**
  读一个字节的外设寄存器。

  @param[out]  Value  读到的字节
**/
STATIC
EFI_STATUS
SpmiRead (
  IN  UINT32  Channel,
  IN  UINT32  Offset,
  OUT UINT32  *Value
  )
{
  UINTN       Base;
  EFI_STATUS  Status;

  Base = (UINTN)SPMI_OBS_BASE +
         (UINTN)Channel * (mSpmiVersion >= 0x70000000U ? SPMI_OBS_STEP_V7 : SPMI_OBS_STEP_V5);
  if ((Base + 0x20) > (UINTN)(SPMI_OBS_BASE + SPMI_OBS_WINDOW)) {
    Print (L"spmi: channel %u lies outside the observer window\n", Channel);
    return EFI_INVALID_PARAMETER;
  }

  MmioWrite32 (Base + SPMI_REG_CONFIG, 0);
  MmioWrite32 (Base + SPMI_REG_CMD0, SPMI_CMD (SPMI_OPC_READ_LONG, Offset));
  Status = SpmiWaitDone (Base);
  if (EFI_ERROR (Status)) {
    *Value = 0;
    return Status;
  }

  *Value = MmioRead32 (Base + SPMI_REG_RDATA) & 0xFF;
  return EFI_SUCCESS;
}

/**
  列出给定外设编号占用的通道与所有者；Pid 为 MAX_UINT32 时列出整个 LDO 段。
**/
STATIC
VOID
SpmiPrintMap (
  IN UINT32  Pid,
  IN UINT32  Slave
  )
{
  UINTN   MapBase;
  UINTN   CnfgBase;
  UINT32  Index;
  UINT32  Entry;
  UINT32  EntryPid;
  UINT32  Count;

  if (!SpmiProbe ()) {
    return;
  }

  Print (
    L"spmi: arbiter 0x%08x, %u channels, %a layout\n",
    mSpmiVersion,
    mSpmiChannels,
    mSpmiVersion >= 0x70000000U ? "v7" : "v5"
    );

  MapBase  = (UINTN)SPMI_CORE_BASE + SpmiMapOffset ();
  CnfgBase = (UINTN)SPMI_CNFG_BASE;
  Count    = 0;
  for (Index = 0; Index < mSpmiChannels; Index++) {
    Entry    = MmioRead32 (MapBase + 4 * Index);
    EntryPid = (Entry >> 8) & 0xFF;
    if ((EntryPid == 0) || (EntryPid == 0xFF)) {
      continue;
    }

    if ((Slave != MAX_UINT32) && (((Entry >> 16) & 0xF) != Slave)) {
      continue;
    }

    if (Pid == MAX_UINT32) {
      if ((EntryPid < 0x40) || (EntryPid > 0x4F)) {
        continue;
      }
    } else if (EntryPid != Pid) {
      continue;
    }

    Print (
      L"  channel %u: slave %u pid 0x%02x owner %u\n",
      Index,
      (Entry >> 16) & 0xF,
      EntryPid,
      MmioRead32 (CnfgBase + 4 * Index) & 0x7
      );
    Count++;
  }

  if (Count == 0) {
    Print (L"  no channel for pid 0x%02x\n", Pid);
  }
}

/**
  把每颗 PMIC 上 LDO6 与 LDO9 的电压控制与使能寄存器都读一遍。

  本机不知道 PM8150L 对应哪个 SPMI 从机，这里一次把这四个候选从机上的两只
  LDO 都列出来；电压控制字对得上 2.96 V 的那一条就是从机号。

  寄存器偏移取自 qcom_spmi-regulator：0x40 是电压控制，0x46 是使能控制。
**/
STATIC
VOID
SpmiDumpLdos (
  VOID
  )
{
  UINT32       Slave;
  UINT32       Step;
  UINT32       Pid;
  UINT32       Channel;
  UINT32       FoundSlave;
  UINT32       Owner;
  UINT32       Voltage;
  UINT32       Enable;
  EFI_STATUS   VoltageStatus;
  EFI_STATUS   EnableStatus;

  if (!SpmiProbe ()) {
    return;
  }

  for (Slave = 1; Slave < 16; Slave++) {
    for (Step = 0; Step < 2; Step++) {
      Pid     = (Step == 0) ? 0x45 : 0x48;
      Channel = SpmiChannel (Pid, Slave, &FoundSlave, &Owner);
      if (Channel == MAX_UINT32) {
        continue;
      }

      Voltage = 0;
      Enable  = 0;
      VoltageStatus = SpmiRead (Channel, 0x40, &Voltage);
      EnableStatus  = SpmiRead (Channel, 0x46, &Enable);
      Print (
        L"slave %u %a: channel %u, voltage 0x%02x (%r), enable 0x%02x (%r)\n",
        Slave,
        (Step == 0) ? "LDO6" : "LDO9",
        Channel,
        Voltage,
        VoltageStatus,
        Enable,
        EnableStatus
        );
    }
  }
}

/**
  按外设编号写或读一个寄存器，供 Shell 里手动打开 LDO 使用。

  @param[in]  Pid     外设编号
  @param[in]  Slave   从机号，MAX_UINT32 表示不限
  @param[in]  Offset  寄存器偏移
  @param[in]  Write   真为写
  @param[in]  Value   写时的值
**/
STATIC
VOID
SpmiAccess (
  IN UINT32   Pid,
  IN UINT32   Slave,
  IN UINT32   Offset,
  IN BOOLEAN  Write,
  IN UINT32   Value
  )
{
  UINT32      Channel;
  UINT32      FoundSlave;
  UINT32      Owner;
  UINT32      ReadBack;
  UINTN       WriteBase;
  EFI_STATUS  Status;

  if (!SpmiProbe ()) {
    return;
  }

  ReadBack = 0;
  Channel  = SpmiChannel (Pid, Slave, &FoundSlave, &Owner);
  if (Channel == MAX_UINT32) {
    Print (L"spmi: no channel for pid 0x%02x\n", Pid);
    return;
  }

  Status = EFI_SUCCESS;
  if (Write) {
    // 写之前先读一下通道状态：这一行打出来说明写窗口是活的，下一行才是真正的写
    WriteBase = (UINTN)SPMI_CHNL_BASE +
                (UINTN)Channel *
                (mSpmiVersion >= 0x70000000U ? SPMI_CH_STEP_V7 : SPMI_CH_STEP_V5);
    Print (
      L"spmi: write channel %u at 0x%lx, status before 0x%08x\n",
      Channel,
      (UINT64)WriteBase,
      MmioRead32 (WriteBase + SPMI_REG_STATUS)
      );
    FlushConsole ();
    Status = SpmiWrite (Channel, Offset, Value);
  }

  if (!EFI_ERROR (Status)) {
    Status = SpmiRead (Channel, Offset, &ReadBack);
  }

  Print (
    L"spmi: slave %u pid 0x%02x channel %u; reg 0x%02x = 0x%02x (%r)\n",
    FoundSlave,
    Pid,
    Channel,
    Offset,
    ReadBack,
    Status
    );
}

/**
  把四个 SPMI 窗口的 GCD 登记列出来，不读寄存器；先分清窗口有没有登记。
**/
STATIC
VOID
SpmiPrintWindows (
  VOID
  )
{
  Print (L"core   0x%lx: ", (UINT64)SPMI_CORE_BASE);
  PrintGcd (L"", SPMI_CORE_BASE, SPMI_CORE_SIZE);
  Print (L"cnfg   0x%lx: ", (UINT64)SPMI_CNFG_BASE);
  PrintGcd (L"", SPMI_CNFG_BASE, SPMI_CNFG_SIZE);
  Print (L"chnls  0x%lx: ", (UINT64)SPMI_CHNL_BASE);
  PrintGcd (L"", SPMI_CHNL_BASE, SPMI_CHNL_WINDOW);
  Print (L"obsrvr 0x%lx: ", (UINT64)SPMI_OBS_BASE);
  PrintGcd (L"", SPMI_OBS_BASE, SPMI_OBS_WINDOW);
}

/**
  看一个绝对地址的 GCD 登记与 4 字节取值。写通道窗口先前一访问就把总线挂住，
  用它先分清是窗口读不通还是映射没建好。
**/
STATIC
VOID
SpmiPeek (
  IN EFI_PHYSICAL_ADDRESS  Address
  )
{
  EFI_STATUS                       Status;
  EFI_GCD_MEMORY_SPACE_DESCRIPTOR  Descriptor;

  ZeroMem (&Descriptor, sizeof (Descriptor));
  Status = gDS->GetMemorySpaceDescriptor (Address, &Descriptor);
  if (EFI_ERROR (Status)) {
    Print (L"peek 0x%lx: no GCD entry (%r)\n", Address, Status);
  } else {
    Print (
      L"peek 0x%lx: gcd type %u, attributes 0x%lx\n",
      Address,
      Descriptor.GcdMemoryType,
      Descriptor.Attributes
      );
  }

  FlushConsole ();
  Print (L"peek 0x%lx: value 0x%08x\n", Address, MmioRead32 ((UINTN)Address));
}

/**
  断开再连接 SD 控制器句柄，让 SdMmcPciHcDxe 重新枚举卡片。

  改完时钟或供电之后用它验证，不必重烤固件。断开只针对本控制器的句柄，
  其它块设备不受影响。
**/
STATIC
VOID
PrintReinit (
  VOID
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  Controller;

  FindSdController (&Controller);
  Print (L"controller handle: 0x%lx\n", (UINT64)(UINTN)Controller);
  if (Controller == NULL) {
    Print (L"  SDHCI non-discoverable device not found\n");
    return;
  }

  Status = gBS->DisconnectController (Controller, NULL, NULL);
  Print (L"  disconnect: %r\n", Status);

  Status = gBS->ConnectController (Controller, NULL, NULL, TRUE);
  Print (L"  connect: %r\n", Status);

  PrintBlockIo ();
}

/**
  把 SDCC2 的时钟打开，保证寄存器读取不会落在没有时钟的控制器上。
**/
STATIC
VOID
EnsureClocks (
  VOID
  )
{
  EFI_STATUS  Status;

  if (EFI_ERROR (LocateClocks ())) {
    return;
  }

  Status = mClock->EnableClock (mClock, mAhbClockId);
  if (EFI_ERROR (Status)) {
    Print (L"enable gcc_sdcc2_ahb_clk: %r\n", Status);
  }

  Status = mClock->EnableClock (mClock, mAppsClockId);
  if (EFI_ERROR (Status)) {
    Print (L"enable gcc_sdcc2_apps_clk: %r\n", Status);
  }
}

// 内存日志的过滤关键字。DxeCore 的池分配与内存描述符占满整个区域，与 SD 栈
// 无关；异常现场也在这一组里，寄存器转储与驱动日志进了同一块区域
STATIC CONST CHAR8  *mLogKeywords[] = {
  "sdcc", "sdmmc", "sd card", "sdhc", "blockio", "non-discoverable",
  "spmi", "pmic", "vreg", "rpmh", "ldo",
  "start failed", "unsupported", "error", "fail", "timeout",
  "exception", "synchronous", "esr", "elr", " pc 0x", "stack dump",
  "  x", "  v", "  sp 0x"
};

#define LOG_LINE_PRINT_MAX 160
#define LOG_MATCH_MAX      120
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

/**
  判断一行日志里是否出现关键字，比较时忽略大小写。
**/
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

/**
  把一段日志正文按行送进控制台，行间留出时间让 USB 串口的发送队列排空。
**/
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

/**
  打印内存日志区里与 SD 栈相关的行，再附上末尾原文。
**/
STATIC
VOID
PrintLog (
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

/**
  清空内存日志区，下一次启动会从区域开头开始记。
**/
STATIC
VOID
PrintLogClear (
  VOID
  )
{
  LOG_REGION_HEADER  *Header;

  Header = (LOG_REGION_HEADER *)(UINTN)LOG_REGION_BASE;
  if ((Header->Magic != LOG_REGION_MAGIC) || (Header->Size != LOG_REGION_SIZE)) {
    Print (L"debug log: no buffer (magic 0x%08x size 0x%08x)\n", Header->Magic, Header->Size);
    return;
  }

  Header->Written = 0;
  Print (L"debug log cleared\n");
}

/**
  登记窗口、读 RSC 版本、查两条资源地址。

  每一步先打印再动手，串口最后一行就是停下的位置。这一组只读，不写 AOP。
**/
STATIC
VOID
RpmhStatus (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT32      Version;
  UINT32      Ncpt;
  UINT32      Address;
  UINTN       Index;

  Print (L"rpmh: mapping the cmd-db and RSC windows\n");
  gBS->Stall (2000);
  Print (L"rpmh: GCD before mapping\n");
  PrintGcd (L"RSC   ", 0x18220000ULL, 0x10000ULL);
  PrintGcd (L"cmd-db", 0x80860000ULL, 0x20000ULL);
  gBS->Stall (2000);
  Status = QcomRpmhMap ();
  Print (L"rpmh: map %r\n", Status);
  Print (L"rpmh: GCD after mapping\n");
  PrintGcd (L"RSC   ", 0x18220000ULL, 0x10000ULL);
  PrintGcd (L"cmd-db", 0x80860000ULL, 0x20000ULL);
  gBS->Stall (2000);
  if (EFI_ERROR (Status)) {
    return;
  }

  Print (L"rpmh: reading the RSC version at 0x18220000\n");
  gBS->Stall (2000);
  Version = 0;
  Ncpt    = 0;
  Status  = QcomRpmhInfo (&Version, &Ncpt);
  Print (L"rpmh: version 0x%08x, %u commands per TCS (%r)\n", Version, Ncpt, Status);
  gBS->Stall (2000);
  if (EFI_ERROR (Status)) {
    return;
  }

  for (Index = 0; Index < ARRAY_SIZE (mSdRails); Index++) {
    Address = 0;
    Status  = QcomRpmhLookup (mSdRails[Index], &Address);
    Print (L"rpmh: %s -> 0x%08x (%r)\n", mSdRailNames[Index], Address, Status);
    gBS->Stall (2000);
  }
}

/**
  经 RPMh 开关 SD 的两路供电，然后读回使能寄存器。

  @param[in]  Enable  真为打开
**/
STATIC
VOID
RpmhSetRails (
  IN BOOLEAN  Enable
  )
{
  EFI_STATUS  Status;
  UINT32      Value;
  UINTN       Index;

  Print (L"rpmh: %a ldoc9 and ldoc6\n", Enable ? "enabling" : "disabling");
  gBS->Stall (2000);
  Status = QcomRpmhSetEnable (mSdRails, ARRAY_SIZE (mSdRails), Enable);
  Print (L"rpmh: request %r\n", Status);
  gBS->Stall (2000);
  if (EFI_ERROR (Status) || !Enable) {
    return;
  }

  for (Index = 0; Index < ARRAY_SIZE (mSdRails); Index++) {
    Value  = 0;
    Status = QcomRpmhReadEnable (mSdRails[Index], &Value);
    Print (L"rpmh: %s enable 0x%08x (%r)\n", mSdRailNames[Index], Value, Status);
    gBS->Stall (2000);
  }
}

/**
  打印 DRV 寄存器与两个 active TCS 的现场，全程只读。

  TCS 的 STATUS 的 bit0 为 0 表示这个 TCS 还被上一次请求占着；CONTROL 的 bit16
  是 AMC 模式使能、bit24 是触发位。两项合起来能看出 AOP 是否把 TCS 还了回来。
  这里的寄存器偏移属于 v2.7 布局，本机 RSC 的版本寄存器读出 major 2。
**/
STATIC
VOID
RpmhDumpTcs (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       Base;
  UINTN       Index;

  Status = QcomRpmhMap ();
  Print (L"rpmh: map %r\n", Status);
  if (EFI_ERROR (Status)) {
    return;
  }

  Base = (UINTN)QCOM_RPMH_RSC_BASE;
  Print (
    L"rpmh: drv id 0x%08x solver 0x%08x config 0x%08x\n",
    MmioRead32 (Base + 0x00),
    MmioRead32 (Base + 0x04),
    MmioRead32 (Base + 0x0C)
    );
  Print (
    L"rpmh: irq enable 0x%08x status 0x%08x\n",
    MmioRead32 ((UINTN)QCOM_RPMH_TCS_BASE + 0x00),
    MmioRead32 ((UINTN)QCOM_RPMH_TCS_BASE + 0x04)
    );

  for (Index = 0; Index < 2; Index++) {
    Base = (UINTN)QCOM_RPMH_TCS_BASE + Index * QCOM_RPMH_TCS_STRIDE;
    Print (
      L"rpmh: tcs%u wait 0x%08x control 0x%08x status 0x%08x enable 0x%08x\n",
      (UINT32)Index,
      MmioRead32 (Base + 0x10),
      MmioRead32 (Base + 0x14),
      MmioRead32 (Base + 0x18),
      MmioRead32 (Base + 0x1C)
      );
  }
}

STATIC
VOID
PrintUsage (
  VOID
  )
{
  Print (L"usage: SdProbe.efi [command]\n");
  Print (L"  status                      clocks, GCD, registers, handles, block devices\n");
  Print (L"  regs                        SDHCI and vendor registers\n");
  Print (L"  clk [hz]                    read both clocks; with hz set gcc_sdcc2_apps_clk\n");
  Print (L"  pins [hex]                  read the SDC2 pad group; with hex write low 16 bits\n");
  Print (L"  vreg read                       PM8150L LDO6/LDO9 on index 0..2\n");
  Print (L"  vreg on|off [index]             switch both rails, index defaults to 2\n");
  Print (L"  vreg level <index> <ldo> <mv>   set one rail's level only\n");
  Print (L"  vreg ctl <index> <ldo> on|off   switch one rail only\n");
  Print (L"  spmi map [pid] [slave]          SPMI channels; no pid lists the LDO block\n");
  Print (L"  spmi ldo                        LDO6/LDO9 voltage and enable on every PMIC\n");
  Print (L"  spmi gcd                        GCD entries of the four arbiter windows\n");
  Print (L"  spmi peek <addr>                GCD entry and one word at an absolute address\n");
  Print (L"  spmi r <pid> <off> [slave]      one byte through the SPMI arbiter\n");
  Print (L"  spmi w <pid> <off> <val> [slave]  write one byte, then read it back\n");
  Print (L"  rpmh                        RSC version, both rail addresses; read only\n");
  Print (L"  rpmh tcs                    DRV and the two active TCS registers; read only\n");
  Print (L"  sdread <index> <lba> [n]    hex dump of raw sectors on a block device\n");
  Print (L"  rpmh on|off                 switch ldoc9 and ldoc6 through RPMh\n");
  Print (L"  reinit                      disconnect and reconnect the SD controller\n");
  Print (L"  log | logclear              memory debug log\n");
}

/**
  入口：按子命令分发。Shell 通过 LoadedImage 的 LoadOptions 传命令行。
**/
EFI_STATUS
EFIAPI
SdProbeMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                 Status;
  EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage;
  CHAR16                     Command[24];
  CHAR16                     Argument[24];
  UINT64                     Frequency;
  UINTN                      Index;
  UINTN                      DeviceIndex;
  UINTN                      Lba;
  UINTN                      Count;
  BOOLEAN                    Hex;
  BOOLEAN                    Enable;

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

  if (!ArgumentToken (LoadedImage, 1, Command, ARRAY_SIZE (Command))) {
    PrintStatus ();
    return EFI_SUCCESS;
  }

  if (StrCmp (Command, L"status") == 0) {
    PrintStatus ();
  } else if (StrCmp (Command, L"regs") == 0) {
    EnsureClocks ();
    PrintRegisters ();
  } else if (StrCmp (Command, L"sdread") == 0) {
    if (!ArgumentToken (LoadedImage, 2, Argument, ARRAY_SIZE (Argument))) {
      PrintUsage ();
    } else {
      DeviceIndex = StrDecimalToUintn (Argument);
      Lba         = 0;
      Count       = 1;
      if (ArgumentToken (LoadedImage, 3, Argument, ARRAY_SIZE (Argument))) {
        Lba = StrDecimalToUintn (Argument);
      }

      if (ArgumentToken (LoadedImage, 4, Argument, ARRAY_SIZE (Argument))) {
        Count = StrDecimalToUintn (Argument);
      }

      PrintSectors (DeviceIndex, Lba, Count);
    }
  } else if (StrCmp (Command, L"clk") == 0) {
    Frequency = 0;
    if (ArgumentToken (LoadedImage, 2, Argument, ARRAY_SIZE (Argument))) {
      Hex       = (Argument[0] == L'0') && ((Argument[1] == L'x') || (Argument[1] == L'X'));
      Frequency = Hex ? StrHexToUint64 (Argument) : StrDecimalToUint64 (Argument);
      PrintClocks (TRUE, Frequency);
    } else {
      PrintClocks (FALSE, 0);
    }
  } else if (StrCmp (Command, L"pins") == 0) {
    if (ArgumentToken (LoadedImage, 2, Argument, ARRAY_SIZE (Argument))) {
      PrintPins (TRUE, (UINT32)StrHexToUint64 (Argument));
    } else {
      PrintPins (FALSE, 0);
    }
  } else if (StrCmp (Command, L"vreg") == 0) {
    EFI_PM_VREG_ID_TYPE VregId;
    UINT32              MilliVolt;

    if (!ArgumentToken (LoadedImage, 2, Argument, ARRAY_SIZE (Argument)) ||
        (StrCmp (Argument, L"read") == 0))
    {
      VregReadAll ();
    } else if ((StrCmp (Argument, L"on") == 0) || (StrCmp (Argument, L"off") == 0)) {
      // Argument 在下面会被索引覆盖，先记下开关方向；缺省索引 2 是 PM8150L
      Enable = (BOOLEAN)(StrCmp (Argument, L"on") == 0);
      Index  = 2;
      if (ArgumentToken (LoadedImage, 3, Argument, ARRAY_SIZE (Argument))) {
        Index = StrDecimalToUintn (Argument);
      }

      VregSetPair (Enable, (UINT32)Index);
    } else if (StrCmp (Argument, L"level") == 0) {
      // vreg level <index> <ldo> <mv>
      if (!ArgumentToken (LoadedImage, 3, Argument, ARRAY_SIZE (Argument))) {
        PrintUsage ();
        return EFI_SUCCESS;
      }

      Index = StrDecimalToUintn (Argument);
      if (!ArgumentToken (LoadedImage, 4, Argument, ARRAY_SIZE (Argument)) ||
          !ParseLdo (Argument, &VregId))
      {
        Print (L"ldo: give 6 or 9\n");
        return EFI_SUCCESS;
      }

      MilliVolt = 0;
      if (ArgumentToken (LoadedImage, 5, Argument, ARRAY_SIZE (Argument))) {
        MilliVolt = (UINT32)StrDecimalToUint64 (Argument);
      }

      VregSetLevelOnly ((UINT32)Index, VregId, MilliVolt);
    } else if (StrCmp (Argument, L"ctl") == 0) {
      // vreg ctl <index> <ldo> on|off
      if (!ArgumentToken (LoadedImage, 3, Argument, ARRAY_SIZE (Argument))) {
        PrintUsage ();
        return EFI_SUCCESS;
      }

      Index = StrDecimalToUintn (Argument);
      if (!ArgumentToken (LoadedImage, 4, Argument, ARRAY_SIZE (Argument)) ||
          !ParseLdo (Argument, &VregId))
      {
        Print (L"ldo: give 6 or 9\n");
        return EFI_SUCCESS;
      }

      Enable = FALSE;
      if (ArgumentToken (LoadedImage, 5, Argument, ARRAY_SIZE (Argument))) {
        Enable = (BOOLEAN)(StrCmp (Argument, L"on") == 0);
      }

      VregControlOnly ((UINT32)Index, VregId, Enable);
    } else {
      PrintUsage ();
    }
  } else if (StrCmp (Command, L"spmi") == 0) {
    UINT32  Pid;
    UINT32  Slave;
    UINT32  Offset;

    if (!ArgumentToken (LoadedImage, 2, Argument, ARRAY_SIZE (Argument)) ||
        (StrCmp (Argument, L"map") == 0))
    {
      Pid   = MAX_UINT32;
      Slave = MAX_UINT32;
      if (ArgumentToken (LoadedImage, 3, Argument, ARRAY_SIZE (Argument))) {
        Pid = (UINT32)StrHexToUintn (Argument);
      }

      if (ArgumentToken (LoadedImage, 4, Argument, ARRAY_SIZE (Argument))) {
        Slave = (UINT32)StrDecimalToUintn (Argument);
      }

      SpmiPrintMap (Pid, Slave);
    } else if (StrCmp (Argument, L"gcd") == 0) {
      SpmiPrintWindows ();
    } else if (StrCmp (Argument, L"peek") == 0) {
      if (!ArgumentToken (LoadedImage, 3, Argument, ARRAY_SIZE (Argument))) {
        PrintUsage ();
        return EFI_SUCCESS;
      }

      SpmiPeek (StrHexToUint64 (Argument));
    } else if (StrCmp (Argument, L"ldo") == 0) {
      SpmiDumpLdos ();
    } else if ((StrCmp (Argument, L"r") == 0) || (StrCmp (Argument, L"w") == 0)) {
      // spmi r <pid> <offset> [slave] / spmi w <pid> <offset> <value> [slave]
      Enable = (BOOLEAN)(StrCmp (Argument, L"w") == 0);
      if (!ArgumentToken (LoadedImage, 3, Argument, ARRAY_SIZE (Argument))) {
        PrintUsage ();
        return EFI_SUCCESS;
      }

      Pid = (UINT32)StrHexToUintn (Argument);
      if (!ArgumentToken (LoadedImage, 4, Argument, ARRAY_SIZE (Argument))) {
        PrintUsage ();
        return EFI_SUCCESS;
      }

      Offset = (UINT32)StrHexToUintn (Argument);
      Slave  = MAX_UINT32;
      Index  = 0;
      if (Enable) {
        if (ArgumentToken (LoadedImage, 5, Argument, ARRAY_SIZE (Argument))) {
          Index = StrHexToUintn (Argument);
        }

        if (ArgumentToken (LoadedImage, 6, Argument, ARRAY_SIZE (Argument))) {
          Slave = (UINT32)StrDecimalToUintn (Argument);
        }
      } else if (ArgumentToken (LoadedImage, 5, Argument, ARRAY_SIZE (Argument))) {
        Slave = (UINT32)StrDecimalToUintn (Argument);
      }

      SpmiAccess (Pid, Slave, Offset, Enable, (UINT32)Index);
    } else {
      PrintUsage ();
    }
  } else if (StrCmp (Command, L"rpmh") == 0) {
    if (!ArgumentToken (LoadedImage, 2, Argument, ARRAY_SIZE (Argument)) ||
        (StrCmp (Argument, L"status") == 0))
    {
      RpmhStatus ();
    } else if (StrCmp (Argument, L"on") == 0) {
      RpmhSetRails (TRUE);
    } else if (StrCmp (Argument, L"off") == 0) {
      RpmhSetRails (FALSE);
    } else if (StrCmp (Argument, L"tcs") == 0) {
      RpmhDumpTcs ();
    } else {
      PrintUsage ();
    }
  } else if (StrCmp (Command, L"reinit") == 0) {
    EnsureClocks ();
    PrintReinit ();
  } else if (StrCmp (Command, L"log") == 0) {
    PrintLog ();
  } else if (StrCmp (Command, L"logclear") == 0) {
    PrintLogClear ();
  } else {
    PrintUsage ();
  }

  // 串口命令行的发送缓冲由驱动异步排空；应用退出得太快时，最后几行会留在
  // 缓冲里。这里停一下，保证输出的最后一行也能到达主机
  gBS->Stall (300 * 1000);

  return EFI_SUCCESS;
}
