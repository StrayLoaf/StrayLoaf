/** @file
  DBY-W09 的 USB CDC-ACM 串口。

  板子没有外露串口，屏幕之外只剩 Type-C 口。厂商 UsbfnDwc3Dxe 已在固件卷里，它提供
  EFI_USBFN_IO_PROTOCOL；本驱动在这个协议之上实现一个 CDC-ACM 函数，并把收发包装成
  EFI_SERIAL_IO_PROTOCOL。终端由 TerminalDxe 在串口句柄下装出，固件卷里的 SerialShell
  把 UEFI Shell 接到这条串口上，屏幕不参与。

  描述符取单接口形式：一个接口（class 02 / subclass 02 / protocol 01）装上一个中断 IN
  通知端点与一对 bulk 端点，Class 描述符依次为 Header、Call Management、ACM。Linux 的
  cdc_acm 在没有 Union 描述符时按单接口处理，要求该接口恰好三个端点，本布局正落在
  这条分支上。

  双接口 IAD 布局在厂商 UsbfnDwc3Dxe 上不可用：ConfigureEnableEndpoints 会经
  UpdateDeviceInfo 把调用方的配置抄成内部 SuperSpeed 描述符，该函数按
  0x30 + 24*NumInterfaces + 32*Endpoints 分配根结构，却按每个端点 192 字节定位后续
  接口的端点表。两个接口时第二张表落在分配区之外，随后 CoreInitImpl 重配端点读到无效
  指针，在 UsbfnIsEpInConfiguration 里触发同步异常。UEFI 的 USBFN 规范只承诺单接口，
  单接口布局同时避开这条未验证分支。

  厂商的 Chapter 9 层只处理 SET_ADDRESS、SET_CONFIG 一类请求，GET_DESCRIPTOR 落在函数
  驱动身上（它的 setup 回调把每一条 setup 包都排进队列），因此设备、配置与字符串描述符
  都由本驱动答复，字符串不依赖厂商驱动内嵌的 PCD 取值。

  控制传输的数据阶段与状态阶段要各交一次 Transfer：厂商状态机在 CTRL_DATA 与
  CTRL_STATUS_2／CTRL_STATUS_3 的入口从客户端队列里搬 URB 进 TRB；缺少状态阶段那一份
  时它停在原状态，主机的控制传输以超时结束。

  端点索引沿用 Qualcomm 栈的写法：端点号即索引，EP1 的 IN 与 OUT 都用索引 1，通知端点
  占索引 2。事件由厂商驱动排进队列，客户端轮询 EventHandler 取走；本驱动用 10 ms 定时器
  与 SerialIo->Write 两条路径调用同一个泵，泵内用 mPumping 防止重入。

  USBFN 的调用顺序与 dagu 的 DaguUsbCdcAcmDxe 一致，那边的同一份 SoC 与同一套厂商栈上的
  结论可以直接借用。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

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

// pid.codes 分配给本项目的 0x1209:0x0001，PC 侧 cdc_acm 直接绑定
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

// CDC 1.2 表 19：0x24 是 CS_INTERFACE，子类型依次为 Header、Call Management、ACM
#define ACM_DESC_TYPE_CS_INTERFACE 0x24
#define ACM_DESC_SUBTYPE_HEADER    0x00
#define ACM_DESC_SUBTYPE_CALL_MGMT 0x01
#define ACM_DESC_SUBTYPE_ACM       0x02

// CDC 1.2 表 20 的 bmCapabilities：位 1 声明支持 Set/Get_Line_Coding 与 Set_Control_Line_State
#define ACM_ACM_CAPABILITIES 0x02

// CDC 1.2 表 19 的三个类请求
#define ACM_REQ_SET_LINE_CODING        0x20
#define ACM_REQ_GET_LINE_CODING        0x21
#define ACM_REQ_SET_CONTROL_LINE_STATE 0x22

#define ACM_REQ_TYPE_MASK    0x60
#define ACM_CONTROL_LINE_DTR 0x0001
#define ACM_CONTROL_LINE_RTS 0x0002

// 本版 MdePkg 没有设备限定描述符，按 USB 2.0 表 9-8 自己写一份
#define ACM_DESC_TYPE_DEVICE_QUALIFIER 0x06

/** CDC 的线路参数，GET/SET_LINE_CODING 的载荷 */
typedef struct {
  UINT32    DataRate;
  UINT8     CharFormat;
  UINT8     ParityType;
  UINT8     DataBits;
} ACM_LINE_CODING;

/** 设备限定描述符 */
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

/** CDC Header Functional 描述符 */
typedef struct {
  UINT8     Length;
  UINT8     DescriptorType;
  UINT8     SubType;
  UINT16    BcdCdc;
} ACM_HEADER_DESCRIPTOR;

/** CDC Call Management 描述符 */
typedef struct {
  UINT8    Length;
  UINT8    DescriptorType;
  UINT8    SubType;
  UINT8    Capabilities;
  UINT8    DataInterface;
} ACM_CALL_MGMT_DESCRIPTOR;

/** CDC Abstract Control Management 描述符 */
typedef struct {
  UINT8    Length;
  UINT8    DescriptorType;
  UINT8    SubType;
  UINT8    Capabilities;
} ACM_ACM_DESCRIPTOR;

/** 枚举时一次给出的配置描述符集合，GET_DESCRIPTOR 与端点配置共用这一份字节 */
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

/** 设备路径：厂商节点加 UART 节点，TerminalDxe 在后面追加终端节点 */
typedef struct {
  VENDOR_DEVICE_PATH          Vendor;
  UART_DEVICE_PATH            Uart;
  EFI_DEVICE_PATH_PROTOCOL    End;
} ACM_DEVICE_PATH;
#pragma pack()

STATIC CONST EFI_GUID  mAcmeDeviceGuid = {
  0x2f4e8d61,
  0x9b3a,
  0x4c07,
  { 0x8d, 0x52, 0x6e, 0x91, 0x3a, 0xc4, 0x07, 0x5b }
};

STATIC CONST CHAR16  mManufacturerText[] = L"StrayLoaf";
STATIC CONST CHAR16  mProductText[]      = L"DBY-W09 UEFI Console";

STATIC EFI_USBFN_IO_PROTOCOL  *mUsbFn;
STATIC EFI_EVENT               mPollTimer;
STATIC EFI_EVENT               mExitBootEvent;
STATIC BOOLEAN                 mControllerStarted;
STATIC BOOLEAN                 mAttached;
// 主机选定配置之前厂商栈不把 OUT 端点算作已配置，接收要等到 SET_CONFIGURATION 之后再提交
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

// 接收与发送各一条环形缓冲，head 写入、tail 读取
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
// 串口句柄与控制台连接进度：TerminalDxe 要在串口句柄上建出终端子句柄，
// 而那一轮连接要等主机 SET_CONFIGURATION 之后才安全
STATIC EFI_HANDLE  mSerialHandle;
STATIC UINTN       mConnectTries;
STATIC BOOLEAN     mTerminalBound;

STATIC EFI_USB_DEVICE_DESCRIPTOR  mDeviceDescriptor = {
  sizeof (EFI_USB_DEVICE_DESCRIPTOR),   // Length
  USB_DESC_TYPE_DEVICE,                 // DescriptorType
  0x0200,                               // BcdUSB
  0x02,                                 // DeviceClass：CDC
  0x00,                                 // DeviceSubClass
  0x00,                                 // DeviceProtocol
  64,                                   // MaxPacketSize0
  ACM_VENDOR_ID,                        // IdVendor
  ACM_PRODUCT_ID,                       // IdProduct
  ACM_DEVICE_RELEASE,                   // BcdDevice
  1,                                    // StrManufacturer
  2,                                    // StrProduct
  0,                                    // StrSerialNumber：留空
  1                                     // NumConfigurations
};

STATIC ACM_CONFIGURATION  mConfiguration = {
  {
    sizeof (EFI_USB_CONFIG_DESCRIPTOR),   // Length
    USB_DESC_TYPE_CONFIG,                 // DescriptorType
    sizeof (ACM_CONFIGURATION),           // TotalLength
    1,                                    // NumInterfaces：单接口装全部端点
    1,                                    // ConfigurationValue
    0,                                    // Configuration
    0x80,                                 // Attributes：总线供电
    50                                    // MaxPower：100 mA
  },
  {
    sizeof (EFI_USB_INTERFACE_DESCRIPTOR),   // Length
    USB_DESC_TYPE_INTERFACE,                 // DescriptorType
    0,                                       // InterfaceNumber
    0,                                       // AlternateSetting
    3,                                       // NumEndpoints：通知 IN 与一对 bulk
    0x02,                                    // InterfaceClass：CDC
    0x02,                                    // InterfaceSubClass：ACM
    0x01,                                    // InterfaceProtocol：AT 命令
    0                                        // Interface
  },
  {
    sizeof (ACM_HEADER_DESCRIPTOR),   // Length
    ACM_DESC_TYPE_CS_INTERFACE,       // DescriptorType
    ACM_DESC_SUBTYPE_HEADER,          // SubType
    0x0110                            // BcdCdc：CDC 1.10
  },
  {
    sizeof (ACM_CALL_MGMT_DESCRIPTOR),   // Length
    ACM_DESC_TYPE_CS_INTERFACE,          // DescriptorType
    ACM_DESC_SUBTYPE_CALL_MGMT,          // SubType
    0x00,                                // Capabilities：呼叫管理由设备侧处理
    0                                    // DataInterface：数据接口就是本接口
  },
  {
    sizeof (ACM_ACM_DESCRIPTOR),   // Length
    ACM_DESC_TYPE_CS_INTERFACE,    // DescriptorType
    ACM_DESC_SUBTYPE_ACM,          // SubType
    ACM_ACM_CAPABILITIES           // Capabilities
  },
  {
    sizeof (EFI_USB_ENDPOINT_DESCRIPTOR),   // Length
    USB_DESC_TYPE_ENDPOINT,                 // DescriptorType
    (UINT8)(0x80 | ACM_NOTIFY_INDEX),       // EndpointAddress：EP2 IN
    USB_ENDPOINT_INTERRUPT,                 // Attributes
    ACM_NOTIFY_PACKET_SIZE,                 // MaxPacketSize
    10                                      // Interval：10 帧
  },
  {
    sizeof (EFI_USB_ENDPOINT_DESCRIPTOR),   // Length
    USB_DESC_TYPE_ENDPOINT,                 // DescriptorType
    (UINT8)(0x80 | ACM_BULK_INDEX),         // EndpointAddress
    USB_ENDPOINT_BULK,                      // Attributes
    ACM_PACKET_SIZE,                        // MaxPacketSize：按查询结果改写
    0                                       // Interval
  },
  {
    sizeof (EFI_USB_ENDPOINT_DESCRIPTOR),   // Length
    USB_DESC_TYPE_ENDPOINT,                 // DescriptorType
    ACM_BULK_INDEX,                         // EndpointAddress
    USB_ENDPOINT_BULK,                      // Attributes
    ACM_PACKET_SIZE,                        // MaxPacketSize
    0                                       // Interval
  }
};

STATIC ACM_QUALIFIER_DESCRIPTOR  mQualifierDescriptor = {
  sizeof (ACM_QUALIFIER_DESCRIPTOR),   // Length
  ACM_DESC_TYPE_DEVICE_QUALIFIER,      // DescriptorType
  0x0200,                              // BcdUSB
  0x02,                                // DeviceClass
  0x00,                                // DeviceSubClass
  0x00,                                // DeviceProtocol
  64,                                  // MaxPacketSize0
  1,                                   // NumConfigurations
  0                                    // Reserved
};

// 字符串描述符的缓冲：2 字节头加每字符 2 字节，长串按 ACM_STRING_LIMIT 截断
STATIC UINT8  mLanguageDescriptor[4] = { 4, USB_DESC_TYPE_STRING, 0x09, 0x04 };
STATIC UINT8  mManufacturerDescriptor[2 + 2 * ACM_STRING_LIMIT];
STATIC UINT8  mProductDescriptor[2 + 2 * ACM_STRING_LIMIT];

// 状态、配置号与接口号的答复：数据阶段推后提交，缓冲必须比调用栈活得久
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
  // 空出一格用来区分满与空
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
    // 溢出时丢新到的字节，读端看到的顺序因此保持不变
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
    // 控制端点的 stall 只看方向位的 IN 侧，厂商栈按这个方向下发指令
    state = TRUE;
    mUsbFn->SetEndpointStallState (
              mUsbFn,
              ACM_EP0_INDEX,
              EfiUsbEndpointDirectionDeviceTx,
              &state
              );
  }
}

/**
  提交控制传输的状态阶段。

  厂商的控制状态机把控制传输分给两组状态：没有数据阶段时由 CTRL_STATUS_2 的入口、
  有数据阶段时由 CTRL_STATUS_3 的入口，把客户端排进队列的零长度 URB 搬进 TRB。
  队列为空时入口报 `UsbfnDwcSendCtrlXfer: No Pending CTRL Xfer`，状态机停在原处不动。
  主机因此永远等不到状态阶段，枚举第一步的 SET_ADDRESS 就卡在这里：xHCI 的
  Address Device 命令以 -62／-71 结束，Linux 报 `device not accepting address`。

  @param[in] Direction  状态阶段的方向，取数据阶段的反向；无数据阶段时为 IN
**/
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

  size   = 0;
  status = mUsbFn->Transfer (mUsbFn, ACM_EP0_INDEX, Direction, &size, mControlAnswer);
  if (EFI_ERROR (status)) {
    DEBUG ((DEBUG_WARN, "UsbAcmSerial: 状态阶段提交失败: %r\n", status));
  }
}

/**
  答复控制传输的数据阶段，随后补上状态阶段。

  数据阶段的方向与状态阶段相反：设备到主机的数据段之后是主机到设备的零长度包。
  主机的 wLength 为零时厂商栈按无数据阶段处理，只等状态阶段。

  @param[in] Data      待发送的数据
  @param[in] Length    数据长度
  @param[in] Requested 主机的 wLength
**/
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

  // 主机选定配置之前厂商栈没有物理端点，提交传输会直接落进 Dwc3 的异常路径。
  // 数据留在环形缓冲里，配置好之后由泵尾部的这次调用补发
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
    // 未枚举或端点失效时丢弃这一段，写入方按超时处理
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
      // 厂商栈自己排端点，这里只记下配置已经选定，接收的提交交给泵去补；
      // 配置号写入本身没有数据阶段，状态阶段仍要由客户端提交
      mConfigured = (BOOLEAN)(Request->Value != 0);
      AcmSendStatus (EfiUsbEndpointDirectionDeviceTx);
      return;
    default:
      // SET_ADDRESS 与 SET_INTERFACE 由厂商栈自己处理，状态阶段由客户端提交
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
      // 厂商自定义请求本函数未定义，回 stall 让主机看到明确的拒绝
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
  // 前几次泵动在屏幕上留下进出痕迹：固件在这里崩溃时，最后一行就是停住的位置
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
        // 端点由厂商栈在 SET_CONFIG 之后才算配置好：attach 时刻提交接收会被
        // DwcPrepareURB 以 physical endpoint[2] not configured（EFI_NO_MEDIA）退回，
        // 依次打出 PrepareUrb Failed 与 Failed to submit transfer 三行。
        // 接收的提交交给泵尾部的 mAttached && mConfigured 分支
        mAttached = TRUE;
        break;
      case EfiUsbMsgBusEventDetach:
        mAttached   = FALSE;
        mConfigured = FALSE;
        AcmAbortTransfers ();
        break;
      case EfiUsbMsgBusEventReset:
        // 枚举过程中的端口复位不拆线：Attach 事件不会再来第二次，把 mAttached
        // 清掉会让泵尾部的接收提交永远不重新发生，bulk OUT 一直 NAK。
        // 端点被厂商栈作废，接收等 SET_CONFIG 重新拉起之后由泵补
        mConfigured = FALSE;
        AcmAbortTransfers ();
        break;
      default:
        break;
    }
  }

  // 主机选定配置之后厂商栈才把 OUT 端点算作已配置，配置之前提交会被退回来：
  // 每轮泵动补一次，直到这次接收被收下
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

/*
  串口句柄下面是否已经有 TerminalDxe 装出的终端子句柄：句柄带 SimpleTextIn，
  设备路径里带本驱动的厂商节点。终端建出来之后不必再接。
*/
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

  // 与 AcmArmReceive 同理：SET_CONFIGURATION 之后厂商栈才有可用端点，连接
  // TerminalDxe 提前一步会让 TtyTerm 的初始化输出提交到未配置的端点上。配置
  // 之后每轮泵动补一次连接，最多 500 毫秒，终端建出来就停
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

  // USB 侧只是把参数转告主机，链路速率由 bulk 传输决定，这里如实记录即可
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
  mControlLines = 0;
  if ((Control & EFI_SERIAL_DATA_TERMINAL_READY) != 0) {
    mControlLines |= ACM_CONTROL_LINE_DTR;
  }
  if ((Control & EFI_SERIAL_REQUEST_TO_SEND) != 0) {
    mControlLines |= ACM_CONTROL_LINE_RTS;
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

  // 只写环形缓冲，泵动交给 10 ms 定时器。TerminalDxe 在 ConnectController 里调用
  // 本函数，而厂商 EventHandler 在那个上下文里调用会把 Dwc3 打崩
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

  // 同上：不在这里泵动，定时器把收到的字节补进环形缓冲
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

/**
  驱动入口：取到厂商的 USBFN 协议，启动控制器，安装串口与设备路径。

  @param[in] ImageHandle   映像句柄
  @param[in] SystemTable   系统表

  @retval EFI_SUCCESS      串口已安装
  @retval 其它             协议缺失或控制器启动失败
**/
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
    // depex 已声明该协议，走不到这里说明固件卷缺件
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

  // SerialIo 装出的时机晚于 BDS 的 ConnectAll（设备模式启动与主机枚举都在那之后
  // 完成），TerminalDxe 不会自行再来绑定。连接由 AcmPoll 在 SET_CONFIGURATION
  // 之后发起：此刻端点尚未配置，TtyTerm 的初始化输出会把 Dwc3 打崩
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
