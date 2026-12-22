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


constexpr int kEffectMillis = 100;

constexpr char kDeviceName[] = "gpio-vibrator";

constexpr size_t kBitBytes = (FF_MAX / 8) + 1;

template <size_t N>
bool hasBit(const std::array<uint8_t, N>& bits, int bit) {
    const auto index = static_cast<size_t>(bit);
    return index / 8 < N && (bits[index / 8] & (1U << (index % 8))) != 0;
}

ndk::ScopedAStatus unsupported(std::string_view feature) {
    LOG(ERROR) << "本机马达不支持 " << feature << "，返回 EX_UNSUPPORTED_OPERATION";
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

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

}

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
}

std::shared_ptr<Vibrator> Vibrator::create() {
    ::android::base::unique_fd fd = openVibrator();
    if (!fd.ok()) return nullptr;
    return ndk::SharedRefBase::make<Vibrator>(std::move(fd));
}

void Vibrator::playLocked(int timeoutMs) {
    if (mEffectId >= 0) stopLocked();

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
        const bool cancelled = mCond.wait_for(
                lock, std::chrono::milliseconds(request.timeout_ms), [this, &request] {
                    return mExiting || mGeneration != request.generation;
                });
        if (mExiting) {
            stopLocked();
            return;
        }
        if (cancelled) continue;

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
    *_aidl_return = 0;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::off() {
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

}
