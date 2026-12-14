// SPDX-License-Identifier: GPL-3.0-or-later
// PM8150B 的电池与充电器读数：直接读 /sys/class/power_supply 下的节点。
//
// 节点的定义来自 drivers/power/supply/pm8150b_battery.c。battery 一颗给出状态、
// 健康、容量、电压、电流、温度与三项容量标称，usb 一颗只给在线状态。驱动不导出
// capacity_level、current_avg、cycle_count、time_to_full_now 与充电策略，本类
// 因此不读这些节点，由接口层按 AIDL 的约定报不支持。
#pragma once

#include <aidl/android/hardware/health/HealthInfo.h>

#include <cstdint>
#include <string>

namespace aidl::android::hardware::health {

// 单个节点的读取结果。kMissing 是驱动没有导出这个属性，接口层据此返回
// EX_UNSUPPORTED_OPERATION；kError 是节点存在而读取失败，接口层据此返回
// STATUS_UNKNOWN。两者的处置不同，不能合并成一个返回值。
enum class ReadStatus { kOk, kMissing, kError };

class PowerSupply {
  public:
    // 只保存两条路径，不打开任何文件：节点在每次读取时打开，驱动侧的属性本来就
    // 是按需计算，用户态没有必要缓存。
    PowerSupply();

    // 读一次全部节点，构造一份 HealthInfo。缺失的节点保持 AIDL 的缺省值，
    // 存在的节点读失败时记一条告警并按缺省值处理，一次读取失败不阻断整份快照。
    HealthInfo Read() const;

    // 下列单项读取对应 IHealth 的 getXxx 事务。节点不存在返回 kMissing，
    // 接口层把这一支翻成 EX_UNSUPPORTED_OPERATION。
    ReadStatus ChargeCounterUah(int32_t* out) const;
    ReadStatus CurrentNowMicroamps(int32_t* out) const;
    ReadStatus Capacity(int32_t* out) const;
    ReadStatus EnergyCounterNwh(int64_t* out) const;
    ReadStatus ChargeStatus(BatteryStatus* out) const;

  private:
    std::string battery_dir_;
    std::string usb_dir_;
};

}  // namespace aidl::android::hardware::health
