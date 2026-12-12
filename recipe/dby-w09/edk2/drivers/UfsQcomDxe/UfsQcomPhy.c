/** @file
  SM8250 UFS PHY（QMP v4，2 lane）的寄存器序列与上电流程。

  表值与上电流程取自 Linux `drivers/phy/qualcomm/phy-qcom-qmp-ufs.c` 的
  `sm8250_ufsphy_cfg` 与 U-Boot `drivers/phy/qcom/phy-qcom-qmp-ufs.c` 的同名配置，寄存器
  偏移取自两份上游的 `phy-qcom-qmp-*-v4.h`。PHY 分六个窗口：SerDes（PLL 与均衡）、
  两条 lane 各自的 TX 与 RX、以及 PCS。

  DBY-W09 的器件是 WDC SDINFDO4-128G，即 iNAND MC EU551（UFS 3.1、Gear4、2 lane）。
  档位传 4 时在基础表之后叠主线的 G4 overlay（`sm8250_ufsphy_hs_g4_tx` 与 `_rx`、
  `sm8150_ufsphy_hs_g4_pcs`），传 3 时只有基础表。开机路径传 3。速率序列是参数：VCO 调谐
  （`QSERDES_V4_COM_VCO_TUNE_MAP`）按 Rate A 写 0x02、按 Rate B 写 0x06，链路的
  `PA_HSSERIES` 要与它一致。主线把 v4 PHY 放进 `PHY_MODE_UFS_HS_B` 时叠
  `phy_cal_table_rate_B`（0x06）；厂商 4.19 在 UFS 3.x 器件上走 `phy_cal_table_rate_A`
  （0x02）并把链路放在 Rate A。两份组合在本机都试过，G4 上均为换档成功、随后对端失联。

  G4 的 PCS 覆盖项里 `TX_LARGE_AMP_DRV_LVL` 与 `BIST_FIXED_PAT_CTRL` 跟主线、厂商一致，
  总要写。`TX_PWM_GEAR_BAND`（`0xD60`）与 `TX_HS_GEAR_BAND`（`0xD68`）：0xaa/0x06 出现在
  主线与 U-Boot 的基础表、以及厂商 4.19 的非 G4 表里；厂商的 G4 表与 XBL 的 G4 分支都不写，
  寄存器因此保留上一次写入的值；0xff/0x1b 只在高通后续平台的下游内核里出现过。开机路径
  沿用基础表，另两组与直接写原值的入口由 Shell 里的试验命令选，见 `UFS_QCOM_BAND_*` 与
  `UFS_QCOM_GEAR_TRIAL.Band`。

  决定档位的是 PCS 的 `TX/RX_HSGEAR_CAPABILITY`：UniPro 在链路启动时按这两个寄存器
  刷新本端 `PA_MAXRXHSGEAR`，并把同一条能力交给器件，两侧的能力因此一起变成这个值。
  XBL 按 G3 写过 3，链路因此只协商到 G3；写成 4 之后同一条 `PA_PWRMODE` 就能换到 G4。
  `DME_SET(PA_MAXRXHSGEAR)` 与 `DME_PEER_SET` 也能临时改到 4，但下一次链路启动又会被
  这两个寄存器覆盖回来。厂商 4.19、主线与 U-Boot 的 v4 表写的都是 3，写 4 的只有 v6
  之后的表；因此开机路径取 3，写 4 留给 Shell 里的试验。

  链路先按 PWM-G1 建立，随后由 UfsQcomDxe 的平台回调写 `PA_PWRMODE` 换到 HS 档，所以
  这些表都在启动 SerDes 之前写完。

  PHY 的复位入口有两个，两份上游都用到：Linux 的 `qmp_ufs_phy_calibrate` 里
  `reset_control_assert(qmp->ufs_reset)` 解析的是设备树里的 `resets = <&ufs_mem_hc 0>`，
  落到 `ufs_qcom_assert_reset()`，写的是主控 `REG_UFS_CFG1` 的 BIT(1)；U-Boot 的
  `no_pcs_sw_reset` 为假时走 PCS 的 `SW_RESET`。Linux 先置位 `REG_UFS_CFG1` 的 BIT(1)
  再写表、写完清位，两侧各等 1 ms；本驱动照这个顺序，之后与 U-Boot 一样清 PCS 的
  `SW_RESET`。只做主控那个位不会让 PHY 的寄存器接口失效——它把 PHY 按在复位里，表照样
  写进去，只是 PCS 一直不就绪。

  SPDX-License-Identifier: GPL-2.0-only
**/

#include "UfsQcomPhy.h"

#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/TimerLib.h>

// 速率序列的取值就是 `PA_HSSERIES` 的值，定义在试验接口里由驱动与探针共用
#include "UfsQcomControl.h"
#include "phy-qcom-qmp-pcs-ufs-v4.h"
#include "phy-qcom-qmp-qserdes-com-v4.h"
#include "phy-qcom-qmp-qserdes-txrx-v4.h"

// QMP v4 的块偏移，取自 Linux qmp_ufs_offsets
#define PHY_SERDES_OFFSET  0x000
#define PHY_TX_OFFSET      0x400
#define PHY_RX_OFFSET      0x600
#define PHY_TX2_OFFSET     0x800
#define PHY_RX2_OFFSET     0xA00
#define PHY_PCS_OFFSET     0xC00

// QPHY_SW_RESET 与 QPHY_POWER_DOWN_CONTROL 的位，名称沿用 Linux 驱动
#define PHY_SW_RESET   BIT0
#define PHY_SW_PWRDN   BIT0

// QPHY_START_CTRL 的位：SerDes 启动
#define PHY_SERDES_START  BIT0

// QPHY_PCS_READY_STATUS 的位
#define PHY_PCS_READY  BIT0

// PCS 里 RX LineCfg 的关闭位（`UFS_PHY_LINECFG_DISABLE`，即 PCS 的 0x148）。置位表示关掉
// RX LineCfg，清位表示打开；厂商 4.19 在上电时打开它
#define PHY_RX_LINECFG_DISABLE_BIT  BIT1

// 能力寄存器（`TX/RX_HSGEAR_CAPABILITY`）的上限：QMP v4 只到 HS-G4
#define UFS_QCOM_PHY_MAX_GEAR  4

// 主控侧的 PHY 软复位：REG_UFS_CFG1 的 BIT(1)，与 Linux 的 ufs_qcom_assert_reset 同一位。
// 上游在写表之前置位、写完表清位，中间的表因此落在复位态里。两侧各留 1 ms，让复位
// 脉冲传播完、参考时钟与电压稳定下来
#define UFS_HC_CFG1_OFFSET         0x00DC
#define UFS_HC_CFG1_PHY_SOFT_RESET BIT1
#define PHY_RESET_SETTLE_US        1000

// 等 PCS 就绪的上限：Linux 6.18 为 10 ms（200 us 起步），U-Boot 2026.10 为 2 s，
// 这里取 200 ms 作为两者的中间值。步长与次数合起来为 200 ms
#define PHY_READY_POLL_STEP_US    100
#define PHY_READY_POLL_MAX_COUNT  2000

typedef struct {
  UINT32    Offset;
  UINT32    Value;
  UINT8     LaneMask;
} UFS_QCOM_PHY_TABLE_ENTRY;

// lane_mask 为 0xff 表示两条 lane 都写；U-Boot 的表项全部是这种取值
#define PHY_TABLE_ENTRY(Reg, Data) \
  {                                \
    .Offset   = (Reg),             \
    .Value    = (Data),            \
    .LaneMask = 0xff               \
  }

// SerDes：PLL 与 VCO 校准参数，取自 U-Boot sm8150_ufsphy_serdes
STATIC CONST UFS_QCOM_PHY_TABLE_ENTRY  mSerdesTable[] = {
  PHY_TABLE_ENTRY (QSERDES_V4_COM_SYSCLK_EN_SEL,               0xd9),
  PHY_TABLE_ENTRY (QSERDES_V4_COM_HSCLK_SEL,                   0x11),
  PHY_TABLE_ENTRY (QSERDES_V4_COM_HSCLK_HS_SWITCH_SEL,         0x00),
  PHY_TABLE_ENTRY (QSERDES_V4_COM_LOCK_CMP_EN,                 0x01),
  PHY_TABLE_ENTRY (QSERDES_V4_COM_VCO_TUNE_MAP,                0x02),
  PHY_TABLE_ENTRY (QSERDES_V4_COM_PLL_IVCO,                    0x0f),
  PHY_TABLE_ENTRY (QSERDES_V4_COM_VCO_TUNE_INITVAL2,           0x00),
  PHY_TABLE_ENTRY (QSERDES_V4_COM_BIN_VCOCAL_HSCLK_SEL,        0x11),
  PHY_TABLE_ENTRY (QSERDES_V4_COM_DEC_START_MODE0,             0x82),
  PHY_TABLE_ENTRY (QSERDES_V4_COM_CP_CTRL_MODE0,               0x06),
  PHY_TABLE_ENTRY (QSERDES_V4_COM_PLL_RCTRL_MODE0,             0x16),
  PHY_TABLE_ENTRY (QSERDES_V4_COM_PLL_CCTRL_MODE0,             0x36),
  PHY_TABLE_ENTRY (QSERDES_V4_COM_LOCK_CMP1_MODE0,             0xff),
  PHY_TABLE_ENTRY (QSERDES_V4_COM_LOCK_CMP2_MODE0,             0x0c),
  PHY_TABLE_ENTRY (QSERDES_V4_COM_BIN_VCOCAL_CMP_CODE1_MODE0,  0xac),
  PHY_TABLE_ENTRY (QSERDES_V4_COM_BIN_VCOCAL_CMP_CODE2_MODE0,  0x1e),
  PHY_TABLE_ENTRY (QSERDES_V4_COM_DEC_START_MODE1,             0x98),
  PHY_TABLE_ENTRY (QSERDES_V4_COM_CP_CTRL_MODE1,               0x06),
  PHY_TABLE_ENTRY (QSERDES_V4_COM_PLL_RCTRL_MODE1,             0x16),
  PHY_TABLE_ENTRY (QSERDES_V4_COM_PLL_CCTRL_MODE1,             0x36),
  PHY_TABLE_ENTRY (QSERDES_V4_COM_LOCK_CMP1_MODE1,             0x32),
  PHY_TABLE_ENTRY (QSERDES_V4_COM_LOCK_CMP2_MODE1,             0x0f),
  PHY_TABLE_ENTRY (QSERDES_V4_COM_BIN_VCOCAL_CMP_CODE1_MODE1,  0xdd),
  PHY_TABLE_ENTRY (QSERDES_V4_COM_BIN_VCOCAL_CMP_CODE2_MODE1,  0x23),
};

// TX：PWM 各档的分频比与驱动强度，取自 U-Boot sm8150_ufsphy_tx
STATIC CONST UFS_QCOM_PHY_TABLE_ENTRY  mTxTable[] = {
  PHY_TABLE_ENTRY (QSERDES_V4_TX_PWM_GEAR_1_DIVIDER_BAND0_1,  0x06),
  PHY_TABLE_ENTRY (QSERDES_V4_TX_PWM_GEAR_2_DIVIDER_BAND0_1,  0x03),
  PHY_TABLE_ENTRY (QSERDES_V4_TX_PWM_GEAR_3_DIVIDER_BAND0_1,  0x01),
  PHY_TABLE_ENTRY (QSERDES_V4_TX_PWM_GEAR_4_DIVIDER_BAND0_1,  0x00),
  PHY_TABLE_ENTRY (QSERDES_V4_TX_LANE_MODE_1,                 0x05),
  PHY_TABLE_ENTRY (QSERDES_V4_TX_TRAN_DRVR_EMP_EN,            0x0c),
};

// RX：信号检测、CDR 与均衡器参数，取自 U-Boot sm8150_ufsphy_rx
STATIC CONST UFS_QCOM_PHY_TABLE_ENTRY  mRxTable[] = {
  PHY_TABLE_ENTRY (QSERDES_V4_RX_SIGDET_LVL,                        0x24),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_SIGDET_CNTRL,                      0x0f),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_SIGDET_DEGLITCH_CNTRL,             0x1e),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_BAND,                           0x18),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_UCDR_FASTLOCK_FO_GAIN,             0x0a),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_UCDR_SO_SATURATION_AND_ENABLE,     0x4b),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_UCDR_PI_CONTROLS,                  0xf1),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_UCDR_FASTLOCK_COUNT_LOW,           0x80),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_UCDR_PI_CTRL2,                     0x80),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_UCDR_FO_GAIN,                      0x0c),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_UCDR_SO_GAIN,                      0x04),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_TERM_BW,                        0x1b),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_EQU_ADAPTOR_CNTRL2,             0x06),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_EQU_ADAPTOR_CNTRL3,             0x04),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_EQU_ADAPTOR_CNTRL4,             0x1d),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_OFFSET_ADAPTOR_CNTRL2,          0x00),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_IDAC_MEASURE_TIME,              0x10),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_IDAC_TSETTLE_LOW,               0xc0),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_IDAC_TSETTLE_HIGH,              0x00),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_MODE_00_LOW,                    0x36),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_MODE_00_HIGH,                   0x36),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_MODE_00_HIGH2,                  0xf6),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_MODE_00_HIGH3,                  0x3b),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_MODE_00_HIGH4,                  0x3d),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_MODE_01_LOW,                    0xe0),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_MODE_01_HIGH,                   0xc8),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_MODE_01_HIGH2,                  0xc8),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_MODE_01_HIGH3,                  0x3b),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_MODE_01_HIGH4,                  0xb1),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_MODE_10_LOW,                    0xe0),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_MODE_10_HIGH,                   0xc8),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_MODE_10_HIGH2,                  0xc8),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_MODE_10_HIGH3,                  0x3b),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_MODE_10_HIGH4,                  0xb1),
};

// Rate B 的 SerDes 项：`QSERDES_V4_COM_VCO_TUNE_MAP` 在基础表里是 0x02（Rate A），
// Rate B 要改成 0x06。这一笔因此不写成表而是一个参数：链路按哪个速率序列训练，VCO
// 就要按哪个序列锁定，两者不一致时 PLL 锁在与链路不同的频率上
#define PHY_VCO_TUNE_RATE_A  0x02
#define PHY_VCO_TUNE_RATE_B  0x06

// PCS：多 lane 控制、驱动电平与调试总线，取自 U-Boot sm8150_ufsphy_pcs。档位能力
// （`TX/RX_HSGEAR_CAPABILITY`）与 TX 档位带不在这张表里，前者由 UfsQcomPhyInit 按目标
// 档位单独写，后者按 `UFS_QCOM_BAND_*` 选一组
STATIC CONST UFS_QCOM_PHY_TABLE_ENTRY  mPcsTable[] = {
  PHY_TABLE_ENTRY (QPHY_V4_PCS_UFS_RX_SIGDET_CTRL2,        0x6d),
  PHY_TABLE_ENTRY (QPHY_V4_PCS_UFS_TX_LARGE_AMP_DRV_LVL,   0x0a),
  PHY_TABLE_ENTRY (QPHY_V4_PCS_UFS_TX_SMALL_AMP_DRV_LVL,   0x02),
  PHY_TABLE_ENTRY (QPHY_V4_PCS_UFS_TX_MID_TERM_CTRL1,      0x43),
  PHY_TABLE_ENTRY (QPHY_V4_PCS_UFS_DEBUG_BUS_CLKSEL,       0x1f),
  PHY_TABLE_ENTRY (QPHY_V4_PCS_UFS_RX_MIN_HIBERN8_TIME,    0xff),
  PHY_TABLE_ENTRY (QPHY_V4_PCS_UFS_MULTI_LANE_CTRL1,       0x02),
};

// G4 的 TX 覆盖项：只有 lane 模式的驱动强度一项，取自主线 sm8250_ufsphy_hs_g4_tx
STATIC CONST UFS_QCOM_PHY_TABLE_ENTRY  mTxG4Table[] = {
  PHY_TABLE_ENTRY (QSERDES_V4_TX_LANE_MODE_1, 0xe5),
};

// G4 的 RX 覆盖项：UCDR、均衡器与 RX_MODE 表按 G4 重写，取自主线
// sm8250_ufsphy_hs_g4_rx。基础表写过的项在这里换值，未列出的项沿用基础表
STATIC CONST UFS_QCOM_PHY_TABLE_ENTRY  mRxG4Table[] = {
  PHY_TABLE_ENTRY (QSERDES_V4_RX_UCDR_SO_SATURATION_AND_ENABLE,  0x5a),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_UCDR_PI_CTRL2,                  0x81),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_UCDR_FO_GAIN,                   0x0e),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_TERM_BW,                     0x6f),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_EQU_ADAPTOR_CNTRL1,          0x04),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_EQU_ADAPTOR_CNTRL2,          0x00),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_EQU_ADAPTOR_CNTRL3,          0x09),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_EQU_ADAPTOR_CNTRL4,          0x07),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_EQ_OFFSET_ADAPTOR_CNTRL1,    0x17),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_IDAC_MEASURE_TIME,           0x20),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_IDAC_TSETTLE_LOW,            0x80),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_IDAC_TSETTLE_HIGH,           0x01),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_MODE_00_LOW,                 0x3f),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_MODE_00_HIGH,                0xff),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_MODE_00_HIGH2,               0xff),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_MODE_00_HIGH3,               0x7f),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_MODE_00_HIGH4,               0x2c),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_MODE_01_LOW,                 0x6d),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_MODE_01_HIGH,                0x6d),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_MODE_01_HIGH2,               0xed),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_RX_MODE_01_HIGH4,               0x3c),
  // 以下两项在主线 sm8250 的 base RX 表里没有，只有 sm8350 之后的表才带；厂商 4.19 的
  // G4 表（`phy_cal_table_rate_A`）里有，缺这两项时 G4 链路能建立，但第一条 UPIU 就超时
  PHY_TABLE_ENTRY (QSERDES_V4_RX_DCC_CTRL1,                      0x0c),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_GM_CAL,                         0x0f),
};

// G4 的 PCS 覆盖项：发射幅度与固定测试图样，取自主线 `sm8150_ufsphy_hs_g4_pcs`，
// 与厂商 4.19 的 `phy_cal_table_rate_A` 一致
STATIC CONST UFS_QCOM_PHY_TABLE_ENTRY  mPcsG4Table[] = {
  PHY_TABLE_ENTRY (QPHY_V4_PCS_UFS_TX_LARGE_AMP_DRV_LVL,  0x10),
  PHY_TABLE_ENTRY (QPHY_V4_PCS_UFS_BIST_FIXED_PAT_CTRL,   0x0a),
};

// TX 档位带的两项。0xAA/0x06 出现在主线与 U-Boot 的基础表、以及厂商 4.19 的非 G4 表
// （`phy_cal_table_rate_A_no_g4`）里；厂商的 G4 表（`phy_cal_table_rate_A`）与 XBL 的 G4
// 分支都不写这两项，寄存器因此保留上一次写入的值
STATIC CONST UFS_QCOM_PHY_TABLE_ENTRY  mPcsBandTable[] = {
  PHY_TABLE_ENTRY (QPHY_V4_PCS_UFS_TX_PWM_GEAR_BAND,  0xaa),
  PHY_TABLE_ENTRY (QPHY_V4_PCS_UFS_TX_HS_GEAR_BAND,   0x06),
};

// 档位带的另一组取值。0xFF 是全档，0x1B 是 0b11011；这一组只在高通后续平台的下游内核
// 里出现过，本机在它与基础表两组取值下的失败现场一致。做成开关是为了在 Shell 里逐项排除
STATIC CONST UFS_QCOM_PHY_TABLE_ENTRY  mPcsBandFF1BTable[] = {
  PHY_TABLE_ENTRY (QPHY_V4_PCS_UFS_TX_PWM_GEAR_BAND,  0xff),
  PHY_TABLE_ENTRY (QPHY_V4_PCS_UFS_TX_HS_GEAR_BAND,   0x1b),
};

/**
  按 lane 掩码写一张表。

  @param[in]  Base     块基址
  @param[in]  Table    表项
  @param[in]  Count    表项数
  @param[in]  LaneMask 本次允许写入的 lane 掩码，表项的 LaneMask 与它取交
**/
STATIC
VOID
UfsQcomPhyConfigure (
  IN UINTN                            Base,
  IN CONST UFS_QCOM_PHY_TABLE_ENTRY  *Table,
  IN UINTN                            Count,
  IN UINT8                            LaneMask
  )
{
  UINTN  Index;

  for (Index = 0; Index < Count; Index++) {
    if ((Table[Index].LaneMask & LaneMask) == 0) {
      continue;
    }

    MmioWrite32 (Base + Table[Index].Offset, Table[Index].Value);
  }
}

/**
  写一张不区分 lane 的表。

  @param[in]  Base   块基址
  @param[in]  Table  表项
  @param[in]  Count  表项数
**/
STATIC
VOID
UfsQcomPhyConfigureAll (
  IN UINTN                            Base,
  IN CONST UFS_QCOM_PHY_TABLE_ENTRY  *Table,
  IN UINTN                            Count
  )
{
  UfsQcomPhyConfigure (Base, Table, Count, 0xff);
}

/**
  置位并读回，保证写操作已经到达 PHY。
**/
STATIC
VOID
UfsQcomPhySetBits (
  IN UINTN   Base,
  IN UINT32  Offset,
  IN UINT32  Bits
  )
{
  MmioOr32 (Base + Offset, Bits);
  // 读回一次，让前面的写穿过 PHY 的寄存器总线
  (VOID)MmioRead32 (Base + Offset);
}

/**
  清位并读回。

  `MmioAndThenOr32` 的参数是「与」掩码与「或」值，因此清位要把它写成
  `(旧值 & ~Bits) | 0`：两者传反了就成了把除目标位以外的所有位都置 1。
**/
STATIC
VOID
UfsQcomPhyClearBits (
  IN UINTN   Base,
  IN UINT32  Offset,
  IN UINT32  Bits
  )
{
  MmioAndThenOr32 (Base + Offset, (UINT32)~Bits, 0);
  // 读回一次，让前面的写穿过 PHY 的寄存器总线
  (VOID)MmioRead32 (Base + Offset);
}

/**
  把 PHY 的关键状态打成一行写进 DEBUG 日志。

  日志区域只有 32 KiB，这一行刻意压短：`ready` 与 `start` 是 PCS 与 SerDes 的状态，
  `pll` 是 SerDes 的锁定位（不在锁上时 PCS 不会就绪），`cfg1` 是主控侧的 PHY 软复位
  与 UniPro 选择位。进入驱动前与超时后各打一次，用来看清是上游移交时 PHY 已经不在
  就绪态，还是本次上电把它弄坏了。
**/
STATIC
VOID
UfsQcomPhyLogState (
  IN UINTN        HcBase,
  IN UINTN        PhyBase,
  IN CONST CHAR8  *Phase
  )
{
  UINTN  Pcs;

  Pcs = PhyBase + PHY_PCS_OFFSET;
  DEBUG ((
    DEBUG_INFO,
    "UfsQcom: PHY %a ready 0x%08x start 0x%08x pll 0x%08x cfg1 0x%08x\n",
    Phase,
    MmioRead32 (Pcs + QPHY_V4_PCS_UFS_READY_STATUS),
    MmioRead32 (Pcs + QPHY_V4_PCS_UFS_PHY_START),
    MmioRead32 (PhyBase + QSERDES_V4_COM_C_READY_STATUS),
    MmioRead32 (HcBase + UFS_HC_CFG1_OFFSET)
    ));
}

/**
  PHY 上电、写表、启动 SerDes，并等待 PCS 就绪。

  调用方负责事先打开 PHY 的参考时钟与 PHY_AUX 时钟。

  @param[in]  HcBase     UFS 主控窗口的物理基址，PHY 软复位在其中的 REG_UFS_CFG1
  @param[in]  PhyBase    PHY 寄存器窗口的物理基址
  @param[in]  Tuning     档位、速率序列与三个余项，见 `UFS_QCOM_PHY_TUNING`

  @retval EFI_SUCCESS      PCS 已就绪
  @retval EFI_TIMEOUT      PCS 在超时前没有就绪
**/
EFI_STATUS
UfsQcomPhyInit (
  IN UINTN                      HcBase,
  IN UINTN                      PhyBase,
  IN CONST UFS_QCOM_PHY_TUNING  *Tuning
  )
{
  UINTN   Pcs;
  UINT32  Status;
  UINT32  Gear;
  UINTN   Index;

  Pcs  = PhyBase + PHY_PCS_OFFSET;
  Gear = Tuning->Gear;

  // 超出上限的档位值没有意义，写进能力寄存器之前先夹住
  if (Gear > UFS_QCOM_PHY_MAX_GEAR) {
    Gear = UFS_QCOM_PHY_MAX_GEAR;
  }

  // 与 Linux 的 qmp_ufs_power_on、U-Boot 的 qmp_ufs_power_on 一致：写表之前先设置
  // POWER_DOWN_CONTROL 的 SW_PWRDN
  UfsQcomPhySetBits (Pcs, QPHY_V4_PCS_UFS_POWER_DOWN_CONTROL, PHY_SW_PWRDN);

  // 先写一笔再读：PHY 还没上电时直接读 SerDes，可能在总线上挂死。这一行因此放在
  // SW_PWRDN 之后，它给出的仍是写表之前的原貌
  UfsQcomPhyLogState (HcBase, PhyBase, "before");

  // 主控复位之后 REG_UFS_CFG1 的 PHY 软复位可能仍是置位的，此时 PHY 一直被按在复位里，
  // PCS 不会就绪。先置位再放开，让写表落在复位态里
  UfsQcomPhySetBits (HcBase, UFS_HC_CFG1_OFFSET, UFS_HC_CFG1_PHY_SOFT_RESET);
  MicroSecondDelay (PHY_RESET_SETTLE_US);

  // 基础表写完再按目标档位叠覆盖项：链路此刻按 PWM-G1 建立，这些值要等 UfsQcomDxe
  // 写完 PA_PWRMODE 才起作用，因此两批之间的顺序没有约束
  UfsQcomPhyConfigureAll (PhyBase + PHY_SERDES_OFFSET, mSerdesTable, ARRAY_SIZE (mSerdesTable));
  UfsQcomPhyConfigure (PhyBase + PHY_TX_OFFSET, mTxTable, ARRAY_SIZE (mTxTable), 1);
  UfsQcomPhyConfigure (PhyBase + PHY_RX_OFFSET, mRxTable, ARRAY_SIZE (mRxTable), 1);
  UfsQcomPhyConfigure (PhyBase + PHY_TX2_OFFSET, mTxTable, ARRAY_SIZE (mTxTable), 2);
  UfsQcomPhyConfigure (PhyBase + PHY_RX2_OFFSET, mRxTable, ARRAY_SIZE (mRxTable), 2);
  UfsQcomPhyConfigureAll (Pcs, mPcsTable, ARRAY_SIZE (mPcsTable));

  // VCO 调谐跟着速率序列走：基础表里的 0x02 是 Rate A，Rate B 要换成 0x06。写在基础表
  // 之后，两项因此不在同一张表里
  MmioWrite32 (
    PhyBase + PHY_SERDES_OFFSET + QSERDES_V4_COM_VCO_TUNE_MAP,
    (Tuning->Series == UFS_QCOM_HS_RATE_A) ? PHY_VCO_TUNE_RATE_A : PHY_VCO_TUNE_RATE_B
    );

  if (Gear >= 4) {
    UfsQcomPhyConfigure (PhyBase + PHY_TX_OFFSET, mTxG4Table, ARRAY_SIZE (mTxG4Table), 1);
    UfsQcomPhyConfigure (PhyBase + PHY_TX2_OFFSET, mTxG4Table, ARRAY_SIZE (mTxG4Table), 2);
    UfsQcomPhyConfigure (PhyBase + PHY_RX_OFFSET, mRxG4Table, ARRAY_SIZE (mRxG4Table), 1);
    UfsQcomPhyConfigure (PhyBase + PHY_RX2_OFFSET, mRxG4Table, ARRAY_SIZE (mRxG4Table), 2);
    UfsQcomPhyConfigureAll (Pcs, mPcsG4Table, ARRAY_SIZE (mPcsG4Table));
  }

  // TX 档位带：三组写法里选一组，选 PHY 复位值时就什么也不写
  if (Tuning->Band == UFS_QCOM_BAND_BASE_TABLE) {
    UfsQcomPhyConfigureAll (Pcs, mPcsBandTable, ARRAY_SIZE (mPcsBandTable));
  } else if (Tuning->Band == UFS_QCOM_BAND_FF_1B) {
    UfsQcomPhyConfigureAll (Pcs, mPcsBandFF1BTable, ARRAY_SIZE (mPcsBandFF1BTable));
  }

  // 档位能力：UniPro 在链路启动时按这两个寄存器刷新本端 PA_MAXRXHSGEAR，并把同一条
  // 能力交给器件，两侧的档位能力因此一起变成这个值。XBL 沿用的是 3
  MmioWrite32 (Pcs + QPHY_V4_PCS_UFS_TX_HSGEAR_CAPABILITY, Gear);
  MmioWrite32 (Pcs + QPHY_V4_PCS_UFS_RX_HSGEAR_CAPABILITY, Gear);
  (VOID)MmioRead32 (Pcs + QPHY_V4_PCS_UFS_TX_HSGEAR_CAPABILITY);

  DEBUG ((
    DEBUG_INFO,
    "UfsQcom: PHY tables written for HS-G%u rate %c band %u (serdes %u, tx %u+%u, rx %u+%u, pcs %u+%u)\n",
    Gear,
    (Tuning->Series == UFS_QCOM_HS_RATE_A) ? 'A' : 'B',
    Tuning->Band,
    (UINT32)ARRAY_SIZE (mSerdesTable),
    (UINT32)ARRAY_SIZE (mTxTable),
    (Gear >= 4) ? (UINT32)ARRAY_SIZE (mTxG4Table) : 0,
    (UINT32)ARRAY_SIZE (mRxTable),
    (Gear >= 4) ? (UINT32)ARRAY_SIZE (mRxG4Table) : 0,
    (UINT32)ARRAY_SIZE (mPcsTable),
    (UINT32)ARRAY_SIZE (mPcsG4Table) +
    ((Tuning->Band == UFS_QCOM_BAND_BASE_TABLE) ? (UINT32)ARRAY_SIZE (mPcsBandTable) : 0) +
    ((Tuning->Band == UFS_QCOM_BAND_FF_1B) ? (UINT32)ARRAY_SIZE (mPcsBandFF1BTable) : 0)
    ));

  // 放开主控的 PHY 软复位，等参考时钟与电压稳定；再取掉 PCS 软复位并启动 SerDes
  UfsQcomPhyClearBits (HcBase, UFS_HC_CFG1_OFFSET, UFS_HC_CFG1_PHY_SOFT_RESET);
  MicroSecondDelay (PHY_RESET_SETTLE_US);
  DEBUG ((
    DEBUG_INFO,
    "UfsQcom: PHY soft reset released, CFG1 0x%08x\n",
    MmioRead32 (HcBase + UFS_HC_CFG1_OFFSET)
    ));

  UfsQcomPhyClearBits (Pcs, QPHY_V4_PCS_UFS_SW_RESET, PHY_SW_RESET);
  UfsQcomPhySetBits (Pcs, QPHY_V4_PCS_UFS_PHY_START, PHY_SERDES_START);

  // `TX_HS_GEAR_BAND` 的原值覆盖：档位带的含义没在规格里写清楚，逐值扫描时用这一条。
  // 这一笔落在 PCS 软复位之后，与 RX LineCfg 同一处：写在前面的话，复位可能把它带走
  if (Tuning->RawBand != UFS_QCOM_BAND_RAW_UNSET) {
    MmioWrite32 (Pcs + QPHY_V4_PCS_UFS_TX_HS_GEAR_BAND, Tuning->RawBand & 0xFF);
    (VOID)MmioRead32 (Pcs + QPHY_V4_PCS_UFS_TX_HS_GEAR_BAND);
    DEBUG ((
      DEBUG_INFO,
      "UfsQcom: TX_HS_GEAR_BAND overridden to 0x%08x\n",
      MmioRead32 (Pcs + QPHY_V4_PCS_UFS_TX_HS_GEAR_BAND)
      ));
  }

  // RX LineCfg 的开关落在 PCS 复位之后：`SW_RESET` 会把这一位带回复位值，先写没有意义
  if (Tuning->LineCfg == UFS_QCOM_LINECFG_DISABLE) {
    UfsQcomPhySetBits (Pcs, QPHY_V4_PCS_UFS_LINECFG_DISABLE, PHY_RX_LINECFG_DISABLE_BIT);
  } else if (Tuning->LineCfg == UFS_QCOM_LINECFG_ENABLE) {
    UfsQcomPhyClearBits (Pcs, QPHY_V4_PCS_UFS_LINECFG_DISABLE, PHY_RX_LINECFG_DISABLE_BIT);
  }

  if (Tuning->LineCfg != UFS_QCOM_LINECFG_KEEP) {
    DEBUG ((
      DEBUG_INFO,
      "UfsQcom: RX LineCfg %a, LINECFG_DISABLE 0x%08x\n",
      (Tuning->LineCfg == UFS_QCOM_LINECFG_DISABLE) ? "disabled" : "enabled",
      MmioRead32 (Pcs + QPHY_V4_PCS_UFS_LINECFG_DISABLE)
      ));
  }

  for (Index = 0; Index < PHY_READY_POLL_MAX_COUNT; Index++) {
    Status = MmioRead32 (Pcs + QPHY_V4_PCS_UFS_READY_STATUS);
    if ((Status & PHY_PCS_READY) != 0) {
      DEBUG ((
        DEBUG_INFO,
        "UfsQcom: PHY PCS ready after %u us (status 0x%08x)\n",
        (UINT32)(Index * PHY_READY_POLL_STEP_US),
        Status
        ));
      return EFI_SUCCESS;
    }

    MicroSecondDelay (PHY_READY_POLL_STEP_US);
  }

  DEBUG ((
    DEBUG_ERROR,
    "UfsQcom: PHY PCS not ready, status 0x%08x, CFG1 0x%08x\n",
    MmioRead32 (Pcs + QPHY_V4_PCS_UFS_READY_STATUS),
    MmioRead32 (HcBase + UFS_HC_CFG1_OFFSET)
    ));
  UfsQcomPhyLogState (HcBase, PhyBase, "after");

  return EFI_TIMEOUT;
}
