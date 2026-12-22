// SPDX-License-Identifier: GPL-3.0-or-later
#include "Thermal.h"

#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <android/log.h>

#include <cstdlib>
#include <string>

using aidl::android::hardware::thermal::IThermal;
using aidl::android::hardware::thermal::impl::strayloaf::Thermal;

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(0);

    auto thermal = ndk::SharedRefBase::make<Thermal>();
    const std::string instance = std::string(IThermal::descriptor) + "/default";
    const binder_status_t status =
            AServiceManager_addService(thermal->asBinder().get(), instance.c_str());
    if (status != STATUS_OK) {
        __android_log_print(ANDROID_LOG_FATAL, "thermal_strayloaf", "register %s failed: %d",
                            instance.c_str(), status);
        return EXIT_FAILURE;
    }
    __android_log_print(ANDROID_LOG_INFO, "thermal_strayloaf", "thermal HAL registered %s",
                        instance.c_str());

    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;
}
