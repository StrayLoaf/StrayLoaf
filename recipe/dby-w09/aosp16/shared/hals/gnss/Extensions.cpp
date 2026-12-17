// SPDX-License-Identifier: GPL-3.0-or-later
// IGnss 配套接口中需要维护状态的两份实现：功耗统计与调试数据。
#include "Extensions.h"

#include <time.h>

namespace aidl::android::hardware::gnss::dby {

namespace {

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

ndk::ScopedAStatus GnssPowerIndicationStub::setCallback(
        const std::shared_ptr<
                ::aidl::android::hardware::gnss::IGnssPowerIndicationCallback>& callback) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        callback_ = callback;
    }
    if (callback) {
        callback->setCapabilitiesCb(
                ::aidl::android::hardware::gnss::IGnssPowerIndicationCallback::CAPABILITY_TOTAL);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus GnssPowerIndicationStub::requestGnssPowerStats() {
    std::shared_ptr<::aidl::android::hardware::gnss::IGnssPowerIndicationCallback> callback;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        callback = callback_;
    }
    if (!callback) return ndk::ScopedAStatus::ok();

    ::aidl::android::hardware::gnss::GnssPowerStats stats;
    stats.elapsedRealtime.flags =
            static_cast<int32_t>(::aidl::android::hardware::gnss::ElapsedRealtime::HAS_TIMESTAMP_NS) |
            static_cast<int32_t>(
                    ::aidl::android::hardware::gnss::ElapsedRealtime::HAS_TIME_UNCERTAINTY_NS);
    stats.elapsedRealtime.timestampNs = ElapsedRealtimeNanos();
    stats.elapsedRealtime.timeUncertaintyNs = 1.0e6;
    stats.totalEnergyMilliJoule = 0.0;
    stats.singlebandTrackingModeEnergyMilliJoule = 0.0;
    stats.multibandTrackingModeEnergyMilliJoule = 0.0;
    stats.singlebandAcquisitionModeEnergyMilliJoule = 0.0;
    stats.multibandAcquisitionModeEnergyMilliJoule = 0.0;
    callback->gnssPowerStatsCb(stats);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus GnssDebugStub::getDebugData(
        ::aidl::android::hardware::gnss::IGnssDebug::DebugData* debug_data) {
    if (!debug_data) return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    debug_data->position = {};
    debug_data->time = {};
    debug_data->satelliteDataArray.clear();

    bool has_location = false;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        has_location = state_->has_location;
        debug_data->position.valid = has_location;
        if (has_location) {
            debug_data->position.latitudeDegrees = state_->latitude_degrees;
            debug_data->position.longitudeDegrees = state_->longitude_degrees;
            debug_data->position.altitudeMeters = static_cast<float>(state_->altitude_meters);
            debug_data->position.horizontalAccuracyMeters = state_->horizontal_accuracy_meters;
            debug_data->position.verticalAccuracyMeters = state_->vertical_accuracy_meters;
        }
    }
    debug_data->position.ageSeconds = 0.0f;
    debug_data->time.timeEstimateMs = RealtimeMillis();
    debug_data->time.timeUncertaintyNs = 1000.0f;
    debug_data->time.frequencyUncertaintyNsPerSec = 0.0f;
    return ndk::ScopedAStatus::ok();
}

}  // namespace aidl::android::hardware::gnss::dby
