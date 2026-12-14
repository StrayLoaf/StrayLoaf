// SPDX-License-Identifier: GPL-3.0-or-later
// android.hardware.vibrator 的注册入口：IVibrator/default 与
// IVibratorManager/default 共用同一颗马达实例，避免两个进程内对象各自持有
// /dev/input/event* 的 fd 而互相覆盖效果。
//
// 服务名的 SELinux 标签由平台 plat_service_contexts 提供
// （android.hardware.vibrator.IVibrator/default 与 IVibratorManager/default 都映射到
// hal_vibrator_service），vendor 侧沿用平台提供的标签即可。
#include "Vibrator.h"
#include "VibratorManager.h"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

using aidl::android::hardware::vibrator::Vibrator;
using aidl::android::hardware::vibrator::VibratorManager;

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(0);

    // 没有 input 节点时服务无法完成任何操作，直接终止并在日志里写明排查方向，
    // 避免框架获取到一个永远报错的 IVibrator。
    auto vibrator = Vibrator::create();
    if (vibrator == nullptr) {
        LOG(FATAL) << "找不到 gpio-vibrator 的 input 节点，确认 gpio-vibrator 已加载、"
                      "gpio72 未被其他驱动占用、/dev/input/event* 存在";
    }

    const std::string vibratorName = "android.hardware.vibrator.IVibrator/default";
    binder_status_t status =
            AServiceManager_addService(vibrator->asBinder().get(), vibratorName.c_str());
    CHECK_EQ(status, STATUS_OK) << "注册 " << vibratorName << " 失败";

    auto manager = ndk::SharedRefBase::make<VibratorManager>(vibrator);
    const std::string managerName = "android.hardware.vibrator.IVibratorManager/default";
    status = AServiceManager_addService(manager->asBinder().get(), managerName.c_str());
    CHECK_EQ(status, STATUS_OK) << "注册 " << managerName << " 失败";

    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;  // joinThreadPool 不返回
}
