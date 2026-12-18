// SPDX-License-Identifier: GPL-3.0-or-later
// vendor 侧相机 provider 服务入口，注册为 ICameraProvider/internal/0。

#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <android/log.h>

#include "CameraProvider.h"

#include <cstdlib>
#include <string>

#define LOG_TAG "DbyCameraService"

int main() {
    constexpr int kThreadCount = 6;
    ABinderProcess_setThreadPoolMaxThreadCount(kThreadCount);
    ABinderProcess_startThreadPool();

    auto provider = ndk::SharedRefBase::make<dby::camera::CameraProvider>();
    if (provider == nullptr || provider->isInitFailed()) {
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG,
                            "camera provider init failed");
        return EXIT_FAILURE;
    }

    const std::string service_name =
        std::string(dby::camera::CameraProvider::descriptor) + "/internal/0";
    binder_exception_t ret =
        AServiceManager_addService(provider->asBinder().get(), service_name.c_str());
    if (ret != EX_NONE) {
        __android_log_print(ANDROID_LOG_FATAL, LOG_TAG,
                            "addService(%s) failed: %d", service_name.c_str(), ret);
        return EXIT_FAILURE;
    }
    __android_log_print(ANDROID_LOG_INFO, LOG_TAG, "registered %s", service_name.c_str());

    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;
}
