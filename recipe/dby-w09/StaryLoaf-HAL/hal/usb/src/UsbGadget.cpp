// SPDX-License-Identifier: GPL-3.0-or-later
#include "UsbGadget.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android-base/strings.h>
#include <android-base/unique_fd.h>

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <thread>

namespace aidl::android::hardware::usb::gadget {

namespace {

constexpr char kGadgetDir[] = "/config/usb_gadget/g1";
constexpr char kUdcClassDir[] = "/sys/class/udc";
constexpr char kFfsRoot[] = "/dev/usb-ffs";
constexpr char kVendorId[] = "0x18D1";
constexpr int kMaxFunctions = 4;
constexpr int64_t kDefaultTimeoutMs = 2000;
constexpr auto kPollInterval = std::chrono::milliseconds(50);
constexpr auto kDisconnectWait = std::chrono::milliseconds(100);
constexpr int kUdcWriteRetries = 20;
constexpr auto kUdcRetryInterval = std::chrono::milliseconds(60);
constexpr int kLinkRetries = 10;
constexpr auto kLinkRetryInterval = std::chrono::milliseconds(50);
constexpr int64_t kRestoreTimeoutMs = 1200;
constexpr char kFfsReadyProperty[] = "sys.usb.ffs.ready";
constexpr auto kFfsReadyPollInterval = std::chrono::milliseconds(10);
constexpr auto kMonitorInterval = std::chrono::milliseconds(100);

struct FunctionSpec {
    int64_t bit;
    const char* instance;
    const char* ffs_prefix;
    int endpoints;
};

constexpr FunctionSpec kFunctions[] = {
    {GadgetFunction::MTP, "ffs.mtp", "mtp", 3},
    {GadgetFunction::PTP, "ffs.ptp", "ptp", 3},
    {GadgetFunction::MIDI, "midi.gs5", nullptr, 0},
    {GadgetFunction::RNDIS, "rndis.gs4", nullptr, 0},
    {GadgetFunction::NCM, "ncm.gs6", nullptr, 0},
    {GadgetFunction::ACCESSORY, "accessory.gs2", nullptr, 0},
    {GadgetFunction::UVC, "uvc.gs7", nullptr, 0},
    {GadgetFunction::ADB, "ffs.adb", "adb", 2},
};

struct Combination {
    int64_t functions;
    const char* product;
    const char* configuration;
    bool os_descriptor;
};

constexpr Combination kCombinations[] = {
    {GadgetFunction::ADB, "0x4EE7", "adb", true},
    {GadgetFunction::MTP, "0x4EE1", "mtp", true},
    {GadgetFunction::MTP | GadgetFunction::ADB, "0x4EE2", "mtp_adb", true},
    {GadgetFunction::PTP, "0x4EE5", "ptp", true},
    {GadgetFunction::PTP | GadgetFunction::ADB, "0x4EE6", "ptp_adb", true},
    {GadgetFunction::MIDI, "0x4EE8", "midi", false},
    {GadgetFunction::MIDI | GadgetFunction::ADB, "0x4EE9", "midi_adb", true},
    {GadgetFunction::RNDIS, "0x4EE3", "rndis", false},
    {GadgetFunction::RNDIS | GadgetFunction::ADB, "0x4EE4", "rndis_adb", true},
    {GadgetFunction::NCM, "0x4EEB", "ncm", false},
    {GadgetFunction::NCM | GadgetFunction::ADB, "0x4EEC", "ncm_adb", true},
    {GadgetFunction::RNDIS | GadgetFunction::NCM, "0x4EEF", "rndis_ncm", false},
    {GadgetFunction::RNDIS | GadgetFunction::NCM | GadgetFunction::ADB, "0x4EF0",
     "rndis_ncm_adb", true},
    {GadgetFunction::ACCESSORY, "0x2D00", "accessory", false},
    {GadgetFunction::ACCESSORY | GadgetFunction::ADB, "0x2D01", "accessory_adb", true},
    {GadgetFunction::UVC, "0x4EED", "uvc", false},
    {GadgetFunction::UVC | GadgetFunction::ADB, "0x4EEE", "uvc_adb", true},
};

std::string gadgetPath(const std::string& relative) {
    return std::string(kGadgetDir) + "/" + relative;
}

bool writeConfigfs(const std::string& path, const std::string& value) {
    int saved = 0;
    bool ok = false;
    {
        ::android::base::unique_fd fd(
                TEMP_FAILURE_RETRY(open(path.c_str(), O_WRONLY | O_CLOEXEC)));
        if (fd.get() < 0) {
            saved = errno;
        } else {
            const ssize_t written =
                    TEMP_FAILURE_RETRY(write(fd.get(), value.data(), value.size()));
            if (written < 0) {
                saved = errno;
            } else if (static_cast<size_t>(written) != value.size()) {
                saved = EIO;
            } else {
                ok = true;
            }
        }
    }
    if (!ok) {
        errno = saved;
    }
    return ok;
}

bool writeFile(const std::string& path, const std::string& value) {
    if (writeConfigfs(path, value)) {
        return true;
    }
    const int error = errno;
    LOG(ERROR) << "写 " << path << " 失败: " << strerror(error) << "，值 " << value;
    errno = error;
    return false;
}

bool unlinkIfExists(const std::string& path) {
    if (unlink(path.c_str()) == 0 || errno == ENOENT) {
        return true;
    }
    PLOG(ERROR) << "删除 " << path << " 失败";
    return false;
}

bool linkFunction(const std::string& function, const std::string& link) {
    for (int attempt = 1; attempt <= kLinkRetries; ++attempt) {
        if (!unlinkIfExists(link)) {
            LOG(WARNING) << "清理 " << link << " 失败，继续尝试链接";
        }
        if (symlink(function.c_str(), link.c_str()) == 0) {
            return true;
        }
        const int error = errno;
        if (error != EPERM && error != EBUSY && error != EEXIST) {
            LOG(ERROR) << "链接 " << function << " 到 " << link << " 失败: " << strerror(error);
            return false;
        }
        if (attempt == kLinkRetries) {
            LOG(ERROR) << "链接 " << function << " 到 " << link << " 重试 " << kLinkRetries
                       << " 次仍未成功: " << strerror(error);
            return false;
        }
        std::this_thread::sleep_for(kLinkRetryInterval);
    }
    return false;
}

bool findUdc(std::string* name, std::chrono::steady_clock::duration budget) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (true) {
        std::error_code error;
        std::filesystem::directory_iterator entry(kUdcClassDir, error);
        if (error) {
            LOG(ERROR) << "枚举 " << kUdcClassDir << " 失败: " << error.message();
        } else {
            const std::filesystem::directory_iterator end;
            while (entry != end) {
                const std::string candidate = entry->path().filename().string();
                if (!candidate.empty() && candidate[0] != '.') {
                    *name = candidate;
                    return true;
                }
                entry.increment(error);
                if (error) {
                    LOG(ERROR) << "遍历 " << kUdcClassDir << " 失败: " << error.message();
                    break;
                }
            }
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(kPollInterval);
    }
}

bool endpointsOf(const FunctionSpec& spec) {
    for (int index = 1; index <= spec.endpoints; ++index) {
        const std::string path = std::string(kFfsRoot) + "/" + spec.ffs_prefix + "/ep" +
                                 std::to_string(index);
        if (access(path.c_str(), R_OK) != 0) {
            return false;
        }
    }
    return true;
}

bool functionsHaveFfs(int64_t functions) {
    for (const auto& spec : kFunctions) {
        if ((functions & spec.bit) != 0 && spec.endpoints > 0) {
            return true;
        }
    }
    return false;
}

bool endpointsReady(int64_t functions, std::chrono::steady_clock::time_point deadline) {
    while (true) {
        bool pending = false;
        for (const auto& spec : kFunctions) {
            if ((functions & spec.bit) == 0 || spec.endpoints == 0) {
                continue;
            }
            if (!endpointsOf(spec)) {
                pending = true;
                break;
            }
        }
        if (!pending) {
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(kPollInterval);
    }
}

bool waitFfsReady(std::chrono::steady_clock::time_point deadline) {
    while (!::android::base::GetBoolProperty(kFfsReadyProperty, false)) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(kFfsReadyPollInterval);
    }
    return true;
}

bool ffsDescriptorsReady(int64_t functions) {
    for (const auto& spec : kFunctions) {
        if ((functions & spec.bit) == 0 || spec.endpoints == 0) {
            continue;
        }
        if (!endpointsOf(spec)) {
            return false;
        }
        std::string ready;
        const std::string path =
                gadgetPath(std::string("functions/") + spec.instance + "/ready");
        if (!::android::base::ReadFileToString(path, &ready) ||
            ::android::base::Trim(ready) != "1") {
            return false;
        }
    }
    return true;
}

const Combination* findCombination(int64_t functions) {
    for (const auto& combination : kCombinations) {
        if (combination.functions == functions) {
            return &combination;
        }
    }
    return nullptr;
}

}

ndk::ScopedAStatus UsbGadget::setCurrentUsbFunctions(
    int64_t functions, const std::shared_ptr<IUsbGadgetCallback>& callback, int64_t timeoutMs,
    int64_t transactionId) {
    std::lock_guard<std::mutex> lock(mMutex);

    Status status = Status::SUCCESS;
    if (functions == GadgetFunction::NONE) {
        if (mFunctions == GadgetFunction::NONE && !mApplied) {
            LOG(INFO) << "gadget 已经是拆下状态";
        } else {
            status = tearDown();
            if (status == Status::SUCCESS) {
                mFunctions = GadgetFunction::NONE;
            }
        }
    } else if (functions == mFunctions && mApplied) {
        LOG(INFO) << "组合没有变化，跳过重新装配";
    } else {
        const int64_t previous = mFunctions;
        const bool previousApplied = mApplied;
        const auto totalBudget =
                std::chrono::milliseconds(timeoutMs > 0 ? timeoutMs : kDefaultTimeoutMs);
        const auto overallDeadline = std::chrono::steady_clock::now() + totalBudget;
        // 框架 timeoutMs 预算内预留旧组合恢复时段
        const auto restoreReserve = std::chrono::milliseconds(
                std::min<int64_t>(kRestoreTimeoutMs, totalBudget.count() / 2));
        status = applyFunctions(functions, overallDeadline - restoreReserve);
        if (status != Status::SUCCESS && previousApplied && previous != GadgetFunction::NONE) {
            LOG(WARNING) << "组合 0x" << std::hex << functions << " 装配失败，恢复组合 0x"
                         << previous;
            const Status restore = applyFunctions(previous, overallDeadline);
            if (restore == Status::SUCCESS) {
                LOG(WARNING) << "已恢复上一个组合，按成功回调以避免框架拆下 gadget";
                status = Status::SUCCESS;
            } else {
                LOG(ERROR) << "恢复上一个组合失败，USB 停在拆下状态";
            }
        }
    }

    if (callback != nullptr) {
        auto ret = callback->setCurrentUsbFunctionsCb(functions, status, transactionId);
        if (!ret.isOk()) {
            LOG(ERROR) << "setCurrentUsbFunctionsCb 失败: " << ret.getDescription();
        }
    }
    return ndk::ScopedAStatus::ok();
}

Status UsbGadget::applyFunctions(int64_t functions,
                                 std::chrono::steady_clock::time_point deadline) {
    const Combination* combination = findCombination(functions);
    if (combination == nullptr) {
        LOG(ERROR) << "不支持的组合 0x" << std::hex << functions;
        return Status::CONFIGURATION_NOT_SUPPORTED;
    }

    const bool hasAdb = (functions & GadgetFunction::ADB) != 0;

    Status status = tearDown();
    if (status != Status::SUCCESS) {
        return status;
    }

    if (!writeFile(gadgetPath("idVendor"), kVendorId)) {
        return Status::ERROR;
    }
    if (!writeFile(gadgetPath("idProduct"), combination->product)) {
        return Status::ERROR;
    }

    if (hasAdb && !waitFfsReady(deadline)) {
        LOG(ERROR) << "adbd 未在超时内写出 FunctionFS 描述符";
        return Status::ERROR;
    }

    int lane = 1;
    for (const auto& spec : kFunctions) {
        if ((functions & spec.bit) == 0) {
            continue;
        }
        const std::string function = gadgetPath(std::string("functions/") + spec.instance);
        const std::string link = gadgetPath("configs/b.1/f" + std::to_string(lane));
        if (!linkFunction(function, link)) {
            return Status::ERROR;
        }
        ++lane;
    }

    if (!writeFile(gadgetPath("configs/b.1/strings/0x409/configuration"),
                   combination->configuration)) {
        return Status::ERROR;
    }
    if (!writeFile(gadgetPath("os_desc/use"), combination->os_descriptor ? "1" : "0")) {
        return Status::ERROR;
    }

    if (functionsHaveFfs(functions) && !endpointsReady(functions, deadline)) {
        LOG(ERROR) << "端点未在超时内就位，放弃绑定";
        return Status::ERROR;
    }

    const auto now = std::chrono::steady_clock::now();
    const auto remaining =
            deadline > now ? deadline - now : std::chrono::steady_clock::duration::zero();
    if (!findUdc(&mUdc, remaining)) {
        LOG(ERROR) << "没有可用的 UDC，dwc3 尚未 probe";
        return Status::ERROR;
    }
    status = writeUdc(mUdc, deadline);
    if (status != Status::SUCCESS) {
        return status;
    }

    LOG(INFO) << "已绑定 " << combination->configuration << " 到 UDC " << mUdc;
    mFunctions = functions;
    mApplied = true;
    return Status::SUCCESS;
}

Status UsbGadget::tearDown() {
    if (!writeConfigfs(gadgetPath("UDC"), "none")) {
        LOG(INFO) << "gadget 本来就没有绑定 UDC";
    } else if (mApplied) {
        std::this_thread::sleep_for(kDisconnectWait);
    }

    for (const char* attribute : {"bDeviceClass", "bDeviceSubClass", "bDeviceProtocol"}) {
        if (!writeFile(gadgetPath(attribute), "0")) {
            return Status::ERROR;
        }
    }
    if (!writeFile(gadgetPath("os_desc/use"), "0")) {
        return Status::ERROR;
    }
    for (int lane = 1; lane <= kMaxFunctions; ++lane) {
        if (!unlinkIfExists(gadgetPath("configs/b.1/f" + std::to_string(lane)))) {
            return Status::ERROR;
        }
    }
    mApplied = false;
    return Status::SUCCESS;
}

Status UsbGadget::writeUdc(const std::string& value,
                           std::chrono::steady_clock::time_point deadline) {
    for (int attempt = 1; attempt <= kUdcWriteRetries; ++attempt) {
        if (writeConfigfs(gadgetPath("UDC"), value)) {
            return Status::SUCCESS;
        }
        // 内核控制器或 FunctionFS 尚未就绪期间返回 EBUSY/ENODEV
        const int error = errno;
        if (error != EBUSY && error != ENODEV) {
            LOG(ERROR) << "写 UDC " << value << " 失败: " << strerror(error);
            return Status::ERROR;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            LOG(ERROR) << "写 UDC " << value << " 到达超时预算: " << strerror(error);
            return Status::ERROR;
        }
        std::this_thread::sleep_for(kUdcRetryInterval);
    }
    LOG(ERROR) << "写 UDC " << value << " 重试 " << kUdcWriteRetries << " 次仍未成功";
    return Status::ERROR;
}

void UsbGadget::startMonitor() {
    std::thread([this]() { monitorLoop(); }).detach();
}

void UsbGadget::monitorLoop() {
    while (true) {
        std::this_thread::sleep_for(kMonitorInterval);
        // adbd 重启触发内核清空 UDC 绑定；try_to_lock 避开装配持锁时段
        std::unique_lock<std::mutex> lock(mMutex, std::try_to_lock);
        if (!lock.owns_lock()) {
            continue;
        }
        if (!mApplied || mUdc.empty() || !functionsHaveFfs(mFunctions)) {
            continue;
        }

        std::string bound;
        if (!::android::base::ReadFileToString(gadgetPath("UDC"), &bound)) {
            continue;
        }
        if (!::android::base::Trim(bound).empty()) {
            continue;
        }

        if (!ffsDescriptorsReady(mFunctions)) {
            continue;
        }
        const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(kDefaultTimeoutMs);
        if (writeUdc(mUdc, deadline) == Status::SUCCESS) {
            LOG(WARNING) << "FunctionFS 重新就绪，已恢复绑定 " << mUdc;
        } else {
            LOG(ERROR) << "FunctionFS 重新就绪后写回 UDC 失败";
        }
    }
}

ndk::ScopedAStatus UsbGadget::getCurrentUsbFunctions(
    const std::shared_ptr<IUsbGadgetCallback>& callback, int64_t transactionId) {
    if (callback == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    }

    int64_t functions = GadgetFunction::NONE;
    bool applied = false;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        functions = mFunctions;
        applied = mApplied;
    }
    const Status status = applied ? Status::FUNCTIONS_APPLIED : Status::FUNCTIONS_NOT_APPLIED;
    auto ret = callback->getCurrentUsbFunctionsCb(functions, status, transactionId);
    if (!ret.isOk()) {
        LOG(ERROR) << "getCurrentUsbFunctionsCb 失败: " << ret.getDescription();
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus UsbGadget::getUsbSpeed(const std::shared_ptr<IUsbGadgetCallback>& callback,
                                          int64_t transactionId) {
    UsbSpeed speed = UsbSpeed::UNKNOWN;
    std::string udc;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        udc = mUdc;
    }
    if (udc.empty()) {
        findUdc(&udc, std::chrono::milliseconds(0));
    }

    std::string value;
    if (!udc.empty() &&
        ::android::base::ReadFileToString("/sys/class/udc/" + udc + "/current_speed", &value)) {
        value = ::android::base::Trim(value);
        if (value == "low-speed") {
            speed = UsbSpeed::LOWSPEED;
        } else if (value == "full-speed") {
            speed = UsbSpeed::FULLSPEED;
        } else if (value == "high-speed") {
            speed = UsbSpeed::HIGHSPEED;
        } else if (value == "super-speed") {
            speed = UsbSpeed::SUPERSPEED;
        } else if (value == "super-speed-plus") {
            speed = UsbSpeed::SUPERSPEED_10Gb;
        }
        LOG(INFO) << "当前速率 " << value;
    } else {
        LOG(WARNING) << "读不到 UDC 的 current_speed";
    }

    if (callback != nullptr) {
        auto ret = callback->getUsbSpeedCb(speed, transactionId);
        if (!ret.isOk()) {
            LOG(ERROR) << "getUsbSpeedCb 失败: " << ret.getDescription();
        }
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus UsbGadget::reset(const std::shared_ptr<IUsbGadgetCallback>& callback,
                                    int64_t transactionId) {
    std::lock_guard<std::mutex> lock(mMutex);

    const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(kDefaultTimeoutMs);
    Status status = Status::SUCCESS;
    if (mApplied) {
        const std::string udc = mUdc;
        const bool hasAdb = (mFunctions & GadgetFunction::ADB) != 0;
        if (!writeConfigfs(gadgetPath("UDC"), "none")) {
            PLOG(ERROR) << "复位时拆下 gadget 失败";
            status = Status::ERROR;
        } else {
            std::this_thread::sleep_for(kDisconnectWait);
            if (hasAdb && !waitFfsReady(deadline)) {
                LOG(ERROR) << "复位时 adbd 未在超时内写出 FunctionFS 描述符";
                status = Status::ERROR;
            } else {
                status = writeUdc(udc, deadline);
            }
        }
    }

    if (callback != nullptr) {
        auto ret = callback->resetCb(status, transactionId);
        if (!ret.isOk()) {
            LOG(ERROR) << "resetCb 失败: " << ret.getDescription();
        }
    }
    return ndk::ScopedAStatus::ok();
}

}
