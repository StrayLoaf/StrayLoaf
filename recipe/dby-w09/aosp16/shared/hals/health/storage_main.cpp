// SPDX-License-Identifier: GPL-3.0-or-later
// IStorage/default 的注册入口。这个服务是 lazy 的：需要回收的一方请求时由 init
// 拉起，闲置时退出；服务名与 VINTF 片段里的 fqname 一致。
#include "Storage.h"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include <cstdlib>
#include <string>

using aidl::android::hardware::health::storage::IStorage;
using aidl::android::hardware::health::storage::Storage;

// init 把服务的 stderr 重定向到 /dev/null，缺省记录器写出的日志因此看不见；
// InitLogging 装上 logd 记录器，LOG 才能进 logcat。argc 用不上。
int main(int /*argc*/, char** argv) {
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
    return EXIT_FAILURE;  // joinThreadPool 不返回
}
