// SPDX-License-Identifier: GPL-3.0-or-later
// IHealth/default 的事务实现与回调维护。
#include "Health.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android/binder_ibinder.h>

#include <string>
#include <unistd.h>
#include <utility>

namespace aidl::android::hardware::health {

namespace {

// 单项读取的结果落到 AIDL 的两种失败上：驱动没有导出的属性报
// EX_UNSUPPORTED_OPERATION，节点存在但读失败报 STATUS_UNKNOWN。框架对前者
// 静默跳过，对后者记日志，两者不能混用。
ndk::ScopedAStatus FromReadStatus(ReadStatus status, const char* subject) {
    if (status == ReadStatus::kMissing) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    // kOk 走这一支时没有什么要返回的，调用方已经拿到读好的值。
    if (status == ReadStatus::kOk) return ndk::ScopedAStatus::ok();
    return ndk::ScopedAStatus::fromServiceSpecificErrorWithMessage(
            IHealth::STATUS_UNKNOWN, (std::string(subject) + " 读取失败").c_str());
}

}  // namespace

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

void Health::OnCallbackUnlinked(void* /* cookie */) {}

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
    // 只比较框架真正消费的状态位。电流、电压与温度每次都抖动，把它们算进变化
    // 会让每次 uevent 都推一份；它们随 60 秒心跳与 update() 一起送出。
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
        // oneway 事务的失败在客户端侧不可观察，宿主进程是否还在只能通过
        // isAlive 判断。每次推送都检查一遍，死掉的回调在本次推送时被清掉。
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
            // 同一份回调重复登记只需再送一份当前快照，列表里保留一份。
            callback->healthInfoChanged(info);
            return ndk::ScopedAStatus::ok();
        }
    }
    // 宿主进程终止时由死亡通知立即清理条目。AOSP 框架的 registerCallback 没有捕获
    // update() 抛出的 STATUS_CALLBACK_DIED，残留的死回调会让 BatteryService 启动失败。
    const binder_status_t link_status =
            AIBinder_linkToDeath(callback->asBinder().get(), death_recipient_, this);
    if (link_status != STATUS_OK) {
        return ndk::ScopedAStatus::fromServiceSpecificErrorWithMessage(
                IHealth::STATUS_UNKNOWN, "登记回调的死亡通知失败");
    }
    callbacks_.push_back(callback);
    // 登记当下就送一份快照：接口允许登记时不上报，但 BatteryService 在拿到第一
    // 份数据之前不更新状态，早送一份省掉一次 update() 往返。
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
    // uevent 只说明某个节点变了，先比较再推；心跳与显式 update() 无条件推送，
    // 把电流、电压与温度的当前值一并送出。state 的比较不看这三个量。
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

ndk::ScopedAStatus Health::getCurrentAverageMicroamps(int32_t* /* out */) {
    // 驱动只有瞬时电流，没有电流滑动平均。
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

ndk::ScopedAStatus Health::getBatteryHealthData(BatteryHealthData* /* out */) {
    // 驱动没有制造日期、首次使用日期、健康度与序列号四个节点，整组不支持。
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Health::getChargingPolicy(BatteryChargingPolicy* /* out */) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Health::setChargingPolicy(BatteryChargingPolicy /* in_value */) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Health::getHingeInfo(std::vector<HingeInfo>* out) {
    out->clear();
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Health::getStorageInfo(std::vector<StorageInfo>* out) {
    // UFS 的寿命估计由 vold 的 IdleMaint 直接读 health_descriptor，这里不重复上报。
    out->clear();
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Health::getDiskStats(std::vector<DiskStats>* out) {
    out->clear();
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

binder_status_t Health::dump(int fd, const char** /* args */, uint32_t /* num_args */) {
    const HealthInfo info = Snapshot();
    ::android::base::WriteStringToFd(info.toString() + "\n", fd);
    fsync(fd);
    return STATUS_OK;
}

}  // namespace aidl::android::hardware::health
