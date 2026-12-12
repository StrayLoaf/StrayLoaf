/** @file
  串口通道门控驱动：把 SerialShell 放到 BDS 的首个启动项上。

  固件卷里的 SerialShell 是 UEFI 应用，只有 BDS 在 TPL_APPLICATION 装载它，EFI
  Shell 的 WaitForEvent 才能工作。本驱动在 DXE 派发阶段把启动项插到 BootOrder
  第一位，BDS 在所有驱动派发完之后才读 BootOrder，因此先跑 SerialShell。应用带
  ``auto`` 装载选项：主机没有打开串口时立即返回，BDS 继续按 BootOrder 启动
  SimpleInit。

  门控判断放在 SerialShell 里而不是这里：DXE 派发跑在 TPL_CALLBACK，等待 DTR
  期间 USB 泵拿不到 CPU；应用在 TPL_APPLICATION 下的 Stall 才能让泵处理主机的
  SET_CONTROL_LINE_STATE。

  串口通道依赖的 EFI Shell 在 FvMain 里，启动项指向同一固件卷里的 SerialShell；
  设备路径由本驱动自己的 LoadedImage 设备句柄追加文件节点得到。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Guid/GlobalVariable.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootManagerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/DevicePath.h>
#include <Protocol/LoadedImage.h>

/* 与 apps/SerialShell/SerialShell.inf 的 FILE_GUID 一致；两处改动需要同步 */
STATIC CONST EFI_GUID  mSerialShellFileGuid = {
  0x7c1d5a93,
  0x2e64,
  0x4b0f,
  { 0x8d, 0x38, 0x95, 0xa1, 0xc6, 0xe0, 0x7f, 0x42 }
};

/* 与 SerialShell.c 的 mAutoOption 一致：应用据此区分自动进入与手动进入 */
STATIC CONST UINT8  mAutoOption[] = "auto";

/*
  串口应用在固件卷里的设备路径。本驱动与它同在 FvMain，用驱动自己的 LoadedImage
  设备句柄（固件卷句柄）追加一个文件节点即可。
*/
STATIC
EFI_STATUS
BuildSerialShellPath (
  OUT EFI_DEVICE_PATH_PROTOCOL  **Path
  )
{
  EFI_STATUS                        Status;
  EFI_LOADED_IMAGE_PROTOCOL         *Self;
  MEDIA_FW_VOL_FILEPATH_DEVICE_PATH FileNode;

  Status = gBS->HandleProtocol (
                  gImageHandle,
                  &gEfiLoadedImageProtocolGuid,
                  (VOID **)&Self
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (Self->DeviceHandle == NULL) {
    return EFI_NOT_FOUND;
  }

  EfiInitializeFwVolDevicepathNode (&FileNode, &mSerialShellFileGuid);
  *Path = AppendDevicePathNode (
            DevicePathFromHandle (Self->DeviceHandle),
            (EFI_DEVICE_PATH_PROTOCOL *)&FileNode
            );
  return (*Path != NULL) ? EFI_SUCCESS : EFI_OUT_OF_RESOURCES;
}

/*
  把指定的启动项编号放到 BootOrder 第一位。

  EfiBootManagerAddLoadOptionVariable 只在编号尚未出现时插入，编号已经在表里时
  原样返回 EFI_ALREADY_STARTED；因此已存在的启动项要在这里自己挪。BootOrder
  的属性沿用变量上的那一份，避免与已有变量不一致。
*/
STATIC
EFI_STATUS
MoveToFront (
  IN UINT16  Number
  )
{
  EFI_STATUS  Status;
  UINTN       Size;
  UINT32      Attributes;
  UINT16      *Order;
  UINT16      *NewOrder;
  UINTN       Count;
  UINTN       Index;
  UINTN       Out;
  UINTN       NewSize;

  Order      = NULL;
  Attributes = EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS
               | EFI_VARIABLE_NON_VOLATILE;
  Size   = 0;
  Status = gRT->GetVariable (
                  L"BootOrder",
                  &gEfiGlobalVariableGuid,
                  &Attributes,
                  &Size,
                  NULL
                  );
  if (Status == EFI_BUFFER_TOO_SMALL) {
    Order = AllocatePool (Size);
    if (Order == NULL) {
      return EFI_OUT_OF_RESOURCES;
    }

    Status = gRT->GetVariable (
                    L"BootOrder",
                    &gEfiGlobalVariableGuid,
                    &Attributes,
                    &Size,
                    Order
                    );
    if (EFI_ERROR (Status)) {
      FreePool (Order);
      return Status;
    }
  } else if (Status != EFI_NOT_FOUND) {
    return Status;
  }

  Count = (Order == NULL) ? 0 : Size / sizeof (UINT16);
  if ((Count > 0) && (Order[0] == Number)) {
    FreePool (Order);
    return EFI_SUCCESS;
  }

  NewSize = (Count + 1) * sizeof (UINT16);
  NewOrder = AllocatePool (NewSize);
  if (NewOrder == NULL) {
    if (Order != NULL) {
      FreePool (Order);
    }

    return EFI_OUT_OF_RESOURCES;
  }

  NewOrder[0] = Number;
  Out         = 1;
  for (Index = 0; Index < Count; Index++) {
    if (Order[Index] != Number) {
      NewOrder[Out++] = Order[Index];
    }
  }

  Status = gRT->SetVariable (
                  L"BootOrder",
                  &gEfiGlobalVariableGuid,
                  Attributes,
                  Out * sizeof (UINT16),
                  NewOrder
                  );

  FreePool (NewOrder);
  if (Order != NULL) {
    FreePool (Order);
  }

  return Status;
}

/*
  找出或创建 SerialShell 的启动项，并把它放到 BootOrder 第一位。

  启动项带四个字节的 ``auto`` 作为 OptionalData，SerialShell 据此走门控路径。
*/
STATIC
EFI_STATUS
EnsureBootOptionFirst (
  VOID
  )
{
  EFI_STATUS                    Status;
  EFI_DEVICE_PATH_PROTOCOL      *Path;
  EFI_BOOT_MANAGER_LOAD_OPTION  Option;
  EFI_BOOT_MANAGER_LOAD_OPTION  *Options;
  UINTN                         Count;
  INTN                          Match;
  UINT16                        Number;

  Path    = NULL;
  Options = NULL;
  Count   = 0;

  Status = BuildSerialShellPath (&Path);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = EfiBootManagerInitializeLoadOption (
             &Option,
             LoadOptionNumberUnassigned,
             LoadOptionTypeBoot,
             LOAD_OPTION_ACTIVE,
             L"Serial Shell",
             Path,
             (UINT8 *)mAutoOption,
             sizeof (mAutoOption) - 1
             );
  FreePool (Path);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Options = EfiBootManagerGetLoadOptions (&Count, LoadOptionTypeBoot);
  Match   = EfiBootManagerFindLoadOption (&Option, Options, Count);
  if (Match >= 0) {
    Number = Options[Match].OptionNumber;
  } else {
    Status = EfiBootManagerAddLoadOptionVariable (&Option, 0);
    Number = (UINT16)Option.OptionNumber;
    if (EFI_ERROR (Status)) {
      EfiBootManagerFreeLoadOptions (Options, Count);
      EfiBootManagerFreeLoadOption (&Option);
      return Status;
    }
  }

  EfiBootManagerFreeLoadOptions (Options, Count);
  EfiBootManagerFreeLoadOption (&Option);
  return MoveToFront (Number);
}

/**
  入口：在 DXE 派发阶段登记启动项，BDS 随后才读 BootOrder。

  @param[in] ImageHandle  映像句柄
  @param[in] SystemTable  系统表

  @retval EFI_SUCCESS     启动项已在 BootOrder 首位
  @retval 其它            变量写入或设备路径构造失败
**/
EFI_STATUS
EFIAPI
ChannelBootEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  return EnsureBootOptionFirst ();
}
