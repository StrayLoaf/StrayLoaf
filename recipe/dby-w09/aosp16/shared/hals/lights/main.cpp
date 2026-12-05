// SPDX-License-Identifier: GPL-3.0-or-later
// android.hardware.light.ILights/default 的注册入口。
//
// 框架在 SystemServer 启动时拿这个服务，BatteryService 与 SystemUI 通过它控制
// 电池灯与通知灯。服务名与 VINTF 片段里的 fqname 一致，SELinux 的服务标签由平台
// 的 plat_service_contexts 提供（android.hardware.light.ILights/default 映射到
// hal_light_service），vendor 侧不用重复登记。
#include "Lights.h"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

using aidl::android::hardware::light::Lights;

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(0);

    auto lights = Lights::create();
    CHECK(lights != nullptr) << "找不到多色通知灯，确认 leds-qcom-lpg 已加载、0022 补丁生效";

    const std::string name = "android.hardware.light.ILights/default";
    binder_status_t status = AServiceManager_addService(lights->asBinder().get(), name.c_str());
    CHECK_EQ(status, STATUS_OK) << "注册 " << name << " 失败";

    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;  // joinThreadPool 不返回
}
