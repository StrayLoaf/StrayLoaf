/** @file
  UFS 主控的换档试验接口。

  HS 档位、速率序列与 PHY 的表值三样东西互相牵扯，换一组参数就要重烤一次固件，
  一轮下来十几分钟，而一轮试验里真正要看的只是几个读数。这份协议把「换一组参数、
  重走一遍开机路径」从驱动里交出来，Shell 里的 `UfsProbe.efi trial` 因此能连续试参数，
  只在找到可用的组合之后才写进默认路径。

  动作分两段。`ArmTrial` 在 Shell 里做完换档之前的那一半——停控制器、按参数写 PHY 表、
  起控制器、把链路重新拉回 PWM-G1——然后把参数暂存在驱动里；探针接着重新绑定控制器
  （`DisconnectController` / `ConnectController`），`UfsPassThruDxe` 走完整的一遍
  「链路启动 → 设备初始化 → 读描述符」，平台回调在 `EdkiiUfsHcPreLinkStartup` 相位补上
  链路启动前的 UniPro 属性，在 `EdkiiUfsHcPostLinkStartup` 相位按暂存的参数换档，读数
  留在驱动里由 `ReadTrialReport` 取走。

  分成两段是有原因的：上游 `ufshcd_probe_hba` 的顺序是链路启动、设备初始化、再换档，
  而在设备初始化之前换档时对端不应答，连本机能换到 G3 的组合也会失败。换档必须落在
  设备初始化之后，这一段只能由 `UfsPassThruDxe` 走。`RecoverLink` 保留只重做前一半的
  入口，用于把一次失败的换档拉回可用的 PWM-G1 链路。

  PHY 的表留在驱动里：它们是驱动的静态数据，探针拿不到，也不该复制一份。协议只交出
  动作与读数，参数用 `UFS_QCOM_GEAR_TRIAL`，结果用 `UFS_QCOM_TRIAL_REPORT`。

  SPDX-License-Identifier: GPL-2.0-only
**/

#ifndef UFS_QCOM_CONTROL_H_
#define UFS_QCOM_CONTROL_H_

#include <Uefi.h>

// 驱动与探针各自带一份同值变量：两个 PE 映像之间无法共享一个符号
#define UFS_QCOM_CONTROL_PROTOCOL_GUID                                                          \
  {                                                                                             \
    0x2b7f4c31, 0x8d6e, 0x4a17, { 0x9e, 0x51, 0x63, 0xb4, 0x2c, 0x8f, 0x0d, 0x76 }              \
  }

// 2 版把换档挪到设备初始化之后，接口分成暂存、读报告与只恢复链路三个方法；3 版在暂存
// 的参数里加上 TX 档位带原值与 RX LineCfg 动作，供在 Shell 里逐项排除 PHY 的余项
#define UFS_QCOM_CONTROL_PROTOCOL_VERSION  3

// 驱动与探针各自定义一份同值变量：两个 PE 映像之间无法共享一个符号
extern EFI_GUID  gUfsQcomControlProtocolGuid;

// PA_HSSERIES 的取值，同时决定 PHY 的 VCO 调谐：Rate A 写 0x02，Rate B 写 0x06
#define UFS_QCOM_HS_RATE_A  1
#define UFS_QCOM_HS_RATE_B  2

// PA_TXHSADAPTTYPE 的取值。传 0 表示按档位取：G4 初始自适应，其余明确关掉
#define UFS_QCOM_ADAPT_AUTO           0
#define UFS_QCOM_ADAPT_INITIAL        0x01
#define UFS_QCOM_ADAPT_NONE           0x03

// `UFS_QCOM_GEAR_TRIAL.Band` 的哨兵：不覆盖 TX 档位带，按 `Flags` 的位选
#define UFS_QCOM_BAND_RAW_UNSET  0xFFFFFFFFu

// `UFS_QCOM_GEAR_TRIAL.LineCfg` 的取值：PHY 的 RX LineCfg 开关。厂商 4.19 在链路启动
// 之前打开它，并在走 UniPro 1.41 的控制器上于链路启动之后关掉它，理由是有器件在换档
// 期间发出的 LineCfg 数据会把主机的 PHY 带进坏状态
#define UFS_QCOM_LINECFG_KEEP     0  ///< 不写，保留 PHY 寄存器里的值
#define UFS_QCOM_LINECFG_DISABLE  1  ///< 置位 `UFS_PHY_RX_LINECFG_DISABLE_BIT`
#define UFS_QCOM_LINECFG_ENABLE   2  ///< 清掉同一位

/**
  试验开关。缺省为 0，此时试验与开机路径完全一致；下面的位打开额外动作。

  前三位是 PHY 与对端的调优项，后两位是 Linux ufs-qcom 在每次链路启动之前做的两件事，
  这两步本驱动的开机路径还没做，因此由试验逐项打开来对照。
**/
// G4 的 PCS 覆盖项再写 TX 档位带的 0xFF/0x1B。上游找不到出处，缺省关
#define UFS_QCOM_TRIAL_PCS_GEAR_BAND        BIT0
// 不做对端 `PA_TACTIVATE` 调优
#define UFS_QCOM_TRIAL_KEEP_PEER_TACTIVATE  BIT1
// 不写 `PA_PEERRXHSADAPTINITIAL`
#define UFS_QCOM_TRIAL_SKIP_PEER_ADAPT      BIT2
// 链路启动前写 `PA_LOCAL_TX_LCC_ENABLE = 0`
#define UFS_QCOM_TRIAL_LOCAL_TX_LCC         BIT3
// 链路启动前写 `DME_VS_CORE_CLK_CTRL` 与 `PA_VS_CORE_CLK_40NS_CYCLES`
#define UFS_QCOM_TRIAL_CORE_CLK_CTRL        BIT4
// 不写 TX 档位带（`TX_PWM_GEAR_BAND` 与 `TX_HS_GEAR_BAND`），寄存器保留上一次写入的值。
// 厂商 4.19 的 G4 表与 XBL 的 G4 分支都不写这两项，而它们的非 G4 分支与主线、U-Boot 的
// 基础表写 0xAA/0x06；与 BIT0 同时给出时以本位为准。注意「不写」不等于「复位」：PHY 的
// 初始化不碰这两个寄存器，上一轮写过的值会一直在
#define UFS_QCOM_TRIAL_SKIP_GEAR_BAND       BIT5

/**
  一次试验的参数。

  档位取 2 到 4；速率序列要与 PHY 的 VCO 调谐一致。只恢复链路用 `RecoverLink`。
**/
typedef struct {
  UINT32    Gear;      ///< 目标 HS 档位：2..4
  UINT32    Series;    ///< `UFS_QCOM_HS_RATE_A` 或 `UFS_QCOM_HS_RATE_B`
  UINT32    Adapt;     ///< `PA_TXHSADAPTTYPE`；0 表示按档位取
  UINT32    Flags;     ///< `UFS_QCOM_TRIAL_*` 的位组合
  UINT32    Band;      ///< 直接写进 `TX_HS_GEAR_BAND` 的原值；`UFS_QCOM_BAND_RAW_UNSET`
                       ///< 表示按 `Flags` 选。档位带是 PHY 里唯一与档位一一对应的余项，
                       ///< 逐值扫一遍比按上游出处挑选更快
  UINT32    LineCfg;   ///< `UFS_QCOM_LINECFG_*`，写 RX LineCfg 的开关
} UFS_QCOM_GEAR_TRIAL;

// 试验停在哪一步，失败时报告里的 `Step` 就是断点。`Rebind` 表示参数已暂存、
// 等重新绑定走到平台回调；报告停在这一步说明那一次绑定没有走到换档
typedef enum {
  UfsQcomTrialStopController = 0,
  UfsQcomTrialPhyInit,
  UfsQcomTrialStartController,
  UfsQcomTrialLinkStartup,
  UfsQcomTrialRebind,
  UfsQcomTrialSwitch,
  UfsQcomTrialDone
} UFS_QCOM_TRIAL_STEP;

/**
  一次试验的读数。

  换档失败时 `Uecpa`/`Uecdl`/`Uecdme` 把 PA 层、数据链路层与 DME 层的错误码分开，
  `PeerAnswered` 说明换档之后对端还答不答 DME 命令，`LocalTxFsm`/`LocalRxFsm` 是本端
  M-PHY 停在哪一步：两者都不是 1（HIBERN8）时链路卡在 HS 入口的中间状态。
**/
typedef struct {
  EFI_STATUS    Status;          ///< 整轮试验的结局
  UINT32        Step;            ///< `UFS_QCOM_TRIAL_STEP`
  UINT32        HostGear;        ///< 换档前本端报出的最高档位
  UINT32        DeviceGear;      ///< 换档前对端报出的最高档位
  UINT32        Lanes;           ///< 实际使用的活动 lane 数
  UINT32        LocalGear;       ///< 换档后读回的 `PA_TxGear`
  UINT32        LocalPwrMode;    ///< 换档后读回的 `PA_PwrMode`
  UINT32        LocalLanes;      ///< 换档后读回的 `PA_ActiveTxDataLanes`
  UINT32        LocalTxFsm;      ///< 本端 M-PHY lane 0 的 TX FSM 状态
  UINT32        LocalRxFsm;      ///< 本端 M-PHY lane 0 的 RX FSM 状态
  UINT32        PeerGear;        ///< 对端报告 `PA_TxGear`
  UINT32        PeerPwrMode;     ///< 对端报告 `PA_PwrMode`
  BOOLEAN       PeerAnswered;    ///< 对端是否答出了上面两个读数
  UINT32        Is;              ///< 主控 `IS`
  UINT32        Hcs;             ///< 主控 `HCS`
  UINT32        Uecpa;           ///< PA 层的错误码
  UINT32        Uecdl;           ///< 数据链路层的错误码
  UINT32        Uecdme;          ///< DME 层的错误码
  UINT64        ElapsedMicros;   ///< 从暂存到换档结束的耗时
} UFS_QCOM_TRIAL_REPORT;

typedef struct _UFS_QCOM_CONTROL_PROTOCOL  UFS_QCOM_CONTROL_PROTOCOL;

/**
  暂存一组试验参数，并把换档之前的那一半做完。

  依次停控制器、按参数写 PHY 表、起控制器、重做链路启动（带 HCE 0→1 的重试层），
  然后把参数留给下一次 `EdkiiUfsHcPostLinkStartup` 回调。参数就位之后由调用方重新绑定
  控制器，换档、读数与设备初始化因此都发生在同一次绑定里。上一组还没等到回调时，
  新的一组直接顶掉它。

  @param[in]   This    本协议
  @param[in]   Trial   试验参数
  @param[out]  Report  暂存之后的读数；失败时也填，`Step` 给出断点，
                       `Status` 为 `EFI_SUCCESS` 且 `Step` 为 `UfsQcomTrialRebind`
                       表示参数已交给驱动，等重新绑定

  @retval EFI_SUCCESS           参数已暂存，可以重新绑定控制器
  @retval EFI_INVALID_PARAMETER 档位或速率序列越界
  @retval 其余                  停控制器、写 PHY 或链路启动失败时的状态
**/
typedef
EFI_STATUS
(EFIAPI *UFS_QCOM_ARM_TRIAL)(
  IN  UFS_QCOM_CONTROL_PROTOCOL  *This,
  IN  CONST UFS_QCOM_GEAR_TRIAL  *Trial,
  OUT UFS_QCOM_TRIAL_REPORT      *Report
  );

/**
  取走最近一次暂存试验的读数。

  @param[in]   This    本协议
  @param[out]  Report  读数

  @retval EFI_SUCCESS    报告有效
  @retval EFI_NOT_READY  还没有完成过一次试验，`Report` 已清零
**/
typedef
EFI_STATUS
(EFIAPI *UFS_QCOM_READ_TRIAL_REPORT)(
  IN  UFS_QCOM_CONTROL_PROTOCOL  *This,
  OUT UFS_QCOM_TRIAL_REPORT      *Report
  );

/**
  只把链路恢复到 PWM-G1：停控制器、按给定速率序列写 PHY 表、起控制器、链路启动，
  再读回两侧状态。一次失败的换档之后用它把对端叫回来，不必重新绑定控制器。

  调用时清掉暂存的试验参数。

  @param[in]   This        本协议
  @param[in]   Series      `UFS_QCOM_HS_RATE_A` 或 `UFS_QCOM_HS_RATE_B`
  @param[in]   Flags       `UFS_QCOM_TRIAL_PCS_GEAR_BAND` 与 `UFS_QCOM_TRIAL_SKIP_GEAR_BAND`
                           决定 PHY 的 TX 档位带写哪一组，其余位忽略
  @param[out]  Report      读数；失败时也填，`Step` 给出断点

  @retval EFI_SUCCESS  链路已在 PWM-G1
  @retval 其余         各步骤失败时的状态
**/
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
