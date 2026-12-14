// SPDX-License-Identifier: GPL-3.0-or-later
// android.hardware.light.ILights/default 的注册入口。
//
// 框架在 SystemServer 启动时获取这个服务，BatteryService 与 SystemUI 通过它控制
// 电池灯与通知灯。服务名与 VINTF 片段里的 fqname 一致，SELinux 的服务标签由平台
// 的 plat_service_contexts 提供（android.hardware.light.ILights/default 映射到
// hal_light_service），vendor 侧沿用平台提供的标签即可。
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

    // 灯不存在时服务无法完成任何操作，直接终止并在日志里写明排查方向，避免
    // SystemServer 获取到一个永远返回空状态的 ILights。
    auto device = findMulticolorLed();
    if (!device) {
        LOG(FATAL) << "找不到含 red 与 green 的多色灯，确认 leds-qcom-lpg 已加载、"
                      "0022 补丁生效、/sys/class/leds 下有 multicolor:status";
    }

    // 初值全零即三盏逻辑灯熄灭，与开机时 LED 的实际状态一致。
    auto lights = ndk::SharedRefBase::make<Lights>(std::move(*device),
                                                   std::array<HwLightState, 3>{});

    const std::string name = "android.hardware.light.ILights/default";
    binder_status_t status = AServiceManager_addService(lights->asBinder().get(), name.c_str());
    CHECK_EQ(status, STATUS_OK) << "注册 " << name << " 失败";

    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;  // joinThreadPool 不返回
}
