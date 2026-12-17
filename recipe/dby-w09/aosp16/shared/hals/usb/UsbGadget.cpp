// SPDX-License-Identifier: GPL-3.0-or-later
// android.hardware.usb.gadget.IUsbGadget/default 的实现。
//
// 框架把功能组合以位图交到这里，本实现负责 configfs 的全部操作：清空旧组合、
// 按组合链接函数、等待 FunctionFS 端点就位、写 UDC 完成绑定。函数目录与
// functionfs 挂载由 usb-gadget.rc 在 on fs 建立，本服务不创建它们。
//
// 与 init.usb.configfs.rc 的差别：该文件由属性触发器按固定组合写死链接与 UDC，
// 每加一种组合就要加一段动作；这里按 GadgetFunction 的位图即时计算，NCM、UVC、
// Accessory、MIDI 与 RNDIS 及其 ,adb 组合因此不需要各自的触发器。
//
// 装配失败时把上一个成功的组合装回去：gadget 停在拆下状态会让设备从主机侧消失，
// 而 adbd 的 ffs 描述符只在重新打开 ep0 时才写回，没有事件能把设备拉回总线。
//
// configfs 的写入统一经 writeConfigfs()：unique_fd 管理描述符，TEMP_FAILURE_RETRY
// 吸收信号中断，errno 在描述符关闭之后仍留给调用者。写 UDC 的 EBUSY 重试依赖这个
// 错误码，回调失败只记录日志，不改变本服务的返回状态。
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

// 以下路径与常量集中在这里，来源是 usb-gadget.rc 的目录创建动作与上游参考实现。
constexpr char kGadgetDir[] = "/config/usb_gadget/g1";
constexpr char kUdcClassDir[] = "/sys/class/udc";
constexpr char kFfsRoot[] = "/dev/usb-ffs";
// Google 的通用 VID，GSI 的 init.usb.configfs.rc 与 Pixel 的 gadget HAL 同值。
constexpr char kVendorId[] = "0x18D1";
// 配置里最多链接的函数数：现有组合最多是 RNDIS + NCM + ADB 三个函数，
// 清理时按这个上限删除 f1 至 f4；多余的一格写不到时返回 ENOENT。
constexpr int kMaxFunctions = 4;
// 框架在 UsbService 里给 setCurrentUsbFunctions 的预算是 2500 ms
// （SET_USB_FUNCTIONS_TIMEOUT_MS），内部留 500 ms 余量用于回调与拆装。
constexpr int64_t kDefaultTimeoutMs = 2000;
// 轮询端点与 UDC 的间隔，沿用 Pixel gadget HAL 的 50 ms。
constexpr auto kPollInterval = std::chrono::milliseconds(50);
// 拆下 gadget 与重新绑定之间留出的时间，让主机观察到断开。
constexpr auto kDisconnectWait = std::chrono::milliseconds(100);
// 写 UDC 的重试次数与间隔：解绑是异步完成的，紧接着的绑定偶尔得到 EBUSY。
// 20 次、每次 60 ms 合计 1200 ms，落在 2000 ms 的内部预算内。
constexpr int kUdcWriteRetries = 20;
constexpr auto kUdcRetryInterval = std::chrono::milliseconds(60);
// 拆绑之后 adbd 与 MtpServer 会短暂关闭 ep0，这段时间里链接 ffs 函数得到 EPERM。
// 10 次、每次 50 ms 覆盖 500 ms 的窗口，仍然失败就按错误处理。
constexpr int kLinkRetries = 10;
constexpr auto kLinkRetryInterval = std::chrono::milliseconds(50);
// 恢复上一个组合的等待预算。拆绑之后 adbd 需要重新关闭并打开 ep0，最多等一个
// BIND 超时周期（1 s）；整次调用仍在框架的 2500 ms 内，首次装配只使用减去这份预留
// 之后的时间。
constexpr int64_t kRestoreTimeoutMs = 1200;
// adbd 每次写出 FunctionFS 描述符后把 sys.usb.ffs.ready 置 1；gadget HAL 在拆绑前
// 清 0 再等待置 1，确保绑定 UDC 时拿到的是 adbd 新写入的描述符。
constexpr char kFfsReadyProperty[] = "sys.usb.ffs.ready";
constexpr auto kFfsReadyPollInterval = std::chrono::milliseconds(10);
// 监视 UDC 是否被 FunctionFS 用户态摘掉；周期只需覆盖主机重枚举的亚秒级重试。
constexpr auto kMonitorInterval = std::chrono::milliseconds(100);

// 一条函数实例的描述。ffs_prefix 非空的函数由用户态进程写描述符，端点文件出现
// 之后才能绑定 UDC；其余是内核函数，链接后立即可绑定。
struct FunctionSpec {
    int64_t bit;
    const char* instance;
    const char* ffs_prefix;
    int endpoints;
};

// 函数表与链接顺序取自 GSI 的 init.usb.configfs.rc 与 Pixel 的 gadget HAL：
// mtp/ptp、网络与媒体函数在前，adb 在后。链接顺序决定主机看到的接口顺序，
// 宿主侧的驱动绑定不受影响。
//
// AUDIO_SOURCE 位在 AIDL 中有定义，但 ACK 6.18 没有 f_audio_source 内核函数，
// 因此不进入函数表；包含该位的组合按 CONFIGURATION_NOT_SUPPORTED 拒绝。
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

// 每个组合对应的 VID/PID、配置字符串与 OS 描述符开关。PID 沿用 AOSP 设备树与
// Pixel HAL 的取值，Windows 的 MTP 与 ADB 驱动按这一组识别用途；MIDI、RNDIS、
// NCM、UVC 与 Accessory 本身不需要 OS 描述符，打开反而多出一段主机必须解析的
// BOS，只有带 ADB 的组合与 MTP/PTP 打开。RNDIS | NCM 这个双网络组合在 AOSP
// 中没有分配 PID，本机取 0x4EEF（不带 ADB）与 0x4EF0（带 ADB）。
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

// configfs 的唯一写入入口。返回值只表达成功与否，失败时 errno 原样保留：
// 描述符在局部作用域内关闭，随后再把调用时的 errno 写回，close 不会覆盖它。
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
                // configfs 的单次写入应当覆盖整个值，短写按内核拒绝处理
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

// 大多数属性只需要成败与日志；需要按错误码决策的调用点直接用 writeConfigfs。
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

// 链接函数实例。目标位置可能残留上一轮的链接：链接指向函数实例目录时，symlink 会把
// 它当成目标目录并试图在其内部创建，得到 EPERM。每次尝试前先清掉残留；拆绑之后
// adbd 与 MtpServer 会短暂关闭 ep0，这段窗口里同样得到 EPERM，按 50 ms 重试覆盖。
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

// 枚举 /sys/class/udc 读取唯一的控制器名。dwc3 的 probe 晚于本服务启动，调用点
// 因此都带等待预算，读取不到时一直等到超时。std::filesystem 全部带 error_code，
// 目录缺失或条目失效时返回错误码而不是抛出异常。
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

// 端点文件出现即说明描述符已经写入：FunctionFS 的 epN 由 ep0 上的描述符创建，
// 与 UDC 是否绑定无关，解绑后 adbd 与 MtpServer 会重新写入。
// 用 access() 而不是 stat()：SELinux 对 functionfs 只授了 read，stat 需要的
// getattr 没有给。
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

bool clearFfsReady() {
    if (!::android::base::SetProperty(kFfsReadyProperty, "0")) {
        LOG(ERROR) << "写属性 " << kFfsReadyProperty << " 为 0 失败";
        return false;
    }
    return true;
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

// FunctionFS 用户态重新写出描述符的判据。configfs 的 ready 属性在 ffs_closed 时
// 先置 0，在 ffs_ready 时置 1；只看端点文件存在可能与旧实例竞态。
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

}  // namespace

ndk::ScopedAStatus UsbGadget::setCurrentUsbFunctions(
    int64_t functions, const std::shared_ptr<IUsbGadgetCallback>& callback, int64_t timeoutMs,
    int64_t transactionId) {
    std::lock_guard<std::mutex> lock(mMutex);

    Status status = Status::SUCCESS;
    if (functions == GadgetFunction::NONE) {
        if (mFunctions == GadgetFunction::NONE && !mApplied) {
            // 开机阶段框架会先请求一次 NONE 再请求实际组合，重复拆解没有意义
            LOG(INFO) << "gadget 已经是拆下状态";
        } else {
            status = tearDown();
            if (status == Status::SUCCESS) {
                mFunctions = GadgetFunction::NONE;
            }
        }
    } else if (functions == mFunctions && mApplied) {
        // usbd 与框架在开机阶段各请求一次同一组合，重复拆装只让主机多看到一轮枚举
        LOG(INFO) << "组合没有变化，跳过重新装配";
    } else {
        // 装配失败时把上一个成功的组合装回去。否则 gadget 停在拆下状态，设备从主机侧
        // 消失，adbd 也无法自行恢复，只能重开 USB 调试或重启设备。
        const int64_t previous = mFunctions;
        const bool previousApplied = mApplied;
        const auto totalBudget =
                std::chrono::milliseconds(timeoutMs > 0 ? timeoutMs : kDefaultTimeoutMs);
        const auto overallDeadline = std::chrono::steady_clock::now() + totalBudget;
        const auto restoreReserve = std::chrono::milliseconds(
                std::min<int64_t>(kRestoreTimeoutMs, totalBudget.count() / 2));
        bool ffsReadyReset = false;
        status = applyFunctions(functions, overallDeadline - restoreReserve, &ffsReadyReset);
        if (status != Status::SUCCESS && previousApplied && previous != GadgetFunction::NONE) {
            LOG(WARNING) << "组合 0x" << std::hex << functions << " 装配失败，恢复组合 0x"
                         << previous;
            const Status restore = applyFunctions(previous, overallDeadline, &ffsReadyReset);
            if (restore == Status::SUCCESS) {
                // 恢复成功就按成功回调：框架收到错误会把组合设为 NONE，反过来拆掉刚
                // 恢复的绑定，设备又从主机侧消失。代价是框架记录的组合与实际不符。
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
                                 std::chrono::steady_clock::time_point deadline,
                                 bool* ffsReadyReset) {
    const Combination* combination = findCombination(functions);
    if (combination == nullptr) {
        LOG(ERROR) << "不支持的组合 0x" << std::hex << functions;
        return Status::CONFIGURATION_NOT_SUPPORTED;
    }

    const bool hasAdb = (functions & GadgetFunction::ADB) != 0;
    if (hasAdb && !*ffsReadyReset) {
        // 先清标志再拆绑：adbd 收到 DISABLE 后关闭旧连接并重新打开 ep0 写描述符，
        // 随后才会把标志置 1。若在它重开之前绑定 UDC，adbd 的 ffs_closed 会把
        // 刚绑定的 gadget 摘掉，主机侧因此再也看不到设备。
        if (!clearFfsReady()) {
            return Status::ERROR;
        }
        *ffsReadyReset = true;
    }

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

    // 等到 adbd 写出新描述符之后再链接 ffs.adb 并绑定 UDC，链接时也不会撞上旧
    // ffs 实例的关闭窗口。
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

    // 只有 ffs 函数需要等待描述符；其余内核函数可以直接绑定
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
    // 未绑定时写 "none" 会得到 EINVAL，这是正常状态，不按失败处理
    if (!writeConfigfs(gadgetPath("UDC"), "none")) {
        LOG(INFO) << "gadget 本来就没有绑定 UDC";
    } else if (mApplied) {
        // 解绑是异步的，留一段时间让主机感知断开，也避开紧接着的绑定
        std::this_thread::sleep_for(kDisconnectWait);
    }

    // MTP 与 PTP 按接口类描述，设备类保持 0；切换组合时复位，避免上一轮的值残留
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
        const int error = errno;
        // EBUSY 是解绑尚未完成；ENODEV 是控制器在复位，两者重试即可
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
    // 服务对象的生命周期等于进程；线程只在这个服务内驻留，不需要单独停止。
    std::thread([this]() { monitorLoop(); }).detach();
}

void UsbGadget::monitorLoop() {
    while (true) {
        std::this_thread::sleep_for(kMonitorInterval);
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

        // 休眠唤醒或主机复位时，dwc3 的 composite_disconnect 会触发 ffs 的
        // disable；adbd 关闭 ep0 后 ffs_closed 把整个 gadget 从 UDC 上摘下来。
        // 用户态重新写好描述符之后把 UDC 写回去，主机才能重新枚举。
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
        // 还没装配过时即时查询一次，构造函数里 dwc3 可能尚未 probe
        findUdc(&udc, std::chrono::milliseconds(0));
    }

    std::string value;
    if (!udc.empty() &&
        ::android::base::ReadFileToString("/sys/class/udc/" + udc + "/current_speed", &value)) {
        // libbase 的 Trim 返回新字符串，不再接受输出参数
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

    // 数据连接复位：拆下 gadget 再按原组合重新绑定，不改变功能组合
    const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(kDefaultTimeoutMs);
    Status status = Status::SUCCESS;
    if (mApplied) {
        const std::string udc = mUdc;
        const bool hasAdb = (mFunctions & GadgetFunction::ADB) != 0;
        if (hasAdb && !clearFfsReady()) {
            status = Status::ERROR;
        }
        if (status == Status::SUCCESS) {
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
    }

    if (callback != nullptr) {
        auto ret = callback->resetCb(status, transactionId);
        if (!ret.isOk()) {
            LOG(ERROR) << "resetCb 失败: " << ret.getDescription();
        }
    }
    return ndk::ScopedAStatus::ok();
}

}  // namespace aidl::android::hardware::usb::gadget
