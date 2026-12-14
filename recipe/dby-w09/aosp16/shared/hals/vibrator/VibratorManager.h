// SPDX-License-Identifier: GPL-3.0-or-later
// 单路马达的 vibrator manager。框架要求 IVibratorManager/default 存在，否则
// VibratorManagerService 获取不到任何控制器，IVibrator/default 也不会被使用。
// 本机只有一颗 ERM 马达，能力位为 0，同步与会话接口都返回不支持，框架按单路
// 路径直接调用 IVibrator.default 的 on()。
#pragma once

#include <aidl/android/hardware/vibrator/BnVibratorManager.h>

#include <memory>

#include "Vibrator.h"

namespace aidl::android::hardware::vibrator {

class VibratorManager : public BnVibratorManager {
  public:
    explicit VibratorManager(std::shared_ptr<Vibrator> vibrator)
        : mVibrator(std::move(vibrator)) {}

    ndk::ScopedAStatus getCapabilities(int32_t* _aidl_return) override;
    ndk::ScopedAStatus getVibratorIds(std::vector<int32_t>* _aidl_return) override;
    ndk::ScopedAStatus getVibrator(int32_t vibratorId,
                                   std::shared_ptr<IVibrator>* _aidl_return) override;
    ndk::ScopedAStatus prepareSynced(const std::vector<int32_t>& vibratorIds) override;
    ndk::ScopedAStatus triggerSynced(const std::shared_ptr<IVibratorCallback>& callback) override;
    ndk::ScopedAStatus cancelSynced() override;
    ndk::ScopedAStatus startSession(const std::vector<int32_t>& vibratorIds,
                                    const VibrationSessionConfig& config,
                                    const std::shared_ptr<IVibratorCallback>& callback,
                                    std::shared_ptr<IVibrationSession>* _aidl_return) override;
    ndk::ScopedAStatus clearSessions() override;

  private:
    static constexpr int32_t kDefaultVibratorId = 0;

    std::shared_ptr<Vibrator> mVibrator;
};

}  // namespace aidl::android::hardware::vibrator
