// SPDX-License-Identifier: GPL-3.0-or-later
// ERM 转子马达的 vibrator HAL 实现。
//
// 硬件由 tlmm gpio72 通断控制，内核侧是驱动 gpio-vibrator（input_ff_create_memless），
// 只支持 FF_RUMBLE 的通断，不支持振幅。用户态经 /dev/input/event* 上传效果并播放，
// 因此这里替换上游参考实现里「创建线程、睡眠、回调」的低层，AIDL 外壳保持同一形状。
#pragma once

#include <aidl/android/hardware/vibrator/BnVibrator.h>
#include <android-base/unique_fd.h>

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>

namespace aidl::android::hardware::vibrator {

class Vibrator : public BnVibrator {
  public:
    // 扫描 /dev/input/event*，按 EVIOCGNAME 查找 gpio-vibrator 并确认 EV_FF 与
    // FF_RUMBLE。查找失败或节点不支持时返回空指针，由 main 终止服务。
    static std::shared_ptr<Vibrator> create();
    // 公开只因为 ndk::SharedRefBase::make<>() 要在自己的上下文里构造；外部入口
    // 是 create()，由它先查找设备节点再决定是否构造对象。fd 交给 unique_fd 接管，
    // 析构时由它关闭，本类不再手工 close。
    explicit Vibrator(::android::base::unique_fd fd);
    ~Vibrator() override;

    ndk::ScopedAStatus getCapabilities(int32_t* _aidl_return) override;
    ndk::ScopedAStatus off() override;
    ndk::ScopedAStatus on(int32_t timeoutMs,
                          const std::shared_ptr<IVibratorCallback>& callback) override;
    ndk::ScopedAStatus perform(Effect effect, EffectStrength strength,
                               const std::shared_ptr<IVibratorCallback>& callback,
                               int32_t* _aidl_return) override;
    ndk::ScopedAStatus performVendorEffect(
            const VendorEffect& effect,
            const std::shared_ptr<IVibratorCallback>& callback) override;
    ndk::ScopedAStatus getSupportedEffects(std::vector<Effect>* _aidl_return) override;
    ndk::ScopedAStatus setAmplitude(float amplitude) override;
    ndk::ScopedAStatus setExternalControl(bool enabled) override;
    ndk::ScopedAStatus getCompositionDelayMax(int32_t* maxDelayMs) override;
    ndk::ScopedAStatus getCompositionSizeMax(int32_t* maxSize) override;
    ndk::ScopedAStatus getSupportedPrimitives(std::vector<CompositePrimitive>* supported) override;
    ndk::ScopedAStatus getPrimitiveDuration(CompositePrimitive primitive,
                                            int32_t* durationMs) override;
    ndk::ScopedAStatus compose(const std::vector<CompositeEffect>& composite,
                               const std::shared_ptr<IVibratorCallback>& callback) override;
    ndk::ScopedAStatus getSupportedAlwaysOnEffects(std::vector<Effect>* _aidl_return) override;
    ndk::ScopedAStatus alwaysOnEnable(int32_t id, Effect effect, EffectStrength strength) override;
    ndk::ScopedAStatus alwaysOnDisable(int32_t id) override;
    ndk::ScopedAStatus getResonantFrequency(float* resonantFreqHz) override;
    ndk::ScopedAStatus getQFactor(float* qFactor) override;
    ndk::ScopedAStatus getFrequencyResolution(float* freqResolutionHz) override;
    ndk::ScopedAStatus getFrequencyMinimum(float* freqMinimumHz) override;
    ndk::ScopedAStatus getBandwidthAmplitudeMap(std::vector<float>* _aidl_return) override;
    ndk::ScopedAStatus getPwlePrimitiveDurationMax(int32_t* durationMs) override;
    ndk::ScopedAStatus getPwleCompositionSizeMax(int32_t* maxSize) override;
    ndk::ScopedAStatus getSupportedBraking(std::vector<Braking>* supported) override;
    ndk::ScopedAStatus composePwle(const std::vector<PrimitivePwle>& composite,
                                   const std::shared_ptr<IVibratorCallback>& callback) override;
    ndk::ScopedAStatus getFrequencyToOutputAccelerationMap(
            std::vector<FrequencyAccelerationMapEntry>* _aidl_return) override;
    ndk::ScopedAStatus getPwleV2PrimitiveDurationMaxMillis(int32_t* maxDurationMs) override;
    ndk::ScopedAStatus getPwleV2PrimitiveDurationMinMillis(int32_t* minDurationMs) override;
    ndk::ScopedAStatus getPwleV2CompositionSizeMax(int32_t* maxSize) override;
    ndk::ScopedAStatus composePwleV2(const CompositePwleV2& composite,
                                     const std::shared_ptr<IVibratorCallback>& callback) override;

  private:
    // 调用方持有 mMutex。上传一个 FF_RUMBLE 效果并播放，效果时长交给内核的
    // memless 定时器；用户态再按 timeoutMs 收尾一次，两层都有时限。
    void playLocked(int timeoutMs);
    void stopLocked();

    // 唯一的后台线程：等待请求、按下发时长休眠、正常结束或被动撤销时收尾。
    void run();
    void startLocked(int timeoutMs, const std::shared_ptr<IVibratorCallback>& callback);

    struct Request {
        int timeout_ms = 0;
        uint64_t generation = 0;
        std::shared_ptr<IVibratorCallback> callback;
    };

    ::android::base::unique_fd mFd;
    std::mutex mMutex;
    std::condition_variable mCond;
    Request mRequest;
    bool mPending = false;
    // 每次 on()/off() 递增。后台线程在播放期间只持有这一份请求，定时等待的谓词
    // 将它与自己的 mRequest.generation 比较：不等意味着请求已被 off() 或新的
    // on() 覆盖，此时既不调用旧回调，也不再触碰硬件——硬件状态已由撤销方
    // 在锁内收尾，后台线程再停一次会打断新一轮请求。
    uint64_t mGeneration = 0;
    bool mExiting = false;
    int mEffectId = -1;
    std::thread mWorker;
};

}  // namespace aidl::android::hardware::vibrator
