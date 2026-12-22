// SPDX-License-Identifier: GPL-3.0-or-later
#include "Lights.h"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include <array>
#include <utility>

using aidl::android::hardware::light::findMulticolorLed;
using aidl::android::hardware::light::HwLightState;
using aidl::android::hardware::light::Lights;

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(0);

    auto device = findMulticolorLed();
    if (!device) {
        LOG(FATAL) << "找不到含 red 与 green 的多色灯，确认 leds-qcom-lpg 已加载、"
                      "0022 补丁生效、/sys/class/leds 下有 multicolor:status";
    }

    auto lights = ndk::SharedRefBase::make<Lights>(std::move(*device),
                                                   std::array<HwLightState, 3>{});

    const std::string name = "android.hardware.light.ILights/default";
    binder_status_t status = AServiceManager_addService(lights->asBinder().get(), name.c_str());
    CHECK_EQ(status, STATUS_OK) << "注册 " << name << " 失败";

    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;
}
