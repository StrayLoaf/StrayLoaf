/* SPDX-License-Identifier: BSD-2-Clause-Patent */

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

STATIC CONST EFI_GUID  mSerialVendorGuid = USB_ACM_VENDOR_GUID;

STATIC CONST CHAR16  mShellOptions[] = L"-nostartup -nomap -delay 0";

STATIC CONST CHAR8  mAutoOption[] = "auto";

#define SERIAL_SHELL_MODE           3
#define SERIAL_SHELL_FALLBACK_MODE  1

#define SERIAL_SHELL_WAIT_STEP_US  100000
#define SERIAL_SHELL_WAIT_STEPS    10
#define SERIAL_SHELL_NO_HOST_STEPS 3

STATIC EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *mAcmOut;
STATIC EFI_SIMPLE_TEXT_OUTPUT_MODE      mTeeMode;
STATIC EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  mTeeOut;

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
      Print (L"SerialShell: USB ACM terminal not found: %r\r\n", Status);
    }

    return Auto ? EFI_ABORTED : Status;
  }

  Status = SerialShellMirrorInit ();
  if (EFI_ERROR (Status)) {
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

  gST->ConIn  = Input;
  gST->ConOut = &mTeeOut;
  gST->StdErr = &mTeeOut;

  Print (L"Serial shell on USB CDC-ACM; type exit to return to boot.\r\n");

  Status = SerialShellRun ();
  if (EFI_ERROR (Status)) {
    Print (L"SerialShell: failed to start the shell: %r\r\n", Status);
  }

  gST->ConIn  = OldInput;
  gST->ConOut = OldOutput;
  gST->StdErr = OldError;

  SerialShellMirrorShutdown ();

  return Auto ? EFI_ABORTED : Status;
}
