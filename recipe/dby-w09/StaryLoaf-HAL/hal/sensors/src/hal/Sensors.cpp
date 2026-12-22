/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "Sensors.h"

#include <aidl/android/hardware/sensors/SensorStatus.h>
#include <android-base/logging.h>
#include <utils/Errors.h>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <ctime>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <utility>

namespace aidl::android::hardware::sensors {

using ::ndk::ScopedAStatus;

namespace {

constexpr uint64_t kQTimerHz = 19200000;
constexpr int64_t kDefaultPeriodNs = 200000000;

struct SensorSpec {
    const char* dataType;
    SensorType type;
    const char* typeAsString;
    const char* name;
    const char* vendor;
    float maxRange;
    float resolution;
    float power;
    int32_t minDelayUs;
    int32_t maxDelayUs;
    int32_t fifoMax;
    int32_t flags;
    enum ssc_sensor_kind kind;
};

const SensorSpec kSpecs[] = {
        {"accel", SensorType::ACCELEROMETER, "", "t1000 Accelerometer", "TDK-Invensense",
         39.2266f, 0.001f, 0.15f, 1250, 1000000, 0, 0, SSC_SENSOR_ACCEL},
        {"gyro", SensorType::GYROSCOPE, "", "t1000 Gyroscope", "TDK-Invensense", 34.9066f,
         0.001f, 0.15f, 1250, 1000000, 0, 0, SSC_SENSOR_GYRO},
        {"mag", SensorType::MAGNETIC_FIELD, "", "mmc56x3x Magnetometer", "memsic", 4900.0f,
         0.15f, 0.1f, 10000, 1000000, 0, 0, SSC_SENSOR_MAG},
        {"ambient_light", SensorType::LIGHT, "", "als_s001_002 Light", "ams AG", 100000.0f,
         0.01f, 0.1f, 0, 0, 0,
         SensorInfo::SENSOR_FLAG_BITS_ON_CHANGE_MODE, SSC_SENSOR_LIGHT},
        {"ambient_light", SensorType::DEVICE_PRIVATE_BASE, "com.google.sensor.color",
         "als_s001_002 Color", "ams AG", 10000.0f, 1.0f, 0.1f, 0, 0, 0,
         SensorInfo::SENSOR_FLAG_BITS_ON_CHANGE_MODE, SSC_SENSOR_LIGHT},
};

const SensorSpec* findSpec(SensorType type) {
    for (const SensorSpec& spec : kSpecs) {
        if (spec.type == type) {
            return &spec;
        }
    }

    return nullptr;
}

int64_t boottimeNs() {
    struct timespec ts;

    clock_gettime(CLOCK_BOOTTIME, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

void panelFrameToDeviceFrame(float& x, float& y) {
    float px = x;
    float py = y;

    x = -py;
    y = px;
}

}

int64_t Sensors::toElapsedRealtime(uint64_t ticks, int64_t* offset) {
    int64_t dspNs = static_cast<int64_t>(
            static_cast<long double>(ticks) * 1000000000.0L / kQTimerHz);

    if (*offset == INT64_MIN) {
        *offset = boottimeNs() - dspNs;
    } else {
        int64_t drift = (boottimeNs() - dspNs) - *offset;

        static thread_local int64_t lastCalibrationNs;
        int64_t now = boottimeNs();

        if (now - lastCalibrationNs > 10LL * 1000000000LL) {
            *offset = now - dspNs;
            lastCalibrationNs = now;
        } else if (drift > 1000LL * 1000LL || drift < -1000LL * 1000LL) {
            *offset = now - dspNs;
        }
    }

    return dspNs + *offset;
}

std::shared_ptr<Sensors> Sensors::Create() {
    SscClient client;
    char err[256] = {};

    for (int attempt = 0; attempt < 60; attempt++) {
        if (!client.valid()) {
            if (client.open(err, sizeof(err)) != 0) {
                LOG(INFO) << "SSC 未就绪（" << err << "），1 秒后重试";
                sleep(1);
                continue;
            }
        }

        if (client.waitReady(1000) == 0) {
            break;
        }

        client.close();
        sleep(1);
    }

    if (!client.valid()) {
        LOG(ERROR) << "连不上 SSC，sensors HAL 退出";
        return nullptr;
    }

    std::map<int32_t, SensorState> sensors;
    int32_t handle = 1;

    for (const SensorSpec& spec : kSpecs) {
        struct ssc_sensor info;

        if (ssc_query(client.handle(), spec.dataType, &info, err, sizeof(err)) != 0) {
            LOG(WARNING) << "查询 " << spec.dataType << " 失败：" << err;
            continue;
        }
        if (!info.available) {
            LOG(WARNING) << spec.dataType << " 在固件里标记为不可用";
            continue;
        }

        SensorState state;
        state.handle = handle++;
        state.type = spec.type;
        state.kind = spec.kind;
        state.info = info;
        state.uid = info.uid;
        state.samplingPeriodNs = kDefaultPeriodNs;

        if (state.info.has_mount_matrix) {
            bool all_zero = true;

            for (float v : state.info.mount_matrix) {
                if (v != 0.0f) {
                    all_zero = false;
                    break;
                }
            }
            if (all_zero) {
                state.info.has_mount_matrix = 0;
            }
        }

        sensors.emplace(state.handle, state);
        LOG(INFO) << "传感器 " << spec.dataType << " handle=" << state.handle << " uid="
                  << std::hex << info.uid.high << ":" << info.uid.low << std::dec
                  << " stream=" << info.stream_type;
    }

    if (sensors.empty()) {
        LOG(ERROR) << "SSC 上没有任何可用传感器";
        return nullptr;
    }

    auto instance = ndk::SharedRefBase::make<Sensors>(std::move(client), std::move(sensors));
    instance->mThread = std::thread(&Sensors::eventLoop, instance.get());
    return instance;
}

SscClient::~SscClient() {
    close();
}

SscClient::SscClient(SscClient&& other) noexcept
    : mClient(other.mClient), mSessions(std::move(other.mSessions)) {
    other.mClient = nullptr;
    other.mSessions.clear();
}

SscClient& SscClient::operator=(SscClient&& other) noexcept {
    if (this != &other) {
        close();
        mClient = other.mClient;
        mSessions = std::move(other.mSessions);
        other.mClient = nullptr;
        other.mSessions.clear();
    }

    return *this;
}

int SscClient::open(char* err, size_t errlen) {
    close();
    return ssc_open(&mClient, err, errlen);
}

void SscClient::close() {
    if (mClient == nullptr) {
        return;
    }

    for (const struct ssc_uid& uid : mSessions) {
        int ret = ssc_disable(mClient, &uid);

        if (ret != 0) {
            LOG(WARNING) << "停止 SSC 上报会话失败：" << ret;
        }
    }

    mSessions.clear();
    ssc_close(mClient);
    mClient = nullptr;
}

int SscClient::waitReady(int timeoutMs) {
    return ssc_wait_ready(mClient, timeoutMs);
}

int SscClient::enable(const struct ssc_uid& uid, int streamType, double rateHz) {
    int ret = ssc_enable(mClient, &uid, streamType, rateHz);

    if (ret != 0) {
        return ret;
    }

    if (!enabled(uid)) {
        mSessions.push_back(uid);
    }

    return 0;
}

int SscClient::disable(const struct ssc_uid& uid) {
    int ret = ssc_disable(mClient, &uid);

    if (ret != 0) {
        return ret;
    }

    for (auto it = mSessions.begin(); it != mSessions.end(); ++it) {
        if (it->low == uid.low && it->high == uid.high) {
            mSessions.erase(it);
            break;
        }
    }

    return 0;
}

bool SscClient::enabled(const struct ssc_uid& uid) const {
    for (const struct ssc_uid& session : mSessions) {
        if (session.low == uid.low && session.high == uid.high) {
            return true;
        }
    }

    return false;
}

Sensors::Sensors(SscClient client, std::map<int32_t, SensorState> sensors)
    : mClient(std::move(client)), mSensors(std::move(sensors)) {}

Sensors::~Sensors() {
    mRunning = false;
    if (mThread.joinable()) {
        mThread.join();
    }
    {
        std::lock_guard<std::mutex> lock(mQueueLock);
        if (mEventFlag != nullptr) {
            ::android::hardware::EventFlag::deleteEventFlag(&mEventFlag);
            mEventFlag = nullptr;
        }
    }
}

ScopedAStatus Sensors::initialize(
        const ::aidl::android::hardware::common::fmq::MQDescriptor<
                Event, ::aidl::android::hardware::common::fmq::SynchronizedReadWrite>&
                eventQueueDescriptor,
        const ::aidl::android::hardware::common::fmq::MQDescriptor<
                int32_t, ::aidl::android::hardware::common::fmq::SynchronizedReadWrite>&
                wakeLockDescriptor,
        const std::shared_ptr<ISensorsCallback>& callback) {
    (void)wakeLockDescriptor;

    if (callback == nullptr) {
        LOG(ERROR) << "initialize 没有 callback";
        return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

    disableAll();

    std::lock_guard<std::mutex> lock(mQueueLock);

    if (mEventFlag != nullptr) {
        ::android::hardware::EventFlag::deleteEventFlag(&mEventFlag);
        mEventFlag = nullptr;
    }

    // 构造参数 true 重置读写指针，描述符内框架侧指针作废
    mEventQueue = std::make_unique<::android::AidlMessageQueue<
            Event, ::aidl::android::hardware::common::fmq::SynchronizedReadWrite>>(
            eventQueueDescriptor, true);

    if (!mEventQueue->isValid() || mEventQueue->getEventFlagWord() == nullptr) {
        LOG(ERROR) << "initialize 拿到的 Event FMQ 描述符不可用";
        mEventQueue.reset();
        return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

    if (::android::hardware::EventFlag::createEventFlag(mEventQueue->getEventFlagWord(),
                                                        &mEventFlag) != ::android::OK) {
        LOG(ERROR) << "initialize 无法给事件队列建立 eventflag："
                   << mEventQueue->getEventFlagWord();
        return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

    mCallback = callback;

    return ScopedAStatus::ok();
}

ScopedAStatus Sensors::activate(int32_t sensorHandle, bool enabled) {
    std::lock_guard<std::mutex> lock(mStateLock);
    auto it = mSensors.find(sensorHandle);

    if (it == mSensors.end()) {
        return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

    SensorState& state = it->second;
    if (state.active == enabled) {
        return ScopedAStatus::ok();
    }

    const char* name = findSpec(state.type)->name;
    // LIGHT 与 color 传感器共用 SSC UID 及其上报会话
    bool siblingActive = anyActiveUid(state.uid, state.handle);
    state.active = enabled;
    if (enabled) {
        if (!siblingActive) {
            enableSensorLocked(state);
        }
        LOG(INFO) << "激活传感器 " << name;
    } else {
        if (!siblingActive) {
            disableSensorLocked(state);
        }
        LOG(INFO) << "停用传感器 " << name;
    }

    return ScopedAStatus::ok();
}

ScopedAStatus Sensors::batch(int32_t sensorHandle, int64_t samplingPeriodNs,
                             int64_t maxReportLatencyNs) {
    std::lock_guard<std::mutex> lock(mStateLock);
    auto it = mSensors.find(sensorHandle);

    if (it == mSensors.end()) {
        return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    if (samplingPeriodNs < 0 || maxReportLatencyNs < 0) {
        return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

    SensorState& state = it->second;
    if (state.info.stream_type != 0) {
        if (maxReportLatencyNs > 0) {
            LOG(WARNING) << "变化上报传感器 " << state.handle << " 不支持批处理延迟";
        }
        return ScopedAStatus::ok();
    }

    const SensorSpec* spec = findSpec(state.type);
    if (spec == nullptr) {
        return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

    if (maxReportLatencyNs > 0) {
        LOG(WARNING) << "传感器 " << state.handle << " 没有批处理 FIFO，"
                     << maxReportLatencyNs << " ns 延迟请求按立即上报处理";
    }

    int64_t minNs = static_cast<int64_t>(spec->minDelayUs) * 1000;
    int64_t maxNs = static_cast<int64_t>(spec->maxDelayUs) * 1000;
    int64_t requestedNs = samplingPeriodNs == 0 ? minNs : samplingPeriodNs;
    int64_t period = std::clamp(requestedNs, minNs, maxNs);

    if (period == state.samplingPeriodNs) {
        return ScopedAStatus::ok();
    }
    state.samplingPeriodNs = period;

    if (state.active) {
        enableSensorLocked(state);
    }

    return ScopedAStatus::ok();
}

ScopedAStatus Sensors::flush(int32_t sensorHandle) {
    std::lock_guard<std::mutex> lock(mStateLock);
    auto it = mSensors.find(sensorHandle);

    if (it == mSensors.end()) {
        return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    if (!mClient.enabled(it->second.uid)) {
        return ScopedAStatus::fromServiceSpecificError(BnSensors::ERROR_BAD_VALUE);
    }

    Event event;
    event.timestamp = boottimeNs();
    event.sensorHandle = sensorHandle;
    event.sensorType = SensorType::META_DATA;
    EventPayload::MetaData meta = {
            .what = EventPayload::MetaData::MetaDataEventType::META_DATA_FLUSH_COMPLETE,
    };
    event.payload.set<EventPayload::Tag::meta>(meta);

    if (!postEvent(event)) {
        return ScopedAStatus::fromServiceSpecificError(BnSensors::ERROR_BAD_VALUE);
    }

    return ScopedAStatus::ok();
}

ScopedAStatus Sensors::getSensorsList(std::vector<SensorInfo>* list) {
    std::lock_guard<std::mutex> lock(mStateLock);

    for (const auto& entry : mSensors) {
        const SensorState& state = entry.second;
        const SensorSpec* spec = findSpec(state.type);
        if (spec == nullptr) {
            continue;
        }

        SensorInfo info;
        info.sensorHandle = state.handle;
        info.name = spec->name;
        info.vendor = spec->vendor;
        info.version = 1;
        info.type = spec->type;
        info.typeAsString = spec->typeAsString;
        info.maxRange = spec->maxRange;
        info.resolution = spec->resolution;
        info.power = spec->power;
        info.minDelayUs = spec->minDelayUs;
        info.maxDelayUs = spec->maxDelayUs;
        info.fifoMaxEventCount = spec->fifoMax;
        info.fifoReservedEventCount = 0;
        info.requiredPermission = "";
        info.flags = spec->flags;
        list->push_back(info);
    }

    return ScopedAStatus::ok();
}

ScopedAStatus Sensors::setOperationMode(OperationMode mode) {
    if (mode == OperationMode::NORMAL) {
        return ScopedAStatus::ok();
    }
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ScopedAStatus Sensors::injectSensorData(const Event& event) {
    (void)event;
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ScopedAStatus Sensors::configDirectReport(int32_t sensorHandle, int32_t channelHandle,
                                          ISensors::RateLevel rate, int32_t* _aidl_return) {
    (void)sensorHandle;
    (void)channelHandle;
    (void)rate;
    *_aidl_return = 0;
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ScopedAStatus Sensors::registerDirectChannel(const ISensors::SharedMemInfo& mem,
                                             int32_t* _aidl_return) {
    (void)mem;
    *_aidl_return = 0;
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ScopedAStatus Sensors::unregisterDirectChannel(int32_t channelHandle) {
    (void)channelHandle;
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

void Sensors::enableSensorLocked(SensorState& state) {
    double rateHz = static_cast<double>(1000000000LL) / state.samplingPeriodNs;
    int ret = mClient.enable(state.uid, state.info.stream_type, rateHz);

    if (ret != 0) {
        LOG(WARNING) << "传感器 " << state.handle << " 启用失败：" << ret;
    }
}

void Sensors::disableSensorLocked(SensorState& state) {
    if (!mClient.enabled(state.uid)) {
        return;
    }

    int ret = mClient.disable(state.uid);
    if (ret != 0) {
        LOG(WARNING) << "关闭传感器 " << state.handle << " 失败：" << ret;
    }
}

void Sensors::disableAll() {
    std::lock_guard<std::mutex> lock(mStateLock);

    for (auto& entry : mSensors) {
        SensorState& state = entry.second;
        state.active = false;
        disableSensorLocked(state);
    }
}

bool Sensors::anyActiveUid(const struct ssc_uid& uid, int32_t exceptHandle) const {
    for (const auto& entry : mSensors) {
        const SensorState& state = entry.second;
        if (state.handle == exceptHandle || !state.active) {
            continue;
        }
        if (state.uid.low == uid.low && state.uid.high == uid.high) {
            return true;
        }
    }
    return false;
}

bool Sensors::postEvent(const Event& event) {
    std::lock_guard<std::mutex> lock(mQueueLock);

    if (mEventQueue == nullptr || mEventFlag == nullptr) {
        LOG(WARNING) << "事件队列未就绪，丢弃本次测量值";
        return false;
    }

    if (!mEventQueue->write(&event, 1)) {
        LOG(WARNING) << "事件队列已满，丢弃本次测量值";
        return false;
    }

    ::android::status_t status = mEventFlag->wake(
            static_cast<uint32_t>(BnSensors::EVENT_QUEUE_FLAG_BITS_READ_AND_PROCESS));

    if (status != ::android::OK) {
        LOG(WARNING) << "唤醒框架线程失败：" << status;
        return false;
    }

    return true;
}

void Sensors::reconnect() {
    char err[256] = {};
    unsigned int attempts = 0;

    while (mRunning) {
        SscClient fresh;
        int ret = fresh.open(err, sizeof(err));

        if (ret == 0) {
            ret = fresh.waitReady(1000);
        }
        if (ret == 0) {
            std::lock_guard<std::mutex> lock(mStateLock);
            mClient = std::move(fresh);

            int restored = 0;
            for (auto& entry : mSensors) {
                SensorState& state = entry.second;

                if (!state.active || mClient.enabled(state.uid)) {
                    continue;
                }
                enableSensorLocked(state);
                restored++;
            }
            LOG(INFO) << "SSC 连接已恢复，重新启用 " << restored << " 路传感器";
            return;
        }

        if (attempts++ % 4 == 0) {
            if (fresh.valid()) {
                LOG(WARNING) << "等待 SSC registry 就绪：" << ret;
            } else {
                LOG(WARNING) << "等待 SSC 恢复：" << err;
            }
        }
        fresh.close();
        for (int i = 0; i < 5 && mRunning; ++i) {
            usleep(100000);
        }
    }
}

void Sensors::eventLoop() {
    int64_t offset = INT64_MIN;

    while (mRunning) {
        struct ssc_event ev = {};
        int ret = ssc_wait_event(mClient.handle(), &ev, 500);

        if (ret == -ETIMEDOUT) {
            continue;
        }
        if (ret == -ENOTCONN) {
            LOG(WARNING) << "SSC 服务重启，保持 HAL 注册并重建通道";
            reconnect();
            // 连接重建后 DSP 时基可能重置，强制重新校准偏移
            offset = INT64_MIN;
            continue;
        }
        if (ret != 0) {
            LOG(WARNING) << "读取 SSC 事件失败：" << ret;
            usleep(100000);
            continue;
        }

        if (ev.msg_id != SSC_MSG_REPORT_MEASUREMENT) {
            ssc_event_free(&ev);
            continue;
        }

        std::vector<SensorState*> states;
        {
            std::lock_guard<std::mutex> lock(mStateLock);
            for (auto& entry : mSensors) {
                SensorState& state = entry.second;
                if (state.active && state.uid.low == ev.uid.low &&
                    state.uid.high == ev.uid.high) {
                    states.push_back(&state);
                }
            }
        }

        if (states.empty()) {
            ssc_event_free(&ev);
            continue;
        }

        struct ssc_sample sample;
        if (ssc_decode_sample(&ev, states[0]->kind, &sample) == 0) {
            int64_t timestamp = toElapsedRealtime(ev.timestamp, &offset);
            for (SensorState* state : states) {
                Event event;
                event.timestamp = timestamp;
                event.sensorHandle = state->handle;
                event.sensorType = state->type;

                if (state->kind == SSC_SENSOR_LIGHT) {
                    if (state->type == SensorType::LIGHT) {
                        event.payload.set<EventPayload::Tag::scalar>(
                                static_cast<float>(sample.value[0]));
                    } else {
                        EventPayload::Data data{};
                        data.values[0] = static_cast<float>(sample.value[1]);
                        event.payload.set<EventPayload::Tag::data>(data);
                    }
                } else {
                    float x = static_cast<float>(sample.value[0]);
                    float y = static_cast<float>(sample.value[1]);
                    float z = static_cast<float>(sample.value[2]);

                    if (state->kind == SSC_SENSOR_ACCEL && state->info.has_mount_matrix) {
                        const float* m = state->info.mount_matrix;

                        float rx = m[0] * x + m[1] * y + m[2] * z;
                        float ry = m[3] * x + m[4] * y + m[5] * z;
                        float rz = m[6] * x + m[7] * y + m[8] * z;

                        x = rx;
                        y = ry;
                        z = rz;
                    }

                    panelFrameToDeviceFrame(x, y);

                    EventPayload::Vec3 vec3;
                    vec3.x = x;
                    vec3.y = y;
                    vec3.z = z;
                    vec3.status = static_cast<SensorStatus>(
                            std::clamp(sample.accuracy, 0, 3));
                    event.payload.set<EventPayload::Tag::vec3>(vec3);
                }

                (void)postEvent(event);
            }
        }

        ssc_event_free(&ev);
    }
}

}
