/** @file
  把 DEBUG 输出追加到固定内存区域的 SerialPortLib 实现。

  设备侧的 DEBUG 平时经 FrameBufferSerialPortLib 直接画在屏幕上，但 UFSDxe 一启动就把
  SoC 带走，屏幕与 USB 串口同时消失，日志留不下来。这里改成写进平台内存映射里预留的
  ``Log Buffer``（0x9FFF7000 + 0x8000）：写入是线性的，写满即停，因此复位之后的下一次
  启动继续往后写时，崩溃前的那一段仍留在区域开头。读出来由 UfsProbe.efi 的 ``log``
  命令负责。

  区域被 DDR 持有，PON 复位不重新训练内存，内容因此跨复位保留。头部记录魔数、容量与
  已写字节数；魔数不符时重新初始化，避免首次写入踩到别的数据。

  行首还会加上自引导开始的毫秒数：引导里有两段数十秒的停顿，只有顺序的日志看不出
  它们落在哪两个驱动之间。基准计数存在区域头部，因为本库被链进每个模块，静态变量
  各模块一份，只有内存里的头部是全平台共用的。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Base.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/PrintLib.h>
#include <Library/SerialPortLib.h>
#include <Library/TimerLib.h>

// 与 PlatformMemoryMapLib 里 "Log Buffer" 一项同界
#define LOG_REGION_BASE  0x9FFF7000ULL
#define LOG_REGION_SIZE  0x00008000U
// 头部多出 CounterStart 一项时一并换掉魔数，以免按旧布局解开新头部
#define LOG_REGION_MAGIC 0x534C4F32U

typedef struct {
  UINT32    Magic;
  UINT32    Size;
  UINT64    Written;        // 已写入的字节数，写满即停
  UINT64    CounterStart;   // 行首时间戳的基准计数，首个写入者填上
} LOG_REGION_HEADER;

STATIC CONST CHAR8  mTimestampFormat[] = "[+%u.%03u] ";

/**
  取日志区域的头部；区域地址固定，直接按物理地址取。
**/
STATIC
LOG_REGION_HEADER *
LogHeader (
  VOID
  )
{
  return (LOG_REGION_HEADER *)(UINTN)LOG_REGION_BASE;
}

/**
  追加一段字节，超出容量时截断，不绕回覆盖已有内容。

  @param[in] Buffer  待写入的字节
  @param[in] Length  字节数
**/
STATIC
VOID
LogAppend (
  IN CONST UINT8  *Buffer,
  IN UINTN        Length
  )
{
  LOG_REGION_HEADER  *Header;
  UINTN              Capacity;
  UINT64             Written;

  Header = LogHeader ();
  if (Header->Magic != LOG_REGION_MAGIC) {
    return;
  }

  Capacity = LOG_REGION_SIZE - sizeof (LOG_REGION_HEADER);
  Written  = Header->Written;
  if (Written >= Capacity) {
    return;
  }

  if (Length > Capacity - (UINTN)Written) {
    Length = Capacity - (UINTN)Written;
  }

  CopyMem (
    (UINT8 *)(UINTN)LOG_REGION_BASE + sizeof (LOG_REGION_HEADER) + Written,
    Buffer,
    Length
    );
  Header->Written = Written + Length;
}

/**
  初始化日志区域。每个模块的 DebugLib 构造时都会调用一次，已有的内容保持不变。

  @retval RETURN_SUCCESS  始终成功
**/
RETURN_STATUS
EFIAPI
SerialPortInitialize (
  VOID
  )
{
  LOG_REGION_HEADER  *Header;

  Header = LogHeader ();
  if ((Header->Magic != LOG_REGION_MAGIC) || (Header->Size != LOG_REGION_SIZE)) {
    ZeroMem (Header, sizeof (*Header));
    Header->Magic        = LOG_REGION_MAGIC;
    Header->Size         = LOG_REGION_SIZE;
    Header->CounterStart = GetPerformanceCounter ();
  }

  return RETURN_SUCCESS;
}

// 行首时间戳。引导里有两段数十秒的停顿，日志只有顺序时看不出落在哪两个驱动之间，
// 加上自第一次写入起的时刻就能直接读出来。基准计数存在日志头部：本库被链进每个模块，
// 各模块的静态变量各自一份，只有内存里的头部才是全平台共用的

/**
  计算本次写入的时间戳，单位为秒与毫秒。

  @param[out] Buffer  存放时间戳的缓冲，至少 24 字节
  @param[in]  Size    Buffer 的字节数

  @return 时间戳的字节数
**/
STATIC
UINTN
TimestampPrefix (
  OUT CHAR8  *Buffer,
  IN  UINTN  Size
  )
{
  LOG_REGION_HEADER  *Header;
  UINT64             Count;
  UINT64             Millis;

  Header = LogHeader ();
  Count  = GetPerformanceCounter ();
  if (Header->Magic == LOG_REGION_MAGIC) {
    // 计数器随 SoC 复位重头开始，这时换一个新基准，时间线从头计
    if ((Header->CounterStart == 0) || (Count < Header->CounterStart)) {
      Header->CounterStart = Count;
    }

    Millis = DivU64x32 (GetTimeInNanoSecond (Count - Header->CounterStart), 1000000);
  } else {
    Millis = 0;
  }

  return AsciiSPrint (
           Buffer,
           Size,
           mTimestampFormat,
           (UINTN)DivU64x32 (Millis, 1000),
           (UINTN)(Millis % 1000)
           );
}

// 不进日志的行首。DxeCore 每装一个协议、每载入一个映像都要打几行，一次启动下来
// 能占满整个区域，把后面驱动的输出挤掉；这里按调用开头的字符串判定，DebugLib 的
// 一条 DEBUG 通常在一次写入里发完
STATIC CONST CHAR8  *mSuppressedPrefixes[] = {
  "InstallProtocolInterface:",
  "Loading driver at ",
  "ProtectUefiImageCommon",
  "SetUefiImageMemoryAttributes"
};

/**
  判断这次写入是否整条丢掉。

  @param[in] Buffer  待写入的字节
  @param[in] Length  字节数

  @retval TRUE   行首命中丢弃表
  @retval FALSE  照常写入
**/
STATIC
BOOLEAN
LogSuppressed (
  IN CONST UINT8  *Buffer,
  IN UINTN        Length
  )
{
  UINTN  Index;
  UINTN  PrefixLength;

  for (Index = 0; Index < ARRAY_SIZE (mSuppressedPrefixes); Index++) {
    PrefixLength = AsciiStrLen (mSuppressedPrefixes[Index]);
    if ((Length >= PrefixLength) &&
        (CompareMem (Buffer, mSuppressedPrefixes[Index], PrefixLength) == 0))
    {
      return TRUE;
    }
  }

  return FALSE;
}

/**
  写入字节。

  @param[in] Buffer         待写入的字节
  @param[in] NumberOfBytes  字节数

  @return 实际写入的字节数
**/
UINTN
EFIAPI
SerialPortWrite (
  IN UINT8  *Buffer,
  IN UINTN  NumberOfBytes
  )
{
  CHAR8  Prefix[24];
  UINTN  PrefixSize;

  if ((Buffer == NULL) || (NumberOfBytes == 0)) {
    return 0;
  }

  if (LogSuppressed (Buffer, NumberOfBytes)) {
    return NumberOfBytes;
  }

  PrefixSize = TimestampPrefix (Prefix, sizeof (Prefix));
  LogAppend ((CONST UINT8 *)Prefix, PrefixSize);
  LogAppend (Buffer, NumberOfBytes);
  return NumberOfBytes;
}

/**
  读入接口只为满足 SerialPortLib 的约定，日志区域只写不读。

  @return 0
**/
UINTN
EFIAPI
SerialPortRead (
  IN OUT UINT8  *Buffer,
  IN     UINTN  NumberOfBytes
  )
{
  return 0;
}

/**
  没有待读字节。

  @retval FALSE 恒为 FALSE
**/
BOOLEAN
EFIAPI
SerialPortPoll (
  VOID
  )
{
  return FALSE;
}

/**
  控制线不支持设置。

  @param[in] Control  控制线取值

  @retval RETURN_UNSUPPORTED  始终不支持
**/
RETURN_STATUS
EFIAPI
SerialPortSetControl (
  IN UINT32  Control
  )
{
  return RETURN_UNSUPPORTED;
}

/**
  控制线不支持读取。

  @param[out] Control  控制线取值

  @retval RETURN_UNSUPPORTED  始终不支持
**/
RETURN_STATUS
EFIAPI
SerialPortGetControl (
  OUT UINT32  *Control
  )
{
  return RETURN_UNSUPPORTED;
}

/**
  线路参数不支持设置。

  @retval RETURN_UNSUPPORTED  始终不支持
**/
RETURN_STATUS
EFIAPI
SerialPortSetAttributes (
  IN OUT UINT64              *BaudRate,
  IN OUT UINT32              *ReceiveFifoDepth,
  IN OUT UINT32              *Timeout,
  IN OUT EFI_PARITY_TYPE     *Parity,
  IN OUT UINT8               *DataBits,
  IN OUT EFI_STOP_BITS_TYPE  *StopBits
  )
{
  return RETURN_UNSUPPORTED;
}
