// SPDX-License-Identifier: GPL-3.0-or-later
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

}
