/*
 * sensors HAL 的入口。
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "Sensors.h"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include <string>

int main(int argc, char** argv) {
    /* 默认的 LOG 只写 stderr，而 init 把服务的 stderr 丢到 /dev/null。
     * 不指定 LogdLogger 时 InitLogging 装的仍是 stderr 记录器，LOG 一条也进不了 logcat。 */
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
