/* SPDX-License-Identifier: BSD-2-Clause-Patent */

#include <Base.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/PrintLib.h>
#include <Library/SerialPortLib.h>
#include <Library/TimerLib.h>

/* 日志区位于固定物理地址，要求早期阶段恒等映射，且仅依赖 TimerLib */
#define LOG_REGION_BASE  0x9FFF7000ULL
#define LOG_REGION_SIZE  0x00008000U
#define LOG_REGION_MAGIC 0x534C4F32U

typedef struct {
  UINT32    Magic;
  UINT32    Size;
  UINT64    Written;
  UINT64    CounterStart;
} LOG_REGION_HEADER;

STATIC CONST CHAR8  mTimestampFormat[] = "[+%u.%03u] ";

STATIC
LOG_REGION_HEADER *
LogHeader (
  VOID
  )
{
  return (LOG_REGION_HEADER *)(UINTN)LOG_REGION_BASE;
}

/* Written 充当追加游标，容量耗尽后截断；调用方需要串行写入 */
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

/* Magic 与 Size 匹配时保留既有内容，日志跨越 PEI 与 DXE 初始化继续追加 */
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

/* 固定容量日志区需要过滤高频 DXE 调试前缀以保留后续输出空间 */
STATIC CONST CHAR8  *mSuppressedPrefixes[] = {
  "InstallProtocolInterface:",
  "Loading driver at ",
  "ProtectUefiImageCommon",
  "SetUefiImageMemoryAttributes"
};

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

UINTN
EFIAPI
SerialPortRead (
  IN OUT UINT8  *Buffer,
  IN     UINTN  NumberOfBytes
  )
{
  return 0;
}

BOOLEAN
EFIAPI
SerialPortPoll (
  VOID
  )
{
  return FALSE;
}

RETURN_STATUS
EFIAPI
SerialPortSetControl (
  IN UINT32  Control
  )
{
  return RETURN_UNSUPPORTED;
}

RETURN_STATUS
EFIAPI
SerialPortGetControl (
  OUT UINT32  *Control
  )
{
  return RETURN_UNSUPPORTED;
}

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
