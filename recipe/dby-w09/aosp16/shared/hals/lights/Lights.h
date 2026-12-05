// SPDX-License-Identifier: GPL-3.0-or-later
// 多色通知灯的 lights HAL 实现。
//
// 硬件是 PM8150L 的三路 LPG，板级设备树只启用红、绿两颗，由 leds-qcom-lpg 注册成
// /sys/class/leds/multicolor:status 这一颗多色灯。框架的 lights AIDL 以逻辑灯为单位
// （电池、通知、注意），逻辑灯与物理灯是多对一，因此这里维护三份请求并按优先级合成，
// 每次变化只写一次 sysfs。
#pragma once

#include <aidl/android/hardware/light/BnLights.h>

#include <mutex>
#include <string>
#include <vector>

namespace aidl::android::hardware::light {

class Lights : public BnLights {
  public:
    // 扫描 /sys/class/leds 找多色灯并读回 max_brightness。找不到时返回空指针，
    // 由 main 决定终止，避免服务起来后所有写入都失败却没人发现。
    static std::shared_ptr<Lights> create();

    ndk::ScopedAStatus getLights(std::vector<HwLight>* _aidl_return) override;
    ndk::ScopedAStatus setLightState(int32_t id, const HwLightState& state) override;

    // 公开只因为 ndk::SharedRefBase::make<>() 要在自己的上下文里构造；外部入口
    // 仍是 create()，由它先扫描硬件再决定是否建对象。
    Lights(std::string led_dir, int max_brightness);

  private:
    // 索引即 id：0 电池、1 通知、2 注意。顺序也决定了 getLights 的枚举结果。
    static constexpr int kLightCount = 3;

    // 调用方持有 mMutex。按通知、注意、电池的优先级合成最终状态并写 sysfs。
    void applyLocked();
    void writeAttr(const char* name, const std::string& value) const;

    const std::string mLedDir;
    const int mMaxBrightness;
    std::mutex mMutex;
    HwLightState mStates[kLightCount];
};

}  // namespace aidl::android::hardware::light
