/*
 * DBY-W09 的 sensors HAL：把 SSC 客户端的测量值送进 Android 的 FMQ。
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef DBY_W09_SENSORS_H
#define DBY_W09_SENSORS_H

#include <atomic>
#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <aidl/android/hardware/common/fmq/MQDescriptor.h>
#include <aidl/android/hardware/common/fmq/SynchronizedReadWrite.h>
#include <aidl/android/hardware/sensors/BnSensors.h>
#include <aidl/android/hardware/sensors/Event.h>
#include <aidl/android/hardware/sensors/ISensorsCallback.h>
#include <aidl/android/hardware/sensors/SensorInfo.h>
#include <fmq/AidlMessageQueue.h>
#include <fmq/EventFlag.h>

extern "C" {
#include "ssc.h"
}

namespace aidl::android::hardware::sensors {

/*
 * SSC 通道与上报会话的 RAII 封装。
 *
 * 通道由 ssc_open 打开、ssc_close 关闭；上报会话由 ssc_enable 建立、ssc_disable
 * 停止。两者都在析构里完成，Create 的重试路径、初始化半途失败与正常退出因此共用
 * 同一条清理顺序：先按登记顺序停止仍在上报的会话，再关闭通道。通道关闭之后
 * ssc_disable 发出的报文无处可发，顺序颠倒只会得到一串发送失败。
 *
 * 会话表放在这里，SensorState 只保留框架侧需要的属性，active 状态由会话表唯一决定。
 */
class SscClient final {
  public:
    SscClient() = default;
    ~SscClient();

    SscClient(const SscClient&) = delete;
    SscClient& operator=(const SscClient&) = delete;
    SscClient(SscClient&& other) noexcept;
    SscClient& operator=(SscClient&&) = delete;

    /* 打开 AF_QIPCRTR 通道并查找 SSC 服务，失败时写入 err 并返回负 errno。 */
    int open(char* err, size_t errlen);
    /* 立刻停止所有会话并关闭通道。析构与 Create 的提前退出都经过这里。 */
    void close();

    bool valid() const { return mClient != nullptr; }
    /* 反复查找 registry 传感器，等到 SDSP 固件完成注册。 */
    int waitReady(int timeoutMs);

    int enable(const struct ssc_uid& uid, int streamType, double rateHz);
    int disable(const struct ssc_uid& uid);
    bool enabled(const struct ssc_uid& uid) const;

    struct ssc_client* handle() const { return mClient; }

  private:
    struct ssc_client* mClient = nullptr;
    std::vector<struct ssc_uid> mSessions;
};

class Sensors final : public BnSensors {
  public:
    static std::shared_ptr<Sensors> Create();
    ~Sensors() override;

    ndk::ScopedAStatus activate(int32_t in_sensorHandle, bool in_enabled) override;
    ndk::ScopedAStatus batch(int32_t in_sensorHandle, int64_t in_samplingPeriodNs,
                             int64_t in_maxReportLatencyNs) override;
    ndk::ScopedAStatus configDirectReport(int32_t in_sensorHandle, int32_t in_channelHandle,
                                          ISensors::RateLevel in_rate,
                                          int32_t* _aidl_return) override;
    ndk::ScopedAStatus flush(int32_t in_sensorHandle) override;
    ndk::ScopedAStatus getSensorsList(
            std::vector<::aidl::android::hardware::sensors::SensorInfo>* _aidl_return) override;
    ndk::ScopedAStatus initialize(
            const ::aidl::android::hardware::common::fmq::MQDescriptor<
                    ::aidl::android::hardware::sensors::Event,
                    ::aidl::android::hardware::common::fmq::SynchronizedReadWrite>&
                    in_eventQueueDescriptor,
            const ::aidl::android::hardware::common::fmq::MQDescriptor<
                    int32_t, ::aidl::android::hardware::common::fmq::SynchronizedReadWrite>&
                    in_wakeLockDescriptor,
            const std::shared_ptr<::aidl::android::hardware::sensors::ISensorsCallback>&
                    in_sensorsCallback) override;
    ndk::ScopedAStatus injectSensorData(
            const ::aidl::android::hardware::sensors::Event& in_event) override;
    ndk::ScopedAStatus registerDirectChannel(
            const ::aidl::android::hardware::sensors::ISensors::SharedMemInfo& in_mem,
            int32_t* _aidl_return) override;
    ndk::ScopedAStatus setOperationMode(
            ::aidl::android::hardware::sensors::ISensors::OperationMode in_mode) override;
    ndk::ScopedAStatus unregisterDirectChannel(int32_t in_channelHandle) override;

  private:
    using Event = ::aidl::android::hardware::sensors::Event;
    using EventPayload = ::aidl::android::hardware::sensors::Event::EventPayload;
    using SensorType = ::aidl::android::hardware::sensors::SensorType;

    struct SensorState {
        int32_t handle;
        SensorType type;
        enum ssc_sensor_kind kind;
        struct ssc_sensor info;
        struct ssc_uid uid;
        int64_t samplingPeriodNs = 200000000;
    };

    // 构造函数私有，实例只由 SharedRefBase::make 创建。
    friend class ndk::SharedRefBase;
    Sensors(SscClient client, std::map<int32_t, SensorState> sensors);

    void eventLoop();
    /* 写入事件队列并唤醒框架线程，队列未就绪、已满或唤醒失败时返回 false。 */
    bool postEvent(const Event& event);
    void disableAll();
    SensorState* findByUid(const struct ssc_uid& uid);
    static int64_t toElapsedRealtime(uint64_t ticks, int64_t* offset);

    SscClient mClient;
    std::map<int32_t, SensorState> mSensors;

    std::mutex mStateLock;
    std::mutex mQueueLock;
    std::unique_ptr<::android::AidlMessageQueue<Event,
                                                ::aidl::android::hardware::common::fmq::
                                                        SynchronizedReadWrite>>
            mEventQueue;
    ::android::hardware::EventFlag* mEventFlag = nullptr;
    std::shared_ptr<::aidl::android::hardware::sensors::ISensorsCallback> mCallback;

    std::thread mThread;
    std::atomic<bool> mRunning{true};
};

}  // namespace aidl::android::hardware::sensors

#endif
