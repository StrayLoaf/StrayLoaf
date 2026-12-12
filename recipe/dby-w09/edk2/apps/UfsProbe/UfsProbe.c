/** @file
  UFS 探针：在 UEFI Shell 里查 UFS 寄存器窗口是否进入 GCD、HWIO 基址能否映射，以及块设备
  是否装出。

  UFSDxe 加载之后句柄上只剩 ImageDevicePath 与 LoadedImage，BlockIo 与 EraseBlock 都没有，
  UFS 在 UEFI 层因此不可见。判断卡在驱动初始化还是卡在平台侧，需要三个事实：UFS 的寄存器
  窗口有没有在 GCD 里登记成 MMIO、标准块设备协议到底有没有句柄、HWIO 能不能映射那个基址。
  这三项由 `ufs`、`read`、`images` 与块设备清单给出。

  另一步是按路径装载并启动一个驱动，把入口返回码打出来。UFSDxe 的入口只有三处提前返回：
  HWIO 里查 ``+UFS_MEM_UFS`` 失败时返回 HWIO 的 ``EFI_STATUS``，``UFSSmmuConfig`` 失败时返回
  ``EFI_DEVICE_ERROR``，设备不从 UFS 启动时只配 SMMU 就回 ``EFI_SUCCESS``；走到安装协议则
  回 ``EFI_SUCCESS`` 且块设备出现。前两种与第四种能从返回码分开，第三种只能靠 IMEM 里的
  启动设备类型判定。DxeCore 的 ``CoreStartImage`` 对驱动同样直接调用入口而不排队，所以
  ``gBS->StartImage`` 能把入口状态同步拿到。

  ``uic`` 与 ``uiclink`` 直接走 UFSHCI 的 UIC 通道：它只写 UICCMDARG1..3 与 UICCMD、
  再轮询 IS.UCCS，全程不经过 DMA，因此能把时钟、电源域、PHY 与链路的问题同 DMA、SMMU 的
  问题分开。``uic`` 只读，``uiclink`` 会启用 HCE 并发一条 DME_LINKSTARTUP，
  ``uicgear`` 只读 DME_GET 的属性，在传输进行中也能跑。``dme`` 按 MIB 号发一条 DME 命令，
  ``peerset`` 对设备侧的属性下命令。

  ``trial`` 走驱动装出的 `UFS_QCOM_CONTROL_PROTOCOL`：探针把参数交给驱动，驱动重写 PHY
  表并把链路拉回 PWM-G1，随后探针重新绑定控制器，由驱动在设备初始化之后按参数换档。这条
  顺序与开机路径相同（上游 `ufshcd_probe_hba` 把换档放在设备初始化之后），换一组参数的代价
  因此是一条命令而不是一轮重烤。``recover`` 只重做换档之前的那一半，把一次失败的换档恢复成
  可用的 PWM-G1 链路。

  ``regs`` 把主控的厂商寄存器与 PHY 的 SerDes、TX、RX、PCS 四个窗口一并打印，
  ``ufsset`` 与 ``physet`` 按窗口偏移写一个 32 位寄存器再读回，用来在 Shell 里对照上游
  写序。它们都经厂商 HWIO 映射访问，与在 Shell 里直接读物理地址不同。

  UFS 窗口的登记范围与厂商 HWIO 的 base 同界：base 名 UFS_MEM_UFS_2LANE_REGS，0x1D80000
  起 0x20000，控制器 0x1D84000、PHY 0x1D87000 与 ICE 0x1D90000 都在段内。

  引导耗时的两项证据也在探针里：``log`` 打印的关键字行带引导毫秒数（由
  MemorySerialPortLib 写在行首），``lograw`` 按区间导出原文，``bench`` 量块设备的
  大块读与逐块读，用两个数把传输时间与每条命令的固定开销分开。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
// EFI_DXE_SERVICES 与 EFI_GCD_MEMORY_SPACE_DESCRIPTOR 都在 PI 规范头里，
// DxeServicesTableLib.h 的 extern gDS 依赖它，因此先于各 Library 头引入
#include <Pi/PiDxeCis.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DevicePathLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiApplicationEntryPoint.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>

#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/EFIClock.h>
#include <Protocol/EFIPmicVreg.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/UfsHostController.h>
#include <Protocol/UfsHostControllerPlatform.h>

// 换档试验接口由同目录级的驱动提供。两个 INF 的分目录不同，EDK2 又不为模块目录外的头
// 文件加搜索路径，这里用相对路径引；两个映像各自带一份同值 GUID 变量
#include "../../Drivers/UfsQcomDxe/UfsQcomControl.h"

EFI_GUID  gUfsQcomControlProtocolGuid = UFS_QCOM_CONTROL_PROTOCOL_GUID;

// UFS 控制器与 PHY 的寄存器窗口，取自厂商 HWIO base 表里 UFS_MEM_UFS_2LANE_REGS 的两个
// 模块 UFS_MEM_UFS（偏移 0x4000，长 0x3000）与 UFS_MEM_MPHY_UFS（偏移 0x7000，长 0xe00）
#define UFS_BASE      0x0000000001D80000ULL
#define UFS_BASE_SIZE 0x0000000000020000ULL
#define UFS_HC_BASE   0x0000000001D84000ULL
#define UFS_HC_SIZE   0x0000000000003000ULL
#define UFS_PHY_BASE  0x0000000001D87000ULL
#define UFS_PHY_SIZE  0x0000000000001000ULL

// GCD 内存类型的名字，下标即 EFI_GCD_MEMORY_TYPE 的取值。串口终端只收 ASCII，
// 输出一律用英文，避免中文落到终端上成为问号
STATIC CONST CHAR8  *mGcdMemoryTypeName[] = {
  "NonExistent",
  "Reserved",
  "SystemMemory",
  "MemoryMappedIo",
  "Io"
};

// DEBUG 落内存的区域，与 MemorySerialPortLib 的 LOG_REGION_* 同界；头部记录魔数、
// 容量、已写字节数，以及行首时间戳的基准计数，正文线性增长，写满即停
#define LOG_REGION_BASE  0x9FFF7000ULL
#define LOG_REGION_SIZE  0x00008000U
#define LOG_REGION_MAGIC 0x534C4F32U  // 带时间戳基准的头部布局，与旧版不同

// XBL 日志缓冲区，平台内存映射里预留的一段，XBL 每次启动都往这里追加
#define XBL_LOG_BASE  0x80884000ULL
#define XBL_LOG_SIZE  0x00014000U

typedef struct {
  UINT32    Magic;
  UINT32    Size;
  UINT64    Written;
  UINT64    CounterStart;
} LOG_REGION_HEADER;

// HWIODxeDriver 装出的 HWIO 协议。厂商 UFSDxe 入口用 +UFS_MEM_UFS 查控制器基址，
// 映射失败时把 DAL 的返回值折成 EFI_PROTOCOL_ERROR，探针在 Shell 里复现这一次查询
STATIC EFI_GUID  mHwioGuid = {
  0x9e61de7c, 0x9927, 0x4f28, { 0x9f, 0x3d, 0x32, 0x07, 0x05, 0xd8, 0x18, 0x01 }
};

// 协议接口首个 8 字节是版本，映射入口依次在 +0x8 与 +0x10：
// (接口, 名字, 基址输出) 与 (接口, 物理地址, 基址输出)。
typedef
EFI_STATUS
(EFIAPI *HWIO_MAP_RANGE) (
  IN VOID         *This,
  IN CONST CHAR8  *Name,
  OUT UINT64      *Base
  );

typedef
EFI_STATUS
(EFIAPI *HWIO_MAP_RANGE_BY_ADDRESS) (
  IN VOID    *This,
  IN UINT64  Phys,
  OUT UINT64 *Base
  );

/**
  复现 UFSDxe 在 HWIO 里的基址查询，打印若干名字的返回值。

  @retval EFI_SUCCESS  查询已执行；映射本身失败时返回值写在输出里
**/
STATIC
VOID
PrintHwioMap (
  VOID
  )
{
  CONST CHAR8    *Names[] = {
    // UFSDxe 实际用的名字：'+' 前缀在 DalHWIOMap.c 里表示按模块名在 base 的模块表里查找，
    // 命中之后整段映射那个 base，而不是只映射模块偏移
    "+UFS_MEM_UFS",
    // 厂商 base 名是 UFS_MEM_UFS_2LANE_REGS，同名的 base 不存在，用作对照
    "UFS_MEM_UFS",
    // 厂商 base 名与长度取自 DALSys.efi 的 PhysMap：0x780000 + 0x10000
    "SECURITY_CONTROL",
    // 0x790000 + 0x10000，GCD 完整覆盖，用来分辨映射机制与覆盖范围
    "PRNG_CFG_PRNG_TOP",
    // 0x100000 + 0x200000，GCD 里没有登记，用作对照
    "CLK_CTL",
    "PSHOLD",
    "UFS_MEM_ICE"
  };
  EFI_STATUS     Status;
  VOID           *Hwio;
  HWIO_MAP_RANGE Map;
  UINT64         Base;
  UINTN          Index;

  Hwio   = NULL;
  Status = gBS->LocateProtocol (&mHwioGuid, NULL, &Hwio);
  if (EFI_ERROR (Status) || (Hwio == NULL)) {
    Print (L"HWIO protocol: %r\n", Status);
    return;
  }

  Map = *(HWIO_MAP_RANGE *)((UINT8 *)Hwio + sizeof (UINT64));
  Print (L"HWIO interface 0x%lx, map 0x%lx\n", (UINT64)(UINTN)Hwio, (UINT64)(UINTN)Map);
  for (Index = 0; Index < ARRAY_SIZE (Names); Index++) {
    Base   = 0;
    Status = Map (Hwio, Names[Index], &Base);
    Print (L"HWIO map %a: %r base 0x%lx\n", Names[Index], Status, Base);
  }
}

/**
  逐个读取 UFS 主控寄存器，判定控制器此刻是否可访问。

  厂商 UFSDxe 从 Shell 启动之后设备立即复位，串口与屏幕都留不下输出，因此需要逐个
  寄存器试探：先打印即将读取的寄存器，再读。复位发生时最后一行就是界碑。读的是
  UFSHCI 的 CAP、VER 与 HCS，它们在时钟与电源就绪时才有意义。
**/
STATIC
VOID
PrintUfsControllerAccess (
  VOID
  )
{
  EFI_STATUS     Status;
  VOID           *Hwio;
  HWIO_MAP_RANGE Map;
  UINT64         Base;
  UINT64         Ice;
  UINT32         Value;

  Hwio   = NULL;
  Status = gBS->LocateProtocol (&mHwioGuid, NULL, &Hwio);
  if (EFI_ERROR (Status) || (Hwio == NULL)) {
    Print (L"HWIO protocol: %r\n", Status);
    return;
  }

  Map    = *(HWIO_MAP_RANGE *)((UINT8 *)Hwio + sizeof (UINT64));
  Base   = 0;
  Status = Map (Hwio, "+UFS_MEM_UFS", &Base);
  Print (L"HWIO map +UFS_MEM_UFS: %r base 0x%lx\n", Status, Base);
  if (EFI_ERROR (Status) || (Base == 0)) {
    return;
  }

  Print (L"read 0x%lx (CAP)\n", Base);
  Value = *(volatile UINT32 *)(UINTN)Base;
  Print (L"  CAP 0x%08x\n", Value);
  Print (L"read 0x%lx (VER)\n", Base + 0x08);
  Value = *(volatile UINT32 *)(UINTN)(Base + 0x08);
  Print (L"  VER 0x%08x\n", Value);
  Print (L"read 0x%lx (HCS)\n", Base + 0x30);
  Value = *(volatile UINT32 *)(UINTN)(Base + 0x30);
  Print (L"  HCS 0x%08x\n", Value);

  // ICE 在 XPU 保护下，读它会不会触发安全违规值得单独确认；这里按模块名拿基址后
  // 只读两个偏移，每读之前先打印，复位发生时就停在那一行
  Ice   = 0;
  Status = Map (Hwio, "+UFS_MEM_ICE", &Ice);
  Print (L"HWIO map +UFS_MEM_ICE: %r base 0x%lx\n", Status, Ice);
  if (EFI_ERROR (Status) || (Ice == 0)) {
    return;
  }

  Print (L"read 0x%lx (ICE)\n", Ice);
  Value = *(volatile UINT32 *)(UINTN)Ice;
  Print (L"  ICE[0] 0x%08x\n", Value);
  Print (L"read 0x%lx (ICE)\n", Ice + 0x1000);
  Value = *(volatile UINT32 *)(UINTN)(Ice + 0x1000);
  Print (L"  ICE[0x1000] 0x%08x\n", Value);
}

/**
  向 UFS 主控的中断状态寄存器写 0。

  读能成不代表写能成：写穿透时钟关断的外设块时，总线会回一个错误响应，TZ 因此把 SoC
  复位。IS 是写 1 清零的寄存器，写 0 等于空操作，用它区分「读允许、写致命」。
**/
STATIC
VOID
WriteUfsInterruptStatus (
  VOID
  )
{
  EFI_STATUS     Status;
  VOID           *Hwio;
  HWIO_MAP_RANGE Map;
  UINT64         Base;

  Hwio   = NULL;
  Status = gBS->LocateProtocol (&mHwioGuid, NULL, &Hwio);
  if (EFI_ERROR (Status) || (Hwio == NULL)) {
    Print (L"HWIO protocol: %r\n", Status);
    return;
  }

  Map    = *(HWIO_MAP_RANGE *)((UINT8 *)Hwio + sizeof (UINT64));
  Base   = 0;
  Status = Map (Hwio, "+UFS_MEM_UFS", &Base);
  Print (L"HWIO map +UFS_MEM_UFS: %r base 0x%lx\n", Status, Base);
  if (EFI_ERROR (Status) || (Base == 0)) {
    return;
  }

  Print (L"write 0 to 0x%lx (IS)\n", Base + 0x20);
  *(volatile UINT32 *)(UINTN)(Base + 0x20) = 0;
  Print (L"  wrote, IS now 0x%08x\n", *(volatile UINT32 *)(UINTN)(Base + 0x20));
}

// UFSHCI 的 UIC 通道寄存器与位，取值与 MdeModulePkg/Bus/Ufs/UfsPassThruDxe/UfsPassThruHci.h
// 一致；UICCMD 的低 8 位就是 opcode，与 Linux 的 COMMAND_OPCODE_MASK 写法相同
#define UFS_HC_CAP_OFFSET      0x00
#define UFS_HC_VER_OFFSET      0x08
#define UFS_HC_IS_OFFSET       0x20
#define UFS_HC_STATUS_OFFSET   0x30
#define UFS_HC_ENABLE_OFFSET   0x34
#define UFS_HC_UIC_CMD_OFFSET  0x90
#define UFS_HC_UIC_ARG1_OFFSET 0x94
#define UFS_HC_UIC_ARG2_OFFSET 0x98
#define UFS_HC_UIC_ARG3_OFFSET 0x9c

#define UFS_HCS_DP       BIT0
#define UFS_HCS_UTRLRDY  BIT1
#define UFS_HCS_UTMRLRDY BIT2
#define UFS_HCS_UCRDY    BIT3
#define UFS_HCE_EN       BIT0
#define UFS_IS_UCCS      BIT10

// 主控的厂商寄存器：PARAM0 记硬件支持的档位上限，CFG1 的 BIT(1) 是 PHY 软复位
// （Linux 的 ufs_qcom_assert_reset 写这一位），BIT(26) 是设备参考时钟使能
#define UFS_HC_PARAM0_OFFSET  0xD0
#define UFS_HC_CFG1_OFFSET    0xDC
#define UFS_CFG1_QUNIPRO_SEL  BIT0
#define UFS_CFG1_PHY_RESET    BIT1
#define UFS_CFG1_DEV_REF_CLK  BIT26
#define UFS_PARAM0_MAX_HS_GEAR 0x70

// PHY 的六个窗口，取自 Linux qmp_ufs_offsets
#define UFS_PHY_SERDES_OFFSET 0x000
#define UFS_PHY_TX_OFFSET     0x400
#define UFS_PHY_RX_OFFSET     0x600
#define UFS_PHY_PCS_OFFSET    0xC00
#define UFS_PCS_READY_STATUS  0x180
#define UFS_PCS_TX_MID_TERM1  0x1D8
#define UFS_PCS_MULTI_LANE1   0x1E0

#define UFS_UIC_DME_GET          0x01
#define UFS_UIC_DME_SET          0x02
#define UFS_UIC_DME_PEER_GET     0x03
#define UFS_UIC_DME_PEER_SET     0x04
#define UFS_UIC_DME_LINK_STARTUP 0x16

// UniPro 的 MIB 属性，取自 Linux include/ufs/unipro.h
#define UFS_MIB_PA_ACTIVETXDATALANES    0x1560
#define UFS_MIB_PA_CONNECTEDTXDATALANES 0x1561
#define UFS_MIB_PA_TXGEAR               0x1568
#define UFS_MIB_PA_HSSERIES             0x156A
#define UFS_MIB_PA_PWRMODE              0x1571
#define UFS_MIB_PA_RXGEAR               0x1583
#define UFS_MIB_PA_TXHSADAPTTYPE        0x15D4

// UIC 命令的轮询上限：100 us 一步，合计 200 ms
#define UFS_POLL_STEP_US  100
#define UFS_POLL_MAX_COUNT 2000

typedef struct {
  CONST CHAR8    *Name;
  UINT32         Mib;
} UFS_UIC_ATTRIBUTE;

STATIC CONST UFS_UIC_ATTRIBUTE  mUicAttributes[] = {
  { "PA_TxGear",               UFS_MIB_PA_TXGEAR               },
  { "PA_TxHSAdaptType",        UFS_MIB_PA_TXHSADAPTTYPE        },
  { "PA_HSSeries",             UFS_MIB_PA_HSSERIES             },
  { "PA_RxGear",               UFS_MIB_PA_RXGEAR               },
  { "PA_PwrMode",              UFS_MIB_PA_PWRMODE              },
  { "PA_ConnectedTxDataLanes", UFS_MIB_PA_CONNECTEDTXDATALANES },
  { "PA_ActiveTxDataLanes",    UFS_MIB_PA_ACTIVETXDATALANES    },
};

/**
  按厂商 HWIO 读 UFS 主控窗口的基址。

  @param[out] Base  窗口基址

  @retval TRUE   已读到基址
  @retval FALSE  HWIO 协议缺失或映射失败
**/
STATIC
BOOLEAN
UfsControllerBase (
  OUT UINT64  *Base
  )
{
  EFI_STATUS     Status;
  VOID           *Hwio;
  HWIO_MAP_RANGE Map;

  *Base  = 0;
  Hwio   = NULL;
  Status = gBS->LocateProtocol (&mHwioGuid, NULL, &Hwio);
  if (EFI_ERROR (Status) || (Hwio == NULL)) {
    Print (L"HWIO protocol: %r\n", Status);
    return FALSE;
  }

  Map    = *(HWIO_MAP_RANGE *)((UINT8 *)Hwio + sizeof (UINT64));
  Status = Map (Hwio, "+UFS_MEM_UFS", Base);
  Print (L"HWIO map +UFS_MEM_UFS: %r base 0x%lx\n", Status, *Base);
  return (!EFI_ERROR (Status)) && (*Base != 0);
}

/**
  按物理地址让厂商 HWIO 映射一段窗口。

  探针读完控制器还要读 PHY，PHY 不是独立模块，只能用按地址的那一个映射入口。
  与 dmem 等 Shell 内建命令的裸指针访问不同，HWIO 的映射会把窗口设成设备内存，
  访问才不会触发同步异常。

  @param[in]  Physical  窗口物理基址
  @param[out] Base      映射后的基址

  @retval TRUE   已映射
  @retval FALSE  HWIO 协议缺失或映射失败
**/
STATIC
BOOLEAN
UfsMapWindowBase (
  IN  UINT64  Physical,
  OUT UINT64  *Base
  )
{
  EFI_STATUS                 Status;
  VOID                       *Hwio;
  HWIO_MAP_RANGE_BY_ADDRESS  Map;

  *Base  = 0;
  Hwio   = NULL;
  Status = gBS->LocateProtocol (&mHwioGuid, NULL, &Hwio);
  if (EFI_ERROR (Status) || (Hwio == NULL)) {
    Print (L"HWIO protocol: %r\n", Status);
    return FALSE;
  }

  Map    = *(HWIO_MAP_RANGE_BY_ADDRESS *)((UINT8 *)Hwio + 2 * sizeof (UINT64));
  Status = Map (Hwio, Physical, Base);
  Print (L"HWIO map 0x%lx: %r base 0x%lx\n", Physical, Status, *Base);
  return (!EFI_ERROR (Status)) && (*Base != 0);
}

STATIC
UINT32
UfsRead32 (
  IN UINT64  Base,
  IN UINT32  Offset
  )
{
  return *(volatile UINT32 *)(UINTN)(Base + Offset);
}

STATIC
VOID
UfsWrite32 (
  IN UINT64  Base,
  IN UINT32  Offset,
  IN UINT32  Value
  )
{
  *(volatile UINT32 *)(UINTN)(Base + Offset) = Value;
}

/**
  取命令行里的第 Index 个词（0 是本映像自身的路径），复制到调用方给的缓冲区。

  Shell 交给应用的 LoadOptions 是整条命令行，首个词是本映像路径。

  @param[in]  LoadedImage  本映像的 LoadedImage
  @param[in]  Index        词序号
  @param[out] Buffer       目标缓冲区
  @param[in]  Size         缓冲区容量，按 CHAR16 计

  @retval TRUE   已复制，缓冲区以 NUL 结尾
  @retval FALSE  序号超出命令行，或词长超过缓冲区
**/
STATIC
BOOLEAN
ArgumentToken (
  IN  EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage,
  IN  UINTN                      Index,
  OUT CHAR16                     *Buffer,
  IN  UINTN                      Size
  )
{
  CONST CHAR16  *Text;
  CONST CHAR16  *Token;
  UINTN         Current;
  UINTN         Length;

  if ((LoadedImage->LoadOptions == NULL) || (LoadedImage->LoadOptionsSize == 0)) {
    return FALSE;
  }

  Text = (CONST CHAR16 *)LoadedImage->LoadOptions;
  for (Current = 0; ; Current++) {
    while ((*Text == L' ') || (*Text == L'\t')) {
      Text++;
    }

    if (*Text == L'\0') {
      return FALSE;
    }

    Token = Text;
    while ((*Text != L'\0') && (*Text != L' ') && (*Text != L'\t')) {
      Text++;
    }

    if (Current == Index) {
      break;
    }
  }

  Length = (UINTN)(Text - Token);
  if ((Length == 0) || (Length + 1 > Size)) {
    return FALSE;
  }

  CopyMem (Buffer, Token, Length * sizeof (CHAR16));
  Buffer[Length] = L'\0';
  return TRUE;
}

/**
  取命令行里的第 Index 个词并按十六进制解析，允许 0x 前缀。

  @param[in]  LoadedImage  本映像的 LoadedImage
  @param[in]  Index        词序号
  @param[out] Value        解析结果

  @retval TRUE   解析成功
  @retval FALSE  词缺失或含非十六进制字符
**/
STATIC
BOOLEAN
HexArgument (
  IN  EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage,
  IN  UINTN                      Index,
  OUT UINT64                     *Value
  )
{
  CHAR16        Text[20];
  CONST CHAR16  *Digits;
  UINTN         Length;
  UINTN         Position;
  CHAR16        Digit;

  if (!ArgumentToken (LoadedImage, Index, Text, ARRAY_SIZE (Text))) {
    return FALSE;
  }

  Digits = Text;
  if ((Text[0] == L'0') && ((Text[1] == L'x') || (Text[1] == L'X'))) {
    Digits = Text + 2;
  }

  Length = StrLen (Digits);
  if (Length == 0) {
    return FALSE;
  }

  *Value = 0;
  for (Position = 0; Position < Length; Position++) {
    Digit = Digits[Position];
    if ((Digit >= L'0') && (Digit <= L'9')) {
      Digit = (CHAR16)(Digit - L'0');
    } else if ((Digit >= L'a') && (Digit <= L'f')) {
      Digit = (CHAR16)(Digit - L'a' + 10);
    } else if ((Digit >= L'A') && (Digit <= L'F')) {
      Digit = (CHAR16)(Digit - L'A' + 10);
    } else {
      return FALSE;
    }

    *Value = (*Value << 4) | Digit;
  }

  return TRUE;
}

/**
  按四个一行打印一段连续寄存器。先打地址再读数，挂在半途时最后一次打印就是界碑。

  @param[in]  Base    窗口映射后的基址
  @param[in]  Offset  段起点的窗口内偏移
  @param[in]  Count   寄存器个数
  @param[in]  Name    段名
**/
STATIC
VOID
PrintRegisterBlock (
  IN UINT64       Base,
  IN UINT32       Offset,
  IN UINT32       Count,
  IN CONST CHAR8  *Name
  )
{
  UINT32  Index;
  UINT32  Column;

  Print (L"  %a 0x%03x, %u words\n", Name, Offset, Count);
  for (Index = 0; Index < Count; Index += 4) {
    Print (L"    %04x:", Offset + Index * sizeof (UINT32));
    for (Column = 0; (Column < 4) && (Index + Column < Count); Column++) {
      Print (L" %08x", UfsRead32 (Base, Offset + (Index + Column) * sizeof (UINT32)));
    }

    Print (L"\n");
  }
}

/**
  打印主控的厂商寄存器与 PHY 的关键窗口，只读。

  `PCS not ready` 之后要分清两件事：PHY 的寄存器接口是不是还在回应（看窗口里是不是刚
  写进去的值），以及主控是不是还把 PHY 按在复位里（看 CFG1 的 BIT(1)）。前者失败说明
  时钟、电源域或窗口映射有问题，后者失败就是复位没有放开。
**/
STATIC
VOID
PrintUfsRegisters (
  VOID
  )
{
  UINT64  Hc;
  UINT64  Phy;
  UINT32  Param0;
  UINT32  Cfg1;

  if (!UfsMapWindowBase (UFS_HC_BASE, &Hc)) {
    return;
  }

  Param0 = UfsRead32 (Hc, UFS_HC_PARAM0_OFFSET);
  Cfg1   = UfsRead32 (Hc, UFS_HC_CFG1_OFFSET);
  Print (L"UFS HC 0x%lx\n", UFS_HC_BASE);
  Print (L"  IS 0x%08x  HCS 0x%08x  HCE 0x%08x\n",
    UfsRead32 (Hc, UFS_HC_IS_OFFSET),
    UfsRead32 (Hc, UFS_HC_STATUS_OFFSET),
    UfsRead32 (Hc, UFS_HC_ENABLE_OFFSET)
    );
  Print (L"  CAP 0x%08x  VER 0x%08x\n",
    UfsRead32 (Hc, UFS_HC_CAP_OFFSET),
    UfsRead32 (Hc, UFS_HC_VER_OFFSET)
    );
  Print (L"  PARAM0 0x%08x  max HS gear %u\n", Param0, (Param0 & UFS_PARAM0_MAX_HS_GEAR) >> 4);
  Print (L"  CFG1 0x%08x  QUNIPRO_SEL %u  PHY_SOFT_RESET %u  DEV_REF_CLK %u\n",
    Cfg1,
    (Cfg1 & UFS_CFG1_QUNIPRO_SEL) != 0,
    (Cfg1 & UFS_CFG1_PHY_RESET) != 0,
    (Cfg1 & UFS_CFG1_DEV_REF_CLK) != 0
    );

  if (!UfsMapWindowBase (UFS_PHY_BASE, &Phy)) {
    return;
  }

  Print (L"UFS PHY 0x%lx\n", UFS_PHY_BASE);
  PrintRegisterBlock (Phy, UFS_PHY_SERDES_OFFSET, 8, "SerDes COM low");
  PrintRegisterBlock (Phy, UFS_PHY_SERDES_OFFSET + 0x090, 40, "SerDes COM PLL");
  PrintRegisterBlock (Phy, UFS_PHY_TX_OFFSET, 8, "TX lane 0");
  PrintRegisterBlock (Phy, UFS_PHY_RX_OFFSET, 12, "RX lane 0");
  PrintRegisterBlock (Phy, UFS_PHY_PCS_OFFSET, 8, "PCS");
  Print (
    L"  PCS READY_STATUS 0x%08x  TX_MID_TERM_CTRL1 0x%08x  MULTI_LANE_CTRL1 0x%08x\n",
    UfsRead32 (Phy, UFS_PHY_PCS_OFFSET + UFS_PCS_READY_STATUS),
    UfsRead32 (Phy, UFS_PHY_PCS_OFFSET + UFS_PCS_TX_MID_TERM1),
    UfsRead32 (Phy, UFS_PHY_PCS_OFFSET + UFS_PCS_MULTI_LANE1)
    );
  Print (
    L"  TX_LANE_MODE_1 0x%08x (0x484)\n",
    UfsRead32 (Phy, UFS_PHY_TX_OFFSET + 0x084)
    );
  // SerDes 的 PLL 锁定位：不在锁上时 PCS 不会就绪
  Print (
    L"  COM C_READY_STATUS (PLL) 0x%08x (0x178)\n",
    UfsRead32 (Phy, UFS_PHY_SERDES_OFFSET + 0x178)
    );
}

/**
  按窗口偏移读或写一个 32 位寄存器，写入时读回。

  用来在 Shell 里对照上游写序，不必为了一个常数重烧固件：例如把 U-Boot 的 HS 覆盖表
  写进 PHY，再看 PCS 是否就绪。省掉值时只读。

  @param[in]  LoadedImage  本映像的 LoadedImage
  @param[in]  Physical     窗口的物理基址
  @param[in]  Size         窗口长度
  @param[in]  Name         命令名，用在提示里

  @retval TRUE   已读或已写
  @retval FALSE  参数缺失或不合法
**/
STATIC
BOOLEAN
WriteUfsRegister (
  IN EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage,
  IN UINT64                     Physical,
  IN UINT64                     Size,
  IN CONST CHAR16               *Name
  )
{
  UINT64  Base;
  UINT64  Offset;
  UINT64  Value;
  BOOLEAN HasValue;

  if (!HexArgument (LoadedImage, 2, &Offset)) {
    Print (L"usage: %s <offset> [value], both hexadecimal\n", Name);
    return FALSE;
  }

  if ((Offset + sizeof (UINT32) > Size) || ((Offset & (sizeof (UINT32) - 1)) != 0)) {
    Print (L"offset 0x%lx outside the window or not word aligned\n", Offset);
    return FALSE;
  }

  HasValue = HexArgument (LoadedImage, 3, &Value);
  if (!UfsMapWindowBase (Physical, &Base)) {
    return FALSE;
  }

  if (!HasValue) {
    Print (
      L"read 0x%lx (0x%lx + 0x%lx) = 0x%08x\n",
      Physical + Offset,
      Physical,
      Offset,
      UfsRead32 (Base, (UINT32)Offset)
      );
    return TRUE;
  }

  Print (
    L"write 0x%08x to 0x%lx (0x%lx + 0x%lx)\n",
    (UINT32)Value,
    Physical + Offset,
    Physical,
    Offset
    );
  UfsWrite32 (Base, (UINT32)Offset, (UINT32)Value);
  Print (L"  readback 0x%08x\n", UfsRead32 (Base, (UINT32)Offset));
  return TRUE;
}

/**
  打印 UIC 通道可见的控制器状态，只读。

  HCS 的四个位把故障分成四段：DP 说明设备是否在总线上，UTRLRDY
  说明传输请求表就绪（时钟与寄存器窗口可写），UCRDY 说明 UIC 命令就绪。
  IS.UCCS 残留为 1 说明上一条 UIC 命令还在完成状态里。
**/
STATIC
VOID
PrintUicState (
  VOID
  )
{
  UINT64  Base;
  UINT32  Cap;
  UINT32  Hcs;
  UINT32  Hce;
  UINT32  Is;

  if (!UfsControllerBase (&Base)) {
    return;
  }

  Cap = UfsRead32 (Base, UFS_HC_CAP_OFFSET);
  Hcs = UfsRead32 (Base, UFS_HC_STATUS_OFFSET);
  Hce = UfsRead32 (Base, UFS_HC_ENABLE_OFFSET);
  Is  = UfsRead32 (Base, UFS_HC_IS_OFFSET);

  Print (L"CAP 0x%08x  VER 0x%08x\n", Cap, UfsRead32 (Base, UFS_HC_VER_OFFSET));
  // CAP 的 NUTRS 在 0:4，NUTMRS 在 16:18，64 位寻址在 24
  Print (
    L"  UTRs %u, UTMRs %u, 64-bit addressing %u\n",
    (Cap & 0x1F) + 1,
    ((Cap >> 16) & 0x7) + 1,
    (Cap >> 24) & 0x1
    );
  Print (
    L"HCS 0x%08x  DP %u  UTRLRDY %u  UTMRLRDY %u  UCRDY %u\n",
    Hcs,
    (Hcs & UFS_HCS_DP) != 0,
    (Hcs & UFS_HCS_UTRLRDY) != 0,
    (Hcs & UFS_HCS_UTMRLRDY) != 0,
    (Hcs & UFS_HCS_UCRDY) != 0
    );
  Print (L"HCE 0x%08x  HCE %u\n", Hce, (Hce & UFS_HCE_EN) != 0);
  Print (L"IS  0x%08x  UCCS %u\n", Is, (Is & UFS_IS_UCCS) != 0);
}

/**
  轮询 IS.UCCS，等一条 UIC 命令完成。

  @param[in]  Base  控制器窗口基址

  @retval TRUE   已完成
  @retval FALSE  200 ms 内没有完成
**/
STATIC
BOOLEAN
UfsPollUicComplete (
  IN UINT64  Base
  )
{
  UINT32  Index;

  for (Index = 0; Index < UFS_POLL_MAX_COUNT; Index++) {
    if ((UfsRead32 (Base, UFS_HC_IS_OFFSET) & UFS_IS_UCCS) != 0) {
      return TRUE;
    }

    gBS->Stall (UFS_POLL_STEP_US);
  }

  return FALSE;
}

/**
  发一条 UIC 命令并读回结果。

  UIC 通道只写 UICCMDARG1..3 与 UICCMD、再轮询 IS.UCCS，全程不经过 DMA。它因此
  能把链路层与数据通道分开：UCRDY 起不来是时钟、电源域或寄存器窗口，命令完成而
  结果码非零是 UniPro 或设备侧，命令完成且结果为零则 UIC 通道本身正常。

  @param[in]  Base     控制器窗口基址
  @param[in]  Opcode   UIC 命令码
  @param[in]  Arg1     命令参数 1；DME_GET 在这里放 ``MIB << 16``
  @param[in]  Arg3     命令参数 3；DME_SET 的取值，DME_GET 传 0
  @param[out] Result2  读回的参数 2，低字节是结果码
  @param[out] Result3  读回的参数 3，DME_GET 的取值在这里

  @retval TRUE   命令已完成
  @retval FALSE  控制器未就绪或命令未完成
**/
STATIC
BOOLEAN
UfsRunUicCommand (
  IN  UINT64  Base,
  IN  UINT32  Opcode,
  IN  UINT32  Arg1,
  IN  UINT32  Arg3,
  OUT UINT32  *Result2,
  OUT UINT32  *Result3
  )
{
  UINT32  Hcs;
  UINT32  Is;

  *Result2 = 0;
  *Result3 = 0;

  // 规范要求 HCS.UCRDY 为 1 时才写 UICCMD
  Hcs = UfsRead32 (Base, UFS_HC_STATUS_OFFSET);
  if ((Hcs & UFS_HCS_UCRDY) == 0) {
    Print (L"  HCS 0x%08x, UCRDY clear: UIC command skipped\n", Hcs);
    return FALSE;
  }

  // UCCS 是写 1 清零的完成位，先把上一轮的完成清掉
  Is = UfsRead32 (Base, UFS_HC_IS_OFFSET);
  if ((Is & UFS_IS_UCCS) != 0) {
    UfsWrite32 (Base, UFS_HC_IS_OFFSET, UFS_IS_UCCS);
  }

  Print (L"  UIC opcode 0x%02x arg1 0x%08x arg3 0x%08x\n", Opcode, Arg1, Arg3);
  UfsWrite32 (Base, UFS_HC_UIC_ARG1_OFFSET, Arg1);
  UfsWrite32 (Base, UFS_HC_UIC_ARG3_OFFSET, Arg3);
  UfsWrite32 (Base, UFS_HC_UIC_ARG2_OFFSET, 0);
  UfsWrite32 (Base, UFS_HC_UIC_CMD_OFFSET, Opcode);

  if (!UfsPollUicComplete (Base)) {
    Print (L"  UIC command did not complete, IS 0x%08x\n", UfsRead32 (Base, UFS_HC_IS_OFFSET));
    return FALSE;
  }

  *Result2 = UfsRead32 (Base, UFS_HC_UIC_ARG2_OFFSET);
  *Result3 = UfsRead32 (Base, UFS_HC_UIC_ARG3_OFFSET);
  Print (L"  result code %u, arg3 0x%08x\n", *Result2 & 0xFF, *Result3);
  return TRUE;
}

/**
  依次发 DME_LINKSTARTUP 与若干 DME_GET，把链路层的结果打出来。

  这是探针里唯一一处会改变控制器状态的命令：链路启动会重新训练 PHY 与 UniPro。
  已经启动过链路的控制器上再发一次是允许的（Linux 的重新初始化也走这条命令），
  但它会打断正在进行的传输，因此放在单独的子命令里。
**/
STATIC
VOID
RunUicLinkStartup (
  VOID
  )
{
  UINT64                   Base;
  UINT32                   Hcs;
  UINT32                   Hce;
  UINT32                   Arg2;
  UINT32                   Arg3;
  UINT32                   Index;
  CONST UFS_UIC_ATTRIBUTE  *Attribute;

  if (!UfsControllerBase (&Base)) {
    return;
  }

  Hce = UfsRead32 (Base, UFS_HC_ENABLE_OFFSET);
  Print (L"HCE 0x%08x\n", Hce);
  if ((Hce & UFS_HCE_EN) == 0) {
    // UfsPassThruDxe 没有绑上时 HCE 可能还是 0，UIC 命令在那种状态下无法发出
    Print (L"write HCE=1 to 0x%lx\n", Base + UFS_HC_ENABLE_OFFSET);
    UfsWrite32 (Base, UFS_HC_ENABLE_OFFSET, UFS_HCE_EN);
    Hcs = 0;
    for (Index = 0; Index < UFS_POLL_MAX_COUNT; Index++) {
      Hcs = UfsRead32 (Base, UFS_HC_STATUS_OFFSET);
      if ((Hcs & UFS_HCS_UCRDY) != 0) {
        break;
      }

      gBS->Stall (UFS_POLL_STEP_US);
    }

    Print (L"  HCS 0x%08x after enabling\n", Hcs);
    if ((Hcs & UFS_HCS_UCRDY) == 0) {
      Print (L"UCRDY never came up: clocks, power domain or register window\n");
      return;
    }
  }

  Print (L"DME_LINKSTARTUP:\n");
  if (!UfsRunUicCommand (Base, UFS_UIC_DME_LINK_STARTUP, 0, 0, &Arg2, &Arg3)) {
    return;
  }

  if ((Arg2 & 0xFF) != 0) {
    Print (L"link startup failed with code %u\n", Arg2 & 0xFF);
    return;
  }

  Print (L"DME_GET attributes:\n");
  for (Index = 0; Index < ARRAY_SIZE (mUicAttributes); Index++) {
    Attribute = &mUicAttributes[Index];
    if (!UfsRunUicCommand (Base, UFS_UIC_DME_GET, Attribute->Mib << 16, 0, &Arg2, &Arg3)) {
      return;
    }

    Print (L"    %a = %u\n", Attribute->Name, Arg3 & 0xFF);
  }
}

/**
  只读取 UniPro 的链路参数，不发 DME_LINKSTARTUP。

  吞吐异常时要先分清是链路模式还是数据通路：每条 4 KiB 命令约 7.8 ms，折合约
  600 KB/s，而 PWM 与 HS 两种模式的速率相差一个数量级以上。链路已经启动的情况下
  DME_GET 不碰数据通路，跑在传输中间也不会打断它。
**/
STATIC
VOID
PrintUicGears (
  VOID
  )
{
  UINT64                   Base;
  UINT32                   Arg2;
  UINT32                   Arg3;
  UINTN                    Index;
  CONST UFS_UIC_ATTRIBUTE  *Attribute;

  if (!UfsControllerBase (&Base)) {
    return;
  }

  Print (L"DME_GET attributes:\n");
  for (Index = 0; Index < ARRAY_SIZE (mUicAttributes); Index++) {
    Attribute = &mUicAttributes[Index];
    if (!UfsRunUicCommand (Base, UFS_UIC_DME_GET, Attribute->Mib << 16, 0, &Arg2, &Arg3)) {
      return;
    }

    Print (L"  %a = %u (result %u)\n", Attribute->Name, Arg3 & 0xFF, Arg2 & 0xFF);
  }
}

/**
  按命令行给的 MIB 发一条 DME 命令。

  换档失败时要分清是哪一条属性被拒、还是换档请求本身被拒：DME_SET 的取值、结果码与
  HCS 的 UPMCRS 一起看就能分开。``peer`` 对设备侧的属性下命令，其余只碰本端。

  用法：``dme <get|peer|set> <mib> [value]``，mib 与 value 都是十六进制。
**/
STATIC
VOID
RunDmeCommand (
  IN EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage
  )
{
  UINT64  Base;
  UINT64  Mib;
  UINT64  Value;
  UINT32  Opcode;
  UINT32  Arg2;
  UINT32  Arg3;
  CHAR16  Action[16];

  if (!ArgumentToken (LoadedImage, 2, Action, ARRAY_SIZE (Action)) ||
      !HexArgument (LoadedImage, 3, &Mib))
  {
    Print (L"dme <get|peer|set|peerset> <mib> [value]\n");
    return;
  }

  Value = 0;
  if (StrCmp (Action, L"get") == 0) {
    Opcode = UFS_UIC_DME_GET;
  } else if (StrCmp (Action, L"peer") == 0) {
    Opcode = UFS_UIC_DME_PEER_GET;
  } else if (StrCmp (Action, L"set") == 0) {
    Opcode = UFS_UIC_DME_SET;
    if (!HexArgument (LoadedImage, 4, &Value)) {
      Print (L"dme set <mib> <value>\n");
      return;
    }
  } else if (StrCmp (Action, L"peerset") == 0) {
    Opcode = UFS_UIC_DME_PEER_SET;
    if (!HexArgument (LoadedImage, 4, &Value)) {
      Print (L"dme peerset <mib> <value>\n");
      return;
    }
  } else {
    Print (L"dme <get|peer|set|peerset> <mib> [value]\n");
    return;
  }

  if (!UfsControllerBase (&Base)) {
    return;
  }

  if (!UfsRunUicCommand (Base, Opcode, (UINT32)Mib << 16, (UINT32)Value, &Arg2, &Arg3)) {
    return;
  }

  Print (
    L"  result 0x%02x UPMCRS 0x%x arg3 0x%08x\n",
    Arg2 & 0xFF,
    (UfsRead32 (Base, UFS_HC_STATUS_OFFSET) >> 8) & 0x7,
    Arg3
    );
}

/**
  换档试验里 `Step` 的中文名字，失败时直接看出断在哪一步。

  @param[in]  Step  `UFS_QCOM_TRIAL_STEP` 的取值

  @return 常量字符串
**/
STATIC
CONST CHAR16 *
TrialStepName (
  IN UINT32  Step
  )
{
  switch (Step) {
    case UfsQcomTrialStopController:
      return L"stop controller";
    case UfsQcomTrialPhyInit:
      return L"write PHY tables";
    case UfsQcomTrialStartController:
      return L"start controller";
    case UfsQcomTrialLinkStartup:
      return L"link startup";
    case UfsQcomTrialRebind:
      return L"waiting for the rebind";
    case UfsQcomTrialSwitch:
      return L"power mode change";
    case UfsQcomTrialDone:
      return L"done";
    default:
      return L"?";
  }
}

/**
  打印一份试验报告。

  @param[in]  Report  读数
**/
STATIC
VOID
PrintTrialReport (
  IN UFS_QCOM_TRIAL_REPORT  *Report
  )
{
  Print (
    L"  status %r, stopped at %u (%s), after %lu us\n",
    Report->Status,
    Report->Step,
    TrialStepName (Report->Step),
    Report->ElapsedMicros
    );
  Print (
    L"  caps host HS-G%u, device HS-G%u, %u lanes\n",
    Report->HostGear,
    Report->DeviceGear,
    Report->Lanes
    );
  Print (
    L"  local power mode 0x%04x, HS-G%u, %u lanes, M-TX FSM %u M-RX FSM %u\n",
    Report->LocalPwrMode,
    Report->LocalGear,
    Report->LocalLanes,
    Report->LocalTxFsm,
    Report->LocalRxFsm
    );
  if (Report->PeerAnswered) {
    Print (L"  peer power mode 0x%04x, HS-G%u\n", Report->PeerPwrMode, Report->PeerGear);
  } else {
    Print (L"  the peer does not answer\n");
  }

  Print (
    L"  IS 0x%08x HCS 0x%08x UECPA 0x%08x UECDL 0x%08x UECDME 0x%08x\n",
    Report->Is,
    Report->Hcs,
    Report->Uecpa,
    Report->Uecdl,
    Report->Uecdme
    );
}

/**
  取控制器句柄与它的试验协议。

  @param[out] Handle   控制器句柄
  @param[out] Control  试验协议

  @retval EFI_SUCCESS  两者都已取得
  @retval 其余         查找失败时的状态
**/
STATIC
EFI_STATUS
LocateControlProtocol (
  OUT EFI_HANDLE                 *Handle,
  OUT UFS_QCOM_CONTROL_PROTOCOL  **Control
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  *Handles;
  UINTN       Count;

  Handles = NULL;
  Count   = 0;
  Status  = gBS->LocateHandleBuffer (
                    ByProtocol,
                    &gUfsQcomControlProtocolGuid,
                    NULL,
                    &Count,
                    &Handles
                    );
  if (EFI_ERROR (Status) || (Count == 0)) {
    return EFI_ERROR (Status) ? Status : EFI_NOT_FOUND;
  }

  Status = gBS->HandleProtocol (Handles[0], &gUfsQcomControlProtocolGuid, (VOID **)Control);
  if (!EFI_ERROR (Status)) {
    *Handle = Handles[0];
  }

  FreePool (Handles);
  return Status;
}

/**
  跑一轮换档试验。

  动作分两段，与开机路径对齐：驱动先把 PHY 表按参数重写、把链路拉回 PWM-G1，然后把参数
  暂存起来（`ArmTrial`）；探针随即断开并重新绑定控制器，UfsPassThruDxe 走一遍链路启动与
  设备初始化，驱动在 `EdkiiUfsHcPostLinkStartup` 里按暂存的参数换档；最后探针用
  `ReadTrialReport` 取走读数。之所以绕一圈，是因为设备初始化之前换档时对端不应答，
  连本机能换到 G3 的组合也会失败。

  用法：``trial <gear> <rate> [adapt] [flags] [hsband] [linecfg]``，参数都是十六进制。rate
  是 1（Rate A）或 2（Rate B）；adapt 省略时为 0，表示按档位取；flags 的位：1 = G4 的
  PCS 档位带写 0xFF/0x1B，2 = 不做对端 `PA_TACTIVATE` 调优，4 = 不写
  `PA_PEERRXHSADAPTINITIAL`，8 = 链路启动前写 `PA_LOCAL_TX_LCC_ENABLE = 0`，16 =
  链路启动前写 `DME_VS_CORE_CLK_CTRL` 与 `PA_VS_CORE_CLK_40NS_CYCLES`，32 = 不写
  TX 档位带（保留 PHY 复位值）。hsband 直接写进 `TX_HS_GEAR_BAND`，省略时按 flags 选；
  linecfg 取 1 关掉 RX LineCfg、2 打开，省略时不动它。

  @param[in]  LoadedImage  本映像的 LoadedImage
**/
STATIC
VOID
RunGearTrial (
  IN EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage
  )
{
  EFI_STATUS                 Status;
  EFI_HANDLE                 Handle;
  UFS_QCOM_CONTROL_PROTOCOL  *Control;
  UFS_QCOM_GEAR_TRIAL        Trial;
  UFS_QCOM_TRIAL_REPORT      Report;
  UINT64                     Gear;
  UINT64                     Rate;
  UINT64                     Adapt;
  UINT64                     Flags;
  UINT64                     Value;

  if (!HexArgument (LoadedImage, 2, &Gear) || !HexArgument (LoadedImage, 3, &Rate)) {
    Print (L"trial <gear> <rate> [adapt] [flags] [hsband] [linecfg]\n");
    Print (L"  gear 2..4, rate 1 = Rate A, 2 = Rate B, all hexadecimal\n");
    Print (L"  flags 1 = PCS gear band 0xFF/0x1B, 2 = keep the peer PA_TACTIVATE, 4 = skip PA_PEERRXHSADAPTINITIAL\n");
    Print (L"        8 = clear PA_LOCAL_TX_LCC_ENABLE before link startup, 16 = write the core clock attributes\n");
    Print (L"        32 = leave the TX gear band at its PHY reset value\n");
    Print (L"  hsband overrides TX_HS_GEAR_BAND with a raw value, linecfg 1 = disable RX LineCfg, 2 = enable\n");
    return;
  }

  Adapt = 0;
  Flags = 0;
  (VOID)HexArgument (LoadedImage, 4, &Adapt);
  (VOID)HexArgument (LoadedImage, 5, &Flags);

  Status = LocateControlProtocol (&Handle, &Control);
  if (EFI_ERROR (Status)) {
    Print (L"UfsQcom control protocol: %r\n", Status);
    return;
  }

  ZeroMem (&Trial, sizeof (Trial));
  Trial.Gear    = (UINT32)Gear;
  Trial.Series  = (UINT32)Rate;
  Trial.Adapt   = (UINT32)Adapt;
  Trial.Flags   = (UINT32)Flags;
  Trial.Band    = UFS_QCOM_BAND_RAW_UNSET;
  Trial.LineCfg = UFS_QCOM_LINECFG_KEEP;
  if (HexArgument (LoadedImage, 6, &Value)) {
    Trial.Band = (UINT32)Value;
  }

  if (HexArgument (LoadedImage, 7, &Value)) {
    Trial.LineCfg = (UINT32)Value;
  }

  Print (
    L"trial gear HS-G%u, rate %c, adapt 0x%x, flags 0x%x, hsband 0x%x, linecfg %u\n",
    Trial.Gear,
    (Trial.Series == UFS_QCOM_HS_RATE_A) ? 'A' : 'B',
    Trial.Adapt,
    Trial.Flags,
    Trial.Band,
    Trial.LineCfg
    );

  Status = Control->ArmTrial (Control, &Trial, &Report);
  if (EFI_ERROR (Status)) {
    PrintTrialReport (&Report);
    return;
  }

  Print (L"  armed at step %u (%s), rebinding the controller\n", Report.Step, TrialStepName (Report.Step));

  // 重新绑定控制器：UfsPassThruDxe 会重建链路、做完设备初始化，再调平台回调。这里故意
  // 不递归：递归会把 ScsiDisk 一并绑上，而链路已断时它的媒体检查没有退出条件，整条命令
  // 就停在盘那一层，报告永远拿不到。要块设备时在 Shell 里跑 `connect -r`
  Status = gBS->DisconnectController (Handle, NULL, NULL);
  Print (L"  disconnect: %r\n", Status);
  if (EFI_ERROR (Status)) {
    Print (L"  the controller was not disconnected, the trial did not run\n");
    return;
  }

  Status = gBS->ConnectController (Handle, NULL, NULL, FALSE);
  Print (L"  connect: %r\n", Status);

  Status = Control->ReadTrialReport (Control, &Report);
  if (EFI_ERROR (Status)) {
    Print (L"  report: %r, the rebind did not reach the power mode change\n", Status);
    return;
  }

  PrintTrialReport (&Report);
  Print (L"  run connect -r for the block devices, then map -r\n");
}

/**
  只把链路恢复到 PWM-G1。

  用法：``recover <rate> [flags]``，两个参数都是十六进制。rate 是 1（Rate A）或 2
  （Rate B）；flags 的位 1、32 与 `trial` 同义，选 PHY 的 TX 档位带写法。一次失败的
  换档之后对端可能停在 HS 一侧，这条命令把它叫回来而不动控制器的绑定。

  @param[in]  LoadedImage  本映像的 LoadedImage
**/
STATIC
VOID
RunLinkRecovery (
  IN EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage
  )
{
  EFI_STATUS                 Status;
  EFI_HANDLE                 Handle;
  UFS_QCOM_CONTROL_PROTOCOL  *Control;
  UFS_QCOM_TRIAL_REPORT      Report;
  UINT64                     Rate;
  UINT64                     Flags;

  if (!HexArgument (LoadedImage, 2, &Rate)) {
    Print (L"recover <rate> [flags]\n");
    Print (L"  rate 1 = Rate A, 2 = Rate B, both hexadecimal\n");
    Print (L"  flags 1 = PCS gear band 0xFF/0x1B, 32 = leave the TX gear band at its reset value\n");
    return;
  }

  Flags = 0;
  (VOID)HexArgument (LoadedImage, 3, &Flags);

  Status = LocateControlProtocol (&Handle, &Control);
  if (EFI_ERROR (Status)) {
    Print (L"UfsQcom control protocol: %r\n", Status);
    return;
  }

  Print (L"recover rate %c, flags 0x%x\n", (Rate == UFS_QCOM_HS_RATE_A) ? 'A' : 'B', (UINT32)Flags);

  Status = Control->RecoverLink (Control, (UINT32)Rate, (UINT32)Flags, &Report);
  PrintTrialReport (&Report);
  if (!EFI_ERROR (Status)) {
    Print (L"  the link is back in PWM-G1\n");
  }
}

/**
  打印 XBL 日志缓冲区里的可打印串。

  XBL 在每次启动的开头记下复位原因与各阶段进度，崩溃之后的下一轮启动里，这一段
  能分清是看门狗、PSCI 复位还是安全违规。缓冲区是平台映射里预留的
  ``XBL Log Buffer``（0x80884000 + 0x14000）。
**/
STATIC
VOID
PrintXblLog (
  VOID
  )
{
  CONST UINT8  *Region;
  UINTN        Offset;
  CHAR8        Text[81];
  UINTN        Length;
  UINTN        Printed;
  UINT8        Byte;

  Region  = (CONST UINT8 *)(UINTN)XBL_LOG_BASE;
  Length  = 0;
  Printed = 0;
  for (Offset = 0; Offset < XBL_LOG_SIZE; Offset++) {
    Byte = Region[Offset];
    if ((Byte >= 0x20) && (Byte < 0x7F)) {
      if (Length < sizeof (Text) - 1) {
        Text[Length++] = (CHAR8)Byte;
      }

      continue;
    }

    if (Length >= 8) {
      Text[Length] = '\0';
      Print (L"%a\n", Text);
      Printed++;
      if (Printed >= 400) {
        Print (L"-- truncated --\n");
        return;
      }
    }

    Length = 0;
  }
}

/**
  列出已装出 LoadedImage 的映像与基址。DxeCore 报「Image at <基址> start failed」
  时，用它按地址认出是哪个驱动。
**/
STATIC
VOID
PrintLoadedImages (
  VOID
  )
{
  EFI_STATUS                 Status;
  EFI_HANDLE                 *Handles;
  UINTN                      Count;
  UINTN                      Index;
  EFI_LOADED_IMAGE_PROTOCOL  *Loaded;
  CHAR16                     *Text;

  Handles = NULL;
  Count   = 0;
  Status  = gBS->LocateHandleBuffer (
                   ByProtocol,
                   &gEfiLoadedImageProtocolGuid,
                   NULL,
                   &Count,
                   &Handles
                   );
  if (EFI_ERROR (Status)) {
    Print (L"LoadedImage handles: %r\n", Status);
    return;
  }

  for (Index = 0; Index < Count; Index++) {
    Loaded = NULL;
    Status = gBS->HandleProtocol (Handles[Index], &gEfiLoadedImageProtocolGuid, (VOID **)&Loaded);
    if (EFI_ERROR (Status) || (Loaded == NULL)) {
      continue;
    }

    Text = ConvertDevicePathToText (Loaded->FilePath, FALSE, FALSE);
    Print (
      L"  0x%08lx  0x%08lx  %s\n",
      (UINT64)(UINTN)Loaded->ImageBase,
      (UINT64)Loaded->ImageSize,
      Text != NULL ? Text : L"(no path)"
      );
    if (Text != NULL) {
      FreePool (Text);
    }
  }

  FreePool (Handles);
}

// 过滤日志时保留的关键字，一律按小写比较。DxeCore 的池分配与内存描述符流水账
// 占满整个区域，与 UFS 栈无关，一次全吐出来还会把 USB 串口的发送缓冲冲掉。
// 异常现场也在这一组里：寄存器转储走 DEBUG，与驱动日志进了同一块区域。
// cdb、ocs 与 sense 指向补丁 0024 的失败 UPIU 明细，开头的缩进使它们不含其他关键字
STATIC CONST CHAR8  *mLogKeywords[] = {
  "ufs", "phy", "scsi", "blockio", "hce", "hcs", "uic", "dme",
  "start failed", "unsupported", "error", "fail", "timeout",
  "exception", "synchronous", "esr", "elr", " pc 0x", "stack dump",
  "  x", "  v", "  sp 0x", "cdb", "ocs", "sense"
};

// 单行超过这个长度时截断，避免某条日志把缓冲撑爆
#define LOG_LINE_PRINT_MAX 160
// 最多打印这么多条命中的行，超出部分只报数量。异常转储的寄存器与栈回溯占 40 行上下
#define LOG_MATCH_MAX      90
// 尾部原文的字节数，用来看日志写到哪一步停下
#define LOG_TAIL_SIZE      400

STATIC
CHAR8
ToLowerAscii (
  IN CHAR8  Ch
  )
{
  if ((Ch >= 'A') && (Ch <= 'Z')) {
    return (CHAR8)(Ch - 'A' + 'a');
  }

  return Ch;
}

/**
  判断一行日志里是否出现关键字，比较时忽略大小写。

  @param[in] Line    行首
  @param[in] Length  行内字节数，不含换行

  @retval TRUE   命中至少一个关键字
  @retval FALSE  没有命中
**/
STATIC
BOOLEAN
LogLineMatches (
  IN CONST CHAR8  *Line,
  IN UINTN        Length
  )
{
  UINTN  Key;
  UINTN  Index;
  UINTN  KeyIndex;
  UINTN  KeyLength;

  for (Key = 0; Key < ARRAY_SIZE (mLogKeywords); Key++) {
    KeyLength = AsciiStrLen (mLogKeywords[Key]);
    for (Index = 0; (Index + KeyLength) <= Length; Index++) {
      for (KeyIndex = 0; KeyIndex < KeyLength; KeyIndex++) {
        if (ToLowerAscii (Line[Index + KeyIndex]) != mLogKeywords[Key][KeyIndex]) {
          break;
        }
      }

      if (KeyIndex == KeyLength) {
        return TRUE;
      }
    }
  }

  return FALSE;
}

/**
  把一段日志正文送进控制台。USB 串口的发送缓冲比一次 4000 字节的输出小不少，
  连续写入会丢字节，所以按行打印并在行间留出一点时间让发送队列排空。

  @param[in] Data    要打印的字节
  @param[in] Length  字节数
  @param[in] Text    长度至少 Length + 4 的临时缓冲
**/
STATIC
VOID
PrintLogBytes (
  IN CONST UINT8  *Data,
  IN UINTN        Length,
  IN CHAR8        *Text
  )
{
  UINTN  Offset;
  UINTN  LineLength;

  Offset = 0;
  while (Offset < Length) {
    LineLength = 0;
    while ((Offset + LineLength < Length) && (Data[Offset + LineLength] != '\n')) {
      LineLength++;
    }

    if (LineLength > LOG_LINE_PRINT_MAX) {
      LineLength = LOG_LINE_PRINT_MAX;
    }

    CopyMem (Text, Data + Offset, LineLength);
    Text[LineLength]     = '\n';
    Text[LineLength + 1] = '\0';
    Print (L"%a", Text);
    gBS->Stall (2000);

    Offset += LineLength;
    // 跳过被截断的剩余部分
    while ((Offset < Length) && (Data[Offset] != '\n')) {
      Offset++;
    }

    Offset++;
  }
}

/**
  打印 DEBUG 落内存区域的内容。区域由 MemorySerialPortLib 写入，跨 SoC 复位保留，
  被复位带走的驱动因此能在下一次启动里被读到。

  整段原文有 32 KiB，一次送给串口只过来约两千字节，所以这里只打印与 UFS 栈相关的行，
  再附上区域末尾几百字节。区域写满时，末尾就是日志中断的位置。
**/
STATIC
VOID
PrintDebugLog (
  VOID
  )
{
  LOG_REGION_HEADER  *Header;
  CONST UINT8        *Data;
  UINTN              Capacity;
  UINTN              Length;
  UINTN              Offset;
  UINTN              LineStart;
  UINTN              LineLength;
  UINTN              Matches;
  UINTN              TailStart;
  CHAR8              *Text;

  Header = (LOG_REGION_HEADER *)(UINTN)LOG_REGION_BASE;
  if ((Header->Magic != LOG_REGION_MAGIC) || (Header->Size != LOG_REGION_SIZE)) {
    Print (L"debug log: no buffer (magic 0x%08x size 0x%08x)\n", Header->Magic, Header->Size);
    return;
  }

  Capacity = LOG_REGION_SIZE - sizeof (*Header);
  Length   = Header->Written < Capacity ? (UINTN)Header->Written : Capacity;
  Data     = (CONST UINT8 *)(UINTN)LOG_REGION_BASE + sizeof (*Header);
  Print (L"debug log: %u of %u bytes\n", Length, Capacity);

  Text = AllocatePool (LOG_LINE_PRINT_MAX + 4);
  if (Text == NULL) {
    return;
  }

  Print (L"matching lines:\n");
  Matches   = 0;
  LineStart = 0;
  for (Offset = 0; Offset <= Length; Offset++) {
    if ((Offset < Length) && (Data[Offset] != '\n')) {
      continue;
    }

    LineLength = Offset - LineStart;
    // 超长行多半是内存描述符或池分配记录，只在关键字命中时截断打印
    if ((LineLength > 0) && LogLineMatches ((CONST CHAR8 *)Data + LineStart, LineLength)) {
      Matches++;
      if (Matches <= LOG_MATCH_MAX) {
        PrintLogBytes (Data + LineStart, LineLength, Text);
      }
    }

    LineStart = Offset + 1;
  }

  if (Matches > LOG_MATCH_MAX) {
    Print (L"-- %u more matching lines\n", Matches - LOG_MATCH_MAX);
  } else if (Matches == 0) {
    Print (L"-- none\n");
  }

  // 末尾原文：区域满时这里就是写入停下的位置
  TailStart = Length > LOG_TAIL_SIZE ? Length - LOG_TAIL_SIZE : 0;
  Print (L"tail from %u:\n", TailStart);
  PrintLogBytes (Data + TailStart, Length - TailStart, Text);

  FreePool (Text);
  Print (L"-- end of debug log --\n");
}

/**
  清空 DEBUG 落内存区域，把「已写字节数」归零。要在启动会弄死设备的驱动之前
  执行，之后写入的日志才会从区域开头开始。
**/
STATIC
VOID
ClearDebugLog (
  VOID
  )
{
  LOG_REGION_HEADER  *Header;

  Header = (LOG_REGION_HEADER *)(UINTN)LOG_REGION_BASE;
  if (Header->Magic != LOG_REGION_MAGIC) {
    Print (L"debug log: no buffer\n");
    return;
  }

  Header->Written = 0;
  Print (L"debug log cleared\n");
}

// 原文导出时每次送出的字节数与行间的等待。USB 串口的发送队排空得比控制台写入慢，
// 一次性把几 KiB 交给它就会丢字节，因此按固定长度分块并在块间留出时间
#define LOG_CHUNK_SIZE   64
#define LOG_CHUNK_STALL  2000

/**
  把一段日志正文按固定长度分块送进控制台，不按行、不截断。

  ``log`` 的过滤会丢与 UFS 无关的行，而补丁 0024 的失败 UPIU 明细、内存描述符与栈内容
  恰恰常在那些行里；需要整段现场时用本函数，字节原样输出。

  @param[in] Data    要打印的字节
  @param[in] Length  字节数
**/
STATIC
VOID
PrintLogChunks (
  IN CONST UINT8  *Data,
  IN UINTN        Length
  )
{
  CHAR8  Text[LOG_CHUNK_SIZE + 1];
  UINTN  Offset;
  UINTN  Chunk;

  for (Offset = 0; Offset < Length; Offset += Chunk) {
    Chunk = Length - Offset;
    if (Chunk > LOG_CHUNK_SIZE) {
      Chunk = LOG_CHUNK_SIZE;
    }

    CopyMem (Text, Data + Offset, Chunk);
    Text[Chunk] = '\0';
    Print (L"%a", Text);
    gBS->Stall (LOG_CHUNK_STALL);
  }
}

/**
  打印 DEBUG 落内存区域的一段原文，不做关键字过滤。

  偏移相对日志正文的起点，长度缺省到已写入的末尾。分块大小与行间等待比 ``log`` 保守，
  整段 32 KiB 取一次大约要十几秒。
**/
STATIC
VOID
PrintDebugLogRange (
  IN EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage
  )
{
  LOG_REGION_HEADER  *Header;
  CONST UINT8        *Data;
  UINTN              Capacity;
  UINTN              Length;
  UINT64             Offset;
  UINT64             Want;

  Header = (LOG_REGION_HEADER *)(UINTN)LOG_REGION_BASE;
  if ((Header->Magic != LOG_REGION_MAGIC) || (Header->Size != LOG_REGION_SIZE)) {
    Print (L"debug log: no buffer (magic 0x%08x size 0x%08x)\n", Header->Magic, Header->Size);
    return;
  }

  if (!HexArgument (LoadedImage, 2, &Offset)) {
    Print (L"usage: lograw <offset> [length], hexadecimal, offset from the first logged byte\n");
    return;
  }

  Capacity = LOG_REGION_SIZE - sizeof (*Header);
  Length   = Header->Written < Capacity ? (UINTN)Header->Written : Capacity;
  Data     = (CONST UINT8 *)(UINTN)LOG_REGION_BASE + sizeof (*Header);
  Print (L"debug log: %u of %u bytes\n", Length, Capacity);

  if (Offset >= Length) {
    Print (L"offset 0x%lx is past the %u bytes written\n", Offset, Length);
    return;
  }

  Want = Length - Offset;
  if (HexArgument (LoadedImage, 3, &Want) && (Want > Length - Offset)) {
    Want = Length - Offset;
  }

  Print (L"range 0x%lx + 0x%lx:\n", Offset, Want);
  PrintLogChunks (Data + Offset, (UINTN)Want);
  Print (L"\n-- end of range --\n");
}

/**
  按物理地址复现一次映射请求，用来分辨「名字查不到」与「整段映射失败」。

  UFS 的 base 是 UFS_MEM_UFS_2LANE_REGS（0x1D80000 起 0x20000）。按地址映射绕开
  名字表，失败就只剩映射范围与映射机制两项原因。

  @retval EFI_SUCCESS  查询已执行；映射本身失败时返回值写在输出里
**/
STATIC
VOID
PrintHwioMapByAddress (
  VOID
  )
{
  STATIC CONST UINT64  Addresses[] = {
    0x0000000001D84000ULL,   // UFS 控制器，落在 base 内的模块偏移 0x4000
    0x0000000001D80000ULL,   // UFS base 起点
    0x0000000000790000ULL,   // PRNG base，GCD 完整覆盖
    0x0000000000100000ULL    // CLK_CTL base，GCD 里没有登记
  };
  EFI_STATUS                 Status;
  VOID                       *Hwio;
  HWIO_MAP_RANGE_BY_ADDRESS  Map;
  UINT64                     Base;
  UINTN                      Index;

  Hwio   = NULL;
  Status = gBS->LocateProtocol (&mHwioGuid, NULL, &Hwio);
  if (EFI_ERROR (Status) || (Hwio == NULL)) {
    Print (L"HWIO protocol: %r\n", Status);
    return;
  }

  Map = *(HWIO_MAP_RANGE_BY_ADDRESS *)((UINT8 *)Hwio + 2 * sizeof (UINT64));
  for (Index = 0; Index < ARRAY_SIZE (Addresses); Index++) {
    Base   = 0;
    Status = Map (Hwio, Addresses[Index], &Base);
    Print (L"HWIO map by address 0x%lx: %r base 0x%lx\n", Addresses[Index], Status, Base);
  }
}

/**
  打印一个寄存器窗口在 GCD 里的登记情况。

  @param[in] Base  窗口起点
  @param[in] Size  窗口长度
**/
STATIC
VOID
PrintMemorySpace (
  IN UINT64  Base,
  IN UINT64  Size
  )
{
  EFI_STATUS                       Status;
  EFI_GCD_MEMORY_SPACE_DESCRIPTOR  Descriptor;
  CONST CHAR8                      *Name;

  Status = gDS->GetMemorySpaceDescriptor (Base, &Descriptor);
  if (EFI_ERROR (Status)) {
    Print (L"  0x%011lx + 0x%05lx  not in GCD (%r)\n", Base, Size, Status);
    return;
  }

  Name = "Unknown";
  if (Descriptor.GcdMemoryType < ARRAY_SIZE (mGcdMemoryTypeName)) {
    Name = mGcdMemoryTypeName[Descriptor.GcdMemoryType];
  }

  Print (
    L"  0x%011lx + 0x%05lx  type %a  attr 0x%lx  descriptor 0x%lx + 0x%lx\n",
    Base,
    Size,
    Name,
    Descriptor.Attributes,
    Descriptor.BaseAddress,
    Descriptor.Length
    );
}

/**
  取命令行里给出的驱动路径。Shell 把整条命令行交给应用，首个词是本映像自身的路径；
  只有它时没有参数，返回 NULL。驱动路径总是单独一个参数，因此取最后一个词。

  启动 UFSDxe 的入口在 Shell 里会走过 SMMU 配置并碰控制器，碰上未上电的 UFS 会挂住整机，
  因此默认不做，需要重现场的时候才显式给路径。

  @param[in] LoadedImage  本映像的 LoadedImage

  @return 以 NUL 结尾的路径，未给参数时返回 NULL
**/
STATIC
CONST CHAR16 *
DriverPath (
  IN EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage
  )
{
  CHAR16  *Text;
  CHAR16  *Last;
  UINTN   Tokens;

  if ((LoadedImage->LoadOptions == NULL) || (LoadedImage->LoadOptionsSize == 0)) {
    return NULL;
  }

  Text   = (CHAR16 *)LoadedImage->LoadOptions;
  Last   = NULL;
  Tokens = 0;
  while (*Text != L'\0') {
    while ((*Text == L' ') || (*Text == L'\t')) {
      Text++;
    }

    if (*Text == L'\0') {
      break;
    }

    Last = Text;
    Tokens++;
    while ((*Text != L'\0') && (*Text != L' ') && (*Text != L'\t')) {
      Text++;
    }
  }

  return (Tokens >= 2) ? Last : NULL;
}

/**
  装载并启动一个映像，打印 LoadImage 与入口的返回码。

  @param[in] ImageHandle  本映像的句柄，作为 LoadImage 的父映像
  @param[in] DevicePath   完整设备路径，由调用方负责释放

  @retval EFI_SUCCESS              入口返回成功
  @retval 其余                      LoadImage 失败时是装载错误，入口失败时是入口状态
**/
STATIC
EFI_STATUS
StartImageAtPath (
  IN EFI_HANDLE                ImageHandle,
  IN EFI_DEVICE_PATH_PROTOCOL  *DevicePath
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  DriverHandle;
  UINTN       ExitDataSize;
  CHAR16      *ExitData;

  DriverHandle = NULL;
  Status       = gBS->LoadImage (FALSE, ImageHandle, DevicePath, NULL, 0, &DriverHandle);
  Print (L"  LoadImage:  %r (0x%lx)\n", Status, Status);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  ExitDataSize = 0;
  ExitData     = NULL;
  Status       = gBS->StartImage (DriverHandle, &ExitDataSize, &ExitData);
  Print (L"  StartImage: %r (0x%lx)\n", Status, Status);

  // 入口失败时映像留在内存里，卸掉之后重复执行才不累积
  if (EFI_ERROR (Status)) {
    gBS->UnloadImage (DriverHandle);
  }

  return Status;
}

/**
  按文本设备路径启动一个驱动。

  @param[in] ImageHandle  本映像的句柄，作为 LoadImage 的父映像
  @param[in] Path         驱动的文本设备路径
**/
STATIC
VOID
StartDriver (
  IN EFI_HANDLE      ImageHandle,
  IN CONST CHAR16    *Path
  )
{
  EFI_DEVICE_PATH_PROTOCOL  *DevicePath;

  Print (L"== start driver %s ==\n", Path);

  DevicePath = ConvertTextToDevicePath (Path);
  if (DevicePath == NULL) {
    Print (L"  path not understood\n");
    return;
  }

  StartImageAtPath (ImageHandle, DevicePath);
  FreePool (DevicePath);
}

/**
  在各个挂载好的卷上按文件名启动驱动。

  Shell 的 ``FSn:`` 只在 Shell 内部有效，转不成设备路径。卷的设备路径由装出
  SimpleFileSystem 的驱动给出（本平台是 FvSimpleFileSystemDxe 的 ``Fv(<GUID>)``），
  用 ``FileDevicePath`` 拼上文件名就是 ``LoadImage`` 接受的完整路径。

  @param[in] ImageHandle  本映像的句柄，作为 LoadImage 的父映像
  @param[in] FileName     带反斜杠开头的文件名，例如 ``\\UFSDxe.efi``
**/
STATIC
VOID
StartDriverFromVolume (
  IN EFI_HANDLE      ImageHandle,
  IN CONST CHAR16    *FileName
  )
{
  EFI_STATUS                Status;
  EFI_HANDLE                *Handles;
  UINTN                     Count;
  UINTN                     Index;
  EFI_DEVICE_PATH_PROTOCOL  *FilePath;
  CHAR16                    *Text;

  Print (L"== start %s from volume ==\n", FileName);

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiSimpleFileSystemProtocolGuid,
                  NULL,
                  &Count,
                  &Handles
                  );
  if (EFI_ERROR (Status)) {
    Print (L"  no file system: %r\n", Status);
    return;
  }

  for (Index = 0; Index < Count; Index++) {
    FilePath = FileDevicePath (Handles[Index], FileName);
    if (FilePath == NULL) {
      continue;
    }

    Text = ConvertDevicePathToText (FilePath, FALSE, FALSE);
    Print (L"-- volume %u: %s\n", Index, Text != NULL ? Text : L"(unnamed)");
    if (Text != NULL) {
      FreePool (Text);
    }

    // 卷上一个文件都没有时 LoadImage 回 Not Found，继续看下一个卷；
    // 找到文件之后无论入口成败都停下来，重复启动同一个驱动没有意义
    Status = StartImageAtPath (ImageHandle, FilePath);
    FreePool (FilePath);
    if (Status != EFI_NOT_FOUND) {
      break;
    }
  }

  FreePool (Handles);
}

// 打点用的桩。把驱动里的 ``bl`` 改写成跳到这里，桩先往标记区写一个槽，再尾跳回原目标，
// 参数与返回地址都不变，被调函数的语义因此保持原样。标记区取 Log Buffer 的末尾
// （0x9FFF7F00），预先填 0xAA，桩把对应槽写成 0。DDR 跨 PON 复位保留，所以复位之后
// 再看一次标记，就能知道驱动走到了哪一步。
#define TRACE_MARK_BASE  0x9FFF7F00ULL
#define TRACE_MARK_FILL  0xAA
#define TRACE_STUB_SIZE  12

typedef struct {
  UINT32    Rva;
  UINT32    Slot;
} TRACE_SITE;

STATIC CONST TRACE_SITE  mTraceSites[] = {
  { 0x25C4, 0 },   // 入口里的第一个调用
  { 0x25C8, 1 },   // 读 Shared IMEM，判定是否从 UFS 启动
  { 0x26C0, 2 },   // 分配驱动上下文
  { 0x2708, 3 },
  { 0x27BC, 4 },
  { 0x28B8, 5 },
  { 0x2B74, 6 },
  { 0x2B8C, 7 }
};

/**
  编码 ``adrp``：把目标所在 4 KiB 页的相对偏移编入 immhi:immlo。
**/
STATIC
UINT32
EncodeAdrp (
  IN UINT32  Rd,
  IN UINT32  Pc,
  IN UINT32  Target
  )
{
  INT64   Delta = ((INT64)(Target & ~0xFFFU)) - (INT64)(Pc & ~0xFFFU);
  UINT32  ImmLo = (UINT32)((Delta >> 12) & 0x3);
  UINT32  ImmHi = (UINT32)((Delta >> 14) & 0x7FFFF);

  return 0x90000000U | (ImmLo << 29) | (ImmHi << 5) | Rd;
}

/**
  编码 ``str wzr, [xRn, #Offset]``，偏移按 4 字节缩放。
**/
STATIC
UINT32
EncodeStrWzr (
  IN UINT32  Rn,
  IN UINT32  Offset
  )
{
  return 0xB9000000U | (((Offset / 4) & 0xFFF) << 10) | (Rn << 5) | 31;
}

/**
  编码 ``b`` 或 ``bl``，偏移按 4 字节缩放。
**/
STATIC
UINT32
EncodeBranch (
  IN BOOLEAN  Link,
  IN UINT32   Pc,
  IN UINT32   Target
  )
{
  INT64  Delta = (INT64)Target - (INT64)Pc;

  return (Link ? 0x94000000U : 0x14000000U) | (((UINT32)(Delta >> 2)) & 0x03FFFFFFU);
}

/**
  解出 ``b``/``bl`` 的目标地址。
**/
STATIC
UINT32
DecodeBranchTarget (
  IN UINT32  Insn,
  IN UINT32  Pc
  )
{
  INT64  Imm = (INT64)(Insn & 0x03FFFFFFU);

  if ((Imm & 0x02000000) != 0) {
    Imm -= 0x04000000;
  }

  return (UINT32)((INT64)Pc + (Imm << 2));
}

/**
  按卷内文件名装载驱动，返回它的句柄。

  @param[in]  ImageHandle   本映像的句柄，作为 LoadImage 的父映像
  @param[in]  FileName      带反斜杠开头的文件名
  @param[out] DriverHandle  装载成功的句柄

  @retval EFI_SUCCESS  已装载
**/
STATIC
EFI_STATUS
LoadDriverFromVolume (
  IN  EFI_HANDLE      ImageHandle,
  IN  CONST CHAR16    *FileName,
  OUT EFI_HANDLE      *DriverHandle
  )
{
  EFI_STATUS                Status;
  EFI_HANDLE                *Handles;
  UINTN                     Count;
  UINTN                     Index;
  EFI_DEVICE_PATH_PROTOCOL  *FilePath;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiSimpleFileSystemProtocolGuid,
                  NULL,
                  &Count,
                  &Handles
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = EFI_NOT_FOUND;
  for (Index = 0; Index < Count; Index++) {
    FilePath = FileDevicePath (Handles[Index], FileName);
    if (FilePath == NULL) {
      continue;
    }

    *DriverHandle = NULL;
    Status        = gBS->LoadImage (FALSE, ImageHandle, FilePath, NULL, 0, DriverHandle);
    FreePool (FilePath);
    if (!EFI_ERROR (Status)) {
      break;
    }
  }

  FreePool (Handles);
  return Status;
}

/**
  给驱动打点后启动它，用标记判定它走到了哪一步。

  @param[in] ImageHandle  本映像的句柄
  @param[in] FileName     带反斜杠开头的文件名
**/
STATIC
VOID
TraceDriver (
  IN EFI_HANDLE      ImageHandle,
  IN CONST CHAR16    *FileName
  )
{
  EFI_STATUS                 Status;
  EFI_HANDLE                 DriverHandle;
  EFI_LOADED_IMAGE_PROTOCOL  *Loaded;
  UINT8                      *Stubs;
  UINT8                      *Marks;
  UINTN                      Site;
  UINTN                      Count;
  UINT32                     Insn;
  UINT32                     Target;
  UINT32                     StubPc;
  UINT32                     *Patch;
  UINTN                      ExitDataSize;
  CHAR16                     *ExitData;

  Print (L"== trace %s ==\n", FileName);

  Status = LoadDriverFromVolume (ImageHandle, FileName, &DriverHandle);
  if (EFI_ERROR (Status)) {
    Print (L"  LoadImage: %r\n", Status);
    return;
  }

  Loaded = NULL;
  Status = gBS->HandleProtocol (DriverHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Loaded);
  if (EFI_ERROR (Status) || (Loaded == NULL)) {
    Print (L"  LoadedImage: %r\n", Status);
    return;
  }

  Count = ARRAY_SIZE (mTraceSites);
  // 池内存在本平台上可写可执行（未开 NX 策略），桩直接写进去即可
  Stubs = AllocatePool (Count * TRACE_STUB_SIZE);
  if (Stubs == NULL) {
    Print (L"  no memory for stubs\n");
    return;
  }

  Marks = (UINT8 *)(UINTN)TRACE_MARK_BASE;
  SetMem (Marks, 64, TRACE_MARK_FILL);

  for (Site = 0; Site < Count; Site++) {
    Patch = (UINT32 *)(UINTN)((UINT8 *)(UINTN)Loaded->ImageBase + mTraceSites[Site].Rva);
    Insn  = *Patch;
    if ((Insn & 0xFC000000U) != 0x94000000U) {
      Print (L"  site %u rva 0x%x is not a bl: 0x%08x\n", Site, mTraceSites[Site].Rva, Insn);
      continue;
    }

    Target = DecodeBranchTarget (Insn, (UINT32)(UINTN)Patch);
    StubPc = (UINT32)(UINTN)(Stubs + Site * TRACE_STUB_SIZE);

    *(UINT32 *)(UINTN)StubPc       = EncodeAdrp (16, StubPc, (UINT32)TRACE_MARK_BASE);
    *(UINT32 *)(UINTN)(StubPc + 4) = EncodeStrWzr (16, mTraceSites[Site].Slot * 4);
    *(UINT32 *)(UINTN)(StubPc + 8) = EncodeBranch (FALSE, StubPc + 8, Target);

    *Patch = EncodeBranch (TRUE, (UINT32)(UINTN)Patch, StubPc);
    Print (L"  site %u rva 0x%x -> 0x%x (target 0x%x)\n", Site, mTraceSites[Site].Rva, StubPc, Target);
  }

  ExitDataSize = 0;
  ExitData     = NULL;
  Status       = gBS->StartImage (DriverHandle, &ExitDataSize, &ExitData);
  Print (L"  StartImage: %r\n", Status);
}

/**
  打印打点标记。复位之后执行它，值为 0 的槽就是驱动走到的位置。
**/
STATIC
VOID
TraceReport (
  VOID
  )
{
  UINTN   Site;
  UINT32  Value;

  Print (L"trace markers at 0x%lx\n", TRACE_MARK_BASE);
  for (Site = 0; Site < ARRAY_SIZE (mTraceSites); Site++) {
    Value = *(UINT32 *)(UINTN)(TRACE_MARK_BASE + mTraceSites[Site].Slot * 4);
    Print (
      L"  rva 0x%x: 0x%08x %a\n",
      mTraceSites[Site].Rva,
      Value,
      (Value == 0) ? "reached" : "not reached"
      );
  }
}

/**
  枚举标准块设备句柄，打印每个设备的容量、块大小与只读标志。
**/
STATIC
VOID
PrintBlockIo (
  VOID
  )
{
  EFI_STATUS                Status;
  EFI_HANDLE                *Handles;
  UINTN                     Count;
  UINTN                     Index;
  EFI_BLOCK_IO_PROTOCOL     *BlockIo;
  EFI_DEVICE_PATH_PROTOCOL  *Path;
  CHAR16                    *Text;

  Handles = NULL;
  Count   = 0;
  Status  = gBS->LocateHandleBuffer (
                   ByProtocol,
                   &gEfiBlockIoProtocolGuid,
                   NULL,
                   &Count,
                   &Handles
                   );
  if (EFI_ERROR (Status)) {
    Print (L"BlockIo handles: locate failed (%r)\n", Status);
    return;
  }

  Print (L"BlockIo handles: %u\n", Count);
  for (Index = 0; Index < Count; Index++) {
    Status = gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo);
    if (EFI_ERROR (Status)) {
      continue;
    }

    if (BlockIo->Media == NULL) {
      Print (L"  [%u] handle without Media\n", Index);
      continue;
    }

    Path = NULL;
    Text = NULL;
    Status = gBS->HandleProtocol (
                    Handles[Index],
                    &gEfiDevicePathProtocolGuid,
                    (VOID **)&Path
                    );
    if (!EFI_ERROR (Status)) {
      Text = ConvertDevicePathToText (Path, FALSE, FALSE);
    }

    Print (
      L"  [%u] size 0x%lx bytes  block 0x%x  readonly %u  path %s\n",
      Index,
      MultU64x32 (BlockIo->Media->LastBlock + 1, BlockIo->Media->BlockSize),
      BlockIo->Media->BlockSize,
      BlockIo->Media->ReadOnly,
      Text == NULL ? L"(none)" : Text
      );

    if (Text != NULL) {
      FreePool (Text);
    }
  }

  FreePool (Handles);
}

// bench 一次最多搬这么多块，按 4 KiB 块是 64 MiB
#define BENCH_BLOCKS_MAX  0x4000

/**
  块设备读基准：先用一次大块读量整段吞吐，再逐块读量每条命令的固定开销。

  UFS 栈的每条 SCSI 命令都要分配一页描述符缓冲、改一次页属性、再释放并恢复，命令的
  固定开销与设备侧传输时间同量级时，引导里成千上万次小读就成了瓶颈。两个数分开就是
  为了把这两项分开。读的是设备开头的块，不改动任何数据。

  @param[in] LoadedImage  本映像的 LoadedImage，参数从它的 LoadOptions 取
**/
STATIC
VOID
BenchBlockIo (
  IN EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage
  )
{
  EFI_STATUS             Status;
  EFI_HANDLE             *Handles;
  UINTN                  Count;
  UINT64                 Index;
  UINT64                 Blocks;
  EFI_BLOCK_IO_PROTOCOL  *BlockIo;
  UINTN                  BlockSize;
  UINTN                  Size;
  UINTN                  Align;
  UINT8                  *Raw;
  UINT8                  *Buffer;
  UINT64                 Start;
  UINT64                 Nanos;
  UINT64                 Micros;
  UINT64                 Bytes;
  UINTN                  Step;
  UINTN                  Done;

  Handles = NULL;
  Count   = 0;
  Status  = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status)) {
    Print (L"bench: locate failed (%r)\n", Status);
    return;
  }

  if (!HexArgument (LoadedImage, 2, &Index) || (Index >= Count)) {
    Print (L"usage: bench <index> [blocks], index from the BlockIo listing, count hexadecimal\n");
    FreePool (Handles);
    return;
  }

  Blocks = 0x400;
  if (HexArgument (LoadedImage, 3, &Blocks) && (Blocks > BENCH_BLOCKS_MAX)) {
    Blocks = BENCH_BLOCKS_MAX;
  }

  Status = gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo);
  FreePool (Handles);
  if (EFI_ERROR (Status) || (BlockIo->Media == NULL) || !BlockIo->Media->MediaPresent) {
    Print (L"bench: handle %lu has no media\n", Index);
    return;
  }

  BlockSize = BlockIo->Media->BlockSize;
  if ((BlockSize == 0) || (Blocks == 0) || (BlockIo->Media->LastBlock + 1 < Blocks)) {
    Print (L"bench: %lu blocks of 0x%x bytes do not fit\n", Blocks, BlockSize);
    return;
  }

  // BlockIo 按 Media->IoAlign 要求缓冲对齐，AllocatePool 只保证 8 字节
  Align = BlockIo->Media->IoAlign > sizeof (UINTN) ? BlockIo->Media->IoAlign : sizeof (UINTN);
  Size  = (UINTN)(Blocks * BlockSize);
  Raw   = AllocatePool (Size + Align - 1);
  if (Raw == NULL) {
    Print (L"bench: out of resources for 0x%lx bytes\n", (UINT64)Size);
    return;
  }

  Buffer = (UINT8 *)(((UINTN)Raw + Align - 1) & ~(Align - 1));
  Bytes  = Size;

  Start  = GetPerformanceCounter ();
  Status = BlockIo->ReadBlocks (BlockIo, BlockIo->Media->MediaId, 0, Size, Buffer);
  Nanos  = GetTimeInNanoSecond (GetPerformanceCounter () - Start);
  Micros = DivU64x32 (Nanos, 1000);
  Print (
    L"bulk %lu blocks of 0x%x bytes: %r in %lu us\n",
    Blocks,
    BlockSize,
    Status,
    Micros
    );
  if (!EFI_ERROR (Status) && (Micros != 0)) {
    Print (L"  %lu KiB/s\n", DivU64x32 (MultU64x32 (Bytes, 1000000), (UINT32)Micros) / 1024);
  }

  // 逐块读：每条命令的固定开销在这个数上，与上面的大块读相减就是传输时间
  Done  = 0;
  Start = GetPerformanceCounter ();
  for (Step = 0; Step < (UINTN)Blocks; Step++) {
    Status = BlockIo->ReadBlocks (BlockIo, BlockIo->Media->MediaId, Step, BlockSize, Buffer);
    if (EFI_ERROR (Status)) {
      break;
    }

    Done++;
  }

  Nanos  = GetTimeInNanoSecond (GetPerformanceCounter () - Start);
  Micros = DivU64x32 (Nanos, 1000);
  if (Done != 0) {
    Print (
      L"single %lu x 0x%x bytes: %lu us per command, %lu commands/s, %r on block %lu\n",
      (UINT64)Done,
      BlockSize,
      DivU64x32 (Micros, (UINT32)Done),
      (Micros == 0) ? 0 : DivU64x32 (MultU64x32 ((UINT64)Done, 1000000), (UINT32)Micros),
      Status,
      (UINT64)Done
      );
  }

  FreePool (Raw);
}

/**
  打印 UFS 栈用到的三个协议是否装出。Shell 的 dh 只认内建 GUID 表，未知 GUID
  查不出句柄，因此这里用 LocateProtocol 直接问。
**/
STATIC
VOID
PrintUfsProtocols (
  VOID
  )
{
  VOID        *Interface;
  EFI_STATUS  Status;

  Interface = NULL;
  Status    = gBS->LocateProtocol (&gEdkiiUfsHostControllerProtocolGuid, NULL, &Interface);
  Print (
    L"UfsHostController (ebc01af5): %r  interface 0x%lx\n",
    Status,
    (UINT64)(UINTN)Interface
    );

  Interface = NULL;
  Status    = gBS->LocateProtocol (&gEdkiiUfsHcPlatformProtocolGuid, NULL, &Interface);
  Print (
    L"UfsHcPlatform (3d18ba13): %r  interface 0x%lx\n",
    Status,
    (UINT64)(UINTN)Interface
    );

  Interface = NULL;
  Status    = gBS->LocateProtocol (&gEfiClockProtocolGuid, NULL, &Interface);
  Print (L"Clock (241afae6): %r  interface 0x%lx\n", Status, (UINT64)(UINTN)Interface);
}

/**
  打印用法。
**/
STATIC
VOID
PrintUsage (
  VOID
  )
{
  Print (L"pass a driver to start it: UfsProbe.efi <device path>|\\<file on volume>\n");
  Print (L"  the Shell's FSn: names do not convert; a leading backslash looks the file up\n");
  Print (L"  on every volume with SimpleFileSystem, e.g. \\UFSDxe.efi\n");
  Print (L"other commands: ufs (show the UFS protocol handles), read (touch UFS HC and ICE registers),\n");
  Print (L"  images (list loaded images), log (dump the DEBUG log kept in memory),\n");
  Print (L"  lograw <offset> [length] (dump a raw range of it, hexadecimal),\n");
  Print (L"  logclear (reset it), xbllog (dump XBL log), list (print the overview)\n");
  Print (L"  write (write 0 to the UFS interrupt status register)\n");
  Print (L"  uic (read CAP, HCS, HCE and IS), uiclink (issue DME_LINKSTARTUP, then DME_GET)\n");
  Print (L"  uicgear (read DME_GET attributes only, without a link startup)\n");
  Print (L"  dme <get|peer|set> <mib> [value] (issue one DME command on a MIB attribute)\n");
  Print (L"  trial <gear> <rate> [adapt] [flags] [hsband] [linecfg] (rebind after arming, so the switch runs after device init)\n");
  Print (L"  recover <rate> [flags] (bring the link back to PWM-G1 without rebinding)\n");
  Print (L"  regs (dump the HC vendor registers and the PHY SerDes/TX/RX/PCS windows)\n");
  Print (L"  ufsset <offset> [value], physet <offset> [value] (read or write one 32-bit register)\n");
  Print (L"  vreg (read the two PHY rails), vregon, vregoff (enable or disable them)\n");
  Print (L"  clock (read the actual rate of every UFS clock)\n");
  Print (L"  trace (start \\UFSDxe.efi with entry call markers), traceshow (read the markers)\n");
  Print (L"  bench <index> [blocks] (read timing of one BlockIo handle, count hexadecimal)\n");
}

// UFS PHY 的两路模拟供电，取自 sm8250 各板 `ufs_mem_phy` 节点的 vdda-phy 与 vdda-pll：
// PM8150 的 LDO5（0.88 V）与 LDO9（1.2 V）。PM8150 是板上主 PMIC，索引取 0
typedef struct {
  CONST CHAR8           *Name;
  EFI_PM_VREG_ID_TYPE   Id;
  UINT32                MilliVolt;
} UFS_PMIC_RAIL;

STATIC CONST UFS_PMIC_RAIL  mUfsRails[] = {
  { "vdda-phy LDO5", EFI_PM_LDO_5, 880  },
  { "vdda-pll LDO9", EFI_PM_LDO_9, 1200 },
};

// PM8150 在板上的 PMIC 索引
#define UFS_PMIC_INDEX  0

// 与 UfsQcomDxe 的表同一组名字，用来核对实际生效的频率
STATIC CONST CHAR8  *mUfsClockNames[] = {
  "gcc_ufs_phy_axi_clk",
  "gcc_aggre_ufs_phy_axi_clk",
  "gcc_ufs_phy_unipro_core_clk",
  "gcc_ufs_phy_ice_core_clk",
  "gcc_ufs_1x_clkref_en",
  "gcc_ufs_phy_phy_aux_clk",
  "gcc_ufs_phy_ahb_clk",
  "gcc_ufs_phy_tx_symbol_0_clk",
  "gcc_ufs_phy_rx_symbol_0_clk",
  "gcc_ufs_phy_rx_symbol_1_clk",
};

/**
  打印 UFS 各时钟的实际频率。

  `gcc_ufs_phy_phy_aux_clk` 是 PHY 侧的参考时钟，SerDes 的 PLL 按它的频率配置分频，
  实际值被父时钟限制时 PLL 不会锁，PCS 也就不会就绪。探针读的是 ClockDxe 里的实际值，
  与驱动写入的目标值对照，就能排除拿不到参考时钟这一项。
**/
STATIC
VOID
PrintClockRates (
  VOID
  )
{
  EFI_CLOCK_PROTOCOL  *Clock;
  EFI_STATUS          Status;
  UINTN               ClockId;
  UINT32              FreqHz;
  UINTN               Index;

  Clock  = NULL;
  Status = gBS->LocateProtocol (&gEfiClockProtocolGuid, NULL, (VOID **)&Clock);
  Print (L"Clock: %r  interface 0x%lx\n", Status, (UINT64)(UINTN)Clock);
  if (EFI_ERROR (Status) || (Clock == NULL)) {
    return;
  }

  for (Index = 0; Index < ARRAY_SIZE (mUfsClockNames); Index++) {
    ClockId = 0;
    Status  = Clock->GetClockID (Clock, mUfsClockNames[Index], &ClockId);
    if (EFI_ERROR (Status)) {
      Print (L"  %a: GetClockID %r\n", mUfsClockNames[Index], Status);
      continue;
    }

    FreqHz = 0;
    Status = Clock->GetClockFreqHz (Clock, ClockId, &FreqHz);
    Print (L"  %a: id 0x%lx  %r  %u Hz\n", mUfsClockNames[Index], (UINT64)ClockId, Status, FreqHz);
  }
}

/**
  读 UFS PHY 两路模拟供电的电压与开关状态，可选先使能或关闭。

  PHY 的 PLL 与收发器吃这两路电，寄存器接口只靠时钟就能回应，所以「表写进去了、
  PCS 不就绪」时先看这两路：它们关着时现象完全一样。XBL 把 boot 设备交给下一级
  之前会撕掉自己的投票，到这里可能已经是关的。

  @param[in]  Action  0 只读，1 使能，2 关闭
**/
STATIC
VOID
ControlPmicRails (
  IN UINT32  Action
  )
{
  EFI_QCOM_PMIC_VREG_PROTOCOL  *Vreg;
  EFI_STATUS                   Status;
  EFI_PM_VREG_STATUS_TYPE      VregStatus;
  CONST UFS_PMIC_RAIL          *Rail;
  UINT32                       MilliVolt;
  UINTN                        Index;

  Vreg   = NULL;
  Status = gBS->LocateProtocol (&gQcomPmicVregProtocolGuid, NULL, (VOID **)&Vreg);
  Print (L"PMIC vreg: %r  interface 0x%lx\n", Status, (UINT64)(UINTN)Vreg);
  if (EFI_ERROR (Status) || (Vreg == NULL)) {
    return;
  }

  for (Index = 0; Index < ARRAY_SIZE (mUfsRails); Index++) {
    Rail = &mUfsRails[Index];

    if (Action == 1) {
      Status = Vreg->VregSetLevel (UFS_PMIC_INDEX, Rail->Id, Rail->MilliVolt);
      Print (L"%a: set level %u mV: %r\n", Rail->Name, Rail->MilliVolt, Status);
      Status = Vreg->VregControl (UFS_PMIC_INDEX, Rail->Id, TRUE);
      Print (L"%a: enable: %r\n", Rail->Name, Status);
    } else if (Action == 2) {
      Status = Vreg->VregControl (UFS_PMIC_INDEX, Rail->Id, FALSE);
      Print (L"%a: disable: %r\n", Rail->Name, Status);
    }

    MilliVolt = 0;
    Status    = Vreg->VregGetLevel (UFS_PMIC_INDEX, Rail->Id, &MilliVolt);
    Print (L"  %a: level %r  %u mV (expected %u)\n", Rail->Name, Status, MilliVolt, Rail->MilliVolt);

    ZeroMem (&VregStatus, sizeof (VregStatus));
    Status = Vreg->VregGetStatus (UFS_PMIC_INDEX, Rail->Id, &VregStatus);
    Print (
      L"    status %r  sw_enable %u  sw_mode %u  pin_ctrled %u  pull_down %u  ok %u\n",
      Status,
      VregStatus.SwEnable,
      VregStatus.SwMode,
      VregStatus.PinCtrled,
      VregStatus.PullDown,
      VregStatus.VregOk
      );
  }
}

/**
  打印寄存器窗口的 GCD 登记、HWIO 映射与块设备清单。不带子命令时的默认输出。
**/
STATIC
VOID
PrintOverview (
  VOID
  )
{
  Print (L"== UFS probe ==\n");
  Print (L"Register windows:\n");
  PrintMemorySpace (UFS_HC_BASE, UFS_HC_SIZE);
  PrintMemorySpace (UFS_PHY_BASE, UFS_PHY_SIZE);
  // 厂商 HWIO 映射的是整个 base，单独打一遍以便看清登记范围够不够
  PrintMemorySpace (UFS_BASE, UFS_BASE_SIZE);
  PrintHwioMap ();
  PrintHwioMapByAddress ();
  PrintBlockIo ();
}

/**
  驱动入口：按命令行执行一个子命令；不带子命令时打印清单。

  子命令名先按词匹配，不命中的词当作驱动路径；驱动路径作为唯一参数给出时它也是最后
  一个词，因此交给 DriverPath 解析。

  @param[in] ImageHandle  映像句柄
  @param[in] SystemTable  系统表

  @retval EFI_SUCCESS     清单与子命令结果已打印
**/
EFI_STATUS
EFIAPI
UfsProbeMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                 Status;
  EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage;
  CONST CHAR16               *Path;
  CHAR16                     Command[24];

  (VOID)SystemTable;

  LoadedImage = NULL;
  Status      = gBS->HandleProtocol (
                       ImageHandle,
                       &gEfiLoadedImageProtocolGuid,
                       (VOID **)&LoadedImage
                       );
  if (EFI_ERROR (Status)) {
    Print (L"LoadedImage: %r\n", Status);
    return Status;
  }

  // 带子命令时不再先打清单：清单上百行，USB 串口的发送缓冲吃不住，也会把
  // 子命令自己的输出顶出去。需要时用 list 显式打印
  if (ArgumentToken (LoadedImage, 1, Command, ARRAY_SIZE (Command))) {
    if (StrCmp (Command, L"list") == 0) {
      PrintOverview ();
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"ufs") == 0) {
      PrintUfsProtocols ();
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"read") == 0) {
      PrintUfsControllerAccess ();
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"images") == 0) {
      PrintLoadedImages ();
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"log") == 0) {
      PrintDebugLog ();
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"lograw") == 0) {
      PrintDebugLogRange (LoadedImage);
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"logclear") == 0) {
      ClearDebugLog ();
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"xbllog") == 0) {
      PrintXblLog ();
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"write") == 0) {
      WriteUfsInterruptStatus ();
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"uic") == 0) {
      PrintUicState ();
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"uiclink") == 0) {
      RunUicLinkStartup ();
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"uicgear") == 0) {
      PrintUicGears ();
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"dme") == 0) {
      RunDmeCommand (LoadedImage);
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"trial") == 0) {
      RunGearTrial (LoadedImage);
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"recover") == 0) {
      RunLinkRecovery (LoadedImage);
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"regs") == 0) {
      PrintUfsRegisters ();
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"ufsset") == 0) {
      WriteUfsRegister (LoadedImage, UFS_HC_BASE, UFS_HC_SIZE, L"ufsset");
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"physet") == 0) {
      WriteUfsRegister (LoadedImage, UFS_PHY_BASE, UFS_PHY_SIZE, L"physet");
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"vreg") == 0) {
      ControlPmicRails (0);
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"bench") == 0) {
      BenchBlockIo (LoadedImage);
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"vregon") == 0) {
      ControlPmicRails (1);
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"vregoff") == 0) {
      ControlPmicRails (2);
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"clock") == 0) {
      PrintClockRates ();
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"trace") == 0) {
      TraceDriver (ImageHandle, L"\\UFSDxe.efi");
      return EFI_SUCCESS;
    }

    if (StrCmp (Command, L"traceshow") == 0) {
      TraceReport ();
      return EFI_SUCCESS;
    }
  } else {
    PrintOverview ();
    return EFI_SUCCESS;
  }

  Path = DriverPath (LoadedImage);
  if (Path == NULL) {
    PrintUsage ();
    return EFI_SUCCESS;
  }

  if (Path[0] == L'\\') {
    StartDriverFromVolume (ImageHandle, Path);
  } else {
    StartDriver (ImageHandle, Path);
  }

  return EFI_SUCCESS;
}
