// SPDX-License-Identifier: GPL-3.0-or-later
// android.hardware.health.IHealth/default 的服务实现。
//
// IHealth 的事务本身很简单：取一份快照、登记回调、通知回调。真正决定设备行为的
// 是快照从哪儿来、以及以什么节奏推送：本类直接读 PM8150B 的 sysfs 节点，只有在
// 三种情形下取值并推送 —— uevent 表示状态变了、60 秒心跳定时器到点、客户端显式
// 调用 update()。没有定时采样，也没有每秒一次的读取。取值的换算见 PowerSupply。
#pragma once

#include <aidl/android/hardware/health/BnHealth.h>
#include <aidl/android/hardware/health/HealthInfo.h>
#include <aidl/android/hardware/health/IHealthInfoCallback.h>
#include <android/binder_ibinder.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "PowerSupply.h"

namespace aidl::android::hardware::health {

class Health : public BnHealth {
  public:
    Health();
    ~Health() override;

    ndk::ScopedAStatus registerCallback(
            const std::shared_ptr<IHealthInfoCallback>& callback) override;
    ndk::ScopedAStatus unregisterCallback(
            const std::shared_ptr<IHealthInfoCallback>& callback) override;
    ndk::ScopedAStatus update() override;

    ndk::ScopedAStatus getHealthInfo(HealthInfo* out) override;
    ndk::ScopedAStatus getChargeCounterUah(int32_t* out) override;
    ndk::ScopedAStatus getCurrentNowMicroamps(int32_t* out) override;
    ndk::ScopedAStatus getCurrentAverageMicroamps(int32_t* out) override;
    ndk::ScopedAStatus getCapacity(int32_t* out) override;
    ndk::ScopedAStatus getEnergyCounterNwh(int64_t* out) override;
    ndk::ScopedAStatus getChargeStatus(BatteryStatus* out) override;
    ndk::ScopedAStatus getBatteryHealthData(BatteryHealthData* out) override;
    ndk::ScopedAStatus getChargingPolicy(BatteryChargingPolicy* out) override;
    ndk::ScopedAStatus setChargingPolicy(BatteryChargingPolicy in_value) override;
    ndk::ScopedAStatus getHingeInfo(std::vector<HingeInfo>* out) override;
    ndk::ScopedAStatus getStorageInfo(std::vector<StorageInfo>* out) override;
    ndk::ScopedAStatus getDiskStats(std::vector<DiskStats>* out) override;

    binder_status_t dump(int fd, const char** args, uint32_t num_args) override;

    // 采样一次并按需推送。force 为真时无论是否变化都推送，供 60 秒心跳与 update()
    // 事务使用；为假时只在状态位变化后推送，供 uevent 使用。返回 false 表示没有
    // 推送，或推送时没有死掉的回调。
    bool Poll(bool force);

  private:
    // 读一次 sysfs 得到一份快照。任何时刻都可以调用，节点缺失按缺省值处理。
    HealthInfo Snapshot() const;

    // 把一份快照发给全部回调。调用方须持有 mutex_；返回是否有死掉回调被清掉。
    bool Notify(const HealthInfo& info);

    // 回调宿主终止时由 binder 的死亡通知调用，清理已经死亡的回调条目。
    static void OnCallbackDied(void* cookie);
    // 非空 cookie 要求登记 onUnlinked，否则新版 libbinder 会退化成 abort。
    // cookie 是本对象的地址，由进程生命周期管理，这里无需释放。
    static void OnCallbackUnlinked(void* cookie);
    void RemoveDeadCallbacks();

    static bool StateChanged(const HealthInfo& before, const HealthInfo& after);

    PowerSupply power_supply_;
    AIBinder_DeathRecipient* death_recipient_;

    // binder 事务在 main.cpp 的轮询线程里派发，回调列表与上一次快照只被这条线程
    // 访问；锁仍然保留，理由是以后若改回线程池派发，这里不需要重写。
    std::mutex mutex_;
    std::vector<std::shared_ptr<IHealthInfoCallback>> callbacks_;
    HealthInfo last_info_{};
    bool has_last_ = false;
};

}  // namespace aidl::android::hardware::health
