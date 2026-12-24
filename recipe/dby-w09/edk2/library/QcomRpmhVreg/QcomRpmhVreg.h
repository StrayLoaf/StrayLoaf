/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef QCOM_RPMH_VREG_H_
#define QCOM_RPMH_VREG_H_

#include <Uefi.h>

#define QCOM_RPMH_RSC_BASE    0x0000000018220000ULL
#define QCOM_RPMH_TCS_BASE    (QCOM_RPMH_RSC_BASE + 0xD00ULL)
#define QCOM_RPMH_TCS_STRIDE  672U

EFI_STATUS
QcomRpmhMap (
  VOID
  );

EFI_STATUS
QcomRpmhInfo (
  OUT UINT32  *Version,
  OUT UINT32  *Ncpt
  );

EFI_STATUS
QcomRpmhLookup (
  IN  CONST CHAR8  *Resource,
  OUT UINT32       *Address
  );

EFI_STATUS
QcomRpmhSetEnable (
  IN CONST CHAR8 * CONST  *Resources,
  IN UINTN                Count,
  IN BOOLEAN              Enable
  );

EFI_STATUS
QcomRpmhReadEnable (
  IN  CONST CHAR8  *Resource,
  OUT UINT32       *Value
  );

#endif
