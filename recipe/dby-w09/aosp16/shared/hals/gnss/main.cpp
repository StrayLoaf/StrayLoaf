// SPDX-License-Identifier: GPL-3.0-or-later
// android.hardware.gnss.IGnss/default 的注册入口。
#include "Gnss.h"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include <string>

using aidl::android::hardware::gnss::dby::Gnss;

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(0);

    auto gnss = ndk::SharedRefBase::make<Gnss>();
    const std::string name = std::string(Gnss::descriptor) + "/default";
    binder_status_t status = AServiceManager_addService(gnss->asBinder().get(), name.c_str());
    if (status != STATUS_OK) {
        LOG(ERROR) << "注册 " << name << " 失败: " << status;
        return EXIT_FAILURE;
    }

    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;
}
