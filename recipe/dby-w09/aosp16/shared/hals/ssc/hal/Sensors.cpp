/*
 * DBY-W09 的 sensors HAL。
 *
 * 传感器只有四个，全部由 SDSP 固件访问：加速度计与陀螺仪是 t1000，
 * 磁力计是 mmc56x3x，环境光是 als_s001_002。HAL 自身不执行采样与融合，
 * 只把 SSC 客户端收到的测量值写进框架的 Event FMQ。
 *
 * 所有传感器都是非唤醒型，因此不实现唤醒锁与批处理 FIFO，flush 直接
 * 返回一条 META_DATA_FLUSH_COMPLETE；batch 收到的延迟请求按立即上报处理。
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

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

/*
 * 固件时间戳的刻度与框架的起报周期。
 *
 * kQTimerHz 是 SDSP 固件时间戳的刻度：固件上报的是 19.2 MHz 的 DSP 计时器计数，
 * 800 Hz 上报下相邻事件的计数差为 24000（实机实测）。
 * kDefaultPeriodNs 是框架在 activate 之前未调 batch 时的起报周期（5 Hz）。
 */
constexpr uint64_t kQTimerHz = 19200000;
constexpr int64_t kDefaultPeriodNs = 200000000;  // 5 Hz

struct SensorSpec {
    const char* dataType;
    SensorType type;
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

/*
 * 传感器描述表，四路都连接在 SDSP 的 SSC 上：
 *
 *   accel          TDK-Invensense t1000，六轴 IMU 的加速度路
 *   gyro           TDK-Invensense t1000，同一颗 IMU 的角速度路
 *   mag            memsic mmc56x3x，三轴磁力计
 *   ambient_light  ams als_s001_002，环境光与色温
 *
 * 型号取自 SSC 上登录的 name 与 vendor 属性，与原厂 sns_reg 的条目一致。
 * 数值来自芯片手册与固件上报的属性：加速度与陀螺仪的最高速率 800 Hz，
 * 磁力计 100 Hz，环境光按变化上报，因此只给环境光置 ON_CHANGE 标志位。
 * 四路都是普通（非唤醒）传感器；HAL 没有批处理 FIFO，fifoMax 全部声明为 0，
 * 框架据此按无批处理方式工作。
 */
const SensorSpec kSpecs[] = {
        {"accel", SensorType::ACCELEROMETER, "t1000 Accelerometer", "TDK-Invensense",
         39.2266f, 0.001f, 0.15f, 1250, 1000000, 0, 0, SSC_SENSOR_ACCEL},
        {"gyro", SensorType::GYROSCOPE, "t1000 Gyroscope", "TDK-Invensense", 34.9066f,
         0.001f, 0.15f, 1250, 1000000, 0, 0, SSC_SENSOR_GYRO},
        {"mag", SensorType::MAGNETIC_FIELD, "mmc56x3x Magnetometer", "memsic", 4900.0f,
         0.15f, 0.1f, 10000, 1000000, 0, 0, SSC_SENSOR_MAG},
        {"ambient_light", SensorType::LIGHT, "als_s001_002 Light", "ams AG", 100000.0f,
         0.01f, 0.1f, 0, 0, 0,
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

/*
 * 面板原生坐标系到机身自然坐标系的换算。
 *
 * 面板是 1600 x 2560 的竖屏，以 90 度安装在横屏机身上：设备树的 panel 节点写
 * rotation = <90>，DRM 报成 RIGHT_UP（面板右侧贴着机身顶边），SurfaceFlinger
 * 据此给逻辑显示加 ROT_90 的安装方向。SLPI 的传感器坐标系跟随面板原生方向，
 * 框架却按机身自然方向解释，候选旋转因此在任何姿态下都多一格：横屏正持时报
 * ROTATION_90，画面比正确方位顺时针多转 90 度。
 *
 * 机身顶边是面板的 +x，机身右侧是面板的 -y，所以机身自然坐标系里的分量是
 * (-y, x)。换算后候选旋转减小一格，画面相对修正前向左转 90 度。z 轴与面板朝向
 * 一致，不参与换算。陀螺仪与磁力计同在这个坐标系里，一并换算。
 *
 * 这段换算的前提是框架把面板安装方向判定为 90 度（自然横屏）。AOSP 的
 * SurfaceFlinger 从 HWC3 的 getDisplayPhysicalOrientation() 得到这个值，厂商 GSI
 * 的 SurfaceFlinger 则读取 ro.surface_flinger.primary_display_orientation，属性写在
 * configs/android17-6.18/vendor-build.prop。缺少该属性时框架按自然竖屏判定，
 * 这里的修正会把候选旋转再减一格，画面变成竖屏。
 */
void panelFrameToDeviceFrame(float& x, float& y) {
    float px = x;
    float py = y;

    x = -py;
    y = px;
}

}  // namespace

/* 固件的时间戳是 19.2 MHz 的 DSP 计时器。第一条事件用它校准到 BOOTTIME。
 * 成员函数只能定义在包含该类的命名空间里，无名命名空间属于嵌套作用域，因此
 * 函数定义放在匿名命名空间之外，而 boottimeNs 仍留在其中供本文件使用。 */
int64_t Sensors::toElapsedRealtime(uint64_t ticks, int64_t* offset) {
    int64_t dspNs = static_cast<int64_t>(
            static_cast<long double>(ticks) * 1000000000.0L / kQTimerHz);

    if (*offset == INT64_MIN) {
        *offset = boottimeNs() - dspNs;
    } else {
        int64_t drift = (boottimeNs() - dspNs) - *offset;

        /* 每 10 秒重新校准一次，抵消两个计时器的频率差 */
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

    /* SDSP 固件与 hexagonrpcd 由 init 启动，SSC 的服务注册晚于本进程，因此按
     * 1 秒间隔最多等待 60 秒。每轮未就绪时关闭已打开的通道，下一轮重新查找。 */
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

        /*
         * 固件的 placement 未配置时是全零。全零表示「未声明安装方向」，
         * 不能当作变换矩阵使用：乘以该矩阵后三轴全部为零，加速度记录恒为 0，
         * 自动旋转无法获取姿态。此时按单位阵处理。
         */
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

    // SharedRefBase 把 operator new 声明为私有，对象只能由 make 构造。
    auto instance = ndk::SharedRefBase::make<Sensors>(std::move(client), std::move(sensors));
    instance->mThread = std::thread(&Sensors::eventLoop, instance.get());
    return instance;
}

/*
 * 会话表与通道的所有权归 SscClient，析构顺序因此是：先停止会话，再关闭通道。
 * Sensors 的析构函数只负责终止事件循环与 eventflag，通道由成员析构关闭。
 */
SscClient::~SscClient() {
    close();
}

SscClient::SscClient(SscClient&& other) noexcept
    : mClient(other.mClient), mSessions(std::move(other.mSessions)) {
    other.mClient = nullptr;
    other.mSessions.clear();
}

int SscClient::open(char* err, size_t errlen) {
    close();
    return ssc_open(&mClient, err, errlen);
}

void SscClient::close() {
    if (mClient == nullptr) {
        return;
    }

    /* 会话停止失败时只记录告警：退出路径没有可重试的时机，通道随后关闭。 */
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

    /* 已开启会话的传感器调整速率时同样经过这里，会话表不重复登记。 */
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

    /* 新的描述符到来时旧的队列与 eventflag 一并丢弃，这是 initialize 的约定。 */
    if (mEventFlag != nullptr) {
        ::android::hardware::EventFlag::deleteEventFlag(&mEventFlag);
        mEventFlag = nullptr;
    }

    mEventQueue = std::make_unique<::android::AidlMessageQueue<
            Event, ::aidl::android::hardware::common::fmq::SynchronizedReadWrite>>(
            eventQueueDescriptor, true /* resetPointers */);

    /* 描述符不匹配时队列创建出来也无法使用（后端指针为空或 eventflag 字缺失），
     * 这里先判定一次，避免 postEvent 反复失败。 */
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
    if (mClient.enabled(state.uid) == enabled) {
        return ScopedAStatus::ok();
    }

    int ret;
    if (enabled) {
        double rateHz = static_cast<double>(1000000000LL) / state.samplingPeriodNs;

        ret = mClient.enable(state.uid, state.info.stream_type, rateHz);
    } else {
        ret = mClient.disable(state.uid);
    }

    if (ret != 0) {
        LOG(ERROR) << "切换传感器 " << state.handle << (enabled ? " 开启" : " 关闭")
                   << " 失败：" << ret;
        return ScopedAStatus::fromServiceSpecificError(BnSensors::ERROR_BAD_VALUE);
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
        /* 变化上报的传感器没有采样周期与批处理 FIFO，非零延迟无法兑现。 */
        if (maxReportLatencyNs > 0) {
            LOG(WARNING) << "变化上报传感器 " << state.handle << " 不支持批处理延迟";
        }
        return ScopedAStatus::ok();
    }

    const SensorSpec* spec = findSpec(state.type);
    if (spec == nullptr) {
        return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

    /*
     * 周期按该传感器的 minDelayUs/maxDelayUs 限制；samplingPeriodNs 为 0 表示
     * 使用最快档位，与框架对 SENSOR_DELAY_FASTEST 的处理一致。
     * 四路传感器都没有批处理 FIFO，fifoMaxEventCount 声明为 0，框架因此不会请求
     * 非零延迟。若调用方仍要求延迟，HAL 逐条立即上报（实际延迟为 0，满足不超过
     * 请求上限的语义）并记录告警，避免静默忽略或宣称不存在的 FIFO 能力。
     */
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

    if (mClient.enabled(state.uid)) {
        double rateHz = static_cast<double>(1000000000LL) / period;

        if (mClient.enable(state.uid, state.info.stream_type, rateHz) != 0) {
            LOG(ERROR) << "传感器 " << state.handle << " 改速率失败";
            return ScopedAStatus::fromServiceSpecificError(BnSensors::ERROR_BAD_VALUE);
        }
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
        info.typeAsString = "";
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
    /* 失败经异常码返回，报告 token 不承载错误码 */
    *_aidl_return = 0;
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ScopedAStatus Sensors::registerDirectChannel(const ISensors::SharedMemInfo& mem,
                                             int32_t* _aidl_return) {
    (void)mem;
    /* 失败经异常码返回，通道句柄不承载错误码 */
    *_aidl_return = 0;
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ScopedAStatus Sensors::unregisterDirectChannel(int32_t channelHandle) {
    (void)channelHandle;
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

void Sensors::disableAll() {
    std::lock_guard<std::mutex> lock(mStateLock);

    for (auto& entry : mSensors) {
        SensorState& state = entry.second;

        if (!mClient.enabled(state.uid)) {
            continue;
        }
        if (mClient.disable(state.uid) != 0) {
            LOG(WARNING) << "关闭传感器 " << state.handle << " 失败";
        }
    }
}

Sensors::SensorState* Sensors::findByUid(const struct ssc_uid& uid) {
    for (auto& entry : mSensors) {
        SensorState& state = entry.second;
        if (state.uid.low == uid.low && state.uid.high == uid.high) {
            return &state;
        }
    }
    return nullptr;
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

    /* 唤醒失败时框架不会察觉队列中存在数据，这一条按未送出处理。 */
    if (status != ::android::OK) {
        LOG(WARNING) << "唤醒框架线程失败：" << status;
        return false;
    }

    return true;
}

void Sensors::eventLoop() {
    int64_t offset = INT64_MIN;

    while (mRunning) {
        struct ssc_event ev;
        int ret = ssc_wait_event(mClient.handle(), &ev, 500);

        if (ret == -ETIMEDOUT) {
            continue;
        }
        if (ret == -ENOTCONN) {
            /* 旧 QRTR 端口随 SDSP 重启失效，进程退出由 init 拉起新实例；
             * 框架的死亡通知会重新连接并恢复传感器的启用状态。 */
            LOG(FATAL) << "SSC 服务重启，退出等待 init 重启 sensors HAL";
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

        SensorState* state;
        {
            std::lock_guard<std::mutex> lock(mStateLock);
            state = findByUid(ev.uid);
        }

        if (state == nullptr) {
            ssc_event_free(&ev);
            continue;
        }

        struct ssc_sample sample;
        if (ssc_decode_sample(&ev, state->kind, &sample) == 0) {
            Event event;
            event.timestamp = toElapsedRealtime(ev.timestamp, &offset);
            event.sensorHandle = state->handle;
            event.sensorType = state->type;

            if (state->type == SensorType::LIGHT) {
                event.payload.set<EventPayload::Tag::scalar>(
                        static_cast<float>(sample.value[0]));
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

            /* 队列满或框架尚未 initialize 时这一条读数丢弃，事件循环继续 */
            (void)postEvent(event);
        }

        ssc_event_free(&ev);
    }
}

}  // namespace aidl::android::hardware::sensors
