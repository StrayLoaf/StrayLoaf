// SPDX-License-Identifier: GPL-3.0-or-later
#include "VibratorManager.h"

#include <android-base/logging.h>

#include <string_view>

namespace aidl::android::hardware::vibrator {
namespace {

// 与管理器的单路模型不符的入口统一调用本函数：先记日志再给出精确的状态码，避免框架
// 只看到异常码而日志里没有任何线索。
ndk::ScopedAStatus unsupported(std::string_view feature) {
    LOG(ERROR) << "本机单路马达不支持 " << feature << "，返回 EX_UNSUPPORTED_OPERATION";
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

}  // namespace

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
        LOG(ERROR) << "getVibrator() 收到未知的 id " << vibratorId;
        *_aidl_return = nullptr;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    *_aidl_return = mVibrator;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus VibratorManager::prepareSynced(const std::vector<int32_t>&) {
    return unsupported("同步准备");
}

ndk::ScopedAStatus VibratorManager::triggerSynced(
        const std::shared_ptr<IVibratorCallback>&) {
    return unsupported("同步触发");
}

ndk::ScopedAStatus VibratorManager::cancelSynced() {
    return unsupported("同步触发");
}

ndk::ScopedAStatus VibratorManager::startSession(
        const std::vector<int32_t>&, const VibrationSessionConfig&,
        const std::shared_ptr<IVibratorCallback>&,
        std::shared_ptr<IVibrationSession>* _aidl_return) {
    LOG(ERROR) << "本机单路马达不支持振动会话，返回空会话与 EX_UNSUPPORTED_OPERATION";
    *_aidl_return = nullptr;
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus VibratorManager::clearSessions() {
    return unsupported("振动会话");
}

}  // namespace aidl::android::hardware::vibrator
