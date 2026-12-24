/* SPDX-License-Identifier: BSD-2-Clause-Patent */

#include <Uefi.h>

#include <Guid/EventGroup.h>
#include <IndustryStandard/Usb.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiLib.h>
#include <Protocol/DevicePath.h>
#include <Protocol/SerialIo.h>
#include <Protocol/SimpleTextIn.h>
#include <Protocol/UsbFunctionIo.h>

#include "UsbAcmSerial.h"

#define ACM_VENDOR_ID         0x1209
#define ACM_PRODUCT_ID        0x0001
#define ACM_DEVICE_RELEASE    0x0001

#define ACM_EP0_INDEX          0
#define ACM_BULK_INDEX         1
#define ACM_NOTIFY_INDEX       2
#define ACM_PACKET_SIZE        512
#define ACM_NOTIFY_PACKET_SIZE 8
#define ACM_RING_SIZE          4096
#define ACM_POLL_MICROSECONDS  (10 * 1000)
#define ACM_DEFAULT_TIMEOUT    100000
#define ACM_STRING_LIMIT       32

#define ACM_DESC_TYPE_CS_INTERFACE 0x24
#define ACM_DESC_SUBTYPE_HEADER    0x00
#define ACM_DESC_SUBTYPE_CALL_MGMT 0x01
#define ACM_DESC_SUBTYPE_ACM       0x02

#define ACM_ACM_CAPABILITIES 0x02

#define ACM_REQ_SET_LINE_CODING        0x20
#define ACM_REQ_GET_LINE_CODING        0x21
#define ACM_REQ_SET_CONTROL_LINE_STATE 0x22

#define ACM_REQ_TYPE_MASK    0x60
#define ACM_CONTROL_LINE_DTR 0x0001
#define ACM_CONTROL_LINE_RTS 0x0002

#define ACM_DESC_TYPE_DEVICE_QUALIFIER 0x06

typedef struct {
  UINT32    DataRate;
  UINT8     CharFormat;
  UINT8     ParityType;
  UINT8     DataBits;
} ACM_LINE_CODING;

#pragma pack(1)
typedef struct {
  UINT8     Length;
  UINT8     DescriptorType;
  UINT16    BcdUSB;
  UINT8     DeviceClass;
  UINT8     DeviceSubClass;
  UINT8     DeviceProtocol;
  UINT8     MaxPacketSize0;
  UINT8     NumConfigurations;
  UINT8     Reserved;
} ACM_QUALIFIER_DESCRIPTOR;

typedef struct {
  UINT8     Length;
  UINT8     DescriptorType;
  UINT8     SubType;
  UINT16    BcdCdc;
} ACM_HEADER_DESCRIPTOR;

typedef struct {
  UINT8    Length;
  UINT8    DescriptorType;
  UINT8    SubType;
  UINT8    Capabilities;
  UINT8    DataInterface;
} ACM_CALL_MGMT_DESCRIPTOR;

typedef struct {
  UINT8    Length;
  UINT8    DescriptorType;
  UINT8    SubType;
  UINT8    Capabilities;
} ACM_ACM_DESCRIPTOR;

typedef struct {
  EFI_USB_CONFIG_DESCRIPTOR     Config;
  EFI_USB_INTERFACE_DESCRIPTOR  Interface;
  ACM_HEADER_DESCRIPTOR         Header;
  ACM_CALL_MGMT_DESCRIPTOR      CallMgmt;
  ACM_ACM_DESCRIPTOR            Acm;
  EFI_USB_ENDPOINT_DESCRIPTOR   Notify;
  EFI_USB_ENDPOINT_DESCRIPTOR   BulkIn;
  EFI_USB_ENDPOINT_DESCRIPTOR   BulkOut;
} ACM_CONFIGURATION;

typedef struct {
  VENDOR_DEVICE_PATH          Vendor;
  UART_DEVICE_PATH            Uart;
  EFI_DEVICE_PATH_PROTOCOL    End;
} ACM_DEVICE_PATH;
#pragma pack()

STATIC CONST EFI_GUID  mAcmeDeviceGuid = USB_ACM_VENDOR_GUID;

STATIC CONST CHAR16  mManufacturerText[] = L"StrayLoaf";
STATIC CONST CHAR16  mProductText[]      = L"DBY-W09 UEFI Console";

STATIC EFI_USBFN_IO_PROTOCOL  *mUsbFn;
STATIC EFI_EVENT               mPollTimer;
STATIC EFI_EVENT               mExitBootEvent;
STATIC BOOLEAN                 mControllerStarted;
STATIC BOOLEAN                 mAttached;
STATIC BOOLEAN  mConfigured;
STATIC BOOLEAN  mPumping;
STATIC UINTN    mPumpTrace;

STATIC UINT8  *mRxBuffer;
STATIC UINT8  *mTxBuffer;
STATIC UINTN   mMaxTransfer;

STATIC BOOLEAN  mRxArmed;
STATIC BOOLEAN  mTxBusy;
STATIC UINTN    mTxPending;
STATIC UINTN    mTxSent;

STATIC UINT8  mRxRing[ACM_RING_SIZE];
STATIC UINTN  mRxHead;
STATIC UINTN  mRxTail;
STATIC UINT8  mTxRing[ACM_RING_SIZE];
STATIC UINTN  mTxHead;
STATIC UINTN  mTxTail;
STATIC UINTN  mRxOverflow;

STATIC ACM_LINE_CODING  mLine = { 115200, 0, 0, 8 };
STATIC UINT16           mControlLines;

STATIC EFI_SERIAL_IO_MODE  mSerialMode = {
  EFI_SERIAL_DATA_TERMINAL_READY | EFI_SERIAL_REQUEST_TO_SEND | EFI_SERIAL_INPUT_BUFFER_EMPTY
    | EFI_SERIAL_OUTPUT_BUFFER_EMPTY,
  ACM_DEFAULT_TIMEOUT,
  115200,
  ACM_RING_SIZE,
  8,
  NoParity,
  OneStopBit
};

STATIC EFI_SERIAL_IO_PROTOCOL  mSerialIo;
STATIC ACM_DEVICE_PATH         mDevicePath;
STATIC EFI_HANDLE  mSerialHandle;
STATIC UINTN       mConnectTries;
STATIC BOOLEAN     mTerminalBound;

STATIC EFI_USB_DEVICE_DESCRIPTOR  mDeviceDescriptor = {
  sizeof (EFI_USB_DEVICE_DESCRIPTOR),
  USB_DESC_TYPE_DEVICE,
  0x0200,
  0x02,
  0x00,
  0x00,
  64,
  ACM_VENDOR_ID,
  ACM_PRODUCT_ID,
  ACM_DEVICE_RELEASE,
  1,
  2,
  0,
  1
};

STATIC ACM_CONFIGURATION  mConfiguration = {
  {
    sizeof (EFI_USB_CONFIG_DESCRIPTOR),
    USB_DESC_TYPE_CONFIG,
    sizeof (ACM_CONFIGURATION),
    1,
    1,
    0,
    0x80,
    50
  },
  {
    sizeof (EFI_USB_INTERFACE_DESCRIPTOR),
    USB_DESC_TYPE_INTERFACE,
    0,
    0,
    3,
    0x02,
    0x02,
    0x01,
    0
  },
  {
    sizeof (ACM_HEADER_DESCRIPTOR),
    ACM_DESC_TYPE_CS_INTERFACE,
    ACM_DESC_SUBTYPE_HEADER,
    0x0110
  },
  {
    sizeof (ACM_CALL_MGMT_DESCRIPTOR),
    ACM_DESC_TYPE_CS_INTERFACE,
    ACM_DESC_SUBTYPE_CALL_MGMT,
    0x00,
    0
  },
  {
    sizeof (ACM_ACM_DESCRIPTOR),
    ACM_DESC_TYPE_CS_INTERFACE,
    ACM_DESC_SUBTYPE_ACM,
    ACM_ACM_CAPABILITIES
  },
  {
    sizeof (EFI_USB_ENDPOINT_DESCRIPTOR),
    USB_DESC_TYPE_ENDPOINT,
    (UINT8)(0x80 | ACM_NOTIFY_INDEX),
    USB_ENDPOINT_INTERRUPT,
    ACM_NOTIFY_PACKET_SIZE,
    10
  },
  {
    sizeof (EFI_USB_ENDPOINT_DESCRIPTOR),
    USB_DESC_TYPE_ENDPOINT,
    (UINT8)(0x80 | ACM_BULK_INDEX),
    USB_ENDPOINT_BULK,
    ACM_PACKET_SIZE,
    0
  },
  {
    sizeof (EFI_USB_ENDPOINT_DESCRIPTOR),
    USB_DESC_TYPE_ENDPOINT,
    ACM_BULK_INDEX,
    USB_ENDPOINT_BULK,
    ACM_PACKET_SIZE,
    0
  }
};

STATIC ACM_QUALIFIER_DESCRIPTOR  mQualifierDescriptor = {
  sizeof (ACM_QUALIFIER_DESCRIPTOR),
  ACM_DESC_TYPE_DEVICE_QUALIFIER,
  0x0200,
  0x02,
  0x00,
  0x00,
  64,
  1,
  0
};

STATIC UINT8  mLanguageDescriptor[4] = { 4, USB_DESC_TYPE_STRING, 0x09, 0x04 };
STATIC UINT8  mManufacturerDescriptor[2 + 2 * ACM_STRING_LIMIT];
STATIC UINT8  mProductDescriptor[2 + 2 * ACM_STRING_LIMIT];

STATIC UINT8  mControlAnswer[2];

STATIC EFI_USB_ENDPOINT_DESCRIPTOR  *mEndpointTable[4];
STATIC EFI_USB_INTERFACE_INFO        mInterfaceInfo;
STATIC EFI_USB_INTERFACE_INFO       *mInterfaceTable[2];
STATIC EFI_USB_CONFIG_INFO           mConfigInfo;
STATIC EFI_USB_CONFIG_INFO          *mConfigTable[2];
STATIC EFI_USB_DEVICE_INFO           mDeviceInfo;

STATIC
UINTN
AcmRingCount (
  IN UINTN  Head,
  IN UINTN  Tail
  )
{
  return (Head + ACM_RING_SIZE - Tail) % ACM_RING_SIZE;
}

STATIC
UINTN
AcmRingFree (
  IN UINTN  Head,
  IN UINTN  Tail
  )
{
  /* 环形缓冲区保留一个空槽，区分满与空状态 */
  return ACM_RING_SIZE - 1 - AcmRingCount (Head, Tail);
}

STATIC
UINTN
AcmRingPut (
  IN UINT8        *Ring,
  IN UINTN        *Head,
  IN UINTN        *Tail,
  IN CONST UINT8  *Data,
  IN UINTN        Length
  )
{
  UINTN  room;
  UINTN  count;

  room = AcmRingFree (*Head, *Tail);
  if (Length > room) {
    Length = room;
  }
  count = Length;
  while (count > 0) {
    Ring[*Head] = *Data;
    *Head       = (*Head + 1) % ACM_RING_SIZE;
    Data++;
    count--;
  }
  return Length;
}

STATIC
UINTN
AcmRingGet (
  IN UINT8        *Ring,
  IN OUT UINTN    *Head,
  IN OUT UINTN    *Tail,
  OUT UINT8       *Data,
  IN UINTN        Length
  )
{
  UINTN  available;
  UINTN  count;

  available = AcmRingCount (*Head, *Tail);
  if (Length > available) {
    Length = available;
  }
  count = Length;
  while (count > 0) {
    *Data = Ring[*Tail];
    *Tail  = (*Tail + 1) % ACM_RING_SIZE;
    Data++;
    count--;
  }
  return Length;
}

STATIC
VOID
AcmStallEndpointZero (
  VOID
  )
{
  BOOLEAN  state;

  if (mUsbFn != NULL) {
    state = TRUE;
    mUsbFn->SetEndpointStallState (
              mUsbFn,
              ACM_EP0_INDEX,
              EfiUsbEndpointDirectionDeviceTx,
              &state
              );
  }
}

STATIC
VOID
AcmSendStatus (
  IN EFI_USBFN_ENDPOINT_DIRECTION  Direction
  )
{
  UINTN       size;
  EFI_STATUS  status;

  if (mUsbFn == NULL) {
    return;
  }

  /* EP0 状态阶段采用零长传输；IN 数据对应 DeviceRx，OUT 数据对应 DeviceTx */
  size   = 0;
  status = mUsbFn->Transfer (mUsbFn, ACM_EP0_INDEX, Direction, &size, mControlAnswer);
  if (EFI_ERROR (status)) {
    DEBUG ((DEBUG_WARN, "UsbAcmSerial: 状态阶段提交失败: %r\n", status));
  }
}

STATIC
VOID
AcmSendData (
  IN CONST VOID  *Data,
  IN UINTN       Length,
  IN UINTN       Requested
  )
{
  UINTN       size;
  EFI_STATUS  status;

  if (mUsbFn == NULL) {
    return;
  }

  if (Requested == 0) {
    AcmSendStatus (EfiUsbEndpointDirectionDeviceTx);
    return;
  }

  size   = MIN (Length, Requested);
  status = mUsbFn->Transfer (
                     mUsbFn,
                     ACM_EP0_INDEX,
                     EfiUsbEndpointDirectionDeviceTx,
                     &size,
                     (VOID *)Data
                     );
  if (!EFI_ERROR (status)) {
    AcmSendStatus (EfiUsbEndpointDirectionDeviceRx);
  }
}

STATIC
VOID
AcmBuildStringDescriptor (
  OUT UINT8        *Descriptor,
  IN CONST CHAR16  *Text
  )
{
  UINTN  length;
  UINTN  index;

  length = StrLen (Text);
  if (length > ACM_STRING_LIMIT) {
    length = ACM_STRING_LIMIT;
  }
  Descriptor[0] = (UINT8)(2 + 2 * length);
  Descriptor[1] = USB_DESC_TYPE_STRING;
  for (index = 0; index < length; index++) {
    Descriptor[2 + 2 * index]       = (UINT8)(Text[index] & 0xFF);
    Descriptor[2 + 2 * index + 1]   = (UINT8)(Text[index] >> 8);
  }
}

STATIC
VOID
AcmAbortTransfers (
  VOID
  )
{
  if ((mUsbFn == NULL) || !mControllerStarted) {
    return;
  }

  mUsbFn->AbortTransfer (mUsbFn, ACM_BULK_INDEX, EfiUsbEndpointDirectionDeviceTx);
  mUsbFn->AbortTransfer (mUsbFn, ACM_BULK_INDEX, EfiUsbEndpointDirectionDeviceRx);
  mTxBusy    = FALSE;
  mTxPending = 0;
  mTxSent    = 0;
  mRxArmed   = FALSE;
}

STATIC
VOID
AcmArmReceive (
  VOID
  )
{
  UINTN       size;
  EFI_STATUS  status;

  if ((mUsbFn == NULL) || mRxArmed || (mRxBuffer == NULL)) {
    return;
  }

  size   = ACM_PACKET_SIZE;
  status = mUsbFn->Transfer (
                     mUsbFn,
                     ACM_BULK_INDEX,
                     EfiUsbEndpointDirectionDeviceRx,
                     &size,
                     mRxBuffer
                     );
  if (!EFI_ERROR (status)) {
    mRxArmed = TRUE;
  }
}

STATIC
VOID
AcmTransmit (
  VOID
  )
{
  UINTN       size;
  EFI_STATUS  status;

  if ((mUsbFn == NULL) || !mConfigured || mTxBusy || (mTxBuffer == NULL)) {
    return;
  }

  if (mTxPending == 0) {
    mTxPending = AcmRingGet (
                   mTxRing,
                   &mTxHead,
                   &mTxTail,
                   mTxBuffer,
                   MIN (mMaxTransfer, AcmRingCount (mTxHead, mTxTail))
                   );
    mTxSent = 0;
  }
  if (mTxPending == 0) {
    return;
  }

  size   = mTxPending - mTxSent;
  status = mUsbFn->Transfer (
                     mUsbFn,
                     ACM_BULK_INDEX,
                     EfiUsbEndpointDirectionDeviceTx,
                     &size,
                     mTxBuffer + mTxSent
                     );
  if (EFI_ERROR (status)) {
    mTxPending = 0;
    mTxSent    = 0;
    return;
  }
  mTxBusy = TRUE;
}

STATIC
VOID
AcmSerializeLine (
  VOID
  )
{
  mLine.DataRate = (UINT32)mSerialMode.BaudRate;
  mLine.DataBits = (UINT8)mSerialMode.DataBits;
  switch (mSerialMode.Parity) {
    case OddParity:
      mLine.ParityType = 1;
      break;
    case EvenParity:
      mLine.ParityType = 2;
      break;
    default:
      mLine.ParityType = 0;
      break;
  }
  switch (mSerialMode.StopBits) {
    case TwoStopBits:
      mLine.CharFormat = 2;
      break;
    case OneFiveStopBits:
      mLine.CharFormat = 1;
      break;
    default:
      mLine.CharFormat = 0;
      break;
  }
}

STATIC
VOID
AcmHandleStandardRequest (
  IN EFI_USB_DEVICE_REQUEST  *Request
  )
{
  UINT8  descriptorType;
  UINT8  descriptorIndex;

  switch (Request->Request) {
    case USB_REQ_GET_DESCRIPTOR:
      descriptorType  = (UINT8)(Request->Value >> 8);
      descriptorIndex = (UINT8)(Request->Value & 0xFF);
      switch (descriptorType) {
        case USB_DESC_TYPE_DEVICE:
          AcmSendData (
            &mDeviceDescriptor,
            sizeof (mDeviceDescriptor),
            Request->Length
            );
          return;
        case USB_DESC_TYPE_CONFIG:
          AcmSendData (&mConfiguration, sizeof (mConfiguration), Request->Length);
          return;
        case USB_DESC_TYPE_STRING:
          switch (descriptorIndex) {
            case 0:
              AcmSendData (
                mLanguageDescriptor,
                mLanguageDescriptor[0],
                Request->Length
                );
              return;
            case 1:
              AcmSendData (
                mManufacturerDescriptor,
                mManufacturerDescriptor[0],
                Request->Length
                );
              return;
            case 2:
              AcmSendData (mProductDescriptor, mProductDescriptor[0], Request->Length);
              return;
            default:
              break;
          }
          break;
        case ACM_DESC_TYPE_DEVICE_QUALIFIER:
          AcmSendData (
            &mQualifierDescriptor,
            sizeof (mQualifierDescriptor),
            Request->Length
            );
          return;
        default:
          break;
      }
      break;
    case USB_REQ_GET_CONFIG:
      mControlAnswer[0] = 1;
      AcmSendData (mControlAnswer, 1, Request->Length);
      return;
    case USB_REQ_GET_INTERFACE:
      mControlAnswer[0] = 0;
      AcmSendData (mControlAnswer, 1, Request->Length);
      return;
    case USB_REQ_GET_STATUS:
      mControlAnswer[0] = 0;
      mControlAnswer[1] = 0;
      AcmSendData (mControlAnswer, 2, Request->Length);
      return;
    case USB_REQ_SET_CONFIG:
      mConfigured = (BOOLEAN)(Request->Value != 0);
      AcmSendStatus (EfiUsbEndpointDirectionDeviceTx);
      return;
    default:
      AcmSendStatus (EfiUsbEndpointDirectionDeviceTx);
      return;
  }

  AcmStallEndpointZero ();
}

STATIC
VOID
AcmHandleClassRequest (
  IN EFI_USB_DEVICE_REQUEST  *Request
  )
{
  UINTN       size;
  EFI_STATUS  status;

  switch (Request->Request) {
    case ACM_REQ_SET_LINE_CODING:
      size = MIN (sizeof (mLine), (UINTN)Request->Length);
      if (size == 0) {
        AcmSendStatus (EfiUsbEndpointDirectionDeviceTx);
        break;
      }
      status = mUsbFn->Transfer (
                         mUsbFn,
                         ACM_EP0_INDEX,
                         EfiUsbEndpointDirectionDeviceRx,
                         &size,
                         &mLine
                         );
      if (!EFI_ERROR (status)) {
        AcmSendStatus (EfiUsbEndpointDirectionDeviceTx);
      }
      break;
    case ACM_REQ_GET_LINE_CODING:
      AcmSerializeLine ();
      AcmSendData (&mLine, sizeof (mLine), Request->Length);
      break;
    case ACM_REQ_SET_CONTROL_LINE_STATE:
      mControlLines = Request->Value;
      AcmSendStatus (EfiUsbEndpointDirectionDeviceTx);
      break;
    default:
      AcmStallEndpointZero ();
      break;
  }
}

STATIC
VOID
AcmHandleSetup (
  IN EFI_USB_DEVICE_REQUEST  *Request
  )
{
  if ((mUsbFn == NULL) || (Request == NULL)) {
    return;
  }

  switch ((Request->RequestType & ACM_REQ_TYPE_MASK) >> 5) {
    case 0x00:
      AcmHandleStandardRequest (Request);
      break;
    case 0x01:
      AcmHandleClassRequest (Request);
      break;
    default:
      AcmStallEndpointZero ();
      break;
  }
}

STATIC
VOID
AcmPump (
  VOID
  )
{
  EFI_STATUS                 status;
  EFI_USBFN_MESSAGE          message;
  EFI_USBFN_MESSAGE_PAYLOAD  payload;
  EFI_USBFN_TRANSFER_RESULT  *result;
  UINTN                      size;

  if ((mUsbFn == NULL) || mPumping) {
    return;
  }

  mPumping = TRUE;
  if (mPumpTrace < 6) {
    DEBUG ((DEBUG_ERROR, "UsbAcmSerial: 泵动 #%d 开始\n", mPumpTrace));
  }
  for ( ; ;) {
    size    = sizeof (payload);
    message = EfiUsbMsgNone;
    status  = mUsbFn->EventHandler (mUsbFn, &message, &size, &payload);
    if (EFI_ERROR (status) || (message == EfiUsbMsgNone)) {
      break;
    }

    switch (message) {
      case EfiUsbMsgSetupPacket:
        AcmHandleSetup (&payload.udr);
        break;
      case EfiUsbMsgEndpointStatusChangedTx:
        result = &payload.utr;
        if (result->EndpointIndex != ACM_BULK_INDEX) {
          break;
        }
        mTxBusy = FALSE;
        if (result->TransferStatus == UsbTransferStatusComplete) {
          mTxSent += result->BytesTransferred;
        } else {
          mTxSent = mTxPending;
        }
        if (mTxSent >= mTxPending) {
          mTxPending = 0;
          mTxSent    = 0;
        }
        break;
      case EfiUsbMsgEndpointStatusChangedRx:
        result = &payload.utr;
        if (result->EndpointIndex != ACM_BULK_INDEX) {
          break;
        }
        mRxArmed = FALSE;
        if ((result->TransferStatus == UsbTransferStatusComplete)
            && (result->BytesTransferred > 0))
        {
          if (AcmRingPut (mRxRing, &mRxHead, &mRxTail, mRxBuffer, result->BytesTransferred)
              < result->BytesTransferred)
          {
            mRxOverflow++;
          }
        }
        AcmArmReceive ();
        break;
      case EfiUsbMsgBusEventAttach:
        mAttached = TRUE;
        break;
      case EfiUsbMsgBusEventDetach:
        mAttached   = FALSE;
        mConfigured = FALSE;
        AcmAbortTransfers ();
        break;
      case EfiUsbMsgBusEventReset:
        mConfigured = FALSE;
        AcmAbortTransfers ();
        break;
      default:
        break;
    }
  }

  if (mAttached && mConfigured && !mRxArmed) {
    AcmArmReceive ();
  }

  AcmTransmit ();
  mPumping = FALSE;
  if (mPumpTrace < 6) {
    DEBUG ((DEBUG_ERROR, "UsbAcmSerial: 泵动 #%d 结束\n", mPumpTrace));
    mPumpTrace++;
  }
}

STATIC
BOOLEAN
AcmTerminalPresent (
  VOID
  )
{
  EFI_STATUS                status;
  EFI_HANDLE                *handles;
  UINTN                     count;
  UINTN                     index;
  EFI_DEVICE_PATH_PROTOCOL  *path;
  EFI_DEVICE_PATH_PROTOCOL  *node;
  BOOLEAN                   found;

  handles = NULL;
  count   = 0;
  status  = gBS->LocateHandleBuffer (
                   ByProtocol,
                   &gEfiSimpleTextInProtocolGuid,
                   NULL,
                   &count,
                   &handles
                   );
  if (EFI_ERROR (status)) {
    return FALSE;
  }

  found = FALSE;
  for (index = 0; (index < count) && !found; index++) {
    if (EFI_ERROR (
          gBS->HandleProtocol (
                 handles[index],
                 &gEfiDevicePathProtocolGuid,
                 (VOID **)&path
                 )
          ))
    {
      continue;
    }
    for (node = path; !IsDevicePathEnd (node); node = NextDevicePathNode (node)) {
      if ((DevicePathType (node) != HARDWARE_DEVICE_PATH)
          || (DevicePathSubType (node) != HW_VENDOR_DP))
      {
        continue;
      }
      if (CompareGuid (&((VENDOR_DEVICE_PATH *)node)->Guid, &mAcmeDeviceGuid)) {
        found = TRUE;
        break;
      }
    }
  }

  FreePool (handles);
  return found;
}

STATIC
VOID
EFIAPI
AcmPoll (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  AcmPump ();

  if ((mSerialHandle != NULL) && mConfigured && !mTerminalBound) {
    if (AcmTerminalPresent ()) {
      mTerminalBound = TRUE;
    } else if (mConnectTries < 50) {
      mConnectTries++;
      gBS->ConnectController (mSerialHandle, NULL, NULL, TRUE);
    }
  }
}

STATIC
EFI_STATUS
EFIAPI
AcmReset (
  IN EFI_SERIAL_IO_PROTOCOL  *This
  )
{
  mRxHead     = 0;
  mRxTail     = 0;
  mTxHead     = 0;
  mTxTail     = 0;
  mRxOverflow = 0;
  mTxPending  = 0;
  mTxSent     = 0;
  mTxBusy     = FALSE;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
AcmSetAttributes (
  IN EFI_SERIAL_IO_PROTOCOL  *This,
  IN UINT64                  BaudRate,
  IN UINT32                  ReceiveFifoDepth,
  IN UINT32                  Timeout,
  IN EFI_PARITY_TYPE         Parity,
  IN UINT8                   DataBits,
  IN EFI_STOP_BITS_TYPE      StopBits
  )
{
  if ((DataBits < 5) || (DataBits > 8)) {
    return EFI_INVALID_PARAMETER;
  }
  if ((Parity < NoParity) || (Parity > SpaceParity)) {
    return EFI_INVALID_PARAMETER;
  }
  if ((StopBits < OneStopBit) || (StopBits > TwoStopBits)) {
    return EFI_INVALID_PARAMETER;
  }

  mSerialMode.BaudRate = (BaudRate == 0) ? 115200 : BaudRate;
  mSerialMode.DataBits = DataBits;
  mSerialMode.Parity   = (UINT32)Parity;
  mSerialMode.StopBits = (UINT32)StopBits;
  if (ReceiveFifoDepth != 0) {
    mSerialMode.ReceiveFifoDepth = MIN (ReceiveFifoDepth, ACM_RING_SIZE);
  }
  if (Timeout != 0) {
    mSerialMode.Timeout = Timeout;
  }
  AcmSerializeLine ();
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
AcmSetControl (
  IN EFI_SERIAL_IO_PROTOCOL  *This,
  IN UINT32                  Control
  )
{
  if ((Control & ~(EFI_SERIAL_DATA_TERMINAL_READY | EFI_SERIAL_REQUEST_TO_SEND)) != 0) {
    return EFI_UNSUPPORTED;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
AcmGetControl (
  IN EFI_SERIAL_IO_PROTOCOL  *This,
  OUT UINT32                 *Control
  )
{
  UINT32  value;

  value = 0;
  if ((mControlLines & ACM_CONTROL_LINE_DTR) != 0) {
    value |= EFI_SERIAL_DATA_TERMINAL_READY;
  }
  if ((mControlLines & ACM_CONTROL_LINE_RTS) != 0) {
    value |= EFI_SERIAL_REQUEST_TO_SEND;
  }
  if (AcmRingCount (mRxHead, mRxTail) == 0) {
    value |= EFI_SERIAL_INPUT_BUFFER_EMPTY;
  }
  if (!mTxBusy && (mTxPending == 0)) {
    value |= EFI_SERIAL_OUTPUT_BUFFER_EMPTY;
  }
  *Control = value;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
AcmWrite (
  IN EFI_SERIAL_IO_PROTOCOL  *This,
  IN OUT UINTN               *BufferSize,
  IN VOID                    *Buffer
  )
{
  UINTN  queued;

  if ((Buffer == NULL) || (BufferSize == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  queued      = AcmRingPut (mTxRing, &mTxHead, &mTxTail, Buffer, *BufferSize);
  *BufferSize = queued;
  return (queued == 0) ? EFI_TIMEOUT : EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
AcmRead (
  IN EFI_SERIAL_IO_PROTOCOL  *This,
  IN OUT UINTN               *BufferSize,
  OUT VOID                   *Buffer
  )
{
  if ((Buffer == NULL) || (BufferSize == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  *BufferSize = AcmRingGet (mRxRing, &mRxHead, &mRxTail, Buffer, *BufferSize);
  return (*BufferSize > 0) ? EFI_SUCCESS : EFI_TIMEOUT;
}

STATIC
VOID
EFIAPI
AcmExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mPollTimer != NULL) {
    gBS->SetTimer (mPollTimer, TimerCancel, 0);
    gBS->CloseEvent (mPollTimer);
    mPollTimer = NULL;
  }
  AcmAbortTransfers ();
  if ((mUsbFn != NULL) && mControllerStarted) {
    mUsbFn->StopController (mUsbFn);
    mControllerStarted = FALSE;
  }
}

STATIC
EFI_STATUS
AcmStartController (
  VOID
  )
{
  EFI_STATUS  status;
  UINT16      maxPacket;
  UINTN       maxTransfer;

  /* UsbFn 描述符表以 NULL 终止，端点地址编码索引与方向 */
  mEndpointTable[0]                     = &mConfiguration.Notify;
  mEndpointTable[1]                     = &mConfiguration.BulkIn;
  mEndpointTable[2]                     = &mConfiguration.BulkOut;
  mEndpointTable[3]                     = NULL;
  mInterfaceInfo.InterfaceDescriptor     = &mConfiguration.Interface;
  mInterfaceInfo.EndpointDescriptorTable = mEndpointTable;
  mInterfaceTable[0]                     = &mInterfaceInfo;
  mInterfaceTable[1]                     = NULL;
  mConfigInfo.ConfigDescriptor           = &mConfiguration.Config;
  mConfigInfo.InterfaceInfoTable         = mInterfaceTable;
  mConfigTable[0]                        = &mConfigInfo;
  mConfigTable[1]                        = NULL;
  mDeviceInfo.DeviceDescriptor           = &mDeviceDescriptor;
  mDeviceInfo.ConfigInfoTable            = mConfigTable;

  status = mUsbFn->StartController (mUsbFn);
  if (EFI_ERROR (status) && (status != EFI_ALREADY_STARTED)) {
    return status;
  }
  mControllerStarted = TRUE;

  maxPacket = ACM_PACKET_SIZE;
  status    = mUsbFn->GetEndpointMaxPacketSize (
                        mUsbFn,
                        UsbEndpointBulk,
                        UsbBusSpeedHigh,
                        &maxPacket
                        );
  if (!EFI_ERROR (status) && (maxPacket != 0)) {
    mConfiguration.BulkIn.MaxPacketSize  = maxPacket;
    mConfiguration.BulkOut.MaxPacketSize = maxPacket;
  }

  maxTransfer = ACM_RING_SIZE;
  status      = mUsbFn->GetMaxTransferSize (mUsbFn, &maxTransfer);
  if (EFI_ERROR (status) || (maxTransfer == 0)) {
    maxTransfer = ACM_PACKET_SIZE;
  }
  mMaxTransfer = MIN (maxTransfer, (UINTN)ACM_RING_SIZE);

  status = mUsbFn->AllocateTransferBuffer (mUsbFn, ACM_PACKET_SIZE, (VOID **)&mRxBuffer);
  if (EFI_ERROR (status)) {
    return status;
  }
  status = mUsbFn->AllocateTransferBuffer (mUsbFn, ACM_PACKET_SIZE, (VOID **)&mTxBuffer);
  if (EFI_ERROR (status)) {
    return status;
  }

  status = mUsbFn->ConfigureEnableEndpoints (mUsbFn, &mDeviceInfo);
  if (EFI_ERROR (status)) {
    return status;
  }

  return EFI_SUCCESS;
}

STATIC
VOID
AcmBuildDevicePath (
  VOID
  )
{
  mDevicePath.Vendor.Header.Type    = HARDWARE_DEVICE_PATH;
  mDevicePath.Vendor.Header.SubType = HW_VENDOR_DP;
  SetDevicePathNodeLength (&mDevicePath.Vendor.Header, sizeof (VENDOR_DEVICE_PATH));
  CopyGuid (&mDevicePath.Vendor.Guid, &mAcmeDeviceGuid);

  mDevicePath.Uart.Header.Type    = MESSAGING_DEVICE_PATH;
  mDevicePath.Uart.Header.SubType = MSG_UART_DP;
  SetDevicePathNodeLength (&mDevicePath.Uart.Header, sizeof (UART_DEVICE_PATH));
  mDevicePath.Uart.BaudRate = mSerialMode.BaudRate;
  mDevicePath.Uart.DataBits = (UINT8)mSerialMode.DataBits;
  mDevicePath.Uart.Parity   = (UINT8)mSerialMode.Parity;
  mDevicePath.Uart.StopBits = (UINT8)mSerialMode.StopBits;

  mDevicePath.End.Type    = END_DEVICE_PATH_TYPE;
  mDevicePath.End.SubType = END_ENTIRE_DEVICE_PATH_SUBTYPE;
  SetDevicePathNodeLength (&mDevicePath.End, sizeof (EFI_DEVICE_PATH_PROTOCOL));
}

EFI_STATUS
EFIAPI
UsbAcmSerialEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  status;
  EFI_HANDLE  handle;

  status = gBS->LocateProtocol (
                  &gEfiUsbFunctionIoProtocolGuid,
                  NULL,
                  (VOID **)&mUsbFn
                  );
  if (EFI_ERROR (status)) {
    DEBUG ((DEBUG_ERROR, "UsbAcmSerial: 找不到 USBFN 协议: %r\n", status));
    return status;
  }

  status = AcmStartController ();
  if (EFI_ERROR (status)) {
    DEBUG ((DEBUG_ERROR, "UsbAcmSerial: 启动控制器失败: %r\n", status));
    return status;
  }

  AcmBuildStringDescriptor (mManufacturerDescriptor, mManufacturerText);
  AcmBuildStringDescriptor (mProductDescriptor, mProductText);
  AcmBuildDevicePath ();

  status = gBS->CreateEvent (
                  EVT_TIMER | EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  AcmPoll,
                  NULL,
                  &mPollTimer
                  );
  if (EFI_ERROR (status)) {
    return status;
  }
  status = gBS->SetTimer (mPollTimer, TimerPeriodic, ACM_POLL_MICROSECONDS);
  if (EFI_ERROR (status)) {
    return status;
  }

  status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  AcmExitBootServices,
                  NULL,
                  &gEfiEventExitBootServicesGuid,
                  &mExitBootEvent
                  );
  if (EFI_ERROR (status)) {
    return status;
  }

  mSerialIo.Revision       = EFI_SERIAL_IO_PROTOCOL_REVISION1p1;
  mSerialIo.Reset          = AcmReset;
  mSerialIo.SetAttributes  = AcmSetAttributes;
  mSerialIo.SetControl     = AcmSetControl;
  mSerialIo.GetControl     = AcmGetControl;
  mSerialIo.Write          = AcmWrite;
  mSerialIo.Read           = AcmRead;
  mSerialIo.Mode           = &mSerialMode;
  mSerialIo.DeviceTypeGuid = NULL;

  handle = NULL;
  status = gBS->InstallMultipleProtocolInterfaces (
                  &handle,
                  &gEfiSerialIoProtocolGuid,
                  &mSerialIo,
                  &gEfiDevicePathProtocolGuid,
                  &mDevicePath,
                  NULL
                  );
  if (EFI_ERROR (status)) {
    return status;
  }

  mSerialHandle = handle;

  DEBUG ((
    DEBUG_INFO,
    "UsbAcmSerial: %04X:%04X 已安装，端点索引 %d，单次传输上限 %d\n",
    ACM_VENDOR_ID,
    ACM_PRODUCT_ID,
    ACM_BULK_INDEX,
    mMaxTransfer
    ));
  return EFI_SUCCESS;
}
