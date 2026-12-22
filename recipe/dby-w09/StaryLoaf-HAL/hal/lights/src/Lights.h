// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aidl/android/hardware/light/BnLights.h>

#include <array>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace aidl::android::hardware::light {

struct LedDevice {
    std::string dir;
    int maxBrightness = 0;

    void write(std::string_view name, std::string_view value) const;
};

std::optional<LedDevice> findMulticolorLed();

class Lights final : public BnLights {
  public:
    Lights(LedDevice device, std::array<HwLightState, 3> initial);

    ndk::ScopedAStatus getLights(std::vector<HwLight>* out) override;
    ndk::ScopedAStatus setLightState(int32_t id, const HwLightState& state) override;

  private:
    static constexpr size_t kLightCount = 3;

    void applyLocked();

    const LedDevice mDevice;
    std::mutex mMutex;
    std::array<HwLightState, kLightCount> mStates;
};

}
