// SPDX-License-Identifier: GPL-3.0-or-later
// android.hardware.gnss.IGnss/default 的服务实现（AIDL V6）。
#pragma once

#include <aidl/android/hardware/gnss/BnGnss.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "AirohaDevice.h"
#include "Extensions.h"
#include "Nmea.h"

namespace aidl::android::hardware::gnss::dby {

class Gnss : public ::aidl::android::hardware::gnss::BnGnss {
  public:
    Gnss();
    ~Gnss() override;

    ndk::ScopedAStatus setCallback(
            const std::shared_ptr<::aidl::android::hardware::gnss::IGnssCallback>& callback)
            override;
    ndk::ScopedAStatus close() override;

    ndk::ScopedAStatus getExtensionPsds(
            std::shared_ptr<::aidl::android::hardware::gnss::IGnssPsds>* out) override;
    ndk::ScopedAStatus getExtensionGnssConfiguration(
            std::shared_ptr<::aidl::android::hardware::gnss::IGnssConfiguration>* out) override;
    ndk::ScopedAStatus getExtensionGnssMeasurement(
            std::shared_ptr<::aidl::android::hardware::gnss::IGnssMeasurementInterface>* out)
            override;
    ndk::ScopedAStatus getExtensionGnssPowerIndication(
            std::shared_ptr<::aidl::android::hardware::gnss::IGnssPowerIndication>* out) override;
    ndk::ScopedAStatus getExtensionGnssBatching(
            std::shared_ptr<::aidl::android::hardware::gnss::IGnssBatching>* out) override;
    ndk::ScopedAStatus getExtensionGnssGeofence(
            std::shared_ptr<::aidl::android::hardware::gnss::IGnssGeofence>* out) override;
    ndk::ScopedAStatus getExtensionGnssNavigationMessage(
            std::shared_ptr<::aidl::android::hardware::gnss::IGnssNavigationMessageInterface>* out)
            override;
    ndk::ScopedAStatus getExtensionAGnss(
            std::shared_ptr<::aidl::android::hardware::gnss::IAGnss>* out) override;
    ndk::ScopedAStatus getExtensionAGnssRil(
            std::shared_ptr<::aidl::android::hardware::gnss::IAGnssRil>* out) override;
    ndk::ScopedAStatus getExtensionGnssDebug(
            std::shared_ptr<::aidl::android::hardware::gnss::IGnssDebug>* out) override;
    ndk::ScopedAStatus getExtensionGnssVisibilityControl(
            std::shared_ptr<::aidl::android::hardware::gnss::visibility_control::
                                    IGnssVisibilityControl>* out) override;
    ndk::ScopedAStatus getExtensionGnssAntennaInfo(
            std::shared_ptr<::aidl::android::hardware::gnss::IGnssAntennaInfo>* out) override;
    ndk::ScopedAStatus getExtensionMeasurementCorrections(
            std::shared_ptr<::aidl::android::hardware::gnss::measurement_corrections::
                                    IMeasurementCorrectionsInterface>* out) override;
    ndk::ScopedAStatus getExtensionGnssAssistanceInterface(
            std::shared_ptr<::aidl::android::hardware::gnss::gnss_assistance::
                                    IGnssAssistanceInterface>* out) override;

    ndk::ScopedAStatus start() override;
    ndk::ScopedAStatus stop() override;
    ndk::ScopedAStatus injectTime(int64_t time_ms, int64_t time_reference_ms,
                                  int32_t uncertainty_ms) override;
    ndk::ScopedAStatus injectLocation(
            const ::aidl::android::hardware::gnss::GnssLocation& location) override;
    ndk::ScopedAStatus injectBestLocation(
            const ::aidl::android::hardware::gnss::GnssLocation& location) override;
    ndk::ScopedAStatus deleteAidingData(
            ::aidl::android::hardware::gnss::IGnss::GnssAidingData aiding_data_flags) override;
    ndk::ScopedAStatus setPositionMode(
            const ::aidl::android::hardware::gnss::IGnss::PositionModeOptions& options) override;
    ndk::ScopedAStatus startSvStatus() override;
    ndk::ScopedAStatus stopSvStatus() override;
    ndk::ScopedAStatus startNmea() override;
    ndk::ScopedAStatus stopNmea() override;

  private:
    void Worker();
    void StopWorker();
    std::shared_ptr<::aidl::android::hardware::gnss::IGnssCallback> Callback();
    void NotifyStatus(::aidl::android::hardware::gnss::IGnssCallback::GnssStatusValue status);
    void ReportLocation(const ParsedLocation& parsed);
    void ReportSatellites(const std::vector<ParsedSatellite>& satellites);
    void ReportNmea(const std::string& sentence);

    AirohaDevice device_;
    NmeaParser parser_;

    std::mutex lifecycle_mutex_;
    std::mutex callback_mutex_;
    std::shared_ptr<::aidl::android::hardware::gnss::IGnssCallback> callback_;
    std::thread worker_;
    std::atomic<bool> running_{false};
    std::atomic<bool> sv_status_active_{false};
    std::atomic<bool> nmea_active_{false};

    std::shared_ptr<DebugState> debug_state_;
    std::shared_ptr<GnssConfigurationStub> configuration_;
    std::shared_ptr<GnssMeasurementStub> measurement_;
    std::shared_ptr<GnssPowerIndicationStub> power_indication_;
    std::shared_ptr<GnssDebugStub> debug_;
    std::shared_ptr<AGnssStub> agnss_;
    std::shared_ptr<AGnssRilStub> agnss_ril_;
    std::shared_ptr<GnssVisibilityControlStub> visibility_control_;
    std::shared_ptr<GnssAntennaInfoStub> antenna_info_;
    std::shared_ptr<GnssPsdsStub> psds_;
    std::shared_ptr<GnssBatchingStub> batching_;
    std::shared_ptr<GnssGeofenceStub> geofence_;
    std::shared_ptr<GnssNavigationMessageStub> navigation_message_;
    std::shared_ptr<MeasurementCorrectionsStub> measurement_corrections_;
    std::shared_ptr<GnssAssistanceStub> assistance_;
};

}  // namespace aidl::android::hardware::gnss::dby
