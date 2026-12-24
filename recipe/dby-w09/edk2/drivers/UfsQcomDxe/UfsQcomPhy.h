/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef UFS_QCOM_PHY_H_
#define UFS_QCOM_PHY_H_

#include <Uefi.h>

#include "UfsQcomControl.h"

#define UFS_QCOM_BAND_PHY_DEFAULT  0
#define UFS_QCOM_BAND_BASE_TABLE   1
#define UFS_QCOM_BAND_FF_1B        2

typedef struct {
  UINT32    Gear;
  UINT32    Series;
  UINT32    Band;
  UINT32    RawBand;
  UINT32    LineCfg;
} UFS_QCOM_PHY_TUNING;

EFI_STATUS
UfsQcomPhyInit (
  IN UINTN                      HcBase,
  IN UINTN                      PhyBase,
  IN CONST UFS_QCOM_PHY_TUNING  *Tuning
  );

#endif
