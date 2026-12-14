// SPDX-License-Identifier: GPL-3.0-or-later
// 多色通知灯的 lights HAL（android.hardware.light.ILights/default）。
//
// 硬件是 PM8150L 的三路 LPG，板级设备树只启用红、绿两颗，由 leds-qcom-lpg 注册成
// /sys/class/leds/multicolor:status 这一颗多色灯。框架的 lights AIDL 以逻辑灯为单位
// （电池、通知、注意），逻辑灯与物理灯是多对一，因此这里维护三份请求，按优先级合成
// 后一次写入 sysfs。
#pragma once

#include <aidl/android/hardware/light/BnLights.h>

#include <array>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace aidl::android::hardware::light {

// 一颗 sysfs 多色灯。属性都在 /sys/class/leds/<名字>/ 下，写入失败只记日志：
// 灯是尽力而为的设备，某次写入失败由下一次状态变化重写全部属性即可。
struct LedDevice {
    std::string dir;
    int maxBrightness = 0;

    // 写入一项属性。失败只记日志，服务的返回状态不受影响。
    void write(std::string_view name, std::string_view value) const;
};

// 按 multi_index 查找红绿两路都在的多色灯。优先 multicolor:status，其次 rgb:status，
// 后者是设备树换成 LED_COLOR_ID_RGB 时驱动给出的名字。找不到时返回 std::nullopt，
// 由调用方决定是否终止。
std::optional<LedDevice> findMulticolorLed();

class Lights final : public BnLights {
  public:
    // 公开只因 ndk::SharedRefBase::make<>() 要在自己的上下文里构造，外部入口是工厂
    // 函数 findMulticolorLed() 与本构造函数。
    Lights(LedDevice device, std::array<HwLightState, 3> initial);

    ndk::ScopedAStatus getLights(std::vector<HwLight>* out) override;
    ndk::ScopedAStatus setLightState(int32_t id, const HwLightState& state) override;

  private:
    // 索引即 id：0 电池、1 通知、2 注意，与 getLights 的枚举顺序一致。
    static constexpr size_t kLightCount = 3;

    // 调用方持有 mMutex。按固定优先级合成最终颜色并写入 sysfs。
    void applyLocked();

    const LedDevice mDevice;
    std::mutex mMutex;
    std::array<HwLightState, kLightCount> mStates;
};

}  // namespace aidl::android::hardware::light
