// SPDX-License-Identifier: GPL-3.0-or-later
#include "Storage.h"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include <cstdlib>
#include <string>

using aidl::android::hardware::health::storage::IStorage;
using aidl::android::hardware::health::storage::Storage;

int main(int, char** argv) {
    android::base::InitLogging(argv, android::base::LogdLogger());

    ABinderProcess_setThreadPoolMaxThreadCount(0);

    auto storage = ndk::SharedRefBase::make<Storage>();
    const std::string instance = std::string(IStorage::descriptor) + "/default";
    if (AServiceManager_registerLazyService(storage->asBinder().get(), instance.c_str()) !=
        STATUS_OK) {
        LOG(FATAL) << "注册 " << instance << " 失败";
    }
    LOG(INFO) << "健康存储 HAL 已注册 " << instance;

    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;
}
