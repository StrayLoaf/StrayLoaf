// SPDX-License-Identifier: GPL-3.0-or-later
#include "Health.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android/binder_ibinder.h>

#include <string>
#include <unistd.h>
#include <utility>

namespace aidl::android::hardware::health {

namespace {

ndk::ScopedAStatus FromReadStatus(ReadStatus status, const char* subject) {
    if (status == ReadStatus::kMissing) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    if (status == ReadStatus::kOk) return ndk::ScopedAStatus::ok();
    return ndk::ScopedAStatus::fromServiceSpecificErrorWithMessage(
            IHealth::STATUS_UNKNOWN, (std::string(subject) + " 读取失败").c_str());
}

}

Health::Health()
    : death_recipient_(AIBinder_DeathRecipient_new(&Health::OnCallbackDied)) {
    if (death_recipient_ == nullptr) {
        LOG(FATAL) << "创建回调死亡通知失败";
    }
    AIBinder_DeathRecipient_setOnUnlinked(death_recipient_, &Health::OnCallbackUnlinked);
}

Health::~Health() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& callback : callbacks_) {
        AIBinder_unlinkToDeath(callback->asBinder().get(), death_recipient_, this);
    }
    AIBinder_DeathRecipient_delete(death_recipient_);
}

void Health::OnCallbackDied(void* cookie) {
    static_cast<Health*>(cookie)->RemoveDeadCallbacks();
}

void Health::OnCallbackUnlinked(void*) {}

void Health::RemoveDeadCallbacks() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = callbacks_.begin(); it != callbacks_.end();) {
        if (!AIBinder_isAlive((*it)->asBinder().get())) {
            LOG(INFO) << "回调的宿主进程已终止，注销该回调";
            it = callbacks_.erase(it);
        } else {
            ++it;
        }
    }
}

bool Health::StateChanged(const HealthInfo& before, const HealthInfo& after) {
    return before.chargerAcOnline != after.chargerAcOnline ||
           before.chargerUsbOnline != after.chargerUsbOnline ||
           before.chargerWirelessOnline != after.chargerWirelessOnline ||
           before.chargerDockOnline != after.chargerDockOnline ||
           before.batteryPresent != after.batteryPresent ||
           before.batteryLevel != after.batteryLevel ||
           before.batteryStatus != after.batteryStatus ||
           before.batteryHealth != after.batteryHealth ||
           before.batteryCapacityLevel != after.batteryCapacityLevel;
}

HealthInfo Health::Snapshot() const {
    return power_supply_.Read();
}

bool Health::Notify(const HealthInfo& info) {
    bool removed = false;
    for (auto it = callbacks_.begin(); it != callbacks_.end();) {
        if (!AIBinder_isAlive((*it)->asBinder().get())) {
            LOG(INFO) << "回调的宿主进程已终止，注销该回调";
            it = callbacks_.erase(it);
            removed = true;
            continue;
        }
        (*it)->healthInfoChanged(info);
        ++it;
    }
    return removed;
}

ndk::ScopedAStatus Health::registerCallback(
        const std::shared_ptr<IHealthInfoCallback>& callback) {
    if (callback == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    }

    const HealthInfo info = Snapshot();
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& existing : callbacks_) {
        if (existing->asBinder() == callback->asBinder()) {
            callback->healthInfoChanged(info);
            return ndk::ScopedAStatus::ok();
        }
    }
    const binder_status_t link_status =
            AIBinder_linkToDeath(callback->asBinder().get(), death_recipient_, this);
    if (link_status != STATUS_OK) {
        return ndk::ScopedAStatus::fromServiceSpecificErrorWithMessage(
                IHealth::STATUS_UNKNOWN, "登记回调的死亡通知失败");
    }
    callbacks_.push_back(callback);
    callback->healthInfoChanged(info);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Health::unregisterCallback(
        const std::shared_ptr<IHealthInfoCallback>& callback) {
    if (callback == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    }

    std::lock_guard<std::mutex> lock(mutex_);
    bool removed = false;
    for (auto it = callbacks_.begin(); it != callbacks_.end();) {
        if ((*it)->asBinder() == callback->asBinder()) {
            const binder_status_t status = AIBinder_unlinkToDeath(
                    (*it)->asBinder().get(), death_recipient_, this);
            if (status != STATUS_OK && status != STATUS_DEAD_OBJECT) {
                LOG(WARNING) << "取消回调的死亡通知失败：" << status;
            }
            it = callbacks_.erase(it);
            removed = true;
        } else {
            ++it;
        }
    }
    if (!removed) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Health::update() {
    const HealthInfo info = Snapshot();
    std::lock_guard<std::mutex> lock(mutex_);
    const bool removed = Notify(info);
    last_info_ = info;
    has_last_ = true;
    if (removed) {
        LOG(INFO) << "update() 推送时清理了已终止的回调宿主";
    }
    return ndk::ScopedAStatus::ok();
}

bool Health::Poll(bool force) {
    const HealthInfo info = Snapshot();
    std::lock_guard<std::mutex> lock(mutex_);
    if (!force && has_last_ && !StateChanged(last_info_, info)) {
        last_info_ = info;
        return false;
    }
    const bool removed = Notify(info);
    last_info_ = info;
    has_last_ = true;
    return removed;
}

ndk::ScopedAStatus Health::getHealthInfo(HealthInfo* out) {
    *out = Snapshot();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Health::getChargeCounterUah(int32_t* out) {
    const ReadStatus status = power_supply_.ChargeCounterUah(out);
    return FromReadStatus(status, "charge_now");
}

ndk::ScopedAStatus Health::getCurrentNowMicroamps(int32_t* out) {
    const ReadStatus status = power_supply_.CurrentNowMicroamps(out);
    return FromReadStatus(status, "current_now");
}

ndk::ScopedAStatus Health::getCurrentAverageMicroamps(int32_t*) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Health::getCapacity(int32_t* out) {
    const ReadStatus status = power_supply_.Capacity(out);
    return FromReadStatus(status, "capacity");
}

ndk::ScopedAStatus Health::getEnergyCounterNwh(int64_t* out) {
    const ReadStatus status = power_supply_.EnergyCounterNwh(out);
    return FromReadStatus(status, "energy_now");
}

ndk::ScopedAStatus Health::getChargeStatus(BatteryStatus* out) {
    const ReadStatus status = power_supply_.ChargeStatus(out);
    return FromReadStatus(status, "status");
}

ndk::ScopedAStatus Health::getBatteryHealthData(BatteryHealthData*) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Health::getChargingPolicy(BatteryChargingPolicy*) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Health::setChargingPolicy(BatteryChargingPolicy) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Health::getHingeInfo(std::vector<HingeInfo>* out) {
    out->clear();
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Health::getStorageInfo(std::vector<StorageInfo>* out) {
    out->clear();
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Health::getDiskStats(std::vector<DiskStats>* out) {
    out->clear();
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

binder_status_t Health::dump(int fd, const char**, uint32_t) {
    const HealthInfo info = Snapshot();
    ::android::base::WriteStringToFd(info.toString() + "\n", fd);
    fsync(fd);
    return STATUS_OK;
}

}
