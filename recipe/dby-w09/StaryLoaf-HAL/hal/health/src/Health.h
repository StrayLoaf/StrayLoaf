// SPDX-License-Identifier: GPL-3.0-or-later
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

    bool Poll(bool force);

  private:
    HealthInfo Snapshot() const;

    bool Notify(const HealthInfo& info);

    static void OnCallbackDied(void* cookie);
    static void OnCallbackUnlinked(void* cookie);
    void RemoveDeadCallbacks();

    static bool StateChanged(const HealthInfo& before, const HealthInfo& after);

    PowerSupply power_supply_;
    AIBinder_DeathRecipient* death_recipient_;

    std::mutex mutex_;
    std::vector<std::shared_ptr<IHealthInfoCallback>> callbacks_;
    HealthInfo last_info_{};
    bool has_last_ = false;
};

}
