/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "Sensors.h"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include <string>

int main(int, char** argv) {
    android::base::InitLogging(argv, android::base::LogdLogger());

    ABinderProcess_setThreadPoolMaxThreadCount(0);

    auto sensors = aidl::android::hardware::sensors::Sensors::Create();
    if (sensors == nullptr) {
        LOG(ERROR) << "sensors HAL 初始化失败";
        return EXIT_FAILURE;
    }

    const std::string name =
            std::string(aidl::android::hardware::sensors::Sensors::descriptor) + "/default";
    binder_status_t status = AServiceManager_addService(sensors->asBinder().get(), name.c_str());
    if (status != STATUS_OK) {
        LOG(ERROR) << "注册 " << name << " 失败：" << status;
        return EXIT_FAILURE;
    }

    LOG(INFO) << "sensors HAL 已注册 " << name;
    ABinderProcess_joinThreadPool();

    return EXIT_FAILURE;
}
