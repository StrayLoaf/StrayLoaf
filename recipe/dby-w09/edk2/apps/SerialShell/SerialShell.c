/** @file
  串口调试 Shell：把固件卷里的 UEFI Shell 挂到 USB CDC-ACM 终端上运行。

  板子只有 Type-C 口，主机侧把它当作一条串口。本程序有两个入口：SimpleInit 的
  启动项按 ``efi_fv_guid`` 装载，以及 ChannelBootDxe 注册的 BDS 首个启动项。
  后者带一个 ``auto`` 装载选项：主机打开串口（CDC 的 DTR 拉高）时才接管，否则
  立刻返回，BDS 继续按 BootOrder 启动 SimpleInit。

  接管之后先把 USB ACM 终端切成 80x64，再把 gST 的 ConIn 换成该终端、ConOut 与
  StdErr 换成一个双写协议：一份写到串口给主机，一份由 SerialShellMirror 画到
  GOP 帧缓冲上。屏幕因此同时显示主机输入的命令与 Shell 的返回，SimpleInit 的
  界面在退出后从备份恢复。

  串口终端由 TerminalDxe 在 UsbAcmSerialDxe 的串口句柄下装出，本程序按设备路径里
  的厂商节点认出它。厂商节点 GUID 取自 UsbAcmSerial.h，与串口驱动共用一份。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiApplicationEntryPoint.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Protocol/DevicePath.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SerialIo.h>
#include <Protocol/SimpleTextIn.h>
#include <Protocol/SimpleTextOut.h>

#include "../../Drivers/UsbAcmSerialDxe/UsbAcmSerial.h"
#include "SerialShellMirror.h"

/* UsbAcmSerialDxe 装在串口句柄上的厂商节点；TerminalDxe 在它之后追加终端节点 */
STATIC CONST EFI_GUID  mSerialVendorGuid = USB_ACM_VENDOR_GUID;

/* Shell 启动参数：不跑 startup.nsh，跳过块设备枚举与缺省的按键等待 */
STATIC CONST CHAR16  mShellOptions[] = L"-nostartup -nomap -delay 0";

/*
  ChannelBootDxe 注册启动项时写进 OptionalData 的四个字节。装载到本程序时它们
  出现在 LoadedImage->LoadOptions 里，据此区分「门控自动进入」与「SimpleInit
  菜单手动进入」：前者等主机打开串口，后者立刻接管。
*/
STATIC CONST CHAR8  mAutoOption[] = "auto";

/* 屏幕镜像的文本模式：TerminalDxe 的模式 3（80x64）；补丁未打时退回模式 1（80x50） */
#define SERIAL_SHELL_MODE           3
#define SERIAL_SHELL_FALLBACK_MODE  1

/* 等待主机的粒度与轮数：100ms 一轮，共 1 秒 */
#define SERIAL_SHELL_WAIT_STEP_US  100000
#define SERIAL_SHELL_WAIT_STEPS    10
/* 连续这么多轮都没看到终端，判定主机没有枚举 ACM，立即返回 */
#define SERIAL_SHELL_NO_HOST_STEPS 3

STATIC EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *mAcmOut;
STATIC EFI_SIMPLE_TEXT_OUTPUT_MODE      mTeeMode;
STATIC EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  mTeeOut;

/*
  设备路径是否带有串口驱动的厂商节点。终端句柄的路径由厂商节点、UART 节点与
  TerminalDxe 追加的终端节点拼成，只认厂商节点的 GUID，与终端类型无关。
*/
STATIC
BOOLEAN
SerialShellMatchPath (
  IN EFI_DEVICE_PATH_PROTOCOL  *Path
  )
{
  EFI_DEVICE_PATH_PROTOCOL  *Node;
  VENDOR_DEVICE_PATH        *Vendor;

  if (Path == NULL) {
    return FALSE;
  }

  for (Node = Path; !IsDevicePathEnd (Node); Node = NextDevicePathNode (Node)) {
    if (DevicePathType (Node) != HARDWARE_DEVICE_PATH) {
      continue;
    }
    if (DevicePathSubType (Node) != HW_VENDOR_DP) {
      continue;
    }
    Vendor = (VENDOR_DEVICE_PATH *)Node;
    if (CompareGuid (&Vendor->Guid, &mSerialVendorGuid)) {
      return TRUE;
    }
  }

  return FALSE;
}

/*
  找出 USB ACM 的终端。TerminalDxe 把 SimpleTextIn 与 SimpleTextOut 装在同一个
  子句柄上，句柄没有 SerialIo，因此按设备路径里的厂商节点定位，再取同一句柄上
  的两个协议。
*/
STATIC
EFI_STATUS
SerialShellFindTerminal (
  OUT EFI_SIMPLE_TEXT_INPUT_PROTOCOL   **Input,
  OUT EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  **Output
  )
{
  EFI_STATUS                       Status;
  EFI_HANDLE                       *Handles;
  UINTN                            Count;
  UINTN                            Index;
  EFI_DEVICE_PATH_PROTOCOL         *Path;
  EFI_SIMPLE_TEXT_INPUT_PROTOCOL   *In;
  EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *Out;

  *Input  = NULL;
  *Output = NULL;
  Handles = NULL;
  Count   = 0;
  Status  = gBS->LocateHandleBuffer (
                   ByProtocol,
                   &gEfiSimpleTextInProtocolGuid,
                   NULL,
                   &Count,
                   &Handles
                   );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  for (Index = 0; Index < Count; Index++) {
    if (EFI_ERROR (
          gBS->HandleProtocol (
                 Handles[Index],
                 &gEfiDevicePathProtocolGuid,
                 (VOID **)&Path
                 )
          ))
    {
      continue;
    }
    if (!SerialShellMatchPath (Path)) {
      continue;
    }
    if (EFI_ERROR (
          gBS->HandleProtocol (
                 Handles[Index],
                 &gEfiSimpleTextInProtocolGuid,
                 (VOID **)&In
                 )
          ))
    {
      continue;
    }
    if (EFI_ERROR (
          gBS->HandleProtocol (
                 Handles[Index],
                 &gEfiSimpleTextOutProtocolGuid,
                 (VOID **)&Out
                 )
          ))
    {
      continue;
    }
    *Input  = In;
    *Output = Out;
    break;
  }

  FreePool (Handles);
  return (*Input != NULL) ? EFI_SUCCESS : EFI_NOT_FOUND;
}

/*
  按厂商节点找出 USB ACM 的 SerialIo。门控只需要它来读 DTR：主机打开串口时
  cdc_acm 会发 SET_CONTROL_LINE_STATE，UsbAcmSerialDxe 把 DTR 记在控制线状态里。
*/
STATIC
EFI_STATUS
SerialShellFindSerial (
  OUT EFI_SERIAL_IO_PROTOCOL  **SerialIo
  )
{
  EFI_STATUS                Status;
  EFI_HANDLE                *Handles;
  UINTN                     Count;
  UINTN                     Index;
  EFI_DEVICE_PATH_PROTOCOL  *Path;
  EFI_SERIAL_IO_PROTOCOL    *Io;

  *SerialIo = NULL;
  Handles   = NULL;
  Count     = 0;
  Status    = gBS->LocateHandleBuffer (
                     ByProtocol,
                     &gEfiSerialIoProtocolGuid,
                     NULL,
                     &Count,
                     &Handles
                     );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  for (Index = 0; Index < Count; Index++) {
    if (EFI_ERROR (
          gBS->HandleProtocol (
                 Handles[Index],
                 &gEfiDevicePathProtocolGuid,
                 (VOID **)&Path
                 )
          ))
    {
      continue;
    }
    if (!SerialShellMatchPath (Path)) {
      continue;
    }
    if (EFI_ERROR (
          gBS->HandleProtocol (
                 Handles[Index],
                 &gEfiSerialIoProtocolGuid,
                 (VOID **)&Io
                 )
          ))
    {
      continue;
    }
    *SerialIo = Io;
    break;
  }

  FreePool (Handles);
  return (*SerialIo != NULL) ? EFI_SUCCESS : EFI_NOT_FOUND;
}

/*
  门控：等主机打开串口。

  主机没有枚举 ACM 终端时立即返回（没插电脑）。电脑插着但串口还没打开时最多
  等一秒；期间 gBS->Stall 让出 TPL_APPLICATION，UsbAcmSerialDxe 的 10ms 泵
  才能在等待里处理 SET_CONTROL_LINE_STATE，DTR 因此能在等待期间出现。
*/
STATIC
EFI_STATUS
SerialShellWaitForHost (
  VOID
  )
{
  EFI_STATUS                       Status;
  EFI_SERIAL_IO_PROTOCOL           *SerialIo;
  EFI_SIMPLE_TEXT_INPUT_PROTOCOL   *Input;
  EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *Output;
  UINT32                           Control;
  UINTN                            Step;
  BOOLEAN                          SawTerminal;

  SawTerminal = FALSE;
  for (Step = 0; Step < SERIAL_SHELL_WAIT_STEPS; Step++) {
    if (!EFI_ERROR (SerialShellFindTerminal (&Input, &Output))) {
      SawTerminal = TRUE;
      if (!EFI_ERROR (SerialShellFindSerial (&SerialIo))) {
        Status = SerialIo->GetControl (SerialIo, &Control);
        if (!EFI_ERROR (Status) && ((Control & EFI_SERIAL_DATA_TERMINAL_READY) != 0)) {
          return EFI_SUCCESS;
        }
      }
    } else if (!SawTerminal && (Step + 1 >= SERIAL_SHELL_NO_HOST_STEPS)) {
      return EFI_NOT_FOUND;
    }

    gBS->Stall (SERIAL_SHELL_WAIT_STEP_US);
  }

  return SawTerminal ? EFI_TIMEOUT : EFI_NOT_FOUND;
}

/*
  是否由 ChannelBootDxe 的首个启动项自动装载。手动从 SimpleInit 菜单装载时
  OptionalData 为空，门控不生效。
*/
STATIC
BOOLEAN
SerialShellIsAutoLaunch (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_STATUS                 Status;
  EFI_LOADED_IMAGE_PROTOCOL  *Loaded;

  Status = gBS->HandleProtocol (
                  ImageHandle,
                  &gEfiLoadedImageProtocolGuid,
                  (VOID **)&Loaded
                  );
  if (EFI_ERROR (Status)) {
    return FALSE;
  }

  //
  // 早期驱动把结尾的 NUL 也算进 OptionalData，长度是 5；这里按前四个字节
  // 判断，两种长度都认，NVRAM 里留下的旧启动项因此同样走门控路径。
  //
  if ((Loaded->LoadOptions == NULL)
      || (Loaded->LoadOptionsSize < sizeof (mAutoOption) - 1))
  {
    return FALSE;
  }

  return (BOOLEAN)(
                   CompareMem (
                     Loaded->LoadOptions,
                     mAutoOption,
                     sizeof (mAutoOption) - 1
                     ) == 0
                   );
}

/*
  双写控制台：每一条输出先交给 ACM 终端（主机看到的就是它），再交给屏幕镜像。
  模式对外只有一种：模式 0 表示 80x64（或终端不支持时的 80x50），Shell 因此
  不会把终端切回 80x25。
*/
STATIC
EFI_STATUS
EFIAPI
SerialShellTeeSetMode (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This,
  IN UINTN                            ModeNumber
  );

STATIC
EFI_STATUS
EFIAPI
SerialShellTeeReset (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This,
  IN BOOLEAN                          ExtendedVerification
  )
{
  return SerialShellTeeSetMode (This, 0);
}

STATIC
EFI_STATUS
EFIAPI
SerialShellTeeOutputString (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This,
  IN CHAR16                           *String
  )
{
  EFI_STATUS  Status;

  if (String == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Status = mAcmOut->OutputString (mAcmOut, String);
  SerialShellMirrorOutput (String);

  mTeeMode.CursorColumn = mAcmOut->Mode->CursorColumn;
  mTeeMode.CursorRow    = mAcmOut->Mode->CursorRow;
  mTeeMode.Attribute    = mAcmOut->Mode->Attribute;
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
SerialShellTeeTestString (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This,
  IN CHAR16                           *String
  )
{
  return mAcmOut->TestString (mAcmOut, String);
}

STATIC
EFI_STATUS
EFIAPI
SerialShellTeeQueryMode (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This,
  IN UINTN                            ModeNumber,
  OUT UINTN                           *Columns,
  OUT UINTN                           *Rows
  )
{
  UINTN  CurrentColumns;
  UINTN  CurrentRows;

  if (ModeNumber != 0) {
    return EFI_UNSUPPORTED;
  }

  if (SerialShellMirrorGeometry (&CurrentColumns, &CurrentRows)) {
    *Columns = CurrentColumns;
    *Rows    = CurrentRows;
    return EFI_SUCCESS;
  }

  return mAcmOut->QueryMode (mAcmOut, mAcmOut->Mode->Mode, Columns, Rows);
}

STATIC
EFI_STATUS
EFIAPI
SerialShellTeeSetMode (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This,
  IN UINTN                            ModeNumber
  )
{
  EFI_STATUS  Status;
  UINTN       Mode;
  UINTN       Columns;
  UINTN       Rows;

  if (ModeNumber != 0) {
    return EFI_UNSUPPORTED;
  }

  Mode   = SERIAL_SHELL_MODE;
  Status = mAcmOut->SetMode (mAcmOut, Mode);
  if (EFI_ERROR (Status)) {
    Mode   = SERIAL_SHELL_FALLBACK_MODE;
    Status = mAcmOut->SetMode (mAcmOut, Mode);
  }

  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = mAcmOut->QueryMode (mAcmOut, Mode, &Columns, &Rows);
  if (!EFI_ERROR (Status)) {
    SerialShellMirrorStart (Columns, Rows);
  }

  ZeroMem (&mTeeMode, sizeof (mTeeMode));
  mTeeMode.MaxMode       = 1;
  mTeeMode.Mode          = 0;
  mTeeMode.Attribute     = (INT32)EFI_TEXT_ATTR (EFI_LIGHTGRAY, EFI_BLACK);
  mTeeMode.CursorVisible = TRUE;

  mAcmOut->SetAttribute (mAcmOut, EFI_TEXT_ATTR (EFI_LIGHTGRAY, EFI_BLACK));
  SerialShellMirrorSetAttribute (EFI_TEXT_ATTR (EFI_LIGHTGRAY, EFI_BLACK));
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
SerialShellTeeSetAttribute (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This,
  IN UINTN                            Attribute
  )
{
  EFI_STATUS  Status;

  Status = mAcmOut->SetAttribute (mAcmOut, Attribute);
  SerialShellMirrorSetAttribute (Attribute);
  mTeeMode.Attribute = (INT32)Attribute;
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
SerialShellTeeClearScreen (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This
  )
{
  EFI_STATUS  Status;

  Status = mAcmOut->ClearScreen (mAcmOut);
  SerialShellMirrorClear ();
  mTeeMode.CursorColumn = 0;
  mTeeMode.CursorRow    = 0;
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
SerialShellTeeSetCursorPosition (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This,
  IN UINTN                            Column,
  IN UINTN                            Row
  )
{
  EFI_STATUS  Status;

  Status = mAcmOut->SetCursorPosition (mAcmOut, Column, Row);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  SerialShellMirrorSetCursor (Column, Row);
  mTeeMode.CursorColumn = (INT32)Column;
  mTeeMode.CursorRow    = (INT32)Row;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
SerialShellTeeEnableCursor (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This,
  IN BOOLEAN                          Visible
  )
{
  EFI_STATUS  Status;

  Status = mAcmOut->EnableCursor (mAcmOut, Visible);
  SerialShellMirrorEnableCursor (Visible);
  mTeeMode.CursorVisible = Visible;
  return Status;
}

/*
  初始化双写协议并切到 80x64。镜像在此之前已由 SerialShellMirrorInit 准备好；
  没有 GOP 或字体时 SetMode 仍会成功，只是不再画屏幕。
*/
STATIC
EFI_STATUS
SerialShellTeeStart (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *AcmOut
  )
{
  mAcmOut = AcmOut;

  ZeroMem (&mTeeMode, sizeof (mTeeMode));
  mTeeMode.MaxMode       = 1;
  mTeeMode.Mode          = 0;
  mTeeMode.Attribute     = (INT32)EFI_TEXT_ATTR (EFI_LIGHTGRAY, EFI_BLACK);
  mTeeMode.CursorVisible = TRUE;

  mTeeOut.Reset              = SerialShellTeeReset;
  mTeeOut.OutputString       = SerialShellTeeOutputString;
  mTeeOut.TestString         = SerialShellTeeTestString;
  mTeeOut.QueryMode          = SerialShellTeeQueryMode;
  mTeeOut.SetMode            = SerialShellTeeSetMode;
  mTeeOut.SetAttribute       = SerialShellTeeSetAttribute;
  mTeeOut.ClearScreen        = SerialShellTeeClearScreen;
  mTeeOut.SetCursorPosition  = SerialShellTeeSetCursorPosition;
  mTeeOut.EnableCursor       = SerialShellTeeEnableCursor;
  mTeeOut.Mode               = &mTeeMode;

  return SerialShellTeeSetMode (&mTeeOut, 0);
}

/*
  从固件卷装载 Shell 并运行到它退出。固件卷文件按 GUID 定位：本程序与 Shell 同在
  FvMain，用自己的 LoadedImage 设备句柄追加文件节点即可。
*/
STATIC
EFI_STATUS
SerialShellRun (
  VOID
  )
{
  EFI_STATUS                        Status;
  EFI_LOADED_IMAGE_PROTOCOL         *Self;
  EFI_LOADED_IMAGE_PROTOCOL         *ShellImage;
  EFI_HANDLE                        ShellHandle;
  EFI_DEVICE_PATH_PROTOCOL          *Path;
  MEDIA_FW_VOL_FILEPATH_DEVICE_PATH FileNode;
  UINTN                             ExitStatus;

  ShellHandle = NULL;
  ShellImage  = NULL;
  ExitStatus  = 0;

  Status = gBS->HandleProtocol (
                  gImageHandle,
                  &gEfiLoadedImageProtocolGuid,
                  (VOID **)&Self
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  EfiInitializeFwVolDevicepathNode (&FileNode, &gUefiShellFileGuid);
  Path = AppendDevicePathNode (
           DevicePathFromHandle (Self->DeviceHandle),
           (EFI_DEVICE_PATH_PROTOCOL *)&FileNode
           );
  if (Path == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = gBS->LoadImage (
                  FALSE,
                  gImageHandle,
                  Path,
                  NULL,
                  0,
                  &ShellHandle
                  );
  FreePool (Path);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->OpenProtocol (
                  ShellHandle,
                  &gEfiLoadedImageProtocolGuid,
                  (VOID **)&ShellImage,
                  gImageHandle,
                  NULL,
                  EFI_OPEN_PROTOCOL_GET_PROTOCOL
                  );
  if (EFI_ERROR (Status)) {
    gBS->UnloadImage (ShellHandle);
    return Status;
  }

  ShellImage->LoadOptions     = (VOID *)mShellOptions;
  ShellImage->LoadOptionsSize = sizeof (mShellOptions);
  Status                      = gBS->StartImage (ShellHandle, &ExitStatus, NULL);
  gBS->UnloadImage (ShellHandle);
  return Status;
}

/**
  入口：门控通过之后换掉控制台，运行 Shell，退出后还原。

  @param[in] ImageHandle  映像句柄
  @param[in] SystemTable  系统表

  @retval EFI_SUCCESS     手动进入且 Shell 正常退出
  @retval EFI_ABORTED     门控未通过，或自动进入结束；BDS 继续下一个启动项
  @retval 其它            手动进入时找不到串口终端或装载 Shell 失败
**/
EFI_STATUS
EFIAPI
SerialShellMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                        Status;
  EFI_SIMPLE_TEXT_INPUT_PROTOCOL    *Input;
  EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL   *Output;
  EFI_SIMPLE_TEXT_INPUT_PROTOCOL    *OldInput;
  EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL   *OldOutput;
  EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL   *OldError;
  BOOLEAN                           Auto;

  Auto = SerialShellIsAutoLaunch (ImageHandle);
  if (Auto) {
    Status = SerialShellWaitForHost ();
    if (EFI_ERROR (Status)) {
      return EFI_ABORTED;
    }
  }

  Status = SerialShellFindTerminal (&Input, &Output);
  if (EFI_ERROR (Status)) {
    if (!Auto) {
      /* 这一行落在屏幕控制台上：串口终端不在了才走到这里 */
      Print (L"SerialShell: USB ACM terminal not found: %r\r\n", Status);
    }

    return Auto ? EFI_ABORTED : Status;
  }

  Status = SerialShellMirrorInit ();
  if (EFI_ERROR (Status)) {
    /* 没有 GOP 或字体时退回只有串口的路径，屏幕保持原样 */
    Print (L"SerialShell: screen mirror unavailable: %r\r\n", Status);
  }

  OldInput  = gST->ConIn;
  OldOutput = gST->ConOut;
  OldError  = gST->StdErr;

  Status = SerialShellTeeStart (Output);
  if (EFI_ERROR (Status)) {
    Print (L"SerialShell: failed to set the console mode: %r\r\n", Status);
    SerialShellMirrorShutdown ();
    return Auto ? EFI_ABORTED : Status;
  }

  /* 直接替换系统表上的三项：ConSplitter 里的屏幕控制台不再参与 Shell 的输入输出 */
  gST->ConIn  = Input;
  gST->ConOut = &mTeeOut;
  gST->StdErr = &mTeeOut;

  Print (L"Serial shell on USB CDC-ACM; type exit to return to boot.\r\n");

  Status = SerialShellRun ();
  if (EFI_ERROR (Status)) {
    /* 终端按 7 位 ASCII 转换，中文在这里只会被丢掉 */
    Print (L"SerialShell: failed to start the shell: %r\r\n", Status);
  }

  gST->ConIn  = OldInput;
  gST->ConOut = OldOutput;
  gST->StdErr = OldError;

  SerialShellMirrorShutdown ();

  /* 自动进入时交回 BDS：返回非成功状态，BDS 继续按 BootOrder 启动 SimpleInit */
  return Auto ? EFI_ABORTED : Status;
}
