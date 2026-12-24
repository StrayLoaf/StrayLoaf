/* SPDX-License-Identifier: BSD-2-Clause-Patent */

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>

STATIC EFI_GUID  mUsbInitGuid = {
  0x2da15ac7, 0x4909, 0x4c4c, { 0xb8, 0xc3, 0xa7, 0x42, 0x19, 0x5e, 0xa4, 0x6e }
};

STATIC EFI_GUID  mUsbConfigGuid = {
  0xe722b03f, 0xb250, 0x42ce, { 0x8e, 0xbd, 0x5b, 0xd5, 0x18, 0x12, 0xd0, 0x37 }
};

#define USB_INIT_START_OFFSET  0x18
#define USB_CORE_PRIMARY       0
#define USB_CORE_OP_DEVICE     2

#define USB_DEVICE_MODE_TRACE_MAGIC  0x45434152544D4455ULL
#define USB_DEVICE_MODE_TRACE_SLOTS  4

#define USB_DEVICE_MODE_STAGE_ENTRY    1
#define USB_DEVICE_MODE_STAGE_EVENT    2
#define USB_DEVICE_MODE_STAGE_NOTIFY   3
#define USB_DEVICE_MODE_STAGE_START    4
#define USB_DEVICE_MODE_STAGE_CONNECT  5

typedef struct {
  UINT64    Magic;
  UINT64    Stage;
  UINT64    EntryEvent;
  UINT64    EntryRegister;
  UINT64    EntryLocate;
  UINT64    NotifyCount;
  UINT64    NotifyLocate;
  UINT64    StartStatus;
  UINT64    ConfigCount;
  UINT64    ConnectCount;
  UINT64    ConnectStatus[USB_DEVICE_MODE_TRACE_SLOTS];
} USB_DEVICE_MODE_TRACE;

STATIC USB_DEVICE_MODE_TRACE  mTrace = { USB_DEVICE_MODE_TRACE_MAGIC };
STATIC EFI_EVENT              mUsbInitEvent;
STATIC VOID                   *mUsbInitRegistration;

typedef
EFI_STATUS
(EFIAPI *USB_INIT_START) (
  IN VOID    *Instance,
  IN UINT8   CoreType,
  IN UINT32  CoreOp
  );

STATIC
VOID
UsbDeviceModeConnect (
  VOID
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  *Handles;
  UINTN       Count;
  UINTN       Index;

  Handles = NULL;
  Status  = gBS->LocateHandleBuffer (
                   ByProtocol,
                   &mUsbConfigGuid,
                   NULL,
                   &Count,
                   &Handles
                   );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "UsbDeviceMode: 取 USB_CONFIG 句柄失败: %r\n", Status));
    return;
  }

  mTrace.ConfigCount = Count;
  for (Index = 0; Index < Count; Index++) {
    Status = gBS->ConnectController (Handles[Index], NULL, NULL, TRUE);
    if (mTrace.ConnectCount < USB_DEVICE_MODE_TRACE_SLOTS) {
      mTrace.ConnectStatus[mTrace.ConnectCount] = (UINT64)Status;
    }
    mTrace.ConnectCount++;
    DEBUG ((DEBUG_INFO, "UsbDeviceMode: connect[%d] = %r\n", (UINT32)Index, Status));
  }
  mTrace.Stage = USB_DEVICE_MODE_STAGE_CONNECT;
  FreePool (Handles);
}

STATIC
VOID
UsbDeviceModeStart (
  IN UINT8  *Instance
  )
{
  EFI_STATUS      Status;
  USB_INIT_START  Start;

  Start  = (USB_INIT_START)(UINTN)ReadUnaligned64 (
                                   (CONST UINT64 *)(Instance + USB_INIT_START_OFFSET)
                                   );
  Status = Start (Instance, USB_CORE_PRIMARY, USB_CORE_OP_DEVICE);
  mTrace.StartStatus = (UINT64)Status;
  mTrace.Stage       = USB_DEVICE_MODE_STAGE_START;
  DEBUG ((
    DEBUG_INFO,
    "UsbDeviceMode: core %d op %d = %r\n",
    USB_CORE_PRIMARY,
    USB_CORE_OP_DEVICE,
    Status
    ));
  if (EFI_ERROR (Status)) {
    return;
  }

  UsbDeviceModeConnect ();
}

STATIC
VOID
EFIAPI
UsbDeviceModeNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_STATUS  Status;
  UINT8       *Instance;

  mTrace.NotifyCount++;
  mTrace.Stage = USB_DEVICE_MODE_STAGE_NOTIFY;

  Instance = NULL;
  Status   = gBS->LocateProtocol (&mUsbInitGuid, NULL, (VOID **)&Instance);
  mTrace.NotifyLocate = (UINT64)Status;
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "UsbDeviceMode: 找不到 UsbInit 实例: %r\n", Status));
    return;
  }

  UsbDeviceModeStart (Instance);
}

EFI_STATUS
EFIAPI
UsbDeviceModeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  UINT8       *Instance;

  mTrace.Stage = USB_DEVICE_MODE_STAGE_ENTRY;

  Status            = gBS->CreateEvent (
                             EVT_NOTIFY_SIGNAL,
                             TPL_CALLBACK,
                             UsbDeviceModeNotify,
                             NULL,
                             &mUsbInitEvent
                             );
  mTrace.EntryEvent = (UINT64)Status;
  if (EFI_ERROR (Status)) {
    return Status;
  }

  mTrace.Stage = USB_DEVICE_MODE_STAGE_EVENT;

  Status               = gBS->RegisterProtocolNotify (
                                &mUsbInitGuid,
                                mUsbInitEvent,
                                &mUsbInitRegistration
                                );
  mTrace.EntryRegister = (UINT64)Status;
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Instance           = NULL;
  Status             = gBS->LocateProtocol (&mUsbInitGuid, NULL, (VOID **)&Instance);
  mTrace.EntryLocate = (UINT64)Status;
  if (!EFI_ERROR (Status)) {
    UsbDeviceModeStart (Instance);
  }

  return EFI_SUCCESS;
}
