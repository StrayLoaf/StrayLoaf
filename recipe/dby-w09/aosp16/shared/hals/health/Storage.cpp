// SPDX-License-Identifier: GPL-3.0-or-later
// UFS 的手动垃圾回收与 WriteBooster 排空。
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

// 两轮触发之间留给驱动的时间。manual_gc 的触发是异步的，连续写入没有意义。
constexpr int kStepSeconds = 2;
// WriteBooster 的可用缓冲写满时的值，单位是 10% 粒度；与驱动报满时的编码一致。
constexpr const char* kWriteBoosterFull = "0x0000000A";

// UFS 主机的 sysfs 路径。默认 fstab 里 userdata 条目带 sysfs_path，
// 形如 /sys/devices/platform/soc@0/1d84000.ufshc，由 libfstab 解析而不是
// 在本进程里拼设备名。没有这一项时返回空串。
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

// 与 AOSP 参考实现同一套时序：只要 manual_gc 要求回收或 WriteBooster 未排空，
// 就写 1 触发并等一轮；超时只结束等待，下一次调用继续。写成 0 收尾是驱动的
// 约定，停止手动回收。
Result RunGarbageCollect(const std::string& host, int64_t timeout_seconds) {
    const std::string gc_path = host + "/manual_gc";
    const std::string wb_path = host + "/attributes/wb_avail_buf";
    const bool has_wb = access(wb_path.c_str(), R_OK) == 0;

    ::android::base::Timer timer;
    Result result = Result::SUCCESS;
    while (true) {
        const std::string requirement = ReadOr(gc_path, "");
        const std::string wb_avail = has_wb ? ReadOr(wb_path, kWriteBoosterFull) : kWriteBoosterFull;

        // disabled 表示驱动不支持手动回收；off 与空串表示当下不需要回收。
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

}  // namespace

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
        // onFinish 是 oneway，发送失败只能在本地记一条；接口约定不让它影响回包。
        if (auto status = callback->onFinish(result); !status.isOk()) {
            LOG(WARNING) << "上报回收结果失败：" << status.getDescription();
        }
    }
    return ndk::ScopedAStatus::ok();
}

binder_status_t Storage::dump(int fd, const char** /* args */, uint32_t /* num_args */) {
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

}  // namespace aidl::android::hardware::health::storage
