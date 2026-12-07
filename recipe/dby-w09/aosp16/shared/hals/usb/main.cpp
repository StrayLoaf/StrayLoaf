// SPDX-License-Identifier: GPL-3.0-or-later
// android.hardware.usb.IUsb/default 的注册入口。
//
// 服务名与 VINTF 片段里的 fqname 一致；SELinux 的服务标签由平台策略提供
// （plat_service_contexts 把 android.hardware.usb.IUsb/default 映射到
// hal_usb_service），vendor 侧只登记可执行文件的类型。
#include "UsbPorts.h"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

using aidl::android::hardware::usb::UsbPorts;

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(0);

    auto ports = UsbPorts::create();
    const std::string name = "android.hardware.usb.IUsb/default";
    binder_status_t status = AServiceManager_addService(ports->asBinder().get(), name.c_str());
    CHECK_EQ(status, STATUS_OK) << "注册 " << name << " 失败";

    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;  // joinThreadPool 不返回
}
