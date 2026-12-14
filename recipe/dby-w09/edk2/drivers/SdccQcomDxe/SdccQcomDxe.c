/** @file
  SM8250 SD 卡主控（SDCC2）的 EDK2 平台驱动。

  平台的 SD 卡控制器是 0x08804000 上的 4 KiB 寄存器窗口，寄存器布局与 SD Host
  Controller Simplified Specification 4.20 的 v5 版本一致（Qualcomm 文档里叫
  SDCC5、mci_removed 变体）。EDK2 的开源栈只缺平台准备这一段：

  1. NonDiscoverableDeviceRegistrationLib 把窗口登记成 SDHCI 类型，伪 PCI 设备
     于是带上 SD Host Controller 的类码，SdMmcPciHcDxe 会绑定它；
  2. 时钟走厂商 ClockDxe 的 EFI_CLOCK_PROTOCOL。GCC 的 SDCC2 输出直接送给卡，
     SDHCI 的分频字段不参与分频，所以通过 SdMmcOverride 的 EdkiiSdMmcSetClockPre
     相位在每次换频之前把 GCC 调到目标值，与 Linux sdhci-msm 的 set_clock 相同；
  3. SDC2 的 clk、cmd、data 三个焊盘组共用 TLMM_NORTH 的 0x0B7000 寄存器，
     按板级设备树写成 16 mA 驱动、clk 不上下拉、cmd 与 data 上拉；
  4. 控制器的厂商寄存器按 Linux probe 与 U-Boot 的 msm_sdhci 写：0x20C 是
     VENDOR_SPEC 的上电值，0x21C 补上 3.0 V 与 8 位总线能力，0x200 在 50 MHz
     以下关掉 DLL。

  槽位声明成 EmbeddedSlot，SdMmcPciHcDxe 因此跳过 Present State 的卡检测：
  本机的卡检测脚是 gpio77，插卡前后电平都不变（Linux 侧同样用 broken-cd 轮询）。
  卡的枚举在 SdMmcPciHcDxe 绑定控制器时一次做完，块设备由 SdDxe 装出。

  最高只用到 3.3 V 高速模式（50 MHz）：UHS 各档要 1.8 V 信号，vqmmc 由 PM8150L
  的 LDO6 供给；而且 SDR104 在 Linux 侧会让右半屏出现周期性干扰。因此能力位里
  清掉 SDR50、SDR104 与 DDR50，只保留默认速度与高速。

  模拟供电（vmmc = LDO9、vqmmc = LDO6）归 AOP 掌管：这两路 LDO 在设备树里挂在
  `qcom,pm8150l-rpmh-regulators` 下，AP 侧的 SPMI 写入会把互连挂住（厂商 PmicDxe
  的 EFI_QCOM_PMIC_VREG_PROTOCOL 走的同一条路，同样停住）。打开两路供电要经 RPMh
  的 active TCS，实现在 Library/QcomRpmhVreg，调用点放在 EdkiiSdMmcInitHostPre：
  DXE 派发早期 RSC 还没被厂商 RpmhDxe 铺开，那时写 TCS 会把整机停在 BDS 之前。

  DMA 取 32 位 ADMA2 与弹跳缓冲：能力位里的 64 位系统总线两项被清掉，
  NonDiscoverablePciDeviceDxe 的 DMA 层因此会在缓冲区超出 32 位时弹跳一次。
  若上机出现传输超时，先查 SMMU 与缓存两项。

  SPDX-License-Identifier: GPL-2.0-only
**/

#include <Uefi.h>
#include <Pi/PiDxeCis.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/NonDiscoverableDeviceRegistrationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiLib.h>

#include <Protocol/EFIClock.h>
#include <Protocol/SdMmcOverride.h>

#include "QcomRpmhVreg.h"

// SD 的两路供电：LDO9 是 vmmc，LDO6 是 vqmmc。资源名按 cmd-db 的
// `ldo<pmic-id><index>` 拼法，PM8150L 的 pmic-id 是 c
STATIC CONST CHAR8  * CONST  mSdRails[] = { "ldoc9", "ldoc6" };

// SDCC2 的寄存器窗口。它落在 uefiplat.cfg 的 PERIPH_SS（0x08800000 + 0x200000）
// 里，GCD 已按 UNCACHEABLE 登记；入口仍按 UFS 的做法核一遍属性，缺条目时补登
#define SDCC2_HC_BASE  0x0000000008804000ULL
#define SDCC2_HC_SIZE  0x0000000000001000ULL

// TLMM_NORTH 的窗口起点与 SDC2 焊盘组的偏移。三个焊盘组共用 0x0B7000 这一个
// 寄存器，位段见 pinctrl-msm 的 SDC_PINGROUP：clk 的驱动位 [8:6]、cmd [5:3]、
// data [2:0]，cmd 上拉位 [12:11]、data [10:9]、clk [15:14]
#define TLMM_NORTH_BASE  0x000000000F900000ULL
#define SDCC2_PINGROUP   0x00000000000B7000ULL

// 上拉取值 3、16 mA 对应的驱动取值 7；与板级设备树的 sdc2_default_state 一致
#define SDCC2_PINGROUP_VALUE  ((7U << 6) | (7U << 3) | (7U << 0) | (3U << 11) | (3U << 9))
#define SDCC2_PINGROUP_MASK   0x0000FFFFU

// 控制器的上电空闲频率。寄存器读取只需要 MCLK，19.2 MHz 是 RPMH CXO 的固定值，
// 比其它频率更容易被 ClockDxe 精确命中
#define SDCC2_IDLE_CLOCK_HZ  19200000ULL

// 枚举阶段的时钟，SD 规范要求识别期不超过 400 kHz
#define SDCC2_INIT_CLOCK_HZ  400000ULL

// 高速模式的基频上限。Linux 的设备树取 202 MHz：写成 201.5 MHz 会让 clk_rcg2
// 的 floor 规则落到 100 MHz 档，DLL 无法锁定；本驱动不用 DLL，但保留同一个值，
// 与 Linux 侧的行为对得上
#define SDCC2_MAX_CLOCK_HZ   202000000ULL

// 基频的 MHz 值，SdMmcPciHcDxe 的 BaseClkFreq 单位是 MHz
#define SDCC2_MAX_CLOCK_MHZ  (SDCC2_MAX_CLOCK_HZ / 1000000)

// v5 变体的厂商寄存器偏移，取自 Linux sdhci-msm 的 msm_offset 与 U-Boot 的
// msm_sdhc_v5_var
#define SDCC5_MCI_VERSION        0x0318
#define SDCC5_DLL_CONFIG         0x0200
#define SDCC5_VENDOR_SPEC        0x020C
#define SDCC5_VENDOR_SPEC_CAPS0  0x021C
#define SDCC5_VENDOR_SPEC_POR    0xA9C

// DLL_CONFIG 的复位与掉电位；50 MHz 以下不参与采样
#define SDCC5_DLL_RST  BIT30
#define SDCC5_DLL_PDN  BIT29

// SDHCI 标准寄存器的少量偏移，只在这里用到的几个
#define SDCC5_CAPABILITIES  0x0040
#define SDCC5_CAN_VDD_300   BIT25
#define SDCC5_CAN_DO_8BIT   BIT18

// SD_MMC_HC_SLOT_CAP 的位段，结构与 SDHCI CAPABILITIES 寄存器同布局。该类型在
// SdMmcPciHcDxe 内部，平台只按位操作，不把私有头文件带进来
#define SDCC_CAP_SLOT_TYPE_MASK  (3ULL << 30)
#define SDCC_CAP_SLOT_EMBEDDED   (1ULL << 30)
#define SDCC_CAP_VOLTAGE_30      (1ULL << 25)
#define SDCC_CAP_VOLTAGE_18      (1ULL << 26)
#define SDCC_CAP_SDR50           (1ULL << 32)
#define SDCC_CAP_SDR104          (1ULL << 33)
#define SDCC_CAP_DDR50           (1ULL << 34)
#define SDCC_CAP_HS400           (1ULL << 63)
#define SDCC_CAP_SYSBUS64_V4     (1ULL << 27)
#define SDCC_CAP_SYSBUS64_V3     (1ULL << 28)

typedef struct {
  EFI_CLOCK_PROTOCOL        *Clock;
  UINTN                     AhbClockId;
  UINTN                     AppsClockId;
  EFI_HANDLE                ControllerHandle;
  EDKII_SD_MMC_OVERRIDE     Override;
} SDCC_QCOM_PRIVATE;

STATIC SDCC_QCOM_PRIVATE  *mPrivate;

STATIC BOOLEAN  mRailsOn;

// SDHCI 的供电寄存器。总线必先供电：不供电就打开卡时钟会把互连挂住（实测写入
// 后整机停住）。电压档选 3.0 V，与卡能力和 XBL 留下的 0x0D 一致
#define SDHCI_POWER_CONTROL  0x0029U
#define SDHCI_POWER_300      0x000DU

// 只用于日志的时钟控制寄存器读数
#define SDHCI_CLOCK_CONTROL  0x002CU

/**
  把一段寄存器窗口核成设备内存；GCD 已按 MMIO 登记时只改属性。

  PERIPH_SS 整段在 uefiplat.cfg 里，正常路径走不到补登；保留这一步是为了与 UFS
  驱动一致，也避免板级配置漏项时寄存器访问落在没有页表映射的地址上。

  @param[in]  Base    窗口基址
  @param[in]  Length  窗口长度

  @retval EFI_SUCCESS  窗口已可用于 MMIO
**/
STATIC
EFI_STATUS
SdccQcomMapMmioWindow (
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
      "SdccQcom: AddMemorySpace 0x%lx + 0x%lx failed: %r\n",
      (UINT64)Base,
      Length,
      Status
      ));
    return Status;
  }

  return gDS->SetMemorySpaceAttributes (Base, Length, EFI_MEMORY_UC);
}

/**
  打开 SDCC2 的两个时钟，并把 MCLK 停在上电空闲频率。

  时钟名取自本机 ClockDxe 的时钟表，与厂商 SdccDxe 用的是同一组。直接写 GCC
  寄存器会碰到非安全总线的权限问题，因此只走协议。

  @param[in,out]  Private  驱动私有数据

  @retval EFI_SUCCESS  两个时钟已使能
**/
STATIC
EFI_STATUS
SdccQcomPowerOn (
  IN OUT SDCC_QCOM_PRIVATE  *Private
  )
{
  EFI_STATUS  Status;
  UINT32      ResultHz;

  Status = Private->Clock->GetClockID (Private->Clock, "gcc_sdcc2_ahb_clk", &Private->AhbClockId);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "SdccQcom: clock gcc_sdcc2_ahb_clk not found: %r\n", Status));
    return Status;
  }

  Status = Private->Clock->EnableClock (Private->Clock, Private->AhbClockId);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "SdccQcom: enabling gcc_sdcc2_ahb_clk failed: %r\n", Status));
    return Status;
  }

  Status = Private->Clock->GetClockID (Private->Clock, "gcc_sdcc2_apps_clk", &Private->AppsClockId);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "SdccQcom: clock gcc_sdcc2_apps_clk not found: %r\n", Status));
    return Status;
  }

  ResultHz = 0;
  Status   = Private->Clock->SetClockFreqHz (
                                 Private->Clock,
                                 Private->AppsClockId,
                                 (UINT32)SDCC2_IDLE_CLOCK_HZ,
                                 EFI_CLOCK_FREQUENCY_HZ_CLOSEST,
                                 &ResultHz
                                 );
  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_ERROR,
      "SdccQcom: setting gcc_sdcc2_apps_clk to %lu Hz failed: %r\n",
      SDCC2_IDLE_CLOCK_HZ,
      Status
      ));
    return Status;
  }

  if (ResultHz != SDCC2_IDLE_CLOCK_HZ) {
    DEBUG ((
      DEBUG_WARN,
      "SdccQcom: gcc_sdcc2_apps_clk runs at %u Hz, asked for %lu Hz\n",
      ResultHz,
      SDCC2_IDLE_CLOCK_HZ
      ));
  }

  Status = Private->Clock->EnableClock (Private->Clock, Private->AppsClockId);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "SdccQcom: enabling gcc_sdcc2_apps_clk failed: %r\n", Status));
    return Status;
  }

  return EFI_SUCCESS;
}

/**
  把 MCLK 调到目标频率。

  SDCC5 不用 SDHCI 的分频字段，卡看到的时钟就是这一步调出来的 GCC 输出，
  因此每次换频都要精确到目标值；CLOSEST 只是给 ClockDxe 留出取整的余地。

  这里不碰 CLOCK_CONTROL 的使能位：XBL 留下的 INT_EN 与 CARD_EN 已经是打开
  状态，SdMmcPciHcDxe 每次换频也会自己写一遍。自己动手反而丢掉 INT_STABLE，
  紧接着的软复位会因此等不到完成位。

  @param[in]  FrequencyHz  目标频率

  @retval EFI_SUCCESS  频率已设置
**/
STATIC
EFI_STATUS
SdccQcomSetClock (
  IN UINT64  FrequencyHz
  )
{
  EFI_STATUS  Status;
  UINT32      ResultHz;

  ResultHz = 0;
  Status   = mPrivate->Clock->SetClockFreqHz (
                                      mPrivate->Clock,
                                      mPrivate->AppsClockId,
                                      (UINT32)FrequencyHz,
                                      EFI_CLOCK_FREQUENCY_HZ_CLOSEST,
                                      &ResultHz
                                      );
  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_ERROR,
      "SdccQcom: setting gcc_sdcc2_apps_clk to %lu Hz failed: %r\n",
      FrequencyHz,
      Status
      ));
    return Status;
  }

  if (ResultHz != FrequencyHz) {
    DEBUG ((
      DEBUG_WARN,
      "SdccQcom: gcc_sdcc2_apps_clk runs at %u Hz, asked for %lu Hz\n",
      ResultHz,
      FrequencyHz
      ));
  }

  return EFI_SUCCESS;
}

/**
  配置 SDC2 的三个焊盘组。

  这三个焊盘组在 TLMM 里没有 GPIO 编号，走不了 EFI_QCOM_TLMM_PROTOCOL 的
  ConfigGpioGroup（它按 GPIO 序号寻址），只能按物理地址写。TLMM_NORTH 的整段
  窗口由 uefiplat.cfg 登记成 NS_DEVICE，写这里不需要 SCM 调用。

  只改低 16 位的上拉与驱动强度，寄存器里其余位（反馈时钟延时一类）保持原值。
**/
STATIC
VOID
SdccQcomConfigurePins (
  VOID
  )
{
  UINT32  Value;

  Value  = MmioRead32 ((UINTN)(TLMM_NORTH_BASE + SDCC2_PINGROUP));
  Value &= ~SDCC2_PINGROUP_MASK;
  Value |= SDCC2_PINGROUP_VALUE;
  MmioWrite32 ((UINTN)(TLMM_NORTH_BASE + SDCC2_PINGROUP), Value);

  DEBUG ((DEBUG_INFO, "SdccQcom: SDC2 pads set to 0x%08x\n", Value));
}

/**
  写控制器的厂商寄存器。

  顺序照 Linux sdhci_msm_probe：先把 VENDOR_SPEC 拉回上电值，再按核心版本补能力位。
  U-Boot 的说明是这部分能力新核心不再上报、必须显式打开，两者写的是同一个寄存器。
  50 MHz 以下 DLL 不参与采样，一并掉电。

  调用点落在 EdkiiSdMmcInitHostPre：软复位会把厂商寄存器带回上电值，写早了没有用。
**/
STATIC
VOID
SdccQcomInitVendorRegisters (
  VOID
  )
{
  UINT32  Version;
  UINT32  Minor;
  UINT32  Major;
  UINT32  Caps;

  MmioWrite32 ((UINTN)(SDCC2_HC_BASE + SDCC5_VENDOR_SPEC), SDCC5_VENDOR_SPEC_POR);

  Version = MmioRead32 ((UINTN)(SDCC2_HC_BASE + SDCC5_MCI_VERSION));
  Major   = (Version >> 28) & 0xF;
  Minor   = Version & 0xFF;
  if ((Major >= 1) && (Minor != 0x11) && (Minor != 0x12)) {
    Caps  = MmioRead32 ((UINTN)(SDCC2_HC_BASE + SDCC5_CAPABILITIES));
    Caps |= SDCC5_CAN_VDD_300 | SDCC5_CAN_DO_8BIT;
    MmioWrite32 ((UINTN)(SDCC2_HC_BASE + SDCC5_VENDOR_SPEC_CAPS0), Caps);
  }

  MmioOr32 ((UINTN)(SDCC2_HC_BASE + SDCC5_DLL_CONFIG), SDCC5_DLL_RST);
  MmioOr32 ((UINTN)(SDCC2_HC_BASE + SDCC5_DLL_CONFIG), SDCC5_DLL_PDN);

  DEBUG ((
    DEBUG_INFO,
    "SdccQcom: core version 0x%08x (major %u minor 0x%02x), vendor registers set\n",
    Version,
    Major,
    Minor
    ));
}

/**
  打开 SD 的两路供电，只做一次。

  使能位在 AOP 手里，请求经 RPMh 的 active TCS 下发。下发时机有硬约束：DXE 派发
  早期 RSC 还没被厂商 RpmhDxe 铺开，在那时写 TCS 会把互连挂住，整机停在 BDS 之前。
  EdkiiSdMmcInitHostPre 由 SdMmcPciHcDxe 在 BDS 连接控制器时调用，那时的上下文与
  在 Shell 里手动下发一致，已验证可成功。

  @retval EFI_SUCCESS  两路 LDO 已打开
**/
STATIC
EFI_STATUS
SdccQcomEnsureRails (
  VOID
  )
{
  EFI_STATUS  Status;

  if (mRailsOn) {
    return EFI_SUCCESS;
  }

  Status = QcomRpmhSetEnable (mSdRails, ARRAY_SIZE (mSdRails), TRUE);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "SdccQcom: enabling the SD rails failed: %r\n", Status));
    return Status;
  }

  mRailsOn = TRUE;

  // 卡从 LDO 上电到能应答 CMD0 之间有毫秒级的上电时间，LDO 使能又经 RPMh 异步
  // 下发，命令发得太早会落到命令超时里。这里留一小段余量；日志里那两处 11 秒
  // 停顿来自软复位的读回轮询，见补丁 0035。
  gBS->Stall (10000);

  DEBUG ((DEBUG_INFO, "SdccQcom: ldoc9 and ldoc6 enabled through RPMh\n"));
  return EFI_SUCCESS;
}

/**
  SdMmcOverride 的能力回调。

  本机只有一路 SD，按槽位 0 处理；匹配不到自己的控制器时直接放行，别的 SDHCI
  设备仍然走通用路径。

  @param[in]      ControllerHandle      控制器句柄
  @param[in]      Slot                  槽位序号
  @param[in,out]  SdMmcHcSlotCapability  SD_MMC_HC_SLOT_CAP，按位操作
  @param[in,out]  BaseClkFreq           基频，单位 MHz

  @retval EFI_SUCCESS  能力位已按本机情况调整
**/
STATIC
EFI_STATUS
EFIAPI
SdccQcomCapability (
  IN      EFI_HANDLE  ControllerHandle,
  IN      UINT8       Slot,
  IN OUT  VOID        *SdMmcHcSlotCapability,
  IN OUT  UINT32      *BaseClkFreq
  )
{
  UINT64  Capability;

  if (ControllerHandle != mPrivate->ControllerHandle) {
    return EFI_SUCCESS;
  }

  if (SdMmcHcSlotCapability == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (Slot != 0) {
    return EFI_NOT_FOUND;
  }

  Capability  = ReadUnaligned64 (SdMmcHcSlotCapability);
  Capability &= ~(SDCC_CAP_SLOT_TYPE_MASK | SDCC_CAP_SDR50 | SDCC_CAP_SDR104 |
                  SDCC_CAP_DDR50 | SDCC_CAP_HS400);
  Capability |= SDCC_CAP_SLOT_EMBEDDED;
  // 只用 3.0 V 信号：UHS 的 1.8 V 档位要 vqmmc，且 SDR104 会干扰显示
  Capability &= ~SDCC_CAP_VOLTAGE_18;
  Capability |= SDCC_CAP_VOLTAGE_30;
  // 32 位 ADMA2 加弹跳缓冲，避免 64 位 DMA 描述符落在未映射的地址上
  Capability &= ~(SDCC_CAP_SYSBUS64_V3 | SDCC_CAP_SYSBUS64_V4);
  WriteUnaligned64 (SdMmcHcSlotCapability, Capability);

  *BaseClkFreq = SDCC2_MAX_CLOCK_MHZ;

  DEBUG ((
    DEBUG_INFO,
    "SdccQcom: capability 0x%016lx, base clock %u MHz\n",
    Capability,
    *BaseClkFreq
    ));

  return EFI_SUCCESS;
}

/**
  SdMmcOverride 的相位回调。

  ResetPre 先把 MCLK 拉到 400 kHz：软复位需要时钟，而卡在这之前可能停在 XBL
  留下的任意频率上。InitHostPre 经 RPMh 打开两路供电，再写厂商寄存器。
  SetClockPre 是核心换频之前的最后一次机会，在这里把 GCC 调到目标频率并声明
  平台接管分频。

  @param[in]      ControllerHandle  控制器句柄
  @param[in]      Slot              槽位序号
  @param[in]      PhaseType         相位类型
  @param[in,out]  PhaseData         相位数据

  @retval EFI_SUCCESS  相位处理完成
**/
STATIC
EFI_STATUS
EFIAPI
SdccQcomNotifyPhase (
  IN      EFI_HANDLE                ControllerHandle,
  IN      UINT8                     Slot,
  IN      EDKII_SD_MMC_PHASE_TYPE   PhaseType,
  IN OUT  VOID                      *PhaseData
  )
{
  EDKII_SD_MMC_CLOCK_SETTING  *ClockSetting;
  EFI_STATUS                  Status;

  if (ControllerHandle != mPrivate->ControllerHandle) {
    return EFI_SUCCESS;
  }

  if (Slot != 0) {
    return EFI_NOT_FOUND;
  }

  switch (PhaseType) {
    case EdkiiSdMmcResetPre:
      // 软复位之前先把总线供电拉起来；时钟位保持 XBL 与 SdMmcPciHcDxe 的设定
      MmioWrite8 ((UINTN)(SDCC2_HC_BASE + SDHCI_POWER_CONTROL), SDHCI_POWER_300);
      Status = SdccQcomSetClock (SDCC2_INIT_CLOCK_HZ);
      if (EFI_ERROR (Status)) {
        return Status;
      }

      DEBUG ((
        DEBUG_INFO,
        "SdccQcom: bus power 0x%02x, clock control 0x%04x before reset\n",
        MmioRead8 ((UINTN)(SDCC2_HC_BASE + SDHCI_POWER_CONTROL)),
        MmioRead16 ((UINTN)(SDCC2_HC_BASE + SDHCI_CLOCK_CONTROL))
        ));
      return EFI_SUCCESS;

    case EdkiiSdMmcInitHostPre:
      // 卡要先有电，后续的 CMD0 与 CMD8 才能得到回应
      Status = SdccQcomEnsureRails ();
      if (EFI_ERROR (Status)) {
        return Status;
      }

      SdccQcomInitVendorRegisters ();
      return EFI_SUCCESS;

    case EdkiiSdMmcSetClockPre:
      if (PhaseData == NULL) {
        return EFI_INVALID_PARAMETER;
      }

      ClockSetting = (EDKII_SD_MMC_CLOCK_SETTING *)PhaseData;
      Status       = SdccQcomSetClock (ClockSetting->ClockFreq);
      if (EFI_ERROR (Status)) {
        return Status;
      }

      // 分频由 GCC 完成，SdMmcPciHcDxe 不再写 SDHCI 的分频字段
      ClockSetting->PlatformClock = TRUE;
      return EFI_SUCCESS;

    default:
      return EFI_SUCCESS;
  }
}

/**
  驱动入口：准备时钟、焊盘与寄存器窗口，装出 override 协议，再登记控制器。

  NonDiscoverablePciDeviceDxe 在句柄上装出伪 PciIo，SdMmcPciHcDxe 绑定它之后
  枚举卡片，SdDxe 再装出块设备与分区协议；本驱动只负责控制器之前的准备。

  @param[in]  ImageHandle  映像句柄
  @param[in]  SystemTable  系统表

  @retval EFI_SUCCESS           控制器句柄已登记
  @retval 其余                  准备步骤失败时的状态
**/
EFI_STATUS
EFIAPI
SdccQcomEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;

  mPrivate = AllocateZeroPool (sizeof (*mPrivate));
  if (mPrivate == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = gBS->LocateProtocol (&gEfiClockProtocolGuid, NULL, (VOID **)&mPrivate->Clock);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "SdccQcom: EFI_CLOCK_PROTOCOL not found: %r\n", Status));
    return Status;
  }

  Status = SdccQcomPowerOn (mPrivate);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  SdccQcomConfigurePins ();

  Status = SdccQcomMapMmioWindow (SDCC2_HC_BASE, SDCC2_HC_SIZE);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  DEBUG ((
    DEBUG_INFO,
    "SdccQcom: leaving XBL registers: power 0x%02x, clock 0x%04x\n",
    MmioRead8 ((UINTN)(SDCC2_HC_BASE + SDHCI_POWER_CONTROL)),
    MmioRead16 ((UINTN)(SDCC2_HC_BASE + SDHCI_CLOCK_CONTROL))
    ));

  // override 必须先于设备登记装出：设备句柄一出现，SdMmcPciHcDxe 就可能被发起绑定
  mPrivate->Override.Version     = EDKII_SD_MMC_OVERRIDE_PROTOCOL_VERSION;
  mPrivate->Override.Capability  = SdccQcomCapability;
  mPrivate->Override.NotifyPhase = SdccQcomNotifyPhase;

  Status = gBS->InstallProtocolInterface (
                  &ImageHandle,
                  &gEdkiiSdMmcOverrideProtocolGuid,
                  EFI_NATIVE_INTERFACE,
                  &mPrivate->Override
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "SdccQcom: installing the override protocol failed: %r\n", Status));
    return Status;
  }

  Status = RegisterNonDiscoverableMmioDevice (
             NonDiscoverableDeviceTypeSdhci,
             NonDiscoverableDeviceDmaTypeNonCoherent,
             NULL,
             &mPrivate->ControllerHandle,
             1,
             (UINTN)SDCC2_HC_BASE,
             (UINTN)SDCC2_HC_SIZE
             );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "SdccQcom: registering the controller failed: %r\n", Status));
    return Status;
  }

  DEBUG ((
    DEBUG_INFO,
    "SdccQcom: controller at 0x%lx ready (handle 0x%lx)\n",
    SDCC2_HC_BASE,
    (UINT64)(UINTN)mPrivate->ControllerHandle
    ));

  return EFI_SUCCESS;
}
