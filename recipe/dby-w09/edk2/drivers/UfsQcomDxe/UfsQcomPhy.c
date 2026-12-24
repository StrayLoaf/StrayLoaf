/* SPDX-License-Identifier: GPL-2.0-only */

#include "UfsQcomPhy.h"

#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/TimerLib.h>

#include "UfsQcomControl.h"
#include "phy-qcom-qmp-pcs-ufs-v4.h"
#include "phy-qcom-qmp-qserdes-com-v4.h"
#include "phy-qcom-qmp-qserdes-txrx-v4.h"

#define PHY_SERDES_OFFSET  0x000
#define PHY_TX_OFFSET      0x400
#define PHY_RX_OFFSET      0x600
#define PHY_TX2_OFFSET     0x800
#define PHY_RX2_OFFSET     0xA00
#define PHY_PCS_OFFSET     0xC00

#define PHY_SW_RESET   BIT0
#define PHY_SW_PWRDN   BIT0

#define PHY_SERDES_START  BIT0

#define PHY_PCS_READY  BIT0

#define PHY_RX_LINECFG_DISABLE_BIT  BIT1

#define UFS_QCOM_PHY_MAX_GEAR  4

#define UFS_HC_CFG1_OFFSET         0x00DC
#define UFS_HC_CFG1_PHY_SOFT_RESET BIT1
// PHY_SOFT_RESET 建立与释放各等待 1 ms，随后写入配置表并启动 PCS
#define PHY_RESET_SETTLE_US        1000

// PCS_READY 等待 PLL 锁定，轮询总时长限制为 200 ms
#define PHY_READY_POLL_STEP_US    100
#define PHY_READY_POLL_MAX_COUNT  2000

typedef struct {
  UINT32    Offset;
  UINT32    Value;
  UINT8     LaneMask;
} UFS_QCOM_PHY_TABLE_ENTRY;

#define PHY_TABLE_ENTRY(Reg, Data) \
  {                                \
    .Offset   = (Reg),             \
    .Value    = (Data),            \
    .LaneMask = 0xff               \
  }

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

STATIC CONST UFS_QCOM_PHY_TABLE_ENTRY  mTxTable[] = {
  PHY_TABLE_ENTRY (QSERDES_V4_TX_PWM_GEAR_1_DIVIDER_BAND0_1,  0x06),
  PHY_TABLE_ENTRY (QSERDES_V4_TX_PWM_GEAR_2_DIVIDER_BAND0_1,  0x03),
  PHY_TABLE_ENTRY (QSERDES_V4_TX_PWM_GEAR_3_DIVIDER_BAND0_1,  0x01),
  PHY_TABLE_ENTRY (QSERDES_V4_TX_PWM_GEAR_4_DIVIDER_BAND0_1,  0x00),
  PHY_TABLE_ENTRY (QSERDES_V4_TX_LANE_MODE_1,                 0x05),
  PHY_TABLE_ENTRY (QSERDES_V4_TX_TRAN_DRVR_EMP_EN,            0x0c),
};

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

#define PHY_VCO_TUNE_RATE_A  0x02
#define PHY_VCO_TUNE_RATE_B  0x06

STATIC CONST UFS_QCOM_PHY_TABLE_ENTRY  mPcsTable[] = {
  PHY_TABLE_ENTRY (QPHY_V4_PCS_UFS_RX_SIGDET_CTRL2,        0x6d),
  PHY_TABLE_ENTRY (QPHY_V4_PCS_UFS_TX_LARGE_AMP_DRV_LVL,   0x0a),
  PHY_TABLE_ENTRY (QPHY_V4_PCS_UFS_TX_SMALL_AMP_DRV_LVL,   0x02),
  PHY_TABLE_ENTRY (QPHY_V4_PCS_UFS_TX_MID_TERM_CTRL1,      0x43),
  PHY_TABLE_ENTRY (QPHY_V4_PCS_UFS_DEBUG_BUS_CLKSEL,       0x1f),
  PHY_TABLE_ENTRY (QPHY_V4_PCS_UFS_RX_MIN_HIBERN8_TIME,    0xff),
  PHY_TABLE_ENTRY (QPHY_V4_PCS_UFS_MULTI_LANE_CTRL1,       0x02),
};

STATIC CONST UFS_QCOM_PHY_TABLE_ENTRY  mTxG4Table[] = {
  PHY_TABLE_ENTRY (QSERDES_V4_TX_LANE_MODE_1, 0xe5),
};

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
  PHY_TABLE_ENTRY (QSERDES_V4_RX_DCC_CTRL1,                      0x0c),
  PHY_TABLE_ENTRY (QSERDES_V4_RX_GM_CAL,                         0x0f),
};

STATIC CONST UFS_QCOM_PHY_TABLE_ENTRY  mPcsG4Table[] = {
  PHY_TABLE_ENTRY (QPHY_V4_PCS_UFS_TX_LARGE_AMP_DRV_LVL,  0x10),
  PHY_TABLE_ENTRY (QPHY_V4_PCS_UFS_BIST_FIXED_PAT_CTRL,   0x0a),
};

STATIC CONST UFS_QCOM_PHY_TABLE_ENTRY  mPcsBandTable[] = {
  PHY_TABLE_ENTRY (QPHY_V4_PCS_UFS_TX_PWM_GEAR_BAND,  0xaa),
  PHY_TABLE_ENTRY (QPHY_V4_PCS_UFS_TX_HS_GEAR_BAND,   0x06),
};

STATIC CONST UFS_QCOM_PHY_TABLE_ENTRY  mPcsBandFF1BTable[] = {
  PHY_TABLE_ENTRY (QPHY_V4_PCS_UFS_TX_PWM_GEAR_BAND,  0xff),
  PHY_TABLE_ENTRY (QPHY_V4_PCS_UFS_TX_HS_GEAR_BAND,   0x1b),
};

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

STATIC
VOID
UfsQcomPhySetBits (
  IN UINTN   Base,
  IN UINT32  Offset,
  IN UINT32  Bits
  )
{
  MmioOr32 (Base + Offset, Bits);
  // 读回操作排空已提交的 MMIO 写
  (VOID)MmioRead32 (Base + Offset);
}

STATIC
VOID
UfsQcomPhyClearBits (
  IN UINTN   Base,
  IN UINT32  Offset,
  IN UINT32  Bits
  )
{
  MmioAndThenOr32 (Base + Offset, (UINT32)~Bits, 0);
  (VOID)MmioRead32 (Base + Offset);
}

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

  if (Gear > UFS_QCOM_PHY_MAX_GEAR) {
    Gear = UFS_QCOM_PHY_MAX_GEAR;
  }

  UfsQcomPhySetBits (Pcs, QPHY_V4_PCS_UFS_POWER_DOWN_CONTROL, PHY_SW_PWRDN);

  UfsQcomPhyLogState (HcBase, PhyBase, "before");

  UfsQcomPhySetBits (HcBase, UFS_HC_CFG1_OFFSET, UFS_HC_CFG1_PHY_SOFT_RESET);
  MicroSecondDelay (PHY_RESET_SETTLE_US);

  UfsQcomPhyConfigureAll (PhyBase + PHY_SERDES_OFFSET, mSerdesTable, ARRAY_SIZE (mSerdesTable));
  UfsQcomPhyConfigure (PhyBase + PHY_TX_OFFSET, mTxTable, ARRAY_SIZE (mTxTable), 1);
  UfsQcomPhyConfigure (PhyBase + PHY_RX_OFFSET, mRxTable, ARRAY_SIZE (mRxTable), 1);
  UfsQcomPhyConfigure (PhyBase + PHY_TX2_OFFSET, mTxTable, ARRAY_SIZE (mTxTable), 2);
  UfsQcomPhyConfigure (PhyBase + PHY_RX2_OFFSET, mRxTable, ARRAY_SIZE (mRxTable), 2);
  UfsQcomPhyConfigureAll (Pcs, mPcsTable, ARRAY_SIZE (mPcsTable));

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

  if (Tuning->Band == UFS_QCOM_BAND_BASE_TABLE) {
    UfsQcomPhyConfigureAll (Pcs, mPcsBandTable, ARRAY_SIZE (mPcsBandTable));
  } else if (Tuning->Band == UFS_QCOM_BAND_FF_1B) {
    UfsQcomPhyConfigureAll (Pcs, mPcsBandFF1BTable, ARRAY_SIZE (mPcsBandFF1BTable));
  }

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

  UfsQcomPhyClearBits (HcBase, UFS_HC_CFG1_OFFSET, UFS_HC_CFG1_PHY_SOFT_RESET);
  MicroSecondDelay (PHY_RESET_SETTLE_US);
  DEBUG ((
    DEBUG_INFO,
    "UfsQcom: PHY soft reset released, CFG1 0x%08x\n",
    MmioRead32 (HcBase + UFS_HC_CFG1_OFFSET)
    ));

  UfsQcomPhyClearBits (Pcs, QPHY_V4_PCS_UFS_SW_RESET, PHY_SW_RESET);
  UfsQcomPhySetBits (Pcs, QPHY_V4_PCS_UFS_PHY_START, PHY_SERDES_START);

  // TX_HS_GEAR_BAND 在 serdes 启动后生效，RawBand 覆写需要紧随其后
  if (Tuning->RawBand != UFS_QCOM_BAND_RAW_UNSET) {
    MmioWrite32 (Pcs + QPHY_V4_PCS_UFS_TX_HS_GEAR_BAND, Tuning->RawBand & 0xFF);
    (VOID)MmioRead32 (Pcs + QPHY_V4_PCS_UFS_TX_HS_GEAR_BAND);
    DEBUG ((
      DEBUG_INFO,
      "UfsQcom: TX_HS_GEAR_BAND overridden to 0x%08x\n",
      MmioRead32 (Pcs + QPHY_V4_PCS_UFS_TX_HS_GEAR_BAND)
      ));
  }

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
