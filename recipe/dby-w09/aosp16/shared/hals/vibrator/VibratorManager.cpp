// SPDX-License-Identifier: GPL-3.0-or-later
#include "VibratorManager.h"

#include <android-base/logging.h>

namespace aidl::android::hardware::vibrator {

ndk::ScopedAStatus VibratorManager::getCapabilities(int32_t* _aidl_return) {
    // 单路马达，没有同步触发与会话能力。
    *_aidl_return = 0;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus VibratorManager::getVibratorIds(std::vector<int32_t>* _aidl_return) {
    *_aidl_return = {kDefaultVibratorId};
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus VibratorManager::getVibrator(
        int32_t vibratorId, std::shared_ptr<IVibrator>* _aidl_return) {
    if (vibratorId != kDefaultVibratorId) {
        *_aidl_return = nullptr;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    *_aidl_return = mVibrator;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus VibratorManager::prepareSynced(
        const std::vector<int32_t>& vibratorIds) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus VibratorManager::triggerSynced(
        const std::shared_ptr<IVibratorCallback>& callback) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus VibratorManager::cancelSynced() {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus VibratorManager::startSession(
        const std::vector<int32_t>& vibratorIds, const VibrationSessionConfig& config,
        const std::shared_ptr<IVibratorCallback>& callback,
        std::shared_ptr<IVibrationSession>* _aidl_return) {
    *_aidl_return = nullptr;
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus VibratorManager::clearSessions() {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

}  // namespace aidl::android::hardware::vibrator
