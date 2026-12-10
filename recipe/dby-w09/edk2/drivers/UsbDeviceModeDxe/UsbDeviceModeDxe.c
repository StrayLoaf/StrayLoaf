/** @file
  DBY-W09 的 USB 设备模式启动点。

  厂商的设备模式链路分三段：UsbConfigDxe 装出 USB_CONFIG 协议，UsbInitDxe 在它的 depex
  满足之后装出实例协议，真正把核心切到设备模式的是实例 +0x18 的入口。这一步在厂商固件里
  由 QcomChargerDxeLA 在识别到数据线时执行（sm6225 的同名驱动反汇编为
  `Start(实例, 0, 2)`），本机固件卷没有这份充电器驱动，设备模式因此一直停在缺省状态：
  入口接口的 +0x8C 是 0x10000，UsbfnDwc3Dxe 的 Supported() 直接返回 EFI_UNSUPPORTED。

  实例协议的 GUID 没有登记在任何 .dec 里，INF 的 [Depex] 因此写不出这一项（BaseTools 报
  4000），驱动改为在入口用 `RegisterProtocolNotify` 登记协议通知，UsbInitDxe 装出实例时
  回调随即执行。`CreateEventEx` 不适用于这条路：它的 GUID 参数把事件登记进事件组，协议
  装出不会信号它，上一轮就是因此一次回调也没有发生。

  回调在协议装出的同一次 TPL 恢复里运行，仍处于派发阶段：UsbfnDwc3Dxe 绑好、
  EFI_USBFN_IO_PROTOCOL 出现之后，UsbAcmSerialDxe 的 depex 能在下一轮派发里满足。

  CoreOp 取 2：UsbInitDxe 把位 1 换成模式字 0x10，UsbConfigDxe 的 StartController 再把
  0x10 换成核心操作 4，正是 UsbfnDwc3Dxe 在 Supported() 里比较的值。CoreOp 4 对应模式字
  0x20，只在非主核心上有效，主核心会返回 EFI_INVALID_PARAMETER。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>

// UsbInitDxe 为每个核心安装的实例协议，布局由入口反汇编得到：
// +0x18 是启动入口，+0x28 是它查到的 USB_CONFIG 接口
STATIC EFI_GUID  mUsbInitGuid = {
  0x2da15ac7, 0x4909, 0x4c4c, { 0xb8, 0xc3, 0xa7, 0x42, 0x19, 0x5e, 0xa4, 0x6e }
};

// UsbConfigDxe 装在每核心句柄上的协议，启动之后这里会多出若干条
STATIC EFI_GUID  mUsbConfigGuid = {
  0xe722b03f, 0xb250, 0x42ce, { 0x8e, 0xbd, 0x5b, 0xd5, 0x18, 0x12, 0xd0, 0x37 }
};

// UsbInitDxe 的实例接口里启动入口的位置，取自入口的 InstallMultipleProtocolInterfaces
#define USB_INIT_START_OFFSET  0x18
// 主核心接的就是机身 Type-C 口，USB30_PRIM 在 0xA600000
#define USB_CORE_PRIMARY       0
// CoreOp 的位 1 表示设备模式
#define USB_CORE_OP_DEVICE     2

/*
  启动记录：入口与通知回调走到哪一步、厂商调用返回什么，由取证程序从本映像的 .data
  里按签名读出。屏上没有串口，DEBUG 输出落在看不见的地方，只能把事实留在内存里等应用来取。
  记录只写不读，进程内的开销可以忽略；签名取 8 个可打印字符，扫描时按 8 字节字对齐。
*/
#define USB_DEVICE_MODE_TRACE_MAGIC  0x45434152544D4455ULL  // "UDMTRACE"
#define USB_DEVICE_MODE_TRACE_SLOTS  4

// 最近完成的步骤，用来判断卡在入口还是卡在通知回调
#define USB_DEVICE_MODE_STAGE_ENTRY    1
#define USB_DEVICE_MODE_STAGE_EVENT    2
#define USB_DEVICE_MODE_STAGE_NOTIFY   3
#define USB_DEVICE_MODE_STAGE_START    4
#define USB_DEVICE_MODE_STAGE_CONNECT  5

typedef struct {
  UINT64    Magic;
  UINT64    Stage;
  UINT64    EntryEvent;      // CreateEvent 的返回值
  UINT64    EntryRegister;   // RegisterProtocolNotify 的返回值
  UINT64    EntryLocate;     // 入口处 LocateProtocol 的返回值
  UINT64    NotifyCount;     // 通知回调触发次数
  UINT64    NotifyLocate;    // 回调里 LocateProtocol 的返回值
  UINT64    StartStatus;     // 实例 +0x18 的返回值
  UINT64    ConfigCount;     // 连接时枚举到的 USB_CONFIG 句柄数
  UINT64    ConnectCount;    // 实际尝试的连接次数
  UINT64    ConnectStatus[USB_DEVICE_MODE_TRACE_SLOTS];
} USB_DEVICE_MODE_TRACE;

STATIC USB_DEVICE_MODE_TRACE  mTrace = { USB_DEVICE_MODE_TRACE_MAGIC };
STATIC EFI_EVENT              mUsbInitEvent;
STATIC VOID                   *mUsbInitRegistration;

/**
  实例 +0x18 的入口：把 CoreOp 换成模式字之后转给 USB_CONFIG 的 StartController。

  @param[in] Instance  实例接口
  @param[in] CoreType  核心序号
  @param[in] CoreOp    核心操作位，位 0 为主机、位 1 为设备

  @retval EFI_SUCCESS  控制器已按请求的模式启动
**/
typedef
EFI_STATUS
(EFIAPI *USB_INIT_START) (
  IN VOID    *Instance,
  IN UINT8   CoreType,
  IN UINT32  CoreOp
  );

/**
  对每个 USB_CONFIG 句柄执行一次 ConnectController。

  每个核心的句柄由 StartController 装出，接口 +0x8C 此时已经写成 4；把它交给驱动模型，
  UsbfnDwc3Dxe 的 DriverBinding 才会对这个句柄跑 Supported() 与 Start()。入口装出的那份
  全局接口 +0x8C 仍是 0x10000，Supported() 会返回 EFI_UNSUPPORTED，不影响结果。
**/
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

/**
  按设备模式启动主核心，再把每核心的接口接给驱动模型。

  @param[in] Instance  UsbInitDxe 的实例接口
**/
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

/**
  实例协议装出时的回调。

  @param[in] Event    协议通知事件
  @param[in] Context  未使用
**/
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

/**
  驱动入口：登记实例协议的装出通知。

  `RegisterProtocolNotify` 不补报已经存在的实例，入口另外查一次：派发顺序不保证本驱动
  早于 UsbInitDxe，两种情形都会汇到同一个启动流程。

  启动失败时控制器保持未启动，UsbAcmSerialDxe 停在 depex 上，不会在设备枚举不起来的情况下
  装出一个读不到数据的串口。

  @param[in] ImageHandle  映像句柄
  @param[in] SystemTable  系统表

  @retval EFI_SUCCESS     通知已登记
**/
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
