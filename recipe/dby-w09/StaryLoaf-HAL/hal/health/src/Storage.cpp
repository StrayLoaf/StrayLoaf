// SPDX-License-Identifier: GPL-3.0-or-later
#include "Storage.h"

#include <android-base/chrono_utils.h>
#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/strings.h>
#include <fstab/fstab.h>
#include <unistd.h>

#include <chrono>
#include <string>

using aidl::android::hardware::health::storage::IGarbageCollectCallback;
using aidl::android::hardware::health::storage::Result;

namespace aidl::android::hardware::health::storage {

namespace {

constexpr int kStepSeconds = 2;
constexpr const char* kWriteBoosterFull = "0x0000000A";

std::string FindUfsHost() {
    ::android::fs_mgr::Fstab fstab;
    if (!::android::fs_mgr::ReadDefaultFstab(&fstab)) {
        LOG(WARNING) << "读不到默认 fstab";
        return {};
    }
    for (const auto& entry : fstab) {
        if (!entry.sysfs_path.empty()) return entry.sysfs_path;
    }
    return {};
}

std::string ReadOr(const std::string& path, const std::string& fallback) {
    std::string value;
    if (!::android::base::ReadFileToString(path, &value)) {
        PLOG(WARNING) << "读取 " << path << " 失败";
        return fallback;
    }
    return ::android::base::Trim(value);
}

Result RunGarbageCollect(const std::string& host, int64_t timeout_seconds) {
    const std::string gc_path = host + "/manual_gc";
    const std::string wb_path = host + "/attributes/wb_avail_buf";
    const bool has_wb = access(wb_path.c_str(), R_OK) == 0;

    ::android::base::Timer timer;
    Result result = Result::SUCCESS;
    while (true) {
        const std::string requirement = ReadOr(gc_path, "");
        const std::string wb_avail = has_wb ? ReadOr(wb_path, kWriteBoosterFull) : kWriteBoosterFull;

        if (requirement == "disabled") break;
        if ((requirement.empty() || requirement == "off") && wb_avail == kWriteBoosterFull) break;

        if (!::android::base::WriteStringToFile("1", gc_path)) {
            PLOG(WARNING) << "触发 " << gc_path << " 失败";
            result = Result::IO_ERROR;
            break;
        }
        if (timer.duration() >= std::chrono::seconds(timeout_seconds)) {
            LOG(WARNING) << "手动回收超过 " << timeout_seconds << " 秒，停止等待";
            break;
        }
        sleep(kStepSeconds);
    }

    if (!::android::base::WriteStringToFile("0", gc_path)) {
        PLOG(WARNING) << "停止 " << gc_path << " 失败";
        result = Result::IO_ERROR;
    }
    return result;
}

}

ndk::ScopedAStatus Storage::garbageCollect(
        int64_t timeout_seconds, const std::shared_ptr<IGarbageCollectCallback>& callback) {
    const std::string host = FindUfsHost();
    Result result = Result::UNKNOWN_ERROR;
    if (host.empty()) {
        LOG(ERROR) << "fstab 里没有带 sysfs_path 的条目，无法定位 UFS 主机";
    } else {
        LOG(INFO) << "在 " << host << " 上执行手动回收，超时 " << timeout_seconds << " 秒";
        result = RunGarbageCollect(host, timeout_seconds);
    }

    if (callback != nullptr) {
        if (auto status = callback->onFinish(result); !status.isOk()) {
            LOG(WARNING) << "上报回收结果失败：" << status.getDescription();
        }
    }
    return ndk::ScopedAStatus::ok();
}

binder_status_t Storage::dump(int fd, const char**, uint32_t) {
    const std::string host = FindUfsHost();
    if (host.empty()) {
        ::android::base::WriteStringToFd("fstab 里没有带 sysfs_path 的条目\n", fd);
    } else {
        const std::string gc_path = host + "/manual_gc";
        const std::string wb_path = host + "/attributes/wb_avail_buf";
        ::android::base::WriteStringToFd(host + "\n", fd);
        ::android::base::WriteStringToFd(gc_path + ": " + ReadOr(gc_path, "读不到") + "\n", fd);
        ::android::base::WriteStringToFd(wb_path + ": " + ReadOr(wb_path, "读不到") + "\n", fd);
    }
    fsync(fd);
    return STATUS_OK;
}

}
