/* SPDX-License-Identifier: BSD-2-Clause-Patent */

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

STATIC CONST EFI_GUID  mSerialShellFileGuid = {
  0x7c1d5a93,
  0x2e64,
  0x4b0f,
  { 0x8d, 0x38, 0x95, 0xa1, 0xc6, 0xe0, 0x7f, 0x42 }
};

STATIC CONST UINT8  mAutoOption[] = "auto";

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

EFI_STATUS
EFIAPI
ChannelBootEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  return EnsureBootOptionFirst ();
}
