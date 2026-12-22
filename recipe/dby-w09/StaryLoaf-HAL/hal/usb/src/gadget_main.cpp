// SPDX-License-Identifier: GPL-3.0-or-later
#include "UsbGadget.h"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

using aidl::android::hardware::usb::gadget::UsbGadget;

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(0);

    auto gadget = UsbGadget::create();
    const std::string name = "android.hardware.usb.gadget.IUsbGadget/default";
    binder_status_t status = AServiceManager_addService(gadget->asBinder().get(), name.c_str());
    CHECK_EQ(status, STATUS_OK) << "注册 " << name << " 失败";

    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;
}
