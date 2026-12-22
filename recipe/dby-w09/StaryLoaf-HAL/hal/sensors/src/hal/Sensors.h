/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef STRAYLOAF_W09_SENSORS_H
#define STRAYLOAF_W09_SENSORS_H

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

class SscClient final {
  public:
    SscClient() = default;
    ~SscClient();

    SscClient(const SscClient&) = delete;
    SscClient& operator=(const SscClient&) = delete;
    SscClient(SscClient&& other) noexcept;
    SscClient& operator=(SscClient&& other) noexcept;

    int open(char* err, size_t errlen);
    void close();

    bool valid() const { return mClient != nullptr; }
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
        bool active = false;
    };

    friend class ndk::SharedRefBase;
    Sensors(SscClient client, std::map<int32_t, SensorState> sensors);

    void eventLoop();
    bool postEvent(const Event& event);
    void reconnect();
    void enableSensorLocked(SensorState& state);
    void disableSensorLocked(SensorState& state);
    void disableAll();
    bool anyActiveUid(const struct ssc_uid& uid, int32_t exceptHandle) const;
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

}

#endif
