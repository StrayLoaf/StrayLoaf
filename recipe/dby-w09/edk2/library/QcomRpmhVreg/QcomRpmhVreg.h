/** @file
  RPMh 的 VREG 客户端，用于开关 cmd-db 里登记的稳压器。

  SD 卡的两路供电（PM8150L 的 LDO9 与 LDO6）在设备树里挂在
  `qcom,pm8150l-rpmh-regulators` 下面，使能位归 AOP 掌管：AP 侧的 SPMI 仲裁器
  只能读，厂商 PmicDxe 的 EFI_QCOM_PMIC_VREG_PROTOCOL 走同一条路。因此这里走
  RPMh，用 AP 自己的 RSC 下发 VREG 请求。

  接口分三步，便于在 Shell 里逐段定位问题：先只登记寄存器窗口，再读 RSC 与
  cmd-db，最后才下发写请求。

  SPDX-License-Identifier: GPL-2.0-only
**/

#ifndef QCOM_RPMH_VREG_H_
#define QCOM_RPMH_VREG_H_

#include <Uefi.h>

// RSC 的 DRV-2 窗口与 TCS 区块，见 sm8250.dtsi 的 rsc@18200000：
// `reg-names` 里 drv-2 在 0x18220000，`qcom,tcs-offset` 是 0xD00。
// 探针要直接读 TCS 寄存器，因此这三个值公开在头文件里
#define QCOM_RPMH_RSC_BASE    0x0000000018220000ULL
#define QCOM_RPMH_TCS_BASE    (QCOM_RPMH_RSC_BASE + 0xD00ULL)
#define QCOM_RPMH_TCS_STRIDE  672U

/**
  把 cmd-db 与 RSC 的两个窗口登记成设备内存，不碰任何寄存器。

  @retval EFI_SUCCESS  两个窗口已可用于 MMIO
**/
EFI_STATUS
QcomRpmhMap (
  VOID
  );

/**
  读 RSC 的版本与每个 TCS 的命令数。

  @param[out]  Version  版本寄存器原值
  @param[out]  Ncpt     每个 TCS 能放几条命令

  @retval EFI_SUCCESS  寄存器可读
**/
EFI_STATUS
QcomRpmhInfo (
  OUT UINT32  *Version,
  OUT UINT32  *Ncpt
  );

/**
  在 cmd-db 里查一个资源名。

  @param[in]   Resource  资源名，最多 8 个字符
  @param[out]  Address   RPMh 资源地址

  @retval EFI_SUCCESS   查到
**/
EFI_STATUS
QcomRpmhLookup (
  IN  CONST CHAR8  *Resource,
  OUT UINT32       *Address
  );

/**
  打开或关闭一组 VREG 资源。

  资源名就是 cmd-db 的键。LDO 类资源按 `ldo<pmic-id><index>` 拼名，见 Linux 的
  drivers/regulator/qcom-rpmh-regulator.c；PM8150L 的 pmic-id 是 c，所以 SD 的
  两路是 `ldoc9`（vmmc）与 `ldoc6`（vqmmc）。

  @param[in]  Resources  资源名数组，每个名字不超过 8 个字符
  @param[in]  Count      资源数量
  @param[in]  Enable     真为打开，假为关闭

  @retval EFI_SUCCESS  请求已被 AOP 接受
**/
EFI_STATUS
QcomRpmhSetEnable (
  IN CONST CHAR8 * CONST  *Resources,
  IN UINTN                Count,
  IN BOOLEAN              Enable
  );

/**
  经 RPMh 读回一路 VREG 的使能寄存器。

  @param[in]   Resource  资源名
  @param[out]  Value     使能寄存器的值

  @retval EFI_SUCCESS  读到回执
**/
EFI_STATUS
QcomRpmhReadEnable (
  IN  CONST CHAR8  *Resource,
  OUT UINT32       *Value
  );

#endif
