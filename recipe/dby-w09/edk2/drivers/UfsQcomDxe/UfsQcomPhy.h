/** @file
  SM8250 UFS PHY（QMP v4，2 lane）的上电与校准。

  表值与流程取自 Linux `drivers/phy/qualcomm/phy-qcom-qmp-ufs.c` 的 `sm8250_ufsphy_cfg`
  与 U-Boot `drivers/phy/qcom/phy-qcom-qmp-ufs.c` 的同名配置。

  SPDX-License-Identifier: GPL-2.0-only
**/

#ifndef UFS_QCOM_PHY_H_
#define UFS_QCOM_PHY_H_

#include <Uefi.h>

// `UFS_QCOM_PHY_TUNING` 的余项取值与试验接口共用：Shell 里的参数直接落在这两个字段上
#include "UfsQcomControl.h"

/**
  PCS 里 TX 档位带（`TX_PWM_GEAR_BAND` 与 `TX_HS_GEAR_BAND`）的三组写法。

  0xAA/0x06 出现在主线、U-Boot 的基础表与厂商 4.19 的非 G4 表（`rate_A_no_g4`）里；厂商的
  G4 表与 XBL 的 G4 分支都不写这两项，寄存器因此保留上一次写入的值；另一组 0xFF/0x1B 只在
  高通后续平台的下游内核里出现过。三组取值在 G4 上给出同一份失败现场，入口在
  `UFS_QCOM_GEAR_TRIAL.Band` 的那个原值字段。
**/
#define UFS_QCOM_BAND_PHY_DEFAULT  0  ///< 不写，保留 PHY 复位值
#define UFS_QCOM_BAND_BASE_TABLE   1  ///< 基础表的 0xAA/0x06
#define UFS_QCOM_BAND_FF_1B        2  ///< 0xFF/0x1B

/**
  一次 PHY 初始化用的参数。

  `Gear` 与 `Series` 互相牵连：档位决定叠不叠 G4 覆盖项，速率序列决定 VCO 调谐，两者
  不一致时 PLL 锁在与链路不同的频率上。其余三项是本次在 Shell 里逐项排除的余项。
**/
typedef struct {
  UINT32    Gear;      ///< 目标 HS 档位。4 及以上叠 G4 覆盖项，并写进 PCS 能力寄存器
  UINT32    Series;    ///< `UFS_QCOM_HS_RATE_A` 或 `UFS_QCOM_HS_RATE_B`
  UINT32    Band;      ///< `UFS_QCOM_BAND_*`，TX 档位带写哪一组
  UINT32    RawBand;   ///< `TX_HS_GEAR_BAND` 的原值；`UFS_QCOM_BAND_RAW_UNSET` 表示不覆盖
  UINT32    LineCfg;   ///< `UFS_QCOM_LINECFG_*`，RX LineCfg 开关
} UFS_QCOM_PHY_TUNING;

/**
  PHY 上电、写表、启动 SerDes，并等待 PCS 就绪。

  调用方负责事先打开 PHY 的参考时钟与 PHY_AUX 时钟。

  @param[in]  HcBase   UFS 主控窗口的物理基址（0x1D84000）
  @param[in]  PhyBase  PHY 寄存器窗口的物理基址（0x1D87000）
  @param[in]  Tuning   档位、速率序列与三个余项，见 `UFS_QCOM_PHY_TUNING`

  @retval EFI_SUCCESS      PCS 已就绪
  @retval EFI_TIMEOUT      PCS 在 200 ms 内没有就绪
**/
EFI_STATUS
UfsQcomPhyInit (
  IN UINTN                      HcBase,
  IN UINTN                      PhyBase,
  IN CONST UFS_QCOM_PHY_TUNING  *Tuning
  );

#endif
