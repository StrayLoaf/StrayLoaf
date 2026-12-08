// SPDX-License-Identifier: GPL-3.0-or-later
// android.hardware.usb.gadget.IUsbGadget/default 的注册入口。
//
// 服务名与 VINTF 片段里的 fqname 一致；SELinux 的服务标签由平台策略提供
// （plat_service_contexts 把 android.hardware.usb.gadget.IUsbGadget/default
// 映射到 hal_usb_gadget_service），vendor 侧只登记可执行文件的类型。
//
// 框架在 VINTF 里看到这个实例后不再写 sys.usb.config，功能组合只经本服务下达；
// 服务注册失败时 UsbService 会在 waitForService() 上停住，因此注册结果用
// CHECK_EQ 校验。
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
    return EXIT_FAILURE;  // joinThreadPool 不返回
}
