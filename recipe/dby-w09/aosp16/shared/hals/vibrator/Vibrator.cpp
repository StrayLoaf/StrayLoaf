// SPDX-License-Identifier: GPL-3.0-or-later
#include "Vibrator.h"

#include <android-base/logging.h>

#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <string>

namespace aidl::android::hardware::vibrator {
namespace {

constexpr int kEffectMillis = 100;

bool testBit(const unsigned long* bits, int bit) {
    return bits[bit / (8 * sizeof(unsigned long))] &
           (1UL << (bit % (8 * sizeof(unsigned long))));
}

// 按设备名找 event 节点。名称来自驱动的 input 设备名（gpio-vibra.c 中固定为
// "gpio-vibrator"），节点编号随 probe 顺序变化，不能固定。读 /dev/input 而不读
// /sys/class/input，省掉 sysfs 的读取许可；EVIOCGNAME 就是同一份名字。
int openVibrator() {
    DIR* dir = opendir("/dev/input");
    if (dir == nullptr) {
        LOG(ERROR) << "打不开 /dev/input：" << std::strerror(errno);
        return -1;
    }
    int found = -1;
    while (const dirent* entry = readdir(dir)) {
        if (std::strncmp(entry->d_name, "event", 5) != 0) continue;

        const std::string path = std::string("/dev/input/") + entry->d_name;
        const int fd = open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;

        char name[256] = {};
        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) < 0 ||
            std::strcmp(name, "gpio-vibrator") != 0) {
            close(fd);
            continue;
        }

        unsigned long evBits[8] = {};
        unsigned long ffBits[8] = {};
        if (ioctl(fd, EVIOCGBIT(0, sizeof(evBits)), evBits) < 0 ||
            !testBit(evBits, EV_FF)) {
            LOG(ERROR) << path << " 没有 EV_FF";
            close(fd);
            continue;
        }
        if (ioctl(fd, EVIOCGBIT(EV_FF, sizeof(ffBits)), ffBits) < 0 ||
            !testBit(ffBits, FF_RUMBLE)) {
            LOG(ERROR) << path << " 没有 FF_RUMBLE";
            close(fd);
            continue;
        }

        LOG(INFO) << "马达 " << path;
        found = fd;
        break;
    }
    closedir(dir);

    if (found < 0) LOG(ERROR) << "在 /dev/input 下找不到 gpio-vibrator";
    return found;
}

}  // namespace

Vibrator::Vibrator(int fd) : mFd(fd) {
    mWorker = std::thread([this] { run(); });
}

Vibrator::~Vibrator() {
    {
        std::lock_guard lock(mMutex);
        mExiting = true;
    }
    mCond.notify_all();
    if (mWorker.joinable()) mWorker.join();
    close(mFd);
}

std::shared_ptr<Vibrator> Vibrator::create() {
    const int fd = openVibrator();
    if (fd < 0) return nullptr;
    // SharedRefBase 把 operator new 设成私有，只能用它的 make<>() 建对象。
    return ndk::SharedRefBase::make<Vibrator>(fd);
}

void Vibrator::playLocked(int timeoutMs) {
    // 上一轮的效果还没擦掉时先收尾，避免 id 泄漏。
    if (mEffectId >= 0) stopLocked();

    // ERM 马达只有通断，strong_magnitude 给满；gpio_vibrator_play_effect() 在
    // strong 为零时才看 weak，两个都为零即断电。replay.length 交给内核的
    // ff-memless 定时器，用户态另有一个同样时长的等待。
    struct ff_effect effect = {};
    effect.type = FF_RUMBLE;
    effect.id = -1;
    effect.replay.length = timeoutMs;
    effect.replay.delay = 0;
    effect.u.rumble.strong_magnitude = 0xffff;
    effect.u.rumble.weak_magnitude = 0;
    if (ioctl(mFd, EVIOCSFF, &effect) < 0) {
        LOG(ERROR) << "EVIOCSFF 失败：" << std::strerror(errno);
        return;
    }
    mEffectId = effect.id;

    struct input_event event = {};
    event.type = EV_FF;
    event.code = mEffectId;
    event.value = 1;
    if (write(mFd, &event, sizeof(event)) != sizeof(event)) {
        LOG(ERROR) << "播放效果失败：" << std::strerror(errno);
    }
}

void Vibrator::stopLocked() {
    if (mEffectId < 0) return;

    struct input_event event = {};
    event.type = EV_FF;
    event.code = mEffectId;
    event.value = 0;
    if (write(mFd, &event, sizeof(event)) != sizeof(event)) {
        LOG(ERROR) << "停止效果失败：" << std::strerror(errno);
    }
    if (ioctl(mFd, EVIOCRMFF, mEffectId) < 0) {
        LOG(ERROR) << "EVIOCRMFF 失败：" << std::strerror(errno);
    }
    mEffectId = -1;
}

void Vibrator::startLocked(int timeoutMs,
                           const std::shared_ptr<IVibratorCallback>& callback) {
    // 新一轮请求顶掉上一轮。先停硬件，后台线程看到 generation 变化会放弃旧回调。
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
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    if (strength != EffectStrength::LIGHT && strength != EffectStrength::MEDIUM &&
        strength != EffectStrength::STRONG) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    std::lock_guard lock(mMutex);
    startLocked(kEffectMillis, callback);
    *_aidl_return = kEffectMillis;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::performVendorEffect(
        const VendorEffect& effect, const std::shared_ptr<IVibratorCallback>& callback) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getSupportedEffects(std::vector<Effect>* _aidl_return) {
    *_aidl_return = {Effect::CLICK, Effect::TICK};
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::setAmplitude(float amplitude) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::setExternalControl(bool enabled) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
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
    supported->clear();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getPrimitiveDuration(CompositePrimitive primitive,
                                                  int32_t* durationMs) {
    *durationMs = 0;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::compose(const std::vector<CompositeEffect>& composite,
                                     const std::shared_ptr<IVibratorCallback>& callback) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getSupportedAlwaysOnEffects(
        std::vector<Effect>* _aidl_return) {
    _aidl_return->clear();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::alwaysOnEnable(int32_t id, Effect effect,
                                            EffectStrength strength) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::alwaysOnDisable(int32_t id) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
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
    supported->clear();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::composePwle(
        const std::vector<PrimitivePwle>& composite,
        const std::shared_ptr<IVibratorCallback>& callback) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getFrequencyToOutputAccelerationMap(
        std::vector<FrequencyAccelerationMapEntry>* _aidl_return) {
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

ndk::ScopedAStatus Vibrator::composePwleV2(
        const CompositePwleV2& composite,
        const std::shared_ptr<IVibratorCallback>& callback) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

}  // namespace aidl::android::hardware::vibrator
