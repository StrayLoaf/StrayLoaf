/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef UFS_QCOM_CONTROL_H_
#define UFS_QCOM_CONTROL_H_

#include <Uefi.h>

#define UFS_QCOM_CONTROL_PROTOCOL_GUID                                                          \
  {                                                                                             \
    0x2b7f4c31, 0x8d6e, 0x4a17, { 0x9e, 0x51, 0x63, 0xb4, 0x2c, 0x8f, 0x0d, 0x76 }              \
  }

#define UFS_QCOM_CONTROL_PROTOCOL_VERSION  3

extern EFI_GUID  gUfsQcomControlProtocolGuid;

// 速率与适配常量对应 PA_HSSERIES 与 PA_TXHSADAPTTYPE UniPro 属性值
#define UFS_QCOM_HS_RATE_A  1
#define UFS_QCOM_HS_RATE_B  2

#define UFS_QCOM_ADAPT_AUTO           0
#define UFS_QCOM_ADAPT_INITIAL        0x01
#define UFS_QCOM_ADAPT_NONE           0x03

#define UFS_QCOM_BAND_RAW_UNSET  0xFFFFFFFFu

#define UFS_QCOM_LINECFG_KEEP     0
#define UFS_QCOM_LINECFG_DISABLE  1
#define UFS_QCOM_LINECFG_ENABLE   2

#define UFS_QCOM_TRIAL_PCS_GEAR_BAND        BIT0
#define UFS_QCOM_TRIAL_KEEP_PEER_TACTIVATE  BIT1
#define UFS_QCOM_TRIAL_SKIP_PEER_ADAPT      BIT2
#define UFS_QCOM_TRIAL_LOCAL_TX_LCC         BIT3
#define UFS_QCOM_TRIAL_CORE_CLK_CTRL        BIT4
#define UFS_QCOM_TRIAL_SKIP_GEAR_BAND       BIT5

typedef struct {
  UINT32    Gear;
  UINT32    Series;
  UINT32    Adapt;
  UINT32    Flags;
  UINT32    Band;
  UINT32    LineCfg;
} UFS_QCOM_GEAR_TRIAL;

typedef enum {
  UfsQcomTrialStopController = 0,
  UfsQcomTrialPhyInit,
  UfsQcomTrialStartController,
  UfsQcomTrialLinkStartup,
  UfsQcomTrialRebind,
  UfsQcomTrialSwitch,
  UfsQcomTrialDone
} UFS_QCOM_TRIAL_STEP;

typedef struct {
  EFI_STATUS    Status;
  UINT32        Step;
  UINT32        HostGear;
  UINT32        DeviceGear;
  UINT32        Lanes;
  UINT32        LocalGear;
  UINT32        LocalPwrMode;
  UINT32        LocalLanes;
  UINT32        LocalTxFsm;
  UINT32        LocalRxFsm;
  UINT32        PeerGear;
  UINT32        PeerPwrMode;
  BOOLEAN       PeerAnswered;
  UINT32        Is;
  UINT32        Hcs;
  UINT32        Uecpa;
  UINT32        Uecdl;
  UINT32        Uecdme;
  UINT64        ElapsedMicros;
} UFS_QCOM_TRIAL_REPORT;

typedef struct _UFS_QCOM_CONTROL_PROTOCOL  UFS_QCOM_CONTROL_PROTOCOL;

typedef
EFI_STATUS
(EFIAPI *UFS_QCOM_ARM_TRIAL)(
  IN  UFS_QCOM_CONTROL_PROTOCOL  *This,
  IN  CONST UFS_QCOM_GEAR_TRIAL  *Trial,
  OUT UFS_QCOM_TRIAL_REPORT      *Report
  );

typedef
EFI_STATUS
(EFIAPI *UFS_QCOM_READ_TRIAL_REPORT)(
  IN  UFS_QCOM_CONTROL_PROTOCOL  *This,
  OUT UFS_QCOM_TRIAL_REPORT      *Report
  );

typedef
EFI_STATUS
(EFIAPI *UFS_QCOM_RECOVER_LINK)(
  IN  UFS_QCOM_CONTROL_PROTOCOL  *This,
  IN  UINT32                     Series,
  IN  UINT32                     Flags,
  OUT UFS_QCOM_TRIAL_REPORT      *Report
  );

struct _UFS_QCOM_CONTROL_PROTOCOL {
  UINT32                       Version;
  UFS_QCOM_ARM_TRIAL           ArmTrial;
  UFS_QCOM_READ_TRIAL_REPORT   ReadTrialReport;
  UFS_QCOM_RECOVER_LINK        RecoverLink;
};

#endif
