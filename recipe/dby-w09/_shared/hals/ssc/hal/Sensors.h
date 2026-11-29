/*
 * DBY-W09 的 sensors HAL：把 SSC 客户端的测量值送进 Android 的 FMQ。
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef DBY_W09_SENSORS_H
#define DBY_W09_SENSORS_H

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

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
        bool enabled = false;
        int64_t samplingPeriodNs = 200000000;
    };

    // 构造函数私有，实例只由 SharedRefBase::make 创建。
    friend class ndk::SharedRefBase;
    Sensors(struct ssc_client* client, std::map<int32_t, SensorState> sensors);

    void eventLoop();
    void postEvent(const Event& event);
    void disableAll();
    SensorState* findByUid(const struct ssc_uid& uid);
    static int64_t toElapsedRealtime(uint64_t ticks, int64_t* offset);

    struct ssc_client* mClient;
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
