// SPDX-License-Identifier: GPL-3.0-or-later
#include "Vibrator.h"
#include "VibratorManager.h"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

using aidl::android::hardware::vibrator::Vibrator;
using aidl::android::hardware::vibrator::VibratorManager;

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(0);

    auto vibrator = Vibrator::create();
    if (vibrator == nullptr) {
        LOG(FATAL) << "找不到 gpio-vibrator 的 input 节点，确认 gpio-vibrator 已加载、"
                      "gpio72 未被其他驱动占用、/dev/input/event* 存在";
    }

    const std::string vibratorName = "android.hardware.vibrator.IVibrator/default";
    binder_status_t status =
            AServiceManager_addService(vibrator->asBinder().get(), vibratorName.c_str());
    CHECK_EQ(status, STATUS_OK) << "注册 " << vibratorName << " 失败";

    auto manager = ndk::SharedRefBase::make<VibratorManager>(vibrator);
    const std::string managerName = "android.hardware.vibrator.IVibratorManager/default";
    status = AServiceManager_addService(manager->asBinder().get(), managerName.c_str());
    CHECK_EQ(status, STATUS_OK) << "注册 " << managerName << " 失败";

    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;
}
