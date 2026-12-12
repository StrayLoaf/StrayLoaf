/** @file
  SM8250 UFS 主控的 EDK2 驱动。

  平台的 UFS 是 0x1D84000 上的 MMIO 设备，EDK2 只提供到控制器抽象这一层：
  UfsPassThruDxe 负责 UFSHCI 的 UTP/UIC 命令、描述符与块设备协议，UfsPciHcDxe 只服务
  PCI 挂载的控制器。本驱动补上缺的那一段——把 Qcom 的 UFS 主控与 PHY 准备起来，装出
  EDKII_UFS_HOST_CONTROLLER_PROTOCOL 与 EDKII_UFS_HC_PLATFORM_PROTOCOL，之后 UIC
  命令、链路启动、SCSI 与 FAT 都由 MdeModulePkg 的开源驱动完成。

  设备侧的准备分三步，与 Linux ufs-qcom 的上电顺序一致：
  1. 时钟与电源域走厂商 ClockDxe 的 EFI_CLOCK_PROTOCOL，按 ClockDxe 自己认得的名字
     取句柄；直接写 GCC 寄存器会碰到非安全总线的权限问题。
  2. PHY 的寄存器序列在 UfsQcomPhy.c，取自 Linux/U-Boot 的 sm8250 表。
  3. UFS 的寄存器窗口不在 uefiplat.cfg 的 RegisterMap 里（GCD 没有登记），入口处补上
     这两段 MMIO 空间并设成设备内存，之后的 MMIO 访问才有正确的页表属性。

  UfsPassThruDxe 建起链路时两端按 PWM-G1 训练，不换档就只有约 600 KB/s。本驱动实现平台
  协议的 Callback，在 EdkiiUfsHcPostLinkStartup 里写 PA_PWRMODE 把链路换到 HS 档。档位与
  lane 数按链路能力取小值：PHY 的 PCS 档位能力寄存器在入口被写成目标档位，UniPro 在链路
  启动时按它刷新本端与器件的 `PA_MAXRXHSGEAR`，两侧因此报同一个档位。`PA_HSSERIES` 与 PHY
  的 VCO 调谐要一致，开机路径取 Rate B（主线的 `phy_cal_table_rate_B`）。自适应类型按档位
  选：G4 走初始自适应，其余走 `PA_NO_ADAPT`；自适应类型与档位不匹配时 `PA_PWRMODE` 会被判
  为非法参数（UIC 结果码 2）。初始自适应之前要先读对端 M-PHY RX 的初始自适应能力，写进
  本端的 `PA_PEERRXHSADAPTINITIAL`：这一步漏掉时 `PA_PWRMODE` 照样成功，G4 上的数据命令却
  一条都不通。本端与对端的 `PA_TACTIVATE`（换档之后 lane 变成活动的时间，单位由
  `PA_GRANULARITY` 给出）也要先拉齐：Linux 给 WDC 的全部型号挂
  UFS_DEVICE_QUIRK_HOST_PA_TACTIVATE，本端的激活时间大于对端时把对端抬到本端之上一个粒度
  单位。G4 被器件拒绝时退到 G3 重试，两者都失败则留在 PWM-G1。

  开机路径的档位是 G3（`UFS_BOOT_GEAR`）：本机能换到 G4，但对端在 HS 入口之后不再应答，
  而 PHY 层已经与厂商 4.19、主线与 U-Boot 三份参考实现逐项一致。
  G4 仍然可以从 Shell 里用 `UfsProbe.efi trial 4 1` 重试。

  同一组动作还以 `UFS_QCOM_CONTROL_PROTOCOL` 的形式开给 Shell 里的 UfsProbe：档位、速率
  序列、PCS 覆盖项与调优开关都是参数，因此换一组参数不必重烤固件。协议接口见同目录的
  UfsQcomControl.h。动作分两段：`ArmTrial` 在 Shell 里重写 PHY 表并把链路拉回 PWM-G1，
  参数暂存在本驱动里；探针随即重新绑定控制器，UfsPassThruDxe 走一遍链路启动与设备初始化，
  平台回调在 `EdkiiUfsHcPreLinkStartup` 相位补上链路启动前的 UniPro 属性，在
  `EdkiiUfsHcPostLinkStartup` 相位按暂存的参数换档。顺序照上游 `ufshcd_probe_hba`：换档
  落在设备初始化之后，与开机路径因此只有 PHY 写表的时机不同。

  PHY 的两路模拟供电（vdda-phy、vdda-pll）本驱动不碰：在 DXE 阶段调厂商 PmicDxe 的
  EFI_QCOM_PMIC_VREG_PROTOCOL 试过一次，整机停在 DXE、屏幕留下不完整画面。这条路先由
  UfsProbe.efi 的 `vreg` 在 Shell 里读状态、`vregon` 手动打开，确认可用之后再接回上电
  流程。
  DMA 走恒等映射：XBL 移交时 boot 设备就是 UFS，它的 SMMU 上下文由 XBL 建好，本驱动
  不重配 SMMU；映射只需要把数据缓冲区按 DMA 方向做缓存维护。若设备上出现传输超时，
  先查 SMMU 与缓存两项。

  SPDX-License-Identifier: GPL-2.0-only
**/

#include <Uefi.h>
#include <Pi/PiDxeCis.h>

#include <Library/ArmLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiLib.h>

#include <Protocol/Cpu.h>
#include <Protocol/DevicePath.h>
#include <Protocol/EFIClock.h>
#include <Protocol/UfsHostController.h>
#include <Protocol/UfsHostControllerPlatform.h>

#include "UfsQcomControl.h"
#include "UfsQcomPhy.h"

// 试验接口的 GUID。EDK2 的 GUID 通常由 DEC 文件生成到每个模块，本地定义的协议不为此
// 另开一个包，驱动与探针各自带一份同值变量
EFI_GUID  gUfsQcomControlProtocolGuid = UFS_QCOM_CONTROL_PROTOCOL_GUID;

#define UFS_QCOM_SIGNATURE  SIGNATURE_32 ('U', 'F', 'S', 'Q')

// UFS 主控与 PHY 的寄存器窗口；窗口在 uefiplat.cfg 的 RegisterMap 里没有条目，
// GCD 由本驱动补登
#define UFS_HC_BASE   0x0000000001D84000ULL
#define UFS_HC_SIZE   0x0000000000003000ULL
#define UFS_PHY_BASE  0x0000000001D87000ULL
#define UFS_PHY_SIZE  0x0000000000001000ULL

// 参考时钟：SM8250 的 UFS 用 RPMH CXO 19.2 MHz
#define UFS_REF_CLOCK_HZ  19200000

// 主控侧的非 UFSHCI 标准寄存器，偏移取自 Linux ufs-qcom.h。CFG1 的 BIT26 是设备参考
// 时钟的门控
#define UFS_HC_CFG1_OFFSET        0x00DC
#define UFS_HC_CFG1_DEV_REF_CLK   BIT26
// UniPro 选择位（Linux 的 QUNIPRO_SEL）：置 1 之后 PA 层按标准 UniPro 运行。
// 只在 HCE 为 0 时写得进去，Linux 也是在使能 HCE 之前动它
#define UFS_HC_CFG1_QUNIPRO_SEL   BIT0
#define UFS_HC_ENABLE_OFFSET      0x0034
#define UFS_HC_HCE_EN             BIT0
#define UFS_HC_SYS1CLK_1US_OFFSET 0x00C0
#define UFS_HC_IS_OFFSET          0x0020
#define UFS_HC_STATUS_OFFSET      0x0030

// HCS 的 UCRDY 与 DP（设备存在）两位：前者说明 UIC 命令通道可用，后者说明链路已建立
#define UFS_HC_HCS_UCRDY          BIT3
#define UFS_HC_HCS_DP             BIT0

// 链路启动的 UIC 命令码，与 UfsPassThruDxe 的 UfsUicDmeLinkStartup 同值
#define UFS_UIC_DME_LINK_STARTUP  0x16

// UIC 命令寄存器。Shell 侧的试验命令在控制器绑定之外发 UIC 命令，因此本驱动自己也
// 实现一份执行入口，不借 UfsPassThruDxe 交出的接口（它的私有数据在断开时就释放了）
#define UFS_HC_UIC_CMD_OFFSET    0x0090
#define UFS_HC_UIC_ARG1_OFFSET   0x0094
#define UFS_HC_UIC_ARG2_OFFSET   0x0098
#define UFS_HC_UIC_ARG3_OFFSET   0x009C
// IS 的 UIC 命令完成位（UCCS，BIT10），写一清零
#define UFS_HC_IS_UCCS           BIT10
// 等 UCRDY 与 UCCS 的上限：与 UfsPassThruDxe 的 UFS_TIMEOUT 同为 3 s
#define UFS_UIC_POLL_STEP_US     100
#define UFS_UIC_POLL_MAX_COUNT   30000

// UFSHCI 的 IS 里换档完成位（UPMS，BIT4）；UfsPassThruDxe 的私有头只列到 UCCS。
// HCS 的 UPMCRS（BIT10..BIT8）报出换档请求的结局：0 是完成，1 是本端发起且已发往对端
#define UFS_HC_IS_UPMS            BIT4
#define UFS_HC_HCS_UPMCRS_SHIFT   8
#define UFS_HC_HCS_UPMCRS_MASK    0x7

// 换档时读回来的 UniPro 错误码寄存器，换档成功而数据通路不通时用来看断在哪一层
#define UFS_HC_UECPA_OFFSET       0x0038
#define UFS_HC_UECDL_OFFSET       0x003C
#define UFS_HC_UECDME_OFFSET      0x0048

// UIC 命令的操作码，与 UFSHCI 的 UICCMD 取值一致
#define UFS_UIC_DME_GET       0x01
#define UFS_UIC_DME_SET       0x02
#define UFS_UIC_DME_PEER_GET  0x03
#define UFS_UIC_DME_PEER_SET  0x04

// UniPro 属性号与取值，取自 Linux include/ufs/unipro.h
#define UFS_PA_ACTIVETXDATALANES    0x1560
#define UFS_PA_CONNECTEDTXDATALANES 0x1561
#define UFS_PA_TXGEAR               0x1568
#define UFS_PA_TXTERMINATION        0x1569
#define UFS_PA_HSSERIES             0x156A
#define UFS_PA_PWRMODE              0x1571
#define UFS_PA_ACTIVERXDATALANES    0x1580
#define UFS_PA_CONNECTEDRXDATALANES 0x1581
#define UFS_PA_RXGEAR               0x1583
#define UFS_PA_RXTERMINATION        0x1584
#define UFS_PA_MAXRXHSGEAR          0x1587
#define UFS_PA_TXHSADAPTTYPE        0x15D4

// PA_TACTIVATE 是换档之后 lane 变成活动所需的时间，取值要乘上 PA_GRANULARITY 给出的
// 粒度才是时间。粒度的合法取值有六档，对应的微秒数见 UfsQcomTunePaTactivate
#define UFS_PA_TACTIVATE            0x15A8
#define UFS_PA_GRANULARITY          0x15AA
#define UFS_PA_GRANULARITY_MAX      6

// 换档时随 PA_PWRMODE 一起交给对端的 DL 层超时值，两侧因此装上同一组数
#define UFS_PA_PWRMODEUSERDATA0     0x15B0
#define UFS_PA_PWRMODEUSERDATA1     0x15B1
#define UFS_PA_PWRMODEUSERDATA2     0x15B2
#define UFS_PA_PWRMODEUSERDATA3     0x15B3
#define UFS_PA_PWRMODEUSERDATA4     0x15B4
#define UFS_PA_PWRMODEUSERDATA5     0x15B5
#define UFS_DME_LOCALFC0TIMEOUT     0xD041
#define UFS_DME_LOCALTC0TIMEOUT     0xD042
#define UFS_DME_LOCALAFC0TIMEOUT    0xD043

// PA_HSSERIES 的取值。速率序列与 PHY 的 VCO 调谐要一致：主线把 v4 PHY 放进
// `PHY_MODE_UFS_HS_B` 时叠 `phy_cal_table_rate_B`（VCO 写 0x06），厂商 4.19 在 UFS 3.x
// 器件上走 `phy_cal_table_rate_A`（VCO 写 0x02）并把链路放在 Rate A。开机路径取前者，
// 后者由 Shell 里的试验命令（`UfsProbe.efi trial`）覆盖
#define UFS_PA_HS_MODE_A  1
#define UFS_PA_HS_MODE_B  2

// PA_PWRMODE 的两个四分之一字节各对应一个方向；FAST 表示 HS 档
#define UFS_PA_FAST_MODE  1

// PA_TXHSADAPTTYPE：HS-G4 进档时做一次初始自适应，其余档位明确关掉
#define UFS_PA_NO_ADAPT       0x03
#define UFS_PA_INITIAL_ADAPT  0x01

// 对端 M-PHY RX 的初始自适应能力。M-PHY 属性按 GenSelectorIndex 分 lane 取样，
// Linux 的 UIC_ARG_MPHY_RX_GEN_SEL_INDEX(lane) 是 PA_MAXDATALANES(4) 加 lane 号，
// 与属性号一起拼进 UIC 命令的参数 1
#define UFS_RX_HS_ADAPT_INITIAL_CAPABILITY  0x009F
#define UFS_MPHY_RX_GEN_SEL_INDEX(Lane)     (4 + (Lane))

// 本端 PA_PEERRXHSADAPTINITIAL：交给本端 TX 的对端 RX 能力。厂商内核读不到对端能力时
// 用 0x91，这条路径只在 UIC 通道不通时才走到
#define UFS_PA_PEERRXHSADAPTINITIAL          0x15D3
#define UFS_PA_PEERRXHSADAPTINITIAL_DEFAULT  0x91

// 链路启动之前要写的两个 UniPro 属性，取自 Linux ufs-qcom 的 link_startup_notify
// （PRE_CHANGE）与 U-Boot 的同名回调：
// - PA_LOCAL_TX_LCC_ENABLE 置 0 之后，本端与对端的 TX LCC 在链路启动完成时都是关的；
//   上游的注释是某些器件在 LCC 打开时换档会出问题。
// - DME_VS_CORE_CLK_CTRL 报出 UniPro core clk 每微秒的周期数（V4 起是 BIT27:16），
//   PA_VS_CORE_CLK_40NS_CYCLES 报每 40 ns 的周期数；300 MHz 时两者分别是 300 与 12。
//   这两个属性决定 PA 层状态机的计时单位，换档握手正在这个量级上。
#define UFS_PA_LOCAL_TX_LCC_ENABLE          0x155E
#define UFS_DME_VS_CORE_CLK_CTRL            0xD002
#define UFS_DME_CORE_CLK_1US_MASK           0x0FFF0000
#define UFS_DME_CORE_CLK_1US_SHIFT          16
#define UFS_DME_CORE_CLK_DIV_EN             BIT8
#define UFS_PA_VS_CORE_CLK_40NS_CYCLES      0x9007
#define UFS_PA_VS_CORE_CLK_40NS_MASK        0x7F
#define UFS_UNIPRO_CORE_CLK_1US_CYCLES      300
#define UFS_UNIPRO_CORE_CLK_40NS_CYCLES     12

// M-PHY 的 TX 与 RX FSM 状态，同样按 GenSelectorIndex 取样。1 是 HIBERN8，本机换档失败
// 之后读到 TX 3（LINE_CFG）与 RX 0（DISABLED），也就是卡在 HS 入口
#define UFS_MPHY_TX_FSM_STATE           0x0041
#define UFS_MPHY_RX_FSM_STATE           0x00C1
#define UFS_MPHY_TX_GEN_SEL_INDEX(Lane) (0 + (Lane))

// 换档目标的上限：SM8250 的 PHY 与 DBY-W09 上的 UFS 器件（iNAND MC EU551）都报 HS-G4，
// Shell 里的试验因此可以试到 4。开机路径取 3：G4 在 HS 入口失联，G3 Rate B 是实测可用的组合
#define UFS_MAX_GEAR    4
#define UFS_BOOT_GEAR   3
#define UFS_LINK_LANES  2
// 等 IS.UPMS 的上限。Linux 的 uic_cmd_timeout 缺省为 500 ms，这里留一倍余量
#define UFS_PWRMODE_POLL_STEP_US    1000
#define UFS_PWRMODE_POLL_MAX_COUNT  1000

// 关控制器时等 HCE 归零的步长与次数，合起来 100 ms
#define UFS_HCE_POLL_STEP_US    100
#define UFS_HCE_POLL_MAX_COUNT  1000

// 链路启动的重试次数，与 Linux ufshcd_link_startup 的 DME_LINKSTARTUP_RETRIES 同为 3
#define UFS_LINK_STARTUP_RETRY_COUNT  3

/**
  UFS 时钟：名字取自本机 ClockDxe 的时钟表，频率 0 表示只使能、不改频率。
  前四项是控制器与 UniPro 的工作时钟；1x_clkref 是 PHY 参考时钟的输出门控
  （Linux 设备树里 ufs_mem_phy 的 qref），phy_aux 由它分频得到，两者都排在
  symbol 时钟之前；tx/rx symbol 是 PHY 侧随链路启动产生的同步时钟。
**/
typedef struct {
  CONST CHAR8    *Name;
  UINT32         FrequencyHz;
} UFS_QCOM_CLOCK;

STATIC CONST UFS_QCOM_CLOCK  mUfsClocks[] = {
  { "gcc_ufs_phy_axi_clk",        300000000 },
  { "gcc_aggre_ufs_phy_axi_clk",  300000000 },
  { "gcc_ufs_phy_unipro_core_clk", 300000000 },
  { "gcc_ufs_phy_ice_core_clk",   300000000 },
  { "gcc_ufs_1x_clkref_en",       0 },
  { "gcc_ufs_phy_phy_aux_clk",    UFS_REF_CLOCK_HZ },
  { "gcc_ufs_phy_ahb_clk",        0 },
  { "gcc_ufs_phy_tx_symbol_0_clk", 0 },
  { "gcc_ufs_phy_rx_symbol_0_clk", 0 },
  { "gcc_ufs_phy_rx_symbol_1_clk", 0 },
};

// UFS PHY 所在的电源域
#define UFS_POWER_DOMAIN_NAME  "ufs_phy_gdsc"

// 一次 Map 的记录，Unmap 时按方向补缓存维护
typedef struct {
  LIST_ENTRY                            Link;
  VOID                                  *HostAddress;
  UINTN                                 Length;
  EDKII_UFS_HOST_CONTROLLER_OPERATION   Operation;
} UFS_QCOM_MAPPING;

/**
  AllocateBuffer 的登记项。

  上游 UfsPassThruDxe 在 UfsPassThruHci.c 的两处错误分支里按字节数调 FreeBuffer
  （EFI_PAGES_TO_SIZE），其余调用点按页数调；协议本身规定的是页数。FreeBuffer
  因此按登记值释放，两种传法都不会多释放页。
**/
typedef struct {
  LIST_ENTRY             Link;
  EFI_PHYSICAL_ADDRESS   Address;
  UINTN                  Pages;
} UFS_QCOM_ALLOCATION;

// 每条 SCSI 命令的耗时拆分。
//
// UfsPassThruDxe 对一条命令依次做 AllocateBuffer → Map → 填描述符 → Flush →
// 轮询完成 → Unmap → FreeBuffer，本驱动在除轮询以外的每一环里；相邻两次 Flush 的
// 间隔则同时含轮询与设备传输。四个数一摆就能分清瓶颈在页属性、缓存维护还是设备侧。
typedef struct {
  UINT64    Commands;
  UINT64    AttributeMicros;
  UINT64    MapMicros;
  UINT64    UnmapMicros;
  UINT64    GapMicros;
  UINT64    LastFlush;
} UFS_QCOM_STATS;

typedef struct {
  UINT32                                Signature;
  EFI_HANDLE                            Handle;
  UINTN                                 Base;
  EFI_CLOCK_PROTOCOL                    *Clock;
  EFI_CPU_ARCH_PROTOCOL                 *Cpu;
  UINTN                                 ClockId[ARRAY_SIZE (mUfsClocks)];
  UINTN                                 PowerDomainId;
  LIST_ENTRY                            MappingList;
  LIST_ENTRY                            AllocationList;
  EDKII_UFS_HOST_CONTROLLER_PROTOCOL    Hc;
  EDKII_UFS_HC_PLATFORM_PROTOCOL        Platform;
  UFS_QCOM_CONTROL_PROTOCOL             Control;
  // 试验参数暂存到下一次平台回调，读数再从这里取走。`TrialArmed` 为真时
  // PostLinkStartup 按暂存的参数换档而不走默认路径
  BOOLEAN                               TrialArmed;
  UFS_QCOM_GEAR_TRIAL                   Trial;
  UINT64                                TrialStart;
  BOOLEAN                               TrialReportValid;
  UFS_QCOM_TRIAL_REPORT                 TrialReport;
  UFS_QCOM_STATS                        Stats;
} UFS_QCOM_PRIVATE;

// 控制器句柄上的设备路径：UfsPassThruDxe 的 Supported() 要求句柄带设备路径协议。
// 控制器本身没有 UEFI 定义的节点类型，用一个硬件厂商节点占位
#define UFS_QCOM_DEVICE_PATH_GUID                        \
  {                                                      \
    0x7a3c9e14, 0x2f6b, 0x4d18,                          \
    { 0x8a, 0x05, 0x9c, 0x6e, 0x2b, 0x7f, 0x4d, 0x31 }   \
  }

typedef struct {
  VENDOR_DEVICE_PATH          Vendor;
  EFI_DEVICE_PATH_PROTOCOL    End;
} UFS_QCOM_DEVICE_PATH;

STATIC UFS_QCOM_DEVICE_PATH  mUfsDevicePath = {
  {
    {
      HARDWARE_DEVICE_PATH,
      HW_VENDOR_DP,
      { (UINT8)sizeof (VENDOR_DEVICE_PATH), (UINT8)(sizeof (VENDOR_DEVICE_PATH) >> 8) }
    },
    UFS_QCOM_DEVICE_PATH_GUID
  },
  {
    END_DEVICE_PATH_TYPE,
    END_ENTIRE_DEVICE_PATH_SUBTYPE,
    { (UINT8)sizeof (EFI_DEVICE_PATH_PROTOCOL), (UINT8)(sizeof (EFI_DEVICE_PATH_PROTOCOL) >> 8) }
  }
};

/**
  由控制器协议实例取回驱动私有数据。

  @param[in]  This  控制器协议实例

  @return 驱动私有数据
**/
STATIC
UFS_QCOM_PRIVATE *
UfsQcomPrivateFromHc (
  IN EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This
  )
{
  UFS_QCOM_PRIVATE  *Private;

  Private = BASE_CR (This, UFS_QCOM_PRIVATE, Hc);
  ASSERT (Private->Signature == UFS_QCOM_SIGNATURE);
  return Private;
}

/**
  取性能计数器，供两处采样之间取差，换算交给 UfsQcomMicros。

  @return 裸计数
**/
STATIC
UINT64
UfsQcomTicks (
  VOID
  )
{
  return GetPerformanceCounter ();
}

/**
  把裸计数差换成微秒。

  @param[in]  Ticks  两次 UfsQcomTicks 的差

  @return 微秒数
**/
STATIC
UINT64
UfsQcomMicros (
  IN UINT64  Ticks
  )
{
  return DivU64x32 (GetTimeInNanoSecond (Ticks), 1000);
}

/**
  每 128 条命令把耗时拆分打一行，之后清零重新累计。

  Flush 在每条命令的收尾处调一次，也在 query 请求里调，因此这里的“命令数”略多于
  SCSI 命令数；对比的是同一量级，不影响判断。

  @param[in]  Private  驱动私有数据
**/
STATIC
VOID
UfsQcomReportStats (
  IN UFS_QCOM_PRIVATE  *Private
  )
{
  UFS_QCOM_STATS  *Stats;
  UINT64          Commands;

  Stats = &Private->Stats;
  if (Stats->Commands < 128) {
    return;
  }

  Commands = Stats->Commands;
  DEBUG ((
    DEBUG_INFO,
    "UfsQcom: %lu cmds, attr %lu us, map %lu us, unmap %lu us, flush gap %lu us\n",
    Commands,
    DivU64x32 (Stats->AttributeMicros, (UINT32)Commands),
    DivU64x32 (Stats->MapMicros, (UINT32)Commands),
    DivU64x32 (Stats->UnmapMicros, (UINT32)Commands),
    DivU64x32 (Stats->GapMicros, (UINT32)Commands)
    ));
  ZeroMem (Stats, sizeof (*Stats));
}

/**
  返回 UFS 主控的 MMIO 窗口基址。

  @param[in]  This     控制器协议实例
  @param[out] MmioBar  窗口基址

  @retval EFI_SUCCESS            基址已写出
  @retval EFI_INVALID_PARAMETER  参数为空
**/
STATIC
EFI_STATUS
EFIAPI
UfsQcomGetUfsHcMmioBar (
  IN  EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This,
  OUT UINTN                              *MmioBar
  )
{
  UFS_QCOM_PRIVATE  *Private;

  if ((This == NULL) || (MmioBar == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Private  = UfsQcomPrivateFromHc (This);
  *MmioBar = Private->Base;
  return EFI_SUCCESS;
}

/**
  分配描述符缓冲区，并把它设成不可缓存内存。

  UfsPassThruDxe 在缓冲区里填 UTRD、UPIU 与 PRDT，然后靠 Flush() 加门铃；缓冲区按
  可缓存内存访问时，写操作可能还停在 CPU 的缓存里。设成 WC（AArch64 上是 Normal
  Non-Cacheable）之后，Flush 只需要一条 DSB。

  @param[in]  This         控制器协议实例
  @param[in]  Type         分配类型，UfsPassThruDxe 传 AllocateAnyPages
  @param[in]  MemoryType   内存类型
  @param[in]  Pages        页数
  @param[out] HostAddress  分配到的地址
  @param[in]  Attributes   调用方要求的属性，本驱动统一按不可缓存处理

  @retval EFI_SUCCESS           缓冲区已分配
  @retval EFI_INVALID_PARAMETER 参数非法
  @retval EFI_OUT_OF_RESOURCES  内存不足或登记项分配失败
  @retval EFI_DEVICE_ERROR      属性设置失败
**/
STATIC
EFI_STATUS
EFIAPI
UfsQcomAllocateBuffer (
  IN  EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This,
  IN  EFI_ALLOCATE_TYPE                   Type,
  IN  EFI_MEMORY_TYPE                     MemoryType,
  IN  UINTN                               Pages,
  OUT VOID                                **HostAddress,
  IN  UINT64                              Attributes
  )
{
  EFI_STATUS            Status;
  EFI_PHYSICAL_ADDRESS  Address;
  UFS_QCOM_PRIVATE      *Private;
  UFS_QCOM_ALLOCATION   *Node;
  UINT64                Start;

  if ((This == NULL) || (HostAddress == NULL) || (Pages == 0)) {
    return EFI_INVALID_PARAMETER;
  }

  if ((Attributes & ~(UINT64)(EFI_MEMORY_UC | EFI_MEMORY_WC | EFI_MEMORY_WT | EFI_MEMORY_WB)) != 0) {
    return EFI_UNSUPPORTED;
  }

  // 协议规定 Type 由实现忽略（UfsPassThruDxe 传 AllocateAnyPages），因此统一按
  // AllocateAnyPages 分配；把 Type 直接转发给 gBS->AllocatePages 会让
  // AllocateMaxAddress 与 AllocateAddress 带上不存在的上限或地址约束
  (VOID)Type;
  Private = UfsQcomPrivateFromHc (This);

  Address = MAX_UINT64;
  Status  = gBS->AllocatePages (AllocateAnyPages, MemoryType, Pages, &Address);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // 页属性走 EFI_CPU_ARCH_PROTOCOL，不走 gDS->SetMemorySpaceAttributes。后者在 GCD
  // 内存空间锁里回调同一个协议，而 ArmPkg 拆 2 MiB 块时用 AllocatePages 取页级表，
  // 嵌套的内存空间操作会把 GCD 映射链表上的节点释放掉再插入，链因此留下已回收的节点；
  // 本机上那个节点的内容已被填成 0xAF，下一次遍历就在 CoreSearchGcdMapEntry 里报
  // 同步异常。这里只改页表，不动 GCD。
  //
  Start  = UfsQcomTicks ();
  Status = Private->Cpu->SetMemoryAttributes (
                            Private->Cpu,
                            Address,
                            EFI_PAGES_TO_SIZE (Pages),
                            EFI_MEMORY_WC
                            );
  Private->Stats.AttributeMicros += UfsQcomMicros (UfsQcomTicks () - Start);
  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_ERROR,
      "UfsQcom: failed to set buffer 0x%lx uncached: %r\n",
      (UINT64)Address,
      Status
      ));
    gBS->FreePages (Address, Pages);
    return EFI_DEVICE_ERROR;
  }

  // 登记页数，FreeBuffer 按登记值释放
  Node = AllocatePool (sizeof (*Node));
  if (Node == NULL) {
    gBS->FreePages (Address, Pages);
    return EFI_OUT_OF_RESOURCES;
  }

  Node->Address = Address;
  Node->Pages   = Pages;
  InsertTailList (&Private->AllocationList, &Node->Link);

  *HostAddress = (VOID *)(UINTN)Address;
  return EFI_SUCCESS;
}

/**
  释放 AllocateBuffer() 分配的缓冲区。

  释放的页数按 AllocateBuffer() 的记录，入参 Pages 只用于发现调用方的传法差异：
  UfsPassThruDxe 的两处错误分支传字节数，按入参释放会多释放 4096 倍。

  @param[in]  This         控制器协议实例
  @param[in]  Pages        调用方声明的页数
  @param[in]  HostAddress  缓冲区地址

  @retval EFI_SUCCESS           已释放
  @retval EFI_INVALID_PARAMETER 参数非法或地址没有登记
**/
STATIC
EFI_STATUS
EFIAPI
UfsQcomFreeBuffer (
  IN EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This,
  IN UINTN                               Pages,
  IN VOID                                *HostAddress
  )
{
  UFS_QCOM_PRIVATE      *Private;
  UFS_QCOM_ALLOCATION   *Node;
  LIST_ENTRY            *Link;
  EFI_PHYSICAL_ADDRESS  Address;
  UINTN                 RecordedPages;
  UINT64                Start;

  if ((This == NULL) || (HostAddress == NULL) || (Pages == 0)) {
    return EFI_INVALID_PARAMETER;
  }

  Private = UfsQcomPrivateFromHc (This);
  for (Link = Private->AllocationList.ForwardLink;
       Link != &Private->AllocationList;
       Link = Link->ForwardLink)
  {
    Node = BASE_CR (Link, UFS_QCOM_ALLOCATION, Link);
    if (Node->Address != (EFI_PHYSICAL_ADDRESS)(UINTN)HostAddress) {
      continue;
    }

    Address       = Node->Address;
    RecordedPages = Node->Pages;
    if (Pages != RecordedPages) {
      DEBUG ((
        DEBUG_WARN,
        "UfsQcom: FreeBuffer 0x%lx called with %u pages, allocated %u\n",
        (UINT64)Address,
        (UINT32)Pages,
        (UINT32)RecordedPages
        ));
    }

    RemoveEntryList (&Node->Link);
    FreePool (Node);

    // 交回池之前恢复写回策略：页表停在不可缓存上会让后来的对象跑得慢，
    // 也与 GCD 登记的属性对不上
    Start = UfsQcomTicks ();
    Private->Cpu->SetMemoryAttributes (
                    Private->Cpu,
                    Address,
                    EFI_PAGES_TO_SIZE (RecordedPages),
                    EFI_MEMORY_WB
                    );
    Private->Stats.AttributeMicros += UfsQcomMicros (UfsQcomTicks () - Start);
    return gBS->FreePages (Address, RecordedPages);
  }

  DEBUG ((
    DEBUG_ERROR,
    "UfsQcom: FreeBuffer 0x%lx was not allocated by this driver\n",
    (UINT64)(UINTN)HostAddress
    ));
  return EFI_INVALID_PARAMETER;
}

/**
  把一段主机内存交给控制器，返回设备侧地址并记录方向。

  本机 UFS 的 SMMU 上下文由 XBL 建好，设备地址与主机地址相同；需要处理的是数据缓冲
  方向的缓存维护。设备写的方向一律用 `WriteBackInvalidateDataCacheRange`：
  `ArmCacheMaintenanceLib` 的 `CacheRangeOperation` 会把起点向下取整到缓存行，并对
  区间内的每一行跑同一个操作；`InvalidateDataCacheRange` 在这些行上执行的是 `dc ivac`，
  起始缓冲前面那一行如果是脏的（池头部、相邻对象的指针刚被写过），那个写就丢了。
  先写回再失效把邻行的脏数据变成内存里的新值，丢掉的全是不再需要的行。

  @param[in]     This            控制器协议实例
  @param[in]     Operation       访问方向
  @param[in]     HostAddress     主机地址
  @param[in,out] NumberOfBytes   字节数
  @param[out]    DeviceAddress   设备侧地址
  @param[out]    Mapping         映射记录，Unmap 时传回

  @retval EFI_SUCCESS           已建立映射
  @retval EFI_OUT_OF_RESOURCES  映射记录分配失败
  @retval EFI_INVALID_PARAMETER 参数非法
**/
STATIC
EFI_STATUS
EFIAPI
UfsQcomMap (
  IN     EDKII_UFS_HOST_CONTROLLER_PROTOCOL        *This,
  IN     EDKII_UFS_HOST_CONTROLLER_OPERATION       Operation,
  IN     VOID                                      *HostAddress,
  IN OUT UINTN                                     *NumberOfBytes,
  OUT    EFI_PHYSICAL_ADDRESS                      *DeviceAddress,
  OUT    VOID                                      **Mapping
  )
{
  UFS_QCOM_PRIVATE  *Private;
  UFS_QCOM_MAPPING  *Node;
  UINT64            Start;

  if ((This == NULL) || (HostAddress == NULL) || (NumberOfBytes == NULL) ||
      (DeviceAddress == NULL) || (Mapping == NULL))
  {
    return EFI_INVALID_PARAMETER;
  }

  Private = UfsQcomPrivateFromHc (This);
  Start   = UfsQcomTicks ();

  if (*NumberOfBytes == 0) {
    *DeviceAddress = (EFI_PHYSICAL_ADDRESS)(UINTN)HostAddress;
    *Mapping       = NULL;
    return EFI_SUCCESS;
  }

  if (Operation == EdkiiUfsHcOperationBusMasterCommonBuffer) {
    // AllocateBuffer 给出的缓冲区已经是不可缓存内存，地址直接交给设备
    *DeviceAddress = (EFI_PHYSICAL_ADDRESS)(UINTN)HostAddress;
    *Mapping       = NULL;
    return EFI_SUCCESS;
  }

  if (Operation == EdkiiUfsHcOperationBusMasterRead) {
    // 设备读主机内存，先把缓存写回
    WriteBackDataCacheRange (HostAddress, *NumberOfBytes);
  } else if (Operation == EdkiiUfsHcOperationBusMasterWrite) {
    // 设备写主机内存：先写回再失效。只失效的话，缓冲起点所在的上一行里属于别的对象的
    // 脏数据会跟着丢掉，池头部一坏，后面的分配就会把仍在用的块再发出去
    WriteBackInvalidateDataCacheRange (HostAddress, *NumberOfBytes);
  } else {
    return EFI_INVALID_PARAMETER;
  }

  Node = AllocatePool (sizeof (*Node));
  if (Node == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Node->HostAddress = HostAddress;
  Node->Length      = *NumberOfBytes;
  Node->Operation   = Operation;
  InsertTailList (&Private->MappingList, &Node->Link);

  *DeviceAddress = (EFI_PHYSICAL_ADDRESS)(UINTN)HostAddress;
  *Mapping       = Node;
  Private->Stats.MapMicros += UfsQcomMicros (UfsQcomTicks () - Start);
  return EFI_SUCCESS;
}

/**
  结束一次 Map，按方向补缓存维护。

  CommonBuffer 的映射记录为空，直接返回。只有仍然登记在册的节点会被处理：上游
  `UfsReconcileDataTransferBuffer` 在 Unmap 之后不清 `TransReq->DataBufMapping`，
  重复清理同一笔映射时不能再释放一次池块——池块的 free list 指针正好写在块首，
  二次释放之后它会被当成“函数指针”读出来，调用就跳到堆上。

  @param[in]  This     控制器协议实例
  @param[in]  Mapping  由 Map 返回的记录

  @retval EFI_SUCCESS  已解除映射，或该记录已经不在册
**/
STATIC
EFI_STATUS
EFIAPI
UfsQcomUnmap (
  IN EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This,
  IN VOID                                *Mapping
  )
{
  UFS_QCOM_PRIVATE  *Private;
  UFS_QCOM_MAPPING  *Node;
  LIST_ENTRY        *Link;
  UINT64            Start;

  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (Mapping == NULL) {
    return EFI_SUCCESS;
  }

  Private = UfsQcomPrivateFromHc (This);
  Start   = UfsQcomTicks ();
  for (Link = Private->MappingList.ForwardLink;
       Link != &Private->MappingList;
       Link = Link->ForwardLink)
  {
    Node = BASE_CR (Link, UFS_QCOM_MAPPING, Link);
    if ((VOID *)Node != Mapping) {
      continue;
    }

    if (Node->Operation == EdkiiUfsHcOperationBusMasterWrite) {
      // 与 Map 同一种维护方式：写回再失效，邻行的脏数据不会被丢掉
      WriteBackInvalidateDataCacheRange (Node->HostAddress, Node->Length);
    }

    RemoveEntryList (&Node->Link);
    FreePool (Node);
    Private->Stats.UnmapMicros += UfsQcomMicros (UfsQcomTicks () - Start);
    return EFI_SUCCESS;
  }

  DEBUG ((
    DEBUG_WARN,
    "UfsQcom: Unmap 0x%lx is not a live mapping\n",
    (UINT64)(UINTN)Mapping
    ));
  return EFI_SUCCESS;
}

/**
  在门铃写入之前把描述符的写操作推过总线。

  描述符缓冲区按不可缓存内存分配，这里只需一条数据同步屏障。

  @param[in]  This  控制器协议实例

  @retval EFI_SUCCESS  屏障已执行
**/
STATIC
EFI_STATUS
EFIAPI
UfsQcomFlush (
  IN EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This
  )
{
  UFS_QCOM_PRIVATE  *Private;
  UFS_QCOM_STATS    *Stats;
  UINT64            Now;

  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Private = UfsQcomPrivateFromHc (This);
  Stats   = &Private->Stats;
  Now     = UfsQcomTicks ();
  if (Stats->LastFlush != 0) {
    Stats->GapMicros += UfsQcomMicros (Now - Stats->LastFlush);
  }

  Stats->LastFlush = Now;
  Stats->Commands++;

  ArmDataSynchronizationBarrier ();
  UfsQcomReportStats (Private);
  return EFI_SUCCESS;
}

/**
  UFS 寄存器窗口的读写。

  @param[in]     Private  驱动私有数据
  @param[in]     Write    为真时写，否则读
  @param[in]     Width    访问宽度
  @param[in]     Offset   相对窗口基址的偏移
  @param[in]     Count    访问个数
  @param[in,out] Buffer   读写缓冲

  @retval EFI_SUCCESS           访问完成
  @retval EFI_UNSUPPORTED       宽度或偏移超出窗口
  @retval EFI_INVALID_PARAMETER 参数非法
**/
STATIC
EFI_STATUS
UfsQcomMmioAccess (
  IN     UFS_QCOM_PRIVATE                           *Private,
  IN     BOOLEAN                                    Write,
  IN     EDKII_UFS_HOST_CONTROLLER_PROTOCOL_WIDTH   Width,
  IN     UINT64                                     Offset,
  IN     UINTN                                      Count,
  IN OUT VOID                                       *Buffer
  )
{
  UINTN   Size;
  UINTN   Index;
  UINTN   Address;

  if ((Width >= EfiUfsHcWidthMaximum) || (Buffer == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  switch (Width) {
    case EfiUfsHcWidthUint8:
      Size = sizeof (UINT8);
      break;
    case EfiUfsHcWidthUint16:
      Size = sizeof (UINT16);
      break;
    case EfiUfsHcWidthUint32:
      Size = sizeof (UINT32);
      break;
    case EfiUfsHcWidthUint64:
      Size = sizeof (UINT64);
      break;
    default:
      return EFI_INVALID_PARAMETER;
  }

  if ((Offset + MultU64x32 (Size, (UINT32)Count)) > UFS_HC_SIZE) {
    return EFI_UNSUPPORTED;
  }

  Address = (UINTN)(Private->Base + Offset);
  for (Index = 0; Index < Count; Index++) {
    switch (Width) {
      case EfiUfsHcWidthUint8:
        if (Write) {
          MmioWrite8 (Address, ((UINT8 *)Buffer)[Index]);
        } else {
          ((UINT8 *)Buffer)[Index] = MmioRead8 (Address);
        }

        Address += sizeof (UINT8);
        break;
      case EfiUfsHcWidthUint16:
        if (Write) {
          MmioWrite16 (Address, ((UINT16 *)Buffer)[Index]);
        } else {
          ((UINT16 *)Buffer)[Index] = MmioRead16 (Address);
        }

        Address += sizeof (UINT16);
        break;
      case EfiUfsHcWidthUint32:
        if (Write) {
          MmioWrite32 (Address, ((UINT32 *)Buffer)[Index]);
        } else {
          ((UINT32 *)Buffer)[Index] = MmioRead32 (Address);
        }

        Address += sizeof (UINT32);
        break;
      case EfiUfsHcWidthUint64:
        if (Write) {
          MmioWrite64 (Address, ((UINT64 *)Buffer)[Index]);
        } else {
          ((UINT64 *)Buffer)[Index] = MmioRead64 (Address);
        }

        Address += sizeof (UINT64);
        break;
      default:
        return EFI_INVALID_PARAMETER;
    }
  }

  return EFI_SUCCESS;
}

/**
  读 UFS 寄存器窗口。

  @param[in]     This    控制器协议实例
  @param[in]     Width   访问宽度
  @param[in]     Offset  偏移
  @param[in]     Count   个数
  @param[in,out] Buffer  目的缓冲

  @retval EFI_SUCCESS  读取完成
**/
STATIC
EFI_STATUS
EFIAPI
UfsQcomRead (
  IN     EDKII_UFS_HOST_CONTROLLER_PROTOCOL        *This,
  IN     EDKII_UFS_HOST_CONTROLLER_PROTOCOL_WIDTH  Width,
  IN     UINT64                                    Offset,
  IN     UINTN                                     Count,
  IN OUT VOID                                      *Buffer
  )
{
  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  return UfsQcomMmioAccess (UfsQcomPrivateFromHc (This), FALSE, Width, Offset, Count, Buffer);
}

/**
  写 UFS 寄存器窗口。

  @param[in]  This    控制器协议实例
  @param[in]  Width   访问宽度
  @param[in]  Offset  偏移
  @param[in]  Count   个数
  @param[in]  Buffer  源缓冲

  @retval EFI_SUCCESS  写入完成
**/
STATIC
EFI_STATUS
EFIAPI
UfsQcomWrite (
  IN EDKII_UFS_HOST_CONTROLLER_PROTOCOL        *This,
  IN EDKII_UFS_HOST_CONTROLLER_PROTOCOL_WIDTH  Width,
  IN UINT64                                    Offset,
  IN UINTN                                     Count,
  IN VOID                                      *Buffer
  )
{
  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  return UfsQcomMmioAccess (UfsQcomPrivateFromHc (This), TRUE, Width, Offset, Count, Buffer);
}

/**
  把一段寄存器窗口补登进 GCD 并设成设备内存。

  uefiplat.cfg 的 RegisterMap 只列了平台认为需要的窗口，UFS 与 GCC 都不在其中；
  未登记的地址在页表里没有映射，直接访问会触发同步异常。

  @param[in]  Base    窗口基址
  @param[in]  Length  窗口长度

  @retval EFI_SUCCESS  窗口已可用于 MMIO
**/
STATIC
EFI_STATUS
UfsQcomMapMmioWindow (
  IN EFI_PHYSICAL_ADDRESS  Base,
  IN UINT64                Length
  )
{
  EFI_STATUS                       Status;
  EFI_GCD_MEMORY_SPACE_DESCRIPTOR  Descriptor;

  Status = gDS->GetMemorySpaceDescriptor (Base, &Descriptor);
  if (!EFI_ERROR (Status) && (Descriptor.GcdMemoryType == EfiGcdMemoryTypeMemoryMappedIo)) {
    if ((Descriptor.Attributes & (EFI_MEMORY_UC | EFI_MEMORY_WC)) != 0) {
      return EFI_SUCCESS;
    }

    return gDS->SetMemorySpaceAttributes (Base, Length, EFI_MEMORY_UC);
  }

  Status = gDS->AddMemorySpace (EfiGcdMemoryTypeMemoryMappedIo, Base, Length, EFI_MEMORY_UC);
  if (EFI_ERROR (Status) && (Status != EFI_ALREADY_STARTED)) {
    DEBUG ((
      DEBUG_ERROR,
      "UfsQcom: AddMemorySpace 0x%lx + 0x%lx failed: %r\n",
      (UINT64)Base,
      Length,
      Status
      ));
    return Status;
  }

  return gDS->SetMemorySpaceAttributes (Base, Length, EFI_MEMORY_UC);
}

/**
  打开 UFS 的电源域与时钟。

  时钟名沿用本机 ClockDxe 的命名，频率取 Linux ufs-qcom 在同一 SoC 上的配置；分支类
  时钟（ahb、symbol、qref）只使能，频率由父时钟决定。

  @param[in]  Private  驱动私有数据

  @retval EFI_SUCCESS  电源与时钟已就绪
**/
STATIC
EFI_STATUS
UfsQcomPowerOn (
  IN UFS_QCOM_PRIVATE  *Private
  )
{
  EFI_STATUS  Status;
  UINT32      ResultHz;
  UINTN       Index;

  Status = Private->Clock->GetClockPowerDomainID (
                                     Private->Clock,
                                     UFS_POWER_DOMAIN_NAME,
                                     &Private->PowerDomainId
                                     );
  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_ERROR,
      "UfsQcom: clock power domain %a not found: %r\n",
      UFS_POWER_DOMAIN_NAME,
      Status
      ));
    return Status;
  }

  Status = Private->Clock->EnableClockPowerDomain (Private->Clock, Private->PowerDomainId);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "UfsQcom: enabling %a failed: %r\n", UFS_POWER_DOMAIN_NAME, Status));
    return Status;
  }

  for (Index = 0; Index < ARRAY_SIZE (mUfsClocks); Index++) {
    Status = Private->Clock->GetClockID (Private->Clock, mUfsClocks[Index].Name, &Private->ClockId[Index]);
    if (EFI_ERROR (Status)) {
      DEBUG ((
        DEBUG_ERROR,
        "UfsQcom: clock %a not found: %r\n",
        mUfsClocks[Index].Name,
        Status
        ));
      return Status;
    }

    if (mUfsClocks[Index].FrequencyHz != 0) {
      ResultHz = 0;
      Status   = Private->Clock->SetClockFreqHz (
                                    Private->Clock,
                                    Private->ClockId[Index],
                                    mUfsClocks[Index].FrequencyHz,
                                    EFI_CLOCK_FREQUENCY_HZ_CLOSEST,
                                    &ResultHz
                                    );
      if (EFI_ERROR (Status)) {
        DEBUG ((
          DEBUG_ERROR,
          "UfsQcom: setting %a to %u Hz failed: %r\n",
          mUfsClocks[Index].Name,
          mUfsClocks[Index].FrequencyHz,
          Status
          ));
        return Status;
      }

      if (ResultHz != mUfsClocks[Index].FrequencyHz) {
        DEBUG ((
          DEBUG_WARN,
          "UfsQcom: %a runs at %u Hz, asked for %u Hz\n",
          mUfsClocks[Index].Name,
          ResultHz,
          mUfsClocks[Index].FrequencyHz
          ));
      }
    }

    Status = Private->Clock->EnableClock (Private->Clock, Private->ClockId[Index]);
    if (EFI_ERROR (Status)) {
      DEBUG ((
        DEBUG_ERROR,
        "UfsQcom: enabling %a failed: %r\n",
        mUfsClocks[Index].Name,
        Status
        ));
      return Status;
    }
  }

  DEBUG ((DEBUG_INFO, "UfsQcom: clocks and power domain are on\n"));
  return EFI_SUCCESS;
}

// UIC 属性一项：Mib 是 UniPro 属性号，Value 是本端要写的值
typedef struct {
  UINT32    Mib;
  UINT32    Value;
} UFS_QCOM_UIC_ATTRIBUTE;

// DL 层超时的缺省值，取自 Linux unipro.h 的 DL_*_Default。顺序与
// ufshcd_dme_change_power_mode 一致：先是随换档交给对端的六个 user data，再是本端的
// DME 三个属性
STATIC CONST UFS_QCOM_UIC_ATTRIBUTE  mUfsLinkTimeouts[] = {
  { UFS_PA_PWRMODEUSERDATA0, 8191  },
  { UFS_PA_PWRMODEUSERDATA1, 65535 },
  { UFS_PA_PWRMODEUSERDATA2, 32767 },
  { UFS_PA_PWRMODEUSERDATA3, 8191  },
  { UFS_PA_PWRMODEUSERDATA4, 65535 },
  { UFS_PA_PWRMODEUSERDATA5, 32767 },
  { UFS_DME_LOCALFC0TIMEOUT, 8191  },
  { UFS_DME_LOCALTC0TIMEOUT, 65535 },
  { UFS_DME_LOCALAFC0TIMEOUT, 32767 }
};

/**
  发一条带 GenSelectorIndex 的 DME 命令。

  M-PHY 属性按 lane 取样，取样编号放在参数 1 的低 16 位；普通 UniPro 属性传 0。
  UfsPassThruDxe 通过平台协议交出 UIC 命令的执行入口（UfsExecUicCommand），换档序列
  因此不必自己碰 UICCMD 寄存器，也不用管 UCCS 的清理与超时。

  @param[in]  Interface  UfsPassThruDxe 交出的驱动接口
  @param[in]  Opcode     UFS_UIC_DME_GET、UFS_UIC_DME_SET 或对端的那两种
  @param[in]  Mib        UniPro 属性号
  @param[in]  Selector   GenSelectorIndex，普通属性传 0
  @param[in]  Value      DME_SET 的取值，DME_GET 时忽略
  @param[out] Result     DME_GET 读回的取值，可为 NULL

  @retval EFI_SUCCESS  命令完成
  @retval 其余         执行失败时的状态
**/
STATIC
EFI_STATUS
UfsQcomUicDmeSel (
  IN  EDKII_UFS_HC_DRIVER_INTERFACE  *Interface,
  IN  UINT32                         Opcode,
  IN  UINT32                         Mib,
  IN  UINT32                         Selector,
  IN  UINT32                         Value,
  OUT UINT32                         *Result OPTIONAL
  )
{
  EDKII_UIC_COMMAND  Command;
  EFI_STATUS         Status;

  ZeroMem (&Command, sizeof (Command));
  Command.Opcode = Opcode;
  // 高 16 位是属性号，低 16 位是 GenSelectorIndex
  Command.Arg1 = (Mib << 16) | (Selector & 0xFFFF);
  Command.Arg3 = Value;

  Status = Interface->UfsExecUicCommand (Interface, &Command);
  if (EFI_ERROR (Status)) {
    // UfsPassThruDxe 把 UIC 的结果码放回命令结构里，低字节是 UniPro 的应答：
    // 0 正常，1 属性非法，2 属性值非法，3 只读，其余见 UFSHCI 的 UIC Command Result Code
    DEBUG ((
      DEBUG_ERROR,
      "UfsQcom: UIC opcode 0x%02x MIB 0x%04x sel 0x%x value 0x%x: %r, result code 0x%x\n",
      Opcode,
      Mib,
      Selector,
      Value,
      Status,
      Command.Arg2 & 0xFF
      ));
    return Status;
  }

  if (Result != NULL) {
    *Result = Command.Arg3;
  }

  return EFI_SUCCESS;
}

/**
  发一条不带 GenSelectorIndex 的 DME_GET 或 DME_SET。

  @param[in]  Interface  UfsPassThruDxe 交出的驱动接口
  @param[in]  Opcode     UFS_UIC_DME_GET 或 UFS_UIC_DME_SET
  @param[in]  Mib        UniPro 属性号
  @param[in]  Value      DME_SET 的取值，DME_GET 时忽略
  @param[out] Result     DME_GET 读回的取值，可为 NULL

  @retval EFI_SUCCESS  命令完成
  @retval 其余         执行失败时的状态
**/
STATIC
EFI_STATUS
UfsQcomUicDme (
  IN  EDKII_UFS_HC_DRIVER_INTERFACE  *Interface,
  IN  UINT32                         Opcode,
  IN  UINT32                         Mib,
  IN  UINT32                         Value,
  OUT UINT32                         *Result OPTIONAL
  )
{
  return UfsQcomUicDmeSel (Interface, Opcode, Mib, 0, Value, Result);
}

/**
  执行一条 UIC 命令。

  照 UfsPassThruDxe 的 `UfsExecUicCommands` 写：清上一轮的 `UCCS`、写三个参数寄存器、
  等 `HCS.UCRDY`、写 `UICCMD`、等 `UCCS`、读回参数 2 与 3，结果码非零时返回
  `EFI_DEVICE_ERROR`。自己实现一份是为了 Shell 侧那一段：那里的 UIC 命令发生在控制器
  绑定之外，而 UfsPassThruDxe 的接口指向它自己的私有数据，断开时就已经释放。

  @param[in]      This        驱动接口
  @param[in,out]  UicCommand  命令参数与读回的参数

  @retval EFI_SUCCESS       结果码为 0
  @retval EFI_TIMEOUT       UCRDY 或 UCCS 没有在 3 s 内到位
  @retval EFI_DEVICE_ERROR  UniPro 报出非零结果码
**/
STATIC
EFI_STATUS
EFIAPI
UfsQcomExecUicCommand (
  IN     EDKII_UFS_HC_DRIVER_INTERFACE  *This,
  IN OUT EDKII_UIC_COMMAND              *UicCommand
  )
{
  UFS_QCOM_PRIVATE  *Private;
  UINTN             Index;

  if ((This == NULL) || (UicCommand == NULL) || (This->UfsHcProtocol == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Private = UfsQcomPrivateFromHc (This->UfsHcProtocol);

  // UCCS 写一清零：上一轮的完成位不先清掉，下面的轮询会立即命中
  if ((MmioRead32 (Private->Base + UFS_HC_IS_OFFSET) & UFS_HC_IS_UCCS) != 0) {
    MmioWrite32 (Private->Base + UFS_HC_IS_OFFSET, UFS_HC_IS_UCCS);
  }

  // 规范要求 HCS.UCRDY 为 1 才能写 UICCMD
  for (Index = 0; Index < UFS_UIC_POLL_MAX_COUNT; Index++) {
    if ((MmioRead32 (Private->Base + UFS_HC_STATUS_OFFSET) & UFS_HC_HCS_UCRDY) != 0) {
      break;
    }

    MicroSecondDelay (UFS_UIC_POLL_STEP_US);
  }

  if (Index == UFS_UIC_POLL_MAX_COUNT) {
    DEBUG ((
      DEBUG_ERROR,
      "UfsQcom: UCRDY stayed clear, HCS 0x%08x\n",
      MmioRead32 (Private->Base + UFS_HC_STATUS_OFFSET)
      ));
    return EFI_TIMEOUT;
  }

  MmioWrite32 (Private->Base + UFS_HC_UIC_ARG1_OFFSET, UicCommand->Arg1);
  MmioWrite32 (Private->Base + UFS_HC_UIC_ARG2_OFFSET, UicCommand->Arg2);
  MmioWrite32 (Private->Base + UFS_HC_UIC_ARG3_OFFSET, UicCommand->Arg3);
  MmioWrite32 (Private->Base + UFS_HC_UIC_CMD_OFFSET, UicCommand->Opcode);

  for (Index = 0; Index < UFS_UIC_POLL_MAX_COUNT; Index++) {
    if ((MmioRead32 (Private->Base + UFS_HC_IS_OFFSET) & UFS_HC_IS_UCCS) != 0) {
      break;
    }

    MicroSecondDelay (UFS_UIC_POLL_STEP_US);
  }

  if (Index == UFS_UIC_POLL_MAX_COUNT) {
    DEBUG ((
      DEBUG_ERROR,
      "UfsQcom: no UCCS, IS 0x%08x\n",
      MmioRead32 (Private->Base + UFS_HC_IS_OFFSET)
      ));
    return EFI_TIMEOUT;
  }

  UicCommand->Arg2 = MmioRead32 (Private->Base + UFS_HC_UIC_ARG2_OFFSET);
  UicCommand->Arg3 = MmioRead32 (Private->Base + UFS_HC_UIC_ARG3_OFFSET);

  if ((UicCommand->Arg2 & 0xFF) != 0) {
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

// Shell 侧的试验命令与开机路径共用同一份 UIC 执行入口。`UfsHcProtocol` 在驱动入口处
// 填上，不随控制器绑定变化，因此断开与重新绑定之间也能发 UIC 命令
STATIC EDKII_UFS_HC_DRIVER_INTERFACE  mUfsQcomInterface;

/**
  按 WDC 器件的要求抬高对端的 `PA_TACTIVATE`。

  `PA_TACTIVATE` 是 PA 层在换档之后等 lane 变成活动的时间，两侧各用自己的
  `PA_GRANULARITY` 与取值，比较之前先折算成微秒。Linux 把“本端的激活时间小于对端”
  写成 UFS_DEVICE_QUIRK_HOST_PA_TACTIVATE，并在 ufs-qcom 的器件表里给 WDC 的全部型号
  挂上它：本端的激活时间更短时链路在 UniPro 层看起来已经起来，数据却可能落在对端还没
  准备好的窗口里。HS-G4 的符号时间是 G3 的三分之二，这个窗口在换档之后立刻能看出来，
  所以调优放在写属性之前。

  读不到对端属性时只留一行警告：换档命令会给出真正的结论。

  @param[in]  Interface  UfsPassThruDxe 交出的驱动接口
**/
STATIC
VOID
UfsQcomTunePaTactivate (
  IN EDKII_UFS_HC_DRIVER_INTERFACE  *Interface
  )
{
  // PA_GRANULARITY 的六个合法取值各代表多少微秒，取自 Linux 的 gran_to_us_table
  STATIC CONST UINT32  GranularityUs[] = { 1, 4, 8, 16, 32, 100 };

  EFI_STATUS  Status;
  UINT32      HostGranularity;
  UINT32      PeerGranularity;
  UINT32      HostTactivate;
  UINT32      PeerTactivate;
  UINT32      HostUs;
  UINT32      PeerUs;
  UINT32      TunedPeer;

  Status = UfsQcomUicDme (Interface, UFS_UIC_DME_GET, UFS_PA_GRANULARITY, 0, &HostGranularity);
  if (EFI_ERROR (Status)) {
    return;
  }

  Status = UfsQcomUicDme (Interface, UFS_UIC_DME_PEER_GET, UFS_PA_GRANULARITY, 0, &PeerGranularity);
  if (EFI_ERROR (Status)) {
    return;
  }

  Status = UfsQcomUicDme (Interface, UFS_UIC_DME_GET, UFS_PA_TACTIVATE, 0, &HostTactivate);
  if (EFI_ERROR (Status)) {
    return;
  }

  Status = UfsQcomUicDme (Interface, UFS_UIC_DME_PEER_GET, UFS_PA_TACTIVATE, 0, &PeerTactivate);
  if (EFI_ERROR (Status)) {
    return;
  }

  // 粒度越界时折算出来的时间没有意义，直接放弃这一次调优
  if ((HostGranularity < 1) || (HostGranularity > UFS_PA_GRANULARITY_MAX) ||
      (PeerGranularity < 1) || (PeerGranularity > UFS_PA_GRANULARITY_MAX))
  {
    DEBUG ((
      DEBUG_WARN,
      "UfsQcom: PA_GRANULARITY out of range: host %u, peer %u\n",
      HostGranularity,
      PeerGranularity
      ));
    return;
  }

  HostUs = HostTactivate * GranularityUs[HostGranularity - 1];
  PeerUs = PeerTactivate * GranularityUs[PeerGranularity - 1];
  // 四个原始值都写出来：调优之后对端会变成新值，回看这一行才知道原来的取值
  DEBUG ((
    DEBUG_INFO,
    "UfsQcom: PA_TActivate host %u us (gran %u x %u), peer %u us (gran %u x %u)\n",
    HostUs,
    HostGranularity,
    HostTactivate,
    PeerUs,
    PeerGranularity,
    PeerTactivate
    ));

  if (HostUs <= PeerUs) {
    return;
  }

  // 换算到对端的粒度并多给一个单位，与 Linux 的 ufshcd_quirk_tune_host_pa_tactivate 一致
  TunedPeer = HostUs / GranularityUs[PeerGranularity - 1] + 1;
  Status    = UfsQcomUicDme (Interface, UFS_UIC_DME_PEER_SET, UFS_PA_TACTIVATE, TunedPeer, NULL);
  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_WARN,
      "UfsQcom: raising the peer PA_TACTIVATE to %u failed: %r\n",
      TunedPeer,
      Status
      ));
    return;
  }

  DEBUG ((
    DEBUG_INFO,
    "UfsQcom: peer PA_TACTIVATE raised to %u (gran %u), %u us\n",
    TunedPeer,
    PeerGranularity,
    TunedPeer * GranularityUs[PeerGranularity - 1]
    ));
}

/**
  清掉三个 UIC 错误码寄存器。

  `UECPA`、`UECDL` 与 `UECDME` 都是写一清零，而错误位一旦置起就一直留在寄存器里：换档
  失败之后再读，读到的是这一轮与前面几轮叠在一起的位（健康的 G3 那次也读到
  `UECPA 0x80000010`）。换档之前清一次，报告里的错误码才属于这一次尝试。

  @param[in]  Private  驱动私有数据
**/
STATIC
VOID
UfsQcomClearLinkErrors (
  IN UFS_QCOM_PRIVATE  *Private
  )
{
  MmioWrite32 (Private->Base + UFS_HC_UECPA_OFFSET, MAX_UINT32);
  MmioWrite32 (Private->Base + UFS_HC_UECDL_OFFSET, MAX_UINT32);
  MmioWrite32 (Private->Base + UFS_HC_UECDME_OFFSET, MAX_UINT32);
  // 读回一次，让三笔写排在后面的 UIC 命令之前
  (VOID)MmioRead32 (Private->Base + UFS_HC_UECPA_OFFSET);
}

/**
  按给定的档位、速率序列与 lane 数换档，并等 `IS.UPMS`。

  序列照 Linux 的 `ufshcd_dme_change_power_mode()`：先把在本端生效的 gear、活动 lane 数
  与终结电阻写进属性，再写 DL 层的超时值（随换档交给对端）、`PA_TXHSADAPTTYPE` 与
  `PA_PWRMODE`。档位低于 G4 时写 `PA_NO_ADAPT`，写成初始自适应会被判为非法参数（UIC 结果码 2）。
  G4 的初始自适应还需要把对端 RX 的自适应能力写进 `PA_PEERRXHSADAPTINITIAL`，见下方。
  PHY 的表在入口已经写完，速率序列与它一致时换档立即生效。

  @param[in]  Private    驱动私有数据
  @param[in]  Interface  UfsPassThruDxe 交出的驱动接口
  @param[in]  Gear       目标 HS 档位
  @param[in]  Lanes      每个方向的活动 lane 数
  @param[in]  Series     `PA_HSSERIES`，要与 PHY 的 VCO 调谐一致
  @param[in]  Adapt      `PA_TXHSADAPTTYPE`：G4 取初始自适应，其余取 `PA_NO_ADAPT`
  @param[in]  PeerAdapt  真：初始自适应之前读对端 RX 能力并写 `PA_PEERRXHSADAPTINITIAL`

  @retval EFI_SUCCESS  换档完成
  @retval EFI_TIMEOUT  换档之后没等到 `UPMS`
  @retval 其余         UIC 命令失败时的状态
**/
STATIC
EFI_STATUS
UfsQcomSwitchLinkMode (
  IN UFS_QCOM_PRIVATE               *Private,
  IN EDKII_UFS_HC_DRIVER_INTERFACE  *Interface,
  IN UINT32                         Gear,
  IN UINT32                         Lanes,
  IN UINT32                         Series,
  IN UINT32                         Adapt,
  IN BOOLEAN                        PeerAdapt
  )
{
  // 属性之间无依赖，顺序照 Linux 的 ufshcd_dme_change_power_mode 排：先写档位、lane 数
  // 与终结电阻，再写速率序列与自适应类型
  UFS_QCOM_UIC_ATTRIBUTE  Attributes[] = {
    { UFS_PA_RXGEAR,            Gear   },
    { UFS_PA_ACTIVERXDATALANES, Lanes  },
    { UFS_PA_RXTERMINATION,     1      },
    { UFS_PA_TXGEAR,            Gear   },
    { UFS_PA_ACTIVETXDATALANES, Lanes  },
    { UFS_PA_TXTERMINATION,     1      },
    { UFS_PA_HSSERIES,          Series },
    { UFS_PA_TXHSADAPTTYPE,     Adapt  }
  };

  EFI_STATUS  Status;
  UINT32      Value;
  UINT32      PeerAdaptValue;
  UINTN       Index;

  // 上一轮留下的错误码会让人把旧的失败当成这一次的结果
  UfsQcomClearLinkErrors (Private);

  if ((Adapt == UFS_PA_INITIAL_ADAPT) && PeerAdapt) {
    // 初始自适应由本端 TX 发起，起点是本端知道的对端 RX 能力。厂商内核先读对端
    // M-PHY RX lane 0 的 RX_HS_ADAPT_INITIAL_CAPABILITY，再把这份值写进本端的
    // PA_PEERRXHSADAPTINITIAL。读的时候缺了 GenSelectorIndex、或者当成对端属性去写，
    // UIC 分别回通信失败与属性值非法，对端因此没收到自适应要求：PA_PWRMODE 照样成功，
    // 数据命令在 G4 上一条都不通
    Status = UfsQcomUicDmeSel (
               Interface,
               UFS_UIC_DME_PEER_GET,
               UFS_RX_HS_ADAPT_INITIAL_CAPABILITY,
               UFS_MPHY_RX_GEN_SEL_INDEX (0),
               0,
               &PeerAdaptValue
               );
    if (EFI_ERROR (Status)) {
      DEBUG ((
        DEBUG_WARN,
        "UfsQcom: reading the peer initial adaptation capability failed, using the default: %r\n",
        Status
        ));
      PeerAdaptValue = UFS_PA_PEERRXHSADAPTINITIAL_DEFAULT;
    } else {
      DEBUG ((
        DEBUG_INFO,
        "UfsQcom: peer RX initial adaptation capability 0x%x\n",
        PeerAdaptValue
        ));
    }

    Status = UfsQcomUicDme (
               Interface,
               UFS_UIC_DME_SET,
               UFS_PA_PEERRXHSADAPTINITIAL,
               PeerAdaptValue,
               NULL
               );
    if (EFI_ERROR (Status)) {
      // 写不进去不终止：后面的 PA_PWRMODE 会给出真正的结论
      DEBUG ((
        DEBUG_WARN,
        "UfsQcom: writing PA_PEERRXHSADAPTINITIAL failed: %r\n",
        Status
        ));
    }
  }

  for (Index = 0; Index < ARRAY_SIZE (Attributes); Index++) {
    Status = UfsQcomUicDme (
               Interface,
               UFS_UIC_DME_SET,
               Attributes[Index].Mib,
               Attributes[Index].Value,
               NULL
               );
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  // UPMS 是写一清零的完成位。上一轮换档留下的完成位会让下面的轮询立刻命中，
  // 因此在发 PA_PWRMODE 之前先清掉
  MmioWrite32 (Private->Base + UFS_HC_IS_OFFSET, UFS_HC_IS_UPMS);

  // DL 层的超时值要在 PA_PWRMODE 之前写：换档命令把它们带给对端，两侧的 FC0 保护
  // 与重传计时器因此一致。缺省值不写也能换档，但对端装上的是它自己那一份
  for (Index = 0; Index < ARRAY_SIZE (mUfsLinkTimeouts); Index++) {
    Status = UfsQcomUicDme (
               Interface,
               UFS_UIC_DME_SET,
               mUfsLinkTimeouts[Index].Mib,
               mUfsLinkTimeouts[Index].Value,
               NULL
               );
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  // 两个四分之一字节分别对应接收与发送方向的档位
  Status = UfsQcomUicDme (
             Interface,
             UFS_UIC_DME_SET,
             UFS_PA_PWRMODE,
             (UFS_PA_FAST_MODE << 4) | UFS_PA_FAST_MODE,
             NULL
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  for (Index = 0; Index < UFS_PWRMODE_POLL_MAX_COUNT; Index++) {
    if ((MmioRead32 (Private->Base + UFS_HC_IS_OFFSET) & UFS_HC_IS_UPMS) != 0) {
      // IS 写一清零，把这一位写回去，免得留给后来者
      MmioWrite32 (Private->Base + UFS_HC_IS_OFFSET, UFS_HC_IS_UPMS);
      break;
    }

    MicroSecondDelay (UFS_PWRMODE_POLL_STEP_US);
  }

  if (Index == UFS_PWRMODE_POLL_MAX_COUNT) {
    DEBUG ((
      DEBUG_ERROR,
      "UfsQcom: no UPMS after %u us\n",
      (UINT32)(UFS_PWRMODE_POLL_STEP_US * UFS_PWRMODE_POLL_MAX_COUNT)
      ));
    return EFI_TIMEOUT;
  }

  // UPMCRS 报出这次换档请求的结局，0 与 1 都是正常值，其余是链路错误
  Value = (MmioRead32 (Private->Base + UFS_HC_STATUS_OFFSET) >> UFS_HC_HCS_UPMCRS_SHIFT) & UFS_HC_HCS_UPMCRS_MASK;
  if (Value > 1) {
    DEBUG ((DEBUG_ERROR, "UfsQcom: UPMCRS reports 0x%x after the power mode change\n", Value));
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

/**
  把 UniPro 的错误码打成一行。

  `IS` 的 UE 位报出本端有没有看到 UniPro 错误，`HCS` 的 UPMCRS 报出换档请求的结局；
  `UECPA` 是 PA 层的错误码（每一位对应一类错误，BIT4 是 generic error），`UECDL` 是
  数据链路层的错误码（BIT1 是 TCx 重传计时器超时、BIT13 是 PA 初始化错误、BIT14 是
  收到对端的 PA 错误指示），`UECDME` 是 DME 层的错误位。换档报成功而数据不通时，
  这四个数分开“链路层无应答”与“DME 侧失败”。

  @param[in]  Private  驱动私有数据
**/
STATIC
VOID
UfsQcomLogLinkErrors (
  IN UFS_QCOM_PRIVATE  *Private
  )
{
  DEBUG ((
    DEBUG_ERROR,
    "UfsQcom: IS 0x%08x HCS 0x%08x UECPA 0x%08x UECDL 0x%08x UECDME 0x%08x\n",
    MmioRead32 (Private->Base + UFS_HC_IS_OFFSET),
    MmioRead32 (Private->Base + UFS_HC_STATUS_OFFSET),
    MmioRead32 (Private->Base + UFS_HC_UECPA_OFFSET),
    MmioRead32 (Private->Base + UFS_HC_UECDL_OFFSET),
    MmioRead32 (Private->Base + UFS_HC_UECDME_OFFSET)
    ));
}

/**
  关掉控制器（HCE 归零），等主控自己确认。

  写 PHY 表与链路启动之前都要走这一步：`REG_UFS_CFG1` 的位与 PHY 的上电序列在 HCE 为 1
  时写不进去或会被忽略。

  @param[in]  Private  驱动私有数据

  @retval EFI_SUCCESS        HCE 已归零
  @retval EFI_DEVICE_ERROR  100 ms 内 HCE 没有归零
**/
STATIC
EFI_STATUS
UfsQcomStopController (
  IN UFS_QCOM_PRIVATE  *Private
  )
{
  UINTN  Index;

  MmioWrite32 (Private->Base + UFS_HC_ENABLE_OFFSET, 0);
  for (Index = 0; Index < UFS_HCE_POLL_MAX_COUNT; Index++) {
    if ((MmioRead32 (Private->Base + UFS_HC_ENABLE_OFFSET) & UFS_HC_HCE_EN) == 0) {
      return EFI_SUCCESS;
    }

    MicroSecondDelay (UFS_HCE_POLL_STEP_US);
  }

  DEBUG ((
    DEBUG_ERROR,
    "UfsQcom: HCE 0x%08x did not clear\n",
    MmioRead32 (Private->Base + UFS_HC_ENABLE_OFFSET)
    ));
  return EFI_DEVICE_ERROR;
}

/**
  打开控制器并等 `HCS.UCRDY`。

  @param[in]  Private  驱动私有数据

  @retval EFI_SUCCESS        UIC 命令通道可用
  @retval EFI_DEVICE_ERROR  100 ms 内 `UCRDY` 没有置起
**/
STATIC
EFI_STATUS
UfsQcomStartController (
  IN UFS_QCOM_PRIVATE  *Private
  )
{
  UINT32  Hcs;
  UINTN   Index;

  MmioWrite32 (Private->Base + UFS_HC_ENABLE_OFFSET, UFS_HC_HCE_EN);
  for (Index = 0; Index < UFS_HCE_POLL_MAX_COUNT; Index++) {
    Hcs = MmioRead32 (Private->Base + UFS_HC_STATUS_OFFSET);
    if ((Hcs & UFS_HC_HCS_UCRDY) != 0) {
      return EFI_SUCCESS;
    }

    MicroSecondDelay (UFS_HCE_POLL_STEP_US);
  }

  DEBUG ((DEBUG_ERROR, "UfsQcom: UCRDY stayed clear, HCS 0x%08x\n", Hcs));
  return EFI_DEVICE_ERROR;
}

/**
  发一条 `DME_LINKSTARTUP`，把两端重新拉回 PWM-G1。

  换档失败之后对端可能停在 HS 一侧不再应答，这一条命令是把它叫回来的入口：失败的档位
  已经写进本端与对端的 PA 层，只有重新启动链路才能把两边重新对齐。

  失败时把控制器停一次再开（HCE 的 0→1），与上游 `ufshcd_link_startup` 的做法相同：
  那条循环在每一次失败后用 `ufshcd_hba_enable()` 重做控制器初始化，最多三次。本机实测
  换档失联之后单发一条 `DME_LINKSTARTUP` 返回结果码 1，所以重试这一层不能省。

  @param[in]  Private    驱动私有数据
  @param[in]  Interface  UfsPassThruDxe 交出的驱动接口

  @retval EFI_SUCCESS  链路已启动
  @retval 其余         三次都失败时最后一次的状态
**/
STATIC
EFI_STATUS
UfsQcomLinkStartup (
  IN UFS_QCOM_PRIVATE               *Private,
  IN EDKII_UFS_HC_DRIVER_INTERFACE  *Interface
  )
{
  EDKII_UIC_COMMAND  Command;
  EFI_STATUS         Status;
  UINT32             Hcs;
  UINTN              Attempt;

  Hcs = 0;
  for (Attempt = 0; Attempt < UFS_LINK_STARTUP_RETRY_COUNT; Attempt++) {
    if (Attempt != 0) {
      // 重启控制器：与 Linux 的 ufshcd_hba_enable 一样把 HCE 拉回 0 再置 1
      Status = UfsQcomStopController (Private);
      if (EFI_ERROR (Status)) {
        return Status;
      }

      Status = UfsQcomStartController (Private);
      if (EFI_ERROR (Status)) {
        return Status;
      }
    }

    ZeroMem (&Command, sizeof (Command));
    Command.Opcode = UFS_UIC_DME_LINK_STARTUP;
    Status         = Interface->UfsExecUicCommand (Interface, &Command);
    if (!EFI_ERROR (Status)) {
      break;
    }

    DEBUG ((
      DEBUG_WARN,
      "UfsQcom: DME_LINKSTARTUP attempt %u failed, result code 0x%x: %r\n",
      (UINT32)(Attempt + 1),
      Command.Arg2 & 0xFF,
      Status
      ));
  }

  if (EFI_ERROR (Status)) {
    return Status;
  }

  Hcs = MmioRead32 (Private->Base + UFS_HC_STATUS_OFFSET);
  DEBUG ((
    DEBUG_INFO,
    "UfsQcom: link started after %u attempt(s), HCS 0x%08x DP %u UCRDY %u\n",
    (UINT32)(Attempt + 1),
    Hcs,
    (Hcs & UFS_HC_HCS_DP) != 0,
    (Hcs & UFS_HC_HCS_UCRDY) != 0
    ));
  return EFI_SUCCESS;
}

/**
  读回本端与对端的档位与功率模式，并打一行日志。

  传输失败时这一行能分开“链路没有换过去”与“链路换了、数据通道不通”；对端读不到时把
  三个错误码寄存器一并打进内存日志。各读数同时填进报告，探针不必再去读内存日志。

  @param[in]   Private    驱动私有数据
  @param[in]   Interface  UfsPassThruDxe 交出的驱动接口
  @param[in]   Series     `PA_HSSERIES`，日志里写成 Rate A 与 Rate B
  @param[in]   Start      换档开始时的计数，用于算耗时
  @param[out]  Report     读数
**/
STATIC
VOID
UfsQcomReportLinkState (
  IN  UFS_QCOM_PRIVATE               *Private,
  IN  EDKII_UFS_HC_DRIVER_INTERFACE  *Interface,
  IN  UINT32                         Series,
  IN  UINT64                         Start,
  OUT UFS_QCOM_TRIAL_REPORT          *Report
  )
{
  UINT32  Value;

  Report->PeerAnswered = FALSE;
  if (!EFI_ERROR (UfsQcomUicDme (Interface, UFS_UIC_DME_GET, UFS_PA_PWRMODE, 0, &Value))) {
    Report->LocalPwrMode = Value;
  }

  // 活动 lane 数在换档之后才有意义；读不到时保留 0
  (VOID)UfsQcomUicDme (Interface, UFS_UIC_DME_GET, UFS_PA_ACTIVETXDATALANES, 0, &Report->LocalLanes);

  // 读回档位与 lane 数，日志里写的是链路实际落到的值而不是目标值
  if (!EFI_ERROR (UfsQcomUicDme (Interface, UFS_UIC_DME_GET, UFS_PA_TXGEAR, 0, &Report->LocalGear))) {
    // 两侧的 M-PHY FSM 状态一并读回：换档失败而对端不应答时，本端停在哪一步只有这两个数
    // 分得开。DME_GET 读的是本端属性，对端不在也能读
    Report->LocalTxFsm = 0;
    Report->LocalRxFsm = 0;
    (VOID)UfsQcomUicDmeSel (
            Interface,
            UFS_UIC_DME_GET,
            UFS_MPHY_TX_FSM_STATE,
            UFS_MPHY_TX_GEN_SEL_INDEX (0),
            0,
            &Report->LocalTxFsm
            );
    (VOID)UfsQcomUicDmeSel (
            Interface,
            UFS_UIC_DME_GET,
            UFS_MPHY_RX_FSM_STATE,
            UFS_MPHY_RX_GEN_SEL_INDEX (0),
            0,
            &Report->LocalRxFsm
            );
    DEBUG ((
      DEBUG_INFO,
      "UfsQcom: link power mode 0x%04x, HS-G%u rate %c, %u lanes, M-TX FSM %u M-RX FSM %u, after %lu us\n",
      Report->LocalPwrMode,
      Report->LocalGear,
      (Series == UFS_PA_HS_MODE_A) ? 'A' : 'B',
      Report->LocalLanes,
      Report->LocalTxFsm,
      Report->LocalRxFsm,
      UfsQcomMicros (UfsQcomTicks () - Start)
      ));
  }

  if (EFI_ERROR (UfsQcomUicDme (Interface, UFS_UIC_DME_PEER_GET, UFS_PA_TXGEAR, 0, &Report->PeerGear))) {
    DEBUG ((DEBUG_ERROR, "UfsQcom: the peer does not answer after the power mode change\n"));
    UfsQcomLogLinkErrors (Private);
    return;
  }

  Report->PeerAnswered = TRUE;
  if (!EFI_ERROR (UfsQcomUicDme (Interface, UFS_UIC_DME_PEER_GET, UFS_PA_PWRMODE, 0, &Report->PeerPwrMode))) {
    DEBUG ((
      DEBUG_INFO,
      "UfsQcom: peer reports power mode 0x%04x and HS-G%u\n",
      Report->PeerPwrMode,
      Report->PeerGear
      ));
  }
}

/**
  把链路从 PWM-G1 换到 HS 档，并把读数填进报告。

  档位与 lane 数按链路自身的能力取：本端与设备各自报出支持的最高 HS 档
  （`PA_MAXRXHSGEAR`），取小的那一个，再夹到 `MaxGear`；活动 lane 数取两侧
  `PA_CONNECTEDRXDATALANES` 与 `PA_CONNECTEDTXDATALANES` 报出的较小值。一侧报 0 表示
  它只有 PWM 能力，换档就此作罢。

  速率序列由调用方给，自适应类型由档位定：G4 走初始自适应，其余走 `PA_NO_ADAPT`。
  自适应类型与档位不匹配时 `PA_PWRMODE` 会被判为非法参数（UIC 结果码 2）。G4 被器件
  拒绝时退到 G3 重试；再失败就留在 PWM-G1。设备参考时钟由主控 `REG_UFS_CFG1` 的
  BIT(26) 门控，Linux 在离开 PWM 档之前打开它。

  @param[in]   Private    驱动私有数据
  @param[in]   Interface  UfsPassThruDxe 交出的驱动接口
  @param[in]   MaxGear    本端允许的最高档位；1 表示只读回状态、不换档
  @param[in]   Series     `PA_HSSERIES`，要与 PHY 的 VCO 调谐一致
  @param[in]   TunePeer   真：按 WDC 的要求抬对端的 `PA_TACTIVATE`
  @param[in]   PeerAdapt  真：G4 的初始自适应之前写 `PA_PEERRXHSADAPTINITIAL`
  @param[in]   Adapt      `PA_TXHSADAPTTYPE`；传 0 表示按档位取
  @param[in]   Fallback   真：G4 被拒时退到 G3 重试。开机路径开，试验命令关，
                         因为试验要看的是所请求档位自己的结局
  @param[out]  Report     读数，可为 NULL

  @retval EFI_SUCCESS       链路已在 HS 档，或链路只有 PWM 能力
  @retval EFI_DEVICE_ERROR  换档完成，但链路没走到 FAST 档
  @retval 其余              UIC 命令失败或等不到 `UPMS` 时的状态
**/
STATIC
EFI_STATUS
UfsQcomNegotiateHighSpeed (
  IN  UFS_QCOM_PRIVATE               *Private,
  IN  EDKII_UFS_HC_DRIVER_INTERFACE  *Interface,
  IN  UINT32                         MaxGear,
  IN  UINT32                         Series,
  IN  BOOLEAN                        TunePeer,
  IN  BOOLEAN                        PeerAdapt,
  IN  UINT32                         AdaptOverride,
  IN  BOOLEAN                        Fallback,
  OUT UFS_QCOM_TRIAL_REPORT          *Report OPTIONAL
  )
{
  EFI_STATUS             Status;
  UINT32                 HostGear;
  UINT32                 DeviceGear;
  UINT32                 Gear;
  UINT32                 Lanes;
  UINT32                 RxLanes;
  UINT32                 TxLanes;
  UINT32                 Adapt;
  UINT64                 Start;
  UFS_QCOM_TRIAL_REPORT  Local;
  UFS_QCOM_TRIAL_REPORT  *Link;

  Link = (Report != NULL) ? Report : &Local;
  ZeroMem (Link, sizeof (*Link));

  // 设备参考时钟由主控 CFG1 的 BIT26 门控：Linux 在离开 PWM 档之前打开它，设备靠
  // 这一路 19.2 MHz 在 HS 档工作
  MmioOr32 (Private->Base + UFS_HC_CFG1_OFFSET, UFS_HC_CFG1_DEV_REF_CLK);
  (VOID)MmioRead32 (Private->Base + UFS_HC_CFG1_OFFSET);

  if (TunePeer) {
    // 换档之前的 PA 层调优：DBY-W09 的器件是 WDC 的 iNAND，Linux 对 WDC 统一要求本端的
    // 激活时间小于对端，换档与随后的数据命令都按调优后的值计时
    UfsQcomTunePaTactivate (Interface);
  }

  Status = UfsQcomUicDme (Interface, UFS_UIC_DME_GET, UFS_PA_MAXRXHSGEAR, 0, &HostGear);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = UfsQcomUicDme (Interface, UFS_UIC_DME_PEER_GET, UFS_PA_MAXRXHSGEAR, 0, &DeviceGear);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Link->HostGear   = HostGear;
  Link->DeviceGear = DeviceGear;
  Gear             = MIN (HostGear, DeviceGear);
  if (Gear > MaxGear) {
    Gear = MaxGear;
  }

  Status = UfsQcomUicDme (Interface, UFS_UIC_DME_GET, UFS_PA_CONNECTEDRXDATALANES, 0, &RxLanes);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = UfsQcomUicDme (Interface, UFS_UIC_DME_GET, UFS_PA_CONNECTEDTXDATALANES, 0, &TxLanes);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Lanes = MIN (RxLanes, TxLanes);
  if (Lanes > UFS_LINK_LANES) {
    Lanes = UFS_LINK_LANES;
  }

  Link->Lanes = Lanes;

  // 两侧能力与实际连接数各一行，换档失败时先看这几个数
  DEBUG ((
    DEBUG_INFO,
    "UfsQcom: link capabilities host HS-G%u, device HS-G%u, %u/%u connected lanes, rate %c\n",
    HostGear,
    DeviceGear,
    RxLanes,
    TxLanes,
    (Series == UFS_PA_HS_MODE_A) ? 'A' : 'B'
    ));

  Start = UfsQcomTicks ();
  if (MaxGear <= 1) {
    // 试验命令要求只恢复链路：不写 PA_PWRMODE，只读回两侧状态
    UfsQcomReportLinkState (Private, Interface, Series, Start, Link);
    return EFI_SUCCESS;
  }

  if ((Gear == 0) || (Lanes == 0)) {
    DEBUG ((
      DEBUG_WARN,
      "UfsQcom: link reports HS-G%u and %u lanes, staying in PWM\n",
      Gear,
      Lanes
      ));
    UfsQcomReportLinkState (Private, Interface, Series, Start, Link);
    return EFI_SUCCESS;
  }

  Adapt  = (AdaptOverride != 0) ? AdaptOverride : ((Gear >= 4) ? UFS_PA_INITIAL_ADAPT : UFS_PA_NO_ADAPT);
  Status = UfsQcomSwitchLinkMode (Private, Interface, Gear, Lanes, Series, Adapt, PeerAdapt);
  if (EFI_ERROR (Status) && Fallback && (Gear >= 4)) {
    // G4 不被接受时退到 G3 重试：PHY 仍按 G4 那份表在跑，与 G3 的 5 Gbps 档位也能相配
    DEBUG ((
      DEBUG_WARN,
      "UfsQcom: HS-G4 at rate %c was rejected, retrying HS-G3: %r\n",
      (Series == UFS_PA_HS_MODE_A) ? 'A' : 'B',
      Status
      ));
    Gear   = 3;
    Adapt  = UFS_PA_NO_ADAPT;
    Status = UfsQcomSwitchLinkMode (Private, Interface, Gear, Lanes, Series, Adapt, PeerAdapt);
  }

  if (EFI_ERROR (Status)) {
    return Status;
  }

  UfsQcomReportLinkState (Private, Interface, Series, Start, Link);

  if (((Link->LocalPwrMode & 0xf) != UFS_PA_FAST_MODE) ||
      (((Link->LocalPwrMode >> 4) & 0xf) != UFS_PA_FAST_MODE))
  {
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

/**
  平台回调里的开机路径：按默认参数换档。

  @param[in]  Private    驱动私有数据
  @param[in]  Interface  UfsPassThruDxe 交出的驱动接口

  @retval EFI_SUCCESS       链路已在 HS 档，或链路只有 PWM 能力
  @retval EFI_DEVICE_ERROR  换档完成，但链路没走到 FAST 档
  @retval 其余              UIC 命令失败或等不到 `UPMS` 时的状态
**/
STATIC
EFI_STATUS
UfsQcomSetHighSpeedMode (
  IN UFS_QCOM_PRIVATE               *Private,
  IN EDKII_UFS_HC_DRIVER_INTERFACE  *Interface
  )
{
  return UfsQcomNegotiateHighSpeed (
           Private,
           Interface,
           UFS_BOOT_GEAR,
           UFS_PA_HS_MODE_B,
           TRUE,
           TRUE,
           0,
           TRUE,
           NULL
           );
}

/**
  把主控的 `IS` 与三个 UniPro 错误码寄存器填进报告。

  @param[in]   Private  驱动私有数据
  @param[out]  Report   读数
**/
STATIC
VOID
UfsQcomFillLinkErrors (
  IN  UFS_QCOM_PRIVATE       *Private,
  OUT UFS_QCOM_TRIAL_REPORT  *Report
  )
{
  Report->Is     = MmioRead32 (Private->Base + UFS_HC_IS_OFFSET);
  Report->Hcs    = MmioRead32 (Private->Base + UFS_HC_STATUS_OFFSET);
  Report->Uecpa  = MmioRead32 (Private->Base + UFS_HC_UECPA_OFFSET);
  Report->Uecdl  = MmioRead32 (Private->Base + UFS_HC_UECDL_OFFSET);
  Report->Uecdme = MmioRead32 (Private->Base + UFS_HC_UECDME_OFFSET);
}

/**
  写链路启动之前的两步 UniPro 属性。

  Linux ufs-qcom 在 `link_startup_notify` 的 PRE_CHANGE 里做这两件事，U-Boot 的同名回调
  也一样：关掉本端的 TX LCC，并把 UniPro core clk 的周期数报给 PA 层。两者都影响 PA 层
  状态机的计时，而 HS 入口的握手就落在这个量级上。开关由试验参数给出，缺省不写，
  开机路径因此保持原样。

  @param[in]  Interface  UfsPassThruDxe 交出的驱动接口
  @param[in]  Flags      `UFS_QCOM_TRIAL_*` 的位组合

  @retval EFI_SUCCESS  需要写的都写进去了
  @retval 其余         UIC 命令失败时的状态
**/
STATIC
EFI_STATUS
UfsQcomApplyPrelinkAttributes (
  IN EDKII_UFS_HC_DRIVER_INTERFACE  *Interface,
  IN UINT32                         Flags
  )
{
  EFI_STATUS  Status;
  UINT32      Value;

  if ((Flags & UFS_QCOM_TRIAL_LOCAL_TX_LCC) != 0) {
    Status = UfsQcomUicDme (Interface, UFS_UIC_DME_SET, UFS_PA_LOCAL_TX_LCC_ENABLE, 0, NULL);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    DEBUG ((DEBUG_INFO, "UfsQcom: PA_LOCAL_TX_LCC_ENABLE cleared before link startup\n"));
  }

  if ((Flags & UFS_QCOM_TRIAL_CORE_CLK_CTRL) != 0) {
    // 两个属性都是读改写：V4 的周期数在 BIT27:16，40 ns 的周期数在低 7 位
    Status = UfsQcomUicDme (Interface, UFS_UIC_DME_GET, UFS_DME_VS_CORE_CLK_CTRL, 0, &Value);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    Value &= ~(UINT32)UFS_DME_CORE_CLK_1US_MASK;
    Value |= UFS_UNIPRO_CORE_CLK_1US_CYCLES << UFS_DME_CORE_CLK_1US_SHIFT;
    Value &= ~(UINT32)UFS_DME_CORE_CLK_DIV_EN;
    Status = UfsQcomUicDme (Interface, UFS_UIC_DME_SET, UFS_DME_VS_CORE_CLK_CTRL, Value, NULL);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    Status = UfsQcomUicDme (
               Interface,
               UFS_UIC_DME_GET,
               UFS_PA_VS_CORE_CLK_40NS_CYCLES,
               0,
               &Value
               );
    if (EFI_ERROR (Status)) {
      return Status;
    }

    Value &= ~(UINT32)UFS_PA_VS_CORE_CLK_40NS_MASK;
    Value |= UFS_UNIPRO_CORE_CLK_40NS_CYCLES;
    Status = UfsQcomUicDme (
               Interface,
               UFS_UIC_DME_SET,
               UFS_PA_VS_CORE_CLK_40NS_CYCLES,
               Value,
               NULL
               );
    if (EFI_ERROR (Status)) {
      return Status;
    }

    DEBUG ((
      DEBUG_INFO,
      "UfsQcom: core clock attributes set to %u cycles per us and %u per 40 ns\n",
      UFS_UNIPRO_CORE_CLK_1US_CYCLES,
      UFS_UNIPRO_CORE_CLK_40NS_CYCLES
      ));
  }

  return EFI_SUCCESS;
}

/**
  由试验开关选 TX 档位带的写法。

  @param[in]  Flags  `UFS_QCOM_TRIAL_*` 的位组合

  @return `UFS_QCOM_BAND_*`
**/
STATIC
UINT32
UfsQcomBandFromFlags (
  IN UINT32  Flags
  )
{
  if ((Flags & UFS_QCOM_TRIAL_SKIP_GEAR_BAND) != 0) {
    return UFS_QCOM_BAND_PHY_DEFAULT;
  }

  if ((Flags & UFS_QCOM_TRIAL_PCS_GEAR_BAND) != 0) {
    return UFS_QCOM_BAND_FF_1B;
  }

  return UFS_QCOM_BAND_BASE_TABLE;
}

/**
  在设备初始化之后按暂存的参数换档，并把读数留在驱动里。

  与开机路径的差别只有两处：档位由参数给出，G4 被拒时不退到 G3。试验要看的是所请求
  档位自己的结局，回退会把报告里的读数换成 G3 的。

  @param[in]  Private    驱动私有数据
  @param[in]  Interface  UfsPassThruDxe 交出的驱动接口

  @retval EFI_SUCCESS  换档完成，或链路只有 PWM 能力
  @retval 其余         换档与读回失败时的状态；读数已填在 `TrialReport`
**/
STATIC
EFI_STATUS
UfsQcomRunArmedTrial (
  IN UFS_QCOM_PRIVATE               *Private,
  IN EDKII_UFS_HC_DRIVER_INTERFACE  *Interface
  )
{
  UFS_QCOM_TRIAL_REPORT  *Report;
  EFI_STATUS             Status;

  Report                    = &Private->TrialReport;
  Private->TrialReportValid = FALSE;

  Status = UfsQcomNegotiateHighSpeed (
             Private,
             Interface,
             Private->Trial.Gear,
             Private->Trial.Series,
             (Private->Trial.Flags & UFS_QCOM_TRIAL_KEEP_PEER_TACTIVATE) == 0,
             (Private->Trial.Flags & UFS_QCOM_TRIAL_SKIP_PEER_ADAPT) == 0,
             Private->Trial.Adapt,
             FALSE,
             Report
             );

  Report->Status = Status;
  if (EFI_ERROR (Status)) {
    Report->Step = UfsQcomTrialSwitch;
    DEBUG ((
      DEBUG_ERROR,
      "UfsQcom: trial HS-G%u rate %c failed after the device initialized: %r\n",
      Private->Trial.Gear,
      (Private->Trial.Series == UFS_PA_HS_MODE_A) ? 'A' : 'B',
      Status
      ));
  } else {
    Report->Step = UfsQcomTrialDone;
  }

  Report->ElapsedMicros    = UfsQcomMicros (UfsQcomTicks () - Private->TrialStart);
  UfsQcomFillLinkErrors (Private, Report);
  Private->TrialReportValid = TRUE;
  return Status;
}

/**
  暂存一组试验参数，并把换档之前的那一半做完。

  顺序照开机路径的前半段：停控制器 → 写 PHY 表（档位与速率序列决定表值与 VCO 调谐）→
  起控制器 → `DME_LINKSTARTUP`。换档本身留给重新绑定之后的平台回调，因为上游
  `ufshcd_probe_hba` 把换档放在设备初始化之后，而在那之前换档时对端不应答。

  @param[in]   This    本协议
  @param[in]   Trial   试验参数
  @param[out]  Report  暂存之后的读数，`Step` 为 `UfsQcomTrialRebind` 表示已就绪

  @retval EFI_SUCCESS           参数已暂存，可以重新绑定控制器
  @retval EFI_INVALID_PARAMETER 档位或速率序列越界
  @retval 其余                  停控制器、写 PHY 或链路启动失败时的状态
**/
STATIC
EFI_STATUS
EFIAPI
UfsQcomArmTrial (
  IN  UFS_QCOM_CONTROL_PROTOCOL  *This,
  IN  CONST UFS_QCOM_GEAR_TRIAL  *Trial,
  OUT UFS_QCOM_TRIAL_REPORT      *Report
  )
{
  UFS_QCOM_PRIVATE      *Private;
  UFS_QCOM_PHY_TUNING   Tuning;
  EFI_STATUS            Status;
  UINT64                Start;

  if ((This == NULL) || (Trial == NULL) || (Report == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Private = BASE_CR (This, UFS_QCOM_PRIVATE, Control);
  ZeroMem (Report, sizeof (*Report));
  Start        = UfsQcomTicks ();
  Report->Step = UfsQcomTrialStopController;

  // 上一轮的参数与报告一起作废：没走到回调的那一次不该在新一轮里被读到
  Private->TrialArmed       = FALSE;
  Private->TrialReportValid = FALSE;

  if ((Trial->Gear < 2) || (Trial->Gear > UFS_MAX_GEAR) ||
      ((Trial->Series != UFS_PA_HS_MODE_A) && (Trial->Series != UFS_PA_HS_MODE_B)))
  {
    DEBUG ((
      DEBUG_ERROR,
      "UfsQcom: trial gear 0x%x rate 0x%x out of range\n",
      Trial->Gear,
      Trial->Series
      ));
    Report->Status = EFI_INVALID_PARAMETER;
    goto Finish;
  }

  Status = UfsQcomStopController (Private);
  if (EFI_ERROR (Status)) {
    Report->Status = Status;
    goto Finish;
  }

  Tuning.Gear    = Trial->Gear;
  Tuning.Series  = Trial->Series;
  Tuning.Band    = UfsQcomBandFromFlags (Trial->Flags);
  Tuning.RawBand = Trial->Band;
  Tuning.LineCfg = Trial->LineCfg;

  Report->Step = UfsQcomTrialPhyInit;
  Status       = UfsQcomPhyInit ((UINTN)UFS_HC_BASE, (UINTN)UFS_PHY_BASE, &Tuning);
  if (EFI_ERROR (Status)) {
    Report->Status = Status;
    goto Finish;
  }

  Report->Step = UfsQcomTrialStartController;
  Status       = UfsQcomStartController (Private);
  if (EFI_ERROR (Status)) {
    Report->Status = Status;
    goto Finish;
  }

  Report->Step = UfsQcomTrialLinkStartup;
  Status       = UfsQcomLinkStartup (Private, &mUfsQcomInterface);
  if (EFI_ERROR (Status)) {
    Report->Status = Status;
    goto Finish;
  }

  // 参数与起点留给 PostLinkStartup：换档与读数都在那一次绑定里完成
  Private->Trial      = *Trial;
  Private->TrialStart = Start;
  Private->TrialArmed = TRUE;

  Report->Step = UfsQcomTrialRebind;
  DEBUG ((
    DEBUG_INFO,
    "UfsQcom: trial HS-G%u rate %c armed, rebind the controller to run it\n",
    Trial->Gear,
    (Trial->Series == UFS_PA_HS_MODE_A) ? 'A' : 'B'
    ));

Finish:
  UfsQcomFillLinkErrors (Private, Report);
  Report->ElapsedMicros = UfsQcomMicros (UfsQcomTicks () - Start);
  return Report->Status;
}

/**
  取走最近一次暂存试验的读数。

  @param[in]   This    本协议
  @param[out]  Report  读数

  @retval EFI_SUCCESS    报告有效
  @retval EFI_NOT_READY  还没有完成过一次试验，`Report` 已清零
**/
STATIC
EFI_STATUS
EFIAPI
UfsQcomReadTrialReport (
  IN  UFS_QCOM_CONTROL_PROTOCOL  *This,
  OUT UFS_QCOM_TRIAL_REPORT      *Report
  )
{
  UFS_QCOM_PRIVATE  *Private;

  if ((This == NULL) || (Report == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Private = BASE_CR (This, UFS_QCOM_PRIVATE, Control);
  if (!Private->TrialReportValid) {
    ZeroMem (Report, sizeof (*Report));
    return EFI_NOT_READY;
  }

  CopyMem (Report, &Private->TrialReport, sizeof (*Report));
  return EFI_SUCCESS;
}

/**
  只把链路恢复到 PWM-G1。

  顺序与 `ArmTrial` 的前半段相同，只是之后不再换档，改为读回两侧状态。一次失败的换档
  之后对端可能停在 HS 一侧不再应答，这个入口用带 HCE 0→1 重试的链路启动把它叫回来，
  不必重新绑定控制器。暂存的试验参数在这里作废。

  @param[in]   This        本协议
  @param[in]   Series      `UFS_QCOM_HS_RATE_A` 或 `UFS_QCOM_HS_RATE_B`
  @param[in]   Flags       `UFS_QCOM_TRIAL_PCS_GEAR_BAND` 与 `UFS_QCOM_TRIAL_SKIP_GEAR_BAND`
                           决定 TX 档位带写哪一组，其余位忽略
  @param[out]  Report      读数

  @retval EFI_SUCCESS  链路已在 PWM-G1
  @retval 其余         各步骤失败时的状态
**/
STATIC
EFI_STATUS
EFIAPI
UfsQcomRecoverLink (
  IN  UFS_QCOM_CONTROL_PROTOCOL  *This,
  IN  UINT32                     Series,
  IN  UINT32                     Flags,
  OUT UFS_QCOM_TRIAL_REPORT      *Report
  )
{
  UFS_QCOM_PRIVATE      *Private;
  UFS_QCOM_PHY_TUNING   Tuning;
  EFI_STATUS            Status;
  UINT64                Start;

  if ((This == NULL) || (Report == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Private = BASE_CR (This, UFS_QCOM_PRIVATE, Control);
  ZeroMem (Report, sizeof (*Report));
  Start        = UfsQcomTicks ();
  Report->Step = UfsQcomTrialStopController;

  Private->TrialArmed       = FALSE;
  Private->TrialReportValid = FALSE;

  if ((Series != UFS_PA_HS_MODE_A) && (Series != UFS_PA_HS_MODE_B)) {
    Report->Status = EFI_INVALID_PARAMETER;
    goto Finish;
  }

  Status = UfsQcomStopController (Private);
  if (EFI_ERROR (Status)) {
    Report->Status = Status;
    goto Finish;
  }

  // 只恢链路的这一步不动 PHY 的余项：档位取开机路径那一档，档位带按 flags 选
  ZeroMem (&Tuning, sizeof (Tuning));
  Tuning.Gear    = UFS_BOOT_GEAR;
  Tuning.Series  = Series;
  Tuning.Band    = UfsQcomBandFromFlags (Flags);
  Tuning.RawBand = UFS_QCOM_BAND_RAW_UNSET;
  Tuning.LineCfg = UFS_QCOM_LINECFG_KEEP;

  Report->Step = UfsQcomTrialPhyInit;
  Status       = UfsQcomPhyInit ((UINTN)UFS_HC_BASE, (UINTN)UFS_PHY_BASE, &Tuning);
  if (EFI_ERROR (Status)) {
    Report->Status = Status;
    goto Finish;
  }

  Report->Step = UfsQcomTrialStartController;
  Status       = UfsQcomStartController (Private);
  if (EFI_ERROR (Status)) {
    Report->Status = Status;
    goto Finish;
  }

  Report->Step = UfsQcomTrialLinkStartup;
  Status       = UfsQcomLinkStartup (Private, &mUfsQcomInterface);
  if (EFI_ERROR (Status)) {
    Report->Status = Status;
    goto Finish;
  }

  // 档位上取 1 让换档那一段短路：只读回两侧档位与功率模式
  Report->Step = UfsQcomTrialSwitch;
  Status       = UfsQcomNegotiateHighSpeed (
                   Private,
                   &mUfsQcomInterface,
                   1,
                   Series,
                   FALSE,
                   FALSE,
                   0,
                   FALSE,
                   Report
                   );
  Report->Status = Status;
  Report->Step   = EFI_ERROR (Status) ? UfsQcomTrialSwitch : UfsQcomTrialDone;

Finish:
  UfsQcomFillLinkErrors (Private, Report);
  Report->ElapsedMicros = UfsQcomMicros (UfsQcomTicks () - Start);
  return Report->Status;
}

/**
  在使能控制器之前选中标准 UniPro 实现。

  `REG_UFS_CFG1` 的 BIT0 是 UniPro 选择位（Linux 的 `QUNIPRO_SEL`）：
  `ufs_qcom_select_unipro_mode()` 在每次使能 HCE 之前把它置 1，此后 PA 层才把 HS 档
  当成可选档位。这一位在 HCE 为 1 时写不进去，所以先把控制器停掉；UfsPassThruDxe
  随后会自己打开它。

  @param[in]  Private  驱动私有数据

  @retval EFI_SUCCESS       选择位已置 1
  @retval EFI_DEVICE_ERROR  控制器没有停下来
**/
STATIC
EFI_STATUS
UfsQcomSelectUniproMode (
  IN UFS_QCOM_PRIVATE  *Private
  )
{
  UINT32  Cfg1;
  UINT32  Frequency;
  UINT32  Cycles;
  EFI_STATUS  Status;

  Status = UfsQcomStopController (Private);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Cfg1 = MmioRead32 (Private->Base + UFS_HC_CFG1_OFFSET);
  MmioWrite32 (Private->Base + UFS_HC_CFG1_OFFSET, Cfg1 | UFS_HC_CFG1_QUNIPRO_SEL);

  // UTP 内部的 1 us 计时器按 core_clk 配置，Linux 在 HW 4.0 起把它列为必须项；
  // XBL 移交时已经写对，值相同就不重复写
  Frequency = mUfsClocks[0].FrequencyHz / 1000000;
  Cycles    = MmioRead32 (Private->Base + UFS_HC_SYS1CLK_1US_OFFSET);
  if (Cycles != Frequency) {
    MmioWrite32 (Private->Base + UFS_HC_SYS1CLK_1US_OFFSET, Frequency);
    (VOID)MmioRead32 (Private->Base + UFS_HC_SYS1CLK_1US_OFFSET);
  }

  DEBUG ((
    DEBUG_INFO,
    "UfsQcom: CFG1 0x%08x -> 0x%08x with UniPro selected, SYS1CLK_1US 0x%x -> 0x%x\n",
    Cfg1,
    MmioRead32 (Private->Base + UFS_HC_CFG1_OFFSET),
    Cycles,
    MmioRead32 (Private->Base + UFS_HC_SYS1CLK_1US_OFFSET)
    ));
  return EFI_SUCCESS;
}

/**
  平台回调：链路启动之前补上 UniPro 属性，设备初始化之后把链路换到 HS 档。

  UfsPassThruDxe 在链路启动、设备初始化与参考时钟属性都完成之后才调
  `EdkiiUfsHcPostLinkStartup`，时机落在第一条 SCSI 命令之前。暂存的试验参数就在这两个
  相位生效：`PreLinkStartup` 写链路启动前的属性（这些属性会影响随后那一次链路启动），
  `PostLinkStartup` 按暂存的参数换档。没有暂存参数时，`PreLinkStartup` 什么也不做，
  `PostLinkStartup` 走开机路径。

  换档失败不改返回值。此时链路仍停在 PWM-G1，控制器与块设备都可用，只是慢；把错误交
  回去会让 UfsPassThruDxe 判定控制器不可用，盘因此消失。试验路径也一样，结局写进报告。

  @param[in]     ControllerHandle  控制器句柄，平台协议装在同一句柄上
  @param[in]     CallbackPhase     回调相位
  @param[in,out] CallbackData      该相位的数据，各相位都是同一个驱动接口

  @retval EFI_SUCCESS  回调已处理
  @retval 其余         取得平台协议失败时的状态
**/
STATIC
EFI_STATUS
EFIAPI
UfsQcomPlatformCallback (
  IN     EFI_HANDLE                            ControllerHandle,
  IN     EDKII_UFS_HC_PLATFORM_CALLBACK_PHASE  CallbackPhase,
  IN OUT VOID                                  *CallbackData
  )
{
  EDKII_UFS_HC_PLATFORM_PROTOCOL  *Platform;
  UFS_QCOM_PRIVATE                *Private;
  EDKII_UFS_HC_DRIVER_INTERFACE   *Interface;
  EFI_STATUS                      Status;

  if (CallbackData == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Status = gBS->HandleProtocol (
                  ControllerHandle,
                  &gEdkiiUfsHcPlatformProtocolGuid,
                  (VOID **)&Platform
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Private = BASE_CR (Platform, UFS_QCOM_PRIVATE, Platform);

  // 每个相位交出的都是同一个驱动接口，换档与链路启动前的属性都经它发出
  Interface = (EDKII_UFS_HC_DRIVER_INTERFACE *)CallbackData;

  if (CallbackPhase == EdkiiUfsHcPreLinkStartup) {
    if (Private->TrialArmed) {
      // 写不进去不终止链路启动：换档那一相位会给出真正的结论
      Status = UfsQcomApplyPrelinkAttributes (Interface, Private->Trial.Flags);
      if (EFI_ERROR (Status)) {
        DEBUG ((DEBUG_WARN, "UfsQcom: pre-link UniPro attributes not written: %r\n", Status));
      }
    }

    return EFI_SUCCESS;
  }

  if (CallbackPhase != EdkiiUfsHcPostLinkStartup) {
    return EFI_SUCCESS;
  }

  if (Private->TrialArmed) {
    // 换档与读数都在这一次绑定里完成，探针之后用 ReadTrialReport 取走
    Private->TrialArmed = FALSE;
    (VOID)UfsQcomRunArmedTrial (Private, Interface);
    return EFI_SUCCESS;
  }

  Status = UfsQcomSetHighSpeedMode (Private, Interface);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "UfsQcom: staying in PWM mode: %r\n", Status));
  }

  return EFI_SUCCESS;
}

/**
  驱动入口：准备时钟、寄存器窗口与 PHY，然后装出控制器与平台协议。

  UfsPassThruDxe 在控制器句柄上找到这两个协议后自行绑定，UIC 命令、链路启动、
  SCSI 与块设备协议都在它那一层完成。

  @param[in]  ImageHandle  映像句柄
  @param[in]  SystemTable  系统表

  @retval EFI_SUCCESS           协议已装出
  @retval 其余                  准备步骤失败时的状态
**/
EFI_STATUS
EFIAPI
UfsQcomEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS            Status;
  UFS_QCOM_PRIVATE      *Private;
  UFS_QCOM_PHY_TUNING   Tuning;

  Private = AllocateZeroPool (sizeof (*Private));
  if (Private == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Private->Signature = UFS_QCOM_SIGNATURE;
  Private->Base      = (UINTN)UFS_HC_BASE;
  InitializeListHead (&Private->MappingList);
  InitializeListHead (&Private->AllocationList);

  Private->Hc.GetUfsHcMmioBar = UfsQcomGetUfsHcMmioBar;
  Private->Hc.AllocateBuffer  = UfsQcomAllocateBuffer;
  Private->Hc.FreeBuffer      = UfsQcomFreeBuffer;
  Private->Hc.Map             = UfsQcomMap;
  Private->Hc.Unmap           = UfsQcomUnmap;
  Private->Hc.Flush           = UfsQcomFlush;
  Private->Hc.Read            = UfsQcomRead;
  Private->Hc.Write           = UfsQcomWrite;

  Private->Platform.Version      = EDKII_UFS_HC_PLATFORM_PROTOCOL_VERSION;
  Private->Platform.OverrideHcInfo = NULL;
  Private->Platform.Callback     = UfsQcomPlatformCallback;
  Private->Platform.RefClkFreq   = EdkiiUfsCardRefClkFreq19p2Mhz;

  Private->Control.Version           = UFS_QCOM_CONTROL_PROTOCOL_VERSION;
  Private->Control.ArmTrial          = UfsQcomArmTrial;
  Private->Control.ReadTrialReport   = UfsQcomReadTrialReport;
  Private->Control.RecoverLink       = UfsQcomRecoverLink;

  // Shell 侧的试验命令经这份接口发 UIC 命令，它不依赖 UfsPassThruDxe 的绑定
  mUfsQcomInterface.UfsHcProtocol     = &Private->Hc;
  mUfsQcomInterface.UfsExecUicCommand = UfsQcomExecUicCommand;

  Status = gBS->LocateProtocol (&gEfiClockProtocolGuid, NULL, (VOID **)&Private->Clock);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "UfsQcom: EFI_CLOCK_PROTOCOL not found: %r\n", Status));
    return Status;
  }

  // CPU 架构协议用来给描述符缓冲区改页属性；缺它就无法保证设备与 CPU 看到同一份字节
  Status = gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&Private->Cpu);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "UfsQcom: EFI_CPU_ARCH_PROTOCOL not found: %r\n", Status));
    return Status;
  }

  Status = UfsQcomPowerOn (Private);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = UfsQcomMapMmioWindow (UFS_HC_BASE, UFS_HC_SIZE);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = UfsQcomMapMmioWindow (UFS_PHY_BASE, UFS_PHY_SIZE);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  // 档位切换靠标准 UniPro：先把选择位置上，再上电 PHY
  Status = UfsQcomSelectUniproMode (Private);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  ZeroMem (&Tuning, sizeof (Tuning));
  Tuning.Gear    = UFS_BOOT_GEAR;
  Tuning.Series  = UFS_PA_HS_MODE_B;
  Tuning.Band    = UFS_QCOM_BAND_BASE_TABLE;
  Tuning.RawBand = UFS_QCOM_BAND_RAW_UNSET;
  Tuning.LineCfg = UFS_QCOM_LINECFG_KEEP;

  Status = UfsQcomPhyInit ((UINTN)UFS_HC_BASE, (UINTN)UFS_PHY_BASE, &Tuning);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "UfsQcom: PHY bring-up failed: %r\n", Status));
    return Status;
  }

  // 三个协议一次装上：设备路径、平台协议与控制器协议在同一笔事务里可见，
  // UfsPassThruDxe 随便哪一次绑定都能看到参考时钟的声明。
  // 分三次装时，中途失败会让 DxeCore 卸载本映像，留下的协议指向已卸载映像的静态数据
  // 与代码；InstallMultipleProtocolInterfaces 失败时自己会回滚，不会留下半个句柄。
  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Private->Handle,
                  &gEfiDevicePathProtocolGuid,
                  &mUfsDevicePath,
                  &gEdkiiUfsHcPlatformProtocolGuid,
                  &Private->Platform,
                  &gEdkiiUfsHostControllerProtocolGuid,
                  &Private->Hc,
                  &gUfsQcomControlProtocolGuid,
                  &Private->Control,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_ERROR,
      "UfsQcom: installing the controller protocols failed: %r\n",
      Status
      ));
    return Status;
  }

  DEBUG (
    (DEBUG_INFO,
     "UfsQcom: controller at 0x%lx ready\n",
     (UINT64)Private->Base)
    );
  return EFI_SUCCESS;
}
