// SPDX-License-Identifier: GPL-3.0-or-later
#include "Vibrator.h"

#include <android-base/logging.h>

#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>

namespace aidl::android::hardware::vibrator {
namespace {

// 本文件处在 aidl::android 里面，不加限定的 android::base 会先解析到 aidl::android，
// 因此 libbase 的调用都加全局限定 ::android::base。

// perform() 的时长定为 100 ms。AIDL 只要求返回本实现实际使用的毫秒数，框架按返回值
// 计时，硬件本身没有时长概念；该取值与 AOSP 参考实现 aidl/default/Vibrator.cpp 一致。
constexpr int kEffectMillis = 100;

// 驱动的 input 设备名，取自 gpio-vibra.c 的 dev_name。event 节点的编号随 probe 顺序
// 变化，只能按名字匹配。
constexpr char kDeviceName[] = "gpio-vibrator";

// EVIOCGBIT 的结果是位图。EV_MAX 为 0x1f、FF_MAX 为 0x7f（linux/input-event-codes.h），
// 16 字节覆盖两者；尾部未用的位由内核保持为零。
constexpr size_t kBitBytes = (FF_MAX / 8) + 1;

template <size_t N>
bool hasBit(const std::array<uint8_t, N>& bits, int bit) {
    const auto index = static_cast<size_t>(bit);
    return index / 8 < N && (bits[index / 8] & (1U << (index % 8))) != 0;
}

// 能力缺失的入口统一调用本函数：先记日志再给出精确的状态码，避免框架只看到异常码
// 而日志里没有任何线索。
ndk::ScopedAStatus unsupported(std::string_view feature) {
    LOG(ERROR) << "本机马达不支持 " << feature << "，返回 EX_UNSUPPORTED_OPERATION";
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

// 按设备名查找 event 节点。名称来自驱动的 input 设备名（gpio-vibra.c 中固定为
// "gpio-vibrator"），节点编号随 probe 顺序变化，不能固定。读 /dev/input 而不读
// /sys/class/input，省去 sysfs 的读取许可；EVIOCGNAME 就是同一份名字。
::android::base::unique_fd openVibrator() {
    DIR* dir = opendir("/dev/input");
    if (dir == nullptr) {
        PLOG(ERROR) << "打不开 /dev/input";
        return {};
    }

    ::android::base::unique_fd found;
    while (const dirent* entry = readdir(dir)) {
        if (std::strncmp(entry->d_name, "event", 5) != 0) continue;

        const std::string path = std::string("/dev/input/") + entry->d_name;
        ::android::base::unique_fd fd(open(path.c_str(), O_RDWR | O_CLOEXEC));
        if (!fd.ok()) continue;

        char name[256] = {};
        if (ioctl(fd.get(), EVIOCGNAME(sizeof(name) - 1), name) < 0 ||
            std::strcmp(name, kDeviceName) != 0) {
            continue;
        }

        std::array<uint8_t, kBitBytes> evBits = {};
        std::array<uint8_t, kBitBytes> ffBits = {};
        if (ioctl(fd.get(), EVIOCGBIT(0, sizeof(evBits)), evBits.data()) < 0) {
            PLOG(ERROR) << path << " 读不到事件位图";
            continue;
        }
        if (!hasBit(evBits, EV_FF)) {
            LOG(ERROR) << path << " 没有 EV_FF";
            continue;
        }
        if (ioctl(fd.get(), EVIOCGBIT(EV_FF, sizeof(ffBits)), ffBits.data()) < 0) {
            PLOG(ERROR) << path << " 读不到力反馈位图";
            continue;
        }
        if (!hasBit(ffBits, FF_RUMBLE)) {
            LOG(ERROR) << path << " 没有 FF_RUMBLE";
            continue;
        }

        LOG(INFO) << "马达 " << path;
        found = std::move(fd);
        break;
    }
    closedir(dir);

    if (!found.ok()) LOG(ERROR) << "在 /dev/input 下找不到 " << kDeviceName;
    return found;
}

}  // namespace

Vibrator::Vibrator(::android::base::unique_fd fd) : mFd(std::move(fd)) {
    mWorker = std::thread([this] { run(); });
}

Vibrator::~Vibrator() {
    {
        std::lock_guard lock(mMutex);
        mExiting = true;
    }
    mCond.notify_all();
    if (mWorker.joinable()) mWorker.join();
    // mFd 由 unique_fd 关闭，手工 close 会与它的析构重复关闭同一个编号。
}

std::shared_ptr<Vibrator> Vibrator::create() {
    ::android::base::unique_fd fd = openVibrator();
    if (!fd.ok()) return nullptr;
    // SharedRefBase 把 operator new 设成私有，只能用它的 make<>() 构造对象。
    return ndk::SharedRefBase::make<Vibrator>(std::move(fd));
}

void Vibrator::playLocked(int timeoutMs) {
    // 上一轮的效果尚未擦除时先收尾，避免 id 泄漏。
    if (mEffectId >= 0) stopLocked();

    // ERM 马达只有通断，strong_magnitude 取最大值；gpio_vibrator_play_effect() 在
    // strong 为零时才考虑 weak，两个都为零即断电。replay.length 交给内核的
    // ff-memless 定时器，用户态另有一个同样时长的等待。
    struct ff_effect effect = {};
    effect.type = FF_RUMBLE;
    effect.id = -1;
    effect.replay.length = timeoutMs;
    effect.replay.delay = 0;
    effect.u.rumble.strong_magnitude = 0xffff;
    effect.u.rumble.weak_magnitude = 0;
    if (ioctl(mFd.get(), EVIOCSFF, &effect) < 0) {
        LOG(ERROR) << "EVIOCSFF 失败：" << std::strerror(errno);
        return;
    }
    mEffectId = effect.id;

    struct input_event event = {};
    event.type = EV_FF;
    event.code = mEffectId;
    event.value = 1;
    if (write(mFd.get(), &event, sizeof(event)) != static_cast<ssize_t>(sizeof(event))) {
        LOG(ERROR) << "播放效果失败：" << std::strerror(errno);
    }
}

void Vibrator::stopLocked() {
    if (mEffectId < 0) return;

    struct input_event event = {};
    event.type = EV_FF;
    event.code = mEffectId;
    event.value = 0;
    if (write(mFd.get(), &event, sizeof(event)) != static_cast<ssize_t>(sizeof(event))) {
        LOG(ERROR) << "停止效果失败：" << std::strerror(errno);
    }
    if (ioctl(mFd.get(), EVIOCRMFF, mEffectId) < 0) {
        LOG(ERROR) << "EVIOCRMFF 失败：" << std::strerror(errno);
    }
    mEffectId = -1;
}

void Vibrator::startLocked(int timeoutMs,
                           const std::shared_ptr<IVibratorCallback>& callback) {
    // 新一轮请求覆盖上一轮。先停止硬件，后台线程看到 generation 变化会放弃旧回调。
    ++mGeneration;
    stopLocked();
    mRequest.timeout_ms = timeoutMs;
    mRequest.generation = mGeneration;
    mRequest.callback = callback;
    mPending = true;
    mCond.notify_all();
}

void Vibrator::run() {
    std::unique_lock lock(mMutex);
    while (true) {
        mCond.wait(lock, [this] { return mExiting || mPending; });
        if (mExiting) {
            stopLocked();
            return;
        }
        const Request request = std::move(mRequest);
        mPending = false;

        playLocked(request.timeout_ms);
        // generation 只标识请求：等待期间被 off() 或新的 on() 递增后，本线程只放弃
        // 回调与后续的硬件操作，硬件已由撤销方在锁内停止。若 wait_for 已正常到时
        // 并解锁，回调不再受 generation 约束，与 AIDL 对 off() 期间回调的约定一致。
        const bool cancelled = mCond.wait_for(
                lock, std::chrono::milliseconds(request.timeout_ms), [this, &request] {
                    return mExiting || mGeneration != request.generation;
                });
        if (mExiting) {
            stopLocked();
            return;
        }
        if (cancelled) continue;

        // 正常到时：内核的 memless 定时器已经断电，这里再补一次停止并擦除效果。
        stopLocked();
        lock.unlock();
        if (request.callback != nullptr) {
            ndk::ScopedAStatus status = request.callback->onComplete();
            if (!status.isOk()) LOG(ERROR) << "回调 onComplete 失败";
        }
        lock.lock();
    }
}

ndk::ScopedAStatus Vibrator::getCapabilities(int32_t* _aidl_return) {
    // 通断控制，不声明振幅、外部控制、组合效果与频率控制。
    *_aidl_return = 0;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::off() {
    // 递增 generation 让后台线程的 wait_for 立刻醒来并放弃旧回调；mPending 清零
    // 顺带丢弃尚未开始的请求。若后台线程已越过 wait_for 正在调用 onComplete，
    // 本函数无法撤销那次调用，框架按 AIDL 约定自行处理迟到的回调。
    std::lock_guard lock(mMutex);
    ++mGeneration;
    mPending = false;
    mRequest.callback = nullptr;
    stopLocked();
    mCond.notify_all();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::on(int32_t timeoutMs,
                                const std::shared_ptr<IVibratorCallback>& callback) {
    if (timeoutMs <= 0) {
        LOG(ERROR) << "on() 的 timeoutMs 不是正数：" << timeoutMs;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    std::lock_guard lock(mMutex);
    startLocked(timeoutMs, callback);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::perform(Effect effect, EffectStrength strength,
                                     const std::shared_ptr<IVibratorCallback>& callback,
                                     int32_t* _aidl_return) {
    if (effect != Effect::CLICK && effect != Effect::TICK) {
        LOG(ERROR) << "perform() 收到不支持的效果：" << static_cast<int32_t>(effect);
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    if (strength != EffectStrength::LIGHT && strength != EffectStrength::MEDIUM &&
        strength != EffectStrength::STRONG) {
        LOG(ERROR) << "perform() 收到不支持的强度：" << static_cast<int32_t>(strength);
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    std::lock_guard lock(mMutex);
    startLocked(kEffectMillis, callback);
    *_aidl_return = kEffectMillis;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::performVendorEffect(
        const VendorEffect&, const std::shared_ptr<IVibratorCallback>&) {
    return unsupported("厂商自定义效果");
}

ndk::ScopedAStatus Vibrator::getSupportedEffects(std::vector<Effect>* _aidl_return) {
    *_aidl_return = {Effect::CLICK, Effect::TICK};
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::setAmplitude(float) {
    return unsupported("振幅控制");
}

ndk::ScopedAStatus Vibrator::setExternalControl(bool) {
    return unsupported("外部控制");
}

ndk::ScopedAStatus Vibrator::getCompositionDelayMax(int32_t* maxDelayMs) {
    *maxDelayMs = 0;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getCompositionSizeMax(int32_t* maxSize) {
    *maxSize = 0;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getSupportedPrimitives(
        std::vector<CompositePrimitive>* supported) {
    // 组合效果超出通断马达的能力，能力表按空列表上报；这里记一条日志，便于把
    // 框架侧的「无可用原语」与本服务的实现相互对应。
    LOG(INFO) << "本机马达不支持组合原语，返回空列表";
    supported->clear();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getPrimitiveDuration(CompositePrimitive, int32_t* durationMs) {
    *durationMs = 0;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::compose(const std::vector<CompositeEffect>&,
                                     const std::shared_ptr<IVibratorCallback>&) {
    return unsupported("组合效果");
}

ndk::ScopedAStatus Vibrator::getSupportedAlwaysOnEffects(
        std::vector<Effect>* _aidl_return) {
    LOG(INFO) << "本机马达不支持常开效果，返回空列表";
    _aidl_return->clear();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::alwaysOnEnable(int32_t, Effect, EffectStrength) {
    return unsupported("常开效果");
}

ndk::ScopedAStatus Vibrator::alwaysOnDisable(int32_t) {
    return unsupported("常开效果");
}

ndk::ScopedAStatus Vibrator::getResonantFrequency(float* resonantFreqHz) {
    *resonantFreqHz = 0;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getQFactor(float* qFactor) {
    *qFactor = 0;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getFrequencyResolution(float* freqResolutionHz) {
    *freqResolutionHz = 0;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getFrequencyMinimum(float* freqMinimumHz) {
    *freqMinimumHz = 0;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getBandwidthAmplitudeMap(
        std::vector<float>* _aidl_return) {
    LOG(INFO) << "本机马达不支持幅度带宽表，返回空列表";
    _aidl_return->clear();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getPwlePrimitiveDurationMax(int32_t* durationMs) {
    *durationMs = 0;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getPwleCompositionSizeMax(int32_t* maxSize) {
    *maxSize = 0;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getSupportedBraking(std::vector<Braking>* supported) {
    LOG(INFO) << "本机马达不支持制动效果，返回空列表";
    supported->clear();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::composePwle(const std::vector<PrimitivePwle>&,
                                         const std::shared_ptr<IVibratorCallback>&) {
    return unsupported("PWLE 组合效果");
}

ndk::ScopedAStatus Vibrator::getFrequencyToOutputAccelerationMap(
        std::vector<FrequencyAccelerationMapEntry>* _aidl_return) {
    LOG(INFO) << "本机马达不支持频率与加速度的映射，返回空列表";
    _aidl_return->clear();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getPwleV2PrimitiveDurationMaxMillis(int32_t* maxDurationMs) {
    *maxDurationMs = 0;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getPwleV2PrimitiveDurationMinMillis(int32_t* minDurationMs) {
    *minDurationMs = 0;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getPwleV2CompositionSizeMax(int32_t* maxSize) {
    *maxSize = 0;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::composePwleV2(const CompositePwleV2&,
                                           const std::shared_ptr<IVibratorCallback>&) {
    return unsupported("PWLE V2 组合效果");
}

}  // namespace aidl::android::hardware::vibrator
