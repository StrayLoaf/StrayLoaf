/** @file
  串口调试 Shell：把固件卷里的 UEFI Shell 挂到 USB CDC-ACM 终端上运行。

  板子只有 Type-C 口，主机侧把它当作一条串口。本程序由 SimpleInit 的启动项按
  ``efi_fv_guid`` 装载，先把 gST 的 ConIn/ConOut/StdErr 换成 USB ACM 终端，再装载
  固件卷里的 Shell。屏幕因此不参与这条通道：Shell 的输入只来自串口，输出只写到
  串口。Shell 退出后恢复原来的控制台，启动流程继续。

  接管之前先往屏幕写上一段 ASCII 美术字，告诉现场的人屏幕已被主机拿走，Shell 在
  USB CDC-ACM 口上。屏幕侧的文本控制台只有 8x16 的 ASCII 字形表，中文在那里只会
  是空白或 mojibake，因此这段文字全用 ASCII。

  串口终端由 TerminalDxe 在 UsbAcmSerialDxe 的串口句柄下装出，本程序按设备路径里
  的厂商节点认出它。厂商节点 GUID 与 UsbAcmSerialDxe.c 的 mAcmeDeviceGuid 一致，
  两处改动需要同步。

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
#include <Protocol/SimpleTextIn.h>
#include <Protocol/SimpleTextOut.h>

/* UsbAcmSerialDxe 装在串口句柄上的厂商节点；TerminalDxe 在它之后追加终端节点 */
STATIC CONST EFI_GUID  mSerialVendorGuid = {
  0x2f4e8d61,
  0x9b3a,
  0x4c07,
  { 0x8d, 0x52, 0x6e, 0x91, 0x3a, 0xc4, 0x07, 0x5b }
};

/* Shell 启动参数：不跑 startup.nsh，跳过缺省的按键等待 */
STATIC CONST CHAR16  mShellOptions[] = L"-nostartup -delay 0";

/*
  接管之前留在屏幕上的一段。此时 gST->ConOut 还是 ConSplitter，屏幕与 USB ACM 终端
  都收得到，接管之后屏幕不再参与。屏幕侧是 GraphicsConsoleDxe 的 8x16 字形表，覆盖
  ASCII 与 Latin-1，中文落到这里只会是空白或 mojibake，美术字因此只用 ASCII。
  每行以 \r\n 收尾：该驱动的换行只换行，回车才把光标折回行首。宽度 60 列，
  在 80 列的文本模式下放得下。
*/
STATIC CONST CHAR16  mScreenBanner[] =
  L"\r\n"
  L" _  _  ___  ___ _____    _____   _____ ___ ___ ___ ___  ___\r\n"
  L"| || |/ _ \\/ __|_   _|  / _ \\ \\ / / __| _ \\ _ \\_ _|   \\| __|\r\n"
  L"| __ | (_) \\__ \\ | |   | (_) \\ V /| _||   /   /| || |) | _|\r\n"
  L"|_||_|\\___/|___/ |_|    \\___/ \\_/ |___|_|_\\_|_\\___|___/|___|\r\n"
  L"host override: this screen is held by the host, the UEFI Shell runs\r\n"
  L"on the USB CDC-ACM port (1209:0001), exit the shell to return\r\n";

/*
  设备路径是否带有串口驱动的厂商节点。终端句柄的路径由厂商节点、UART 节点与
  TerminalDxe 追加的终端节点拼成，只认第一段的 GUID，与终端类型无关。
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
  从固件卷装载 Shell 并运行到它退出。固件卷文件按 GUID 定位：本程序与 Shell 同在
  FvMain，用自己的 LoadedImage 设备句柄追加文件节点即可。
*/
STATIC
EFI_STATUS
SerialShellRun (
  VOID
  )
{
  EFI_STATUS                       Status;
  EFI_LOADED_IMAGE_PROTOCOL        *Self;
  EFI_LOADED_IMAGE_PROTOCOL        *ShellImage;
  EFI_HANDLE                       ShellHandle;
  EFI_DEVICE_PATH_PROTOCOL         *Path;
  MEDIA_FW_VOL_FILEPATH_DEVICE_PATH FileNode;
  UINTN                            ExitStatus;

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
  入口：换掉控制台，运行 Shell，退出后还原。

  @param[in] ImageHandle  映像句柄
  @param[in] SystemTable  系统表

  @retval EFI_SUCCESS     Shell 正常退出
  @retval 其它            找不到串口终端或装载 Shell 失败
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

  Status = SerialShellFindTerminal (&Input, &Output);
  if (EFI_ERROR (Status)) {
    /* 这一行落在屏幕控制台上：串口终端不在了才走到这里 */
    Print (L"SerialShell: USB ACM terminal not found: %r\r\n", Status);
    return Status;
  }

  /* 屏幕还在 ConSplitter 上，这之后 SimpleInit 的日志与 Shell 输出都走串口 */
  Print (L"%s", mScreenBanner);

  OldInput  = gST->ConIn;
  OldOutput = gST->ConOut;
  OldError  = gST->StdErr;

  /* 直接替换系统表上的三项：ConSplitter 里的屏幕控制台因此收不到 Shell 的输入输出 */
  gST->ConIn  = Input;
  gST->ConOut = Output;
  gST->StdErr = Output;

  Status = SerialShellRun ();
  if (EFI_ERROR (Status)) {
    /* 终端按 7 位 ASCII 转换，中文在这里只会被丢掉 */
    Print (L"SerialShell: failed to start the shell: %r\r\n", Status);
  }

  gST->ConIn  = OldInput;
  gST->ConOut = OldOutput;
  gST->StdErr = OldError;
  return Status;
}
