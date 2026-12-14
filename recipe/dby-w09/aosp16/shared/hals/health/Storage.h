// SPDX-License-Identifier: GPL-3.0-or-later
// android.hardware.health.storage.IStorage/default 的服务实现。
//
// 这个接口只有 garbageCollect 一个事务，作用域是 UFS 的 manual_gc 与
// WriteBooster。设备的 UFS 主机由 fstab 里 userdata 条目的 sysfs_path 定位，
// 与 vold 的 IdleMaint 用的是同一个属性；本进程只做「按驱动要求触发并等待」，
// 不猜测何时需要回收。
#pragma once

#include <aidl/android/hardware/health/storage/BnStorage.h>

#include <cstdint>
#include <memory>

namespace aidl::android::hardware::health::storage {

class Storage : public BnStorage {
  public:
    ndk::ScopedAStatus garbageCollect(
            int64_t timeout_seconds,
            const std::shared_ptr<IGarbageCollectCallback>& callback) override;

    binder_status_t dump(int fd, const char** args, uint32_t num_args) override;
};

}  // namespace aidl::android::hardware::health::storage
