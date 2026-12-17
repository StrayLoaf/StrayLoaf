// SPDX-License-Identifier: GPL-3.0-or-later
// IGnss/default 的服务实现：工作线程负责串口读取与 NMEA 解析，binder 事务只
// 更新状态与回调，不把串口 I/O 放进事务路径。
#define LOG_TAG "GnssDby"

#include "Gnss.h"

#include <aidl/android/hardware/gnss/ElapsedRealtime.h>
#include <aidl/android/hardware/gnss/GnssLocation.h>
#include <aidl/android/hardware/gnss/GnssSignalType.h>
#include <android-base/logging.h>

#include <time.h>
#include <unistd.h>
#include <utility>

namespace aidl::android::hardware::gnss::dby {

namespace {

using ::aidl::android::hardware::gnss::ElapsedRealtime;
using ::aidl::android::hardware::gnss::GnssLocation;
using ::aidl::android::hardware::gnss::GnssSignalType;
using ::aidl::android::hardware::gnss::IGnssCallback;

int64_t ElapsedRealtimeNanos() {
    struct timespec ts;
    clock_gettime(CLOCK_BOOTTIME, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

int64_t RealtimeMillis() {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
}

}  // namespace

Gnss::Gnss() {
    debug_state_ = std::make_shared<DebugState>();
    configuration_ = ndk::SharedRefBase::make<GnssConfigurationStub>();
    measurement_ = ndk::SharedRefBase::make<GnssMeasurementStub>();
    power_indication_ = ndk::SharedRefBase::make<GnssPowerIndicationStub>();
    debug_ = ndk::SharedRefBase::make<GnssDebugStub>(debug_state_);
    agnss_ = ndk::SharedRefBase::make<AGnssStub>();
    agnss_ril_ = ndk::SharedRefBase::make<AGnssRilStub>();
    visibility_control_ = ndk::SharedRefBase::make<GnssVisibilityControlStub>();
    antenna_info_ = ndk::SharedRefBase::make<GnssAntennaInfoStub>();
    psds_ = ndk::SharedRefBase::make<GnssPsdsStub>();
    batching_ = ndk::SharedRefBase::make<GnssBatchingStub>();
    geofence_ = ndk::SharedRefBase::make<GnssGeofenceStub>();
    navigation_message_ = ndk::SharedRefBase::make<GnssNavigationMessageStub>();
    measurement_corrections_ = ndk::SharedRefBase::make<MeasurementCorrectionsStub>();
    assistance_ = ndk::SharedRefBase::make<GnssAssistanceStub>();
}

Gnss::~Gnss() {
    StopWorker();
}

ndk::ScopedAStatus Gnss::setCallback(
        const std::shared_ptr<::aidl::android::hardware::gnss::IGnssCallback>& callback) {
    if (!callback) return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        callback_ = callback;
    }

    callback->gnssSetCapabilitiesCb(0);
    IGnssCallback::GnssSystemInfo system_info;
    system_info.yearOfHw = 2021;
    system_info.name = "Airoha AG3335M GNSS";
    callback->gnssSetSystemInfoCb(system_info);

    std::vector<GnssSignalType> signal_types;
    const std::pair<GnssConstellationType, double> kSignals[] = {
            {GnssConstellationType::GPS, 1575420000.0},
            {GnssConstellationType::GLONASS, 1602000000.0},
            {GnssConstellationType::GALILEO, 1575420000.0},
            {GnssConstellationType::BEIDOU, 1561098000.0},
            // 固件 PAIR067 默认打开 QZSS，L1 C/A 与 GPS 同频。
            {GnssConstellationType::QZSS, 1575420000.0},
    };
    for (const auto& [constellation, frequency] : kSignals) {
        GnssSignalType type;
        type.constellation = constellation;
        type.carrierFrequencyHz = frequency;
        type.codeType = GnssSignalType::CODE_TYPE_C;
        signal_types.push_back(std::move(type));
    }
    callback->gnssSetSignalTypeCapabilitiesCb(signal_types);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::close() {
    StopWorker();
    std::lock_guard<std::mutex> lock(callback_mutex_);
    callback_.reset();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionPsds(
        std::shared_ptr<::aidl::android::hardware::gnss::IGnssPsds>* out) {
    if (!out) return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    *out = psds_;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionGnssConfiguration(
        std::shared_ptr<::aidl::android::hardware::gnss::IGnssConfiguration>* out) {
    if (!out) return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    *out = configuration_;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionGnssMeasurement(
        std::shared_ptr<::aidl::android::hardware::gnss::IGnssMeasurementInterface>* out) {
    if (!out) return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    *out = measurement_;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionGnssPowerIndication(
        std::shared_ptr<::aidl::android::hardware::gnss::IGnssPowerIndication>* out) {
    if (!out) return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    *out = power_indication_;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionGnssBatching(
        std::shared_ptr<::aidl::android::hardware::gnss::IGnssBatching>* out) {
    if (!out) return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    *out = batching_;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionGnssGeofence(
        std::shared_ptr<::aidl::android::hardware::gnss::IGnssGeofence>* out) {
    if (!out) return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    *out = geofence_;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionGnssNavigationMessage(
        std::shared_ptr<::aidl::android::hardware::gnss::IGnssNavigationMessageInterface>* out) {
    if (!out) return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    *out = navigation_message_;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionAGnss(
        std::shared_ptr<::aidl::android::hardware::gnss::IAGnss>* out) {
    if (!out) return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    *out = agnss_;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionAGnssRil(
        std::shared_ptr<::aidl::android::hardware::gnss::IAGnssRil>* out) {
    if (!out) return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    *out = agnss_ril_;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionGnssDebug(
        std::shared_ptr<::aidl::android::hardware::gnss::IGnssDebug>* out) {
    if (!out) return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    *out = debug_;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionGnssVisibilityControl(
        std::shared_ptr<::aidl::android::hardware::gnss::visibility_control::IGnssVisibilityControl>*
                out) {
    if (!out) return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    *out = visibility_control_;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionGnssAntennaInfo(
        std::shared_ptr<::aidl::android::hardware::gnss::IGnssAntennaInfo>* out) {
    if (!out) return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    *out = antenna_info_;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionMeasurementCorrections(
        std::shared_ptr<::aidl::android::hardware::gnss::measurement_corrections::
                                IMeasurementCorrectionsInterface>* out) {
    if (!out) return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    *out = measurement_corrections_;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionGnssAssistanceInterface(
        std::shared_ptr<::aidl::android::hardware::gnss::gnss_assistance::IGnssAssistanceInterface>*
                out) {
    if (!out) return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    *out = assistance_;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::start() {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (running_) return ndk::ScopedAStatus::ok();
    running_ = true;
    parser_.Reset();
    if (worker_.joinable()) worker_.join();
    worker_ = std::thread([this]() { Worker(); });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::stop() {
    StopWorker();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::injectTime(int64_t, int64_t, int32_t) {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::injectLocation(const GnssLocation&) {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::injectBestLocation(const GnssLocation&) {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::deleteAidingData(
        ::aidl::android::hardware::gnss::IGnss::GnssAidingData) {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::setPositionMode(
        const ::aidl::android::hardware::gnss::IGnss::PositionModeOptions&) {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::startSvStatus() {
    sv_status_active_ = true;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::stopSvStatus() {
    sv_status_active_ = false;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::startNmea() {
    nmea_active_ = true;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::stopNmea() {
    nmea_active_ = false;
    return ndk::ScopedAStatus::ok();
}

void Gnss::StopWorker() {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    running_ = false;
    if (worker_.joinable()) worker_.join();
    device_.Stop();
}

std::shared_ptr<IGnssCallback> Gnss::Callback() {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    return callback_;
}

void Gnss::NotifyStatus(IGnssCallback::GnssStatusValue status) {
    auto callback = Callback();
    if (callback) callback->gnssStatusCb(status);
}

void Gnss::ReportLocation(const ParsedLocation& parsed) {
    auto callback = Callback();
    if (!callback) return;

    GnssLocation location;
    location.gnssLocationFlags = parsed.gnss_location_flags;
    location.latitudeDegrees = parsed.latitude_degrees;
    location.longitudeDegrees = parsed.longitude_degrees;
    location.altitudeMeters = parsed.altitude_meters;
    location.speedMetersPerSec = parsed.speed_meters_per_sec;
    location.bearingDegrees = parsed.bearing_degrees;
    location.horizontalAccuracyMeters = parsed.horizontal_accuracy_meters;
    location.verticalAccuracyMeters = parsed.vertical_accuracy_meters;
    location.timestampMillis =
            parsed.timestamp_millis > 0 ? parsed.timestamp_millis : RealtimeMillis();
    location.elapsedRealtime.flags = static_cast<int32_t>(ElapsedRealtime::HAS_TIMESTAMP_NS) |
                                     static_cast<int32_t>(ElapsedRealtime::HAS_TIME_UNCERTAINTY_NS);
    location.elapsedRealtime.timestampNs = ElapsedRealtimeNanos();
    location.elapsedRealtime.timeUncertaintyNs = 1.0e6;

    {
        std::lock_guard<std::mutex> lock(debug_state_->mutex);
        debug_state_->has_location = true;
        debug_state_->latitude_degrees = parsed.latitude_degrees;
        debug_state_->longitude_degrees = parsed.longitude_degrees;
        debug_state_->altitude_meters = parsed.altitude_meters;
        debug_state_->horizontal_accuracy_meters = parsed.horizontal_accuracy_meters;
        debug_state_->vertical_accuracy_meters = parsed.vertical_accuracy_meters;
        debug_state_->timestamp_millis = location.timestampMillis;
    }
    callback->gnssLocationCb(location);
}

void Gnss::ReportSatellites(const std::vector<ParsedSatellite>& satellites) {
    auto callback = Callback();
    if (!callback) return;

    std::vector<IGnssCallback::GnssSvInfo> infos;
    infos.reserve(satellites.size());
    for (const auto& satellite : satellites) {
        IGnssCallback::GnssSvInfo info;
        info.svid = satellite.svid;
        info.constellation = satellite.constellation;
        info.cN0Dbhz = satellite.cn0_db_hz;
        info.basebandCN0DbHz = satellite.cn0_db_hz;
        info.elevationDegrees = satellite.elevation_degrees;
        info.azimuthDegrees = satellite.azimuth_degrees;
        info.carrierFrequencyHz = 0;
        info.svFlag = static_cast<int32_t>(satellite.used_in_fix
                                                   ? IGnssCallback::GnssSvFlags::USED_IN_FIX
                                                   : IGnssCallback::GnssSvFlags::NONE);
        infos.push_back(info);
    }
    callback->gnssSvStatusCb(infos);
}

void Gnss::ReportNmea(const std::string& sentence) {
    auto callback = Callback();
    if (!callback) return;
    std::string line = sentence + "\r\n";
    callback->gnssNmeaCb(ElapsedRealtimeNanos() / 1000000LL, line);
}

void Gnss::Worker() {
    while (running_) {
        if (!device_.Start()) {
            if (!running_) break;
            LOG(ERROR) << "AG3335 初始化失败，稍后重试";
            for (int i = 0; i < 10 && running_; ++i) usleep(50000);
            continue;
        }

        parser_.Reset();
        NotifyStatus(IGnssCallback::GnssStatusValue::ENGINE_ON);
        NotifyStatus(IGnssCallback::GnssStatusValue::SESSION_BEGIN);

        while (running_) {
            std::string line;
            auto result = device_.ReadLine(&line, 200);
            if (result == AirohaDevice::ReadResult::kTimeout) continue;
            if (result == AirohaDevice::ReadResult::kError) {
                LOG(WARNING) << "AG3335 串口读取失败，重新初始化";
                break;
            }
            if (!IsStandardNmea(line)) continue;

            if (nmea_active_) ReportNmea(line);
            ParsedLocation location;
            std::vector<ParsedSatellite> satellites;
            auto event = parser_.Parse(line, &location, &satellites);
            if (event == NmeaParser::Event::kLocation) {
                ReportLocation(location);
            } else if (event == NmeaParser::Event::kSatellites && sv_status_active_) {
                ReportSatellites(satellites);
            }
        }

        NotifyStatus(IGnssCallback::GnssStatusValue::SESSION_END);
        NotifyStatus(IGnssCallback::GnssStatusValue::ENGINE_OFF);
        device_.Stop();
    }
    device_.Stop();
}

}  // namespace aidl::android::hardware::gnss::dby
