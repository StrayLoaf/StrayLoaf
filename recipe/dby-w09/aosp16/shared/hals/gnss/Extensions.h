// SPDX-License-Identifier: GPL-3.0-or-later
// IGnss 的配套接口：配置、调试、功耗与暂不支持的扩展都以最小实现应答，
// 保证框架在启动阶段取到的每个非空扩展都有对象可调用。
#pragma once

#include <aidl/android/hardware/gnss/BnAGnss.h>
#include <aidl/android/hardware/gnss/BnAGnssRil.h>
#include <aidl/android/hardware/gnss/BnGnssAntennaInfo.h>
#include <aidl/android/hardware/gnss/BnGnssBatching.h>
#include <aidl/android/hardware/gnss/BnGnssConfiguration.h>
#include <aidl/android/hardware/gnss/BnGnssDebug.h>
#include <aidl/android/hardware/gnss/BnGnssGeofence.h>
#include <aidl/android/hardware/gnss/BnGnssMeasurementInterface.h>
#include <aidl/android/hardware/gnss/BnGnssNavigationMessageInterface.h>
#include <aidl/android/hardware/gnss/BnGnssPowerIndication.h>
#include <aidl/android/hardware/gnss/BnGnssPsds.h>
#include <aidl/android/hardware/gnss/gnss_assistance/BnGnssAssistanceInterface.h>
#include <aidl/android/hardware/gnss/measurement_corrections/BnMeasurementCorrectionsInterface.h>
#include <aidl/android/hardware/gnss/visibility_control/BnGnssVisibilityControl.h>

#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace aidl::android::hardware::gnss::dby {

// 位置回调顺带写入这里，供 IGnssDebug::getDebugData 读取。
struct DebugState {
    std::mutex mutex;
    bool has_location = false;
    double latitude_degrees = 0.0;
    double longitude_degrees = 0.0;
    double altitude_meters = 0.0;
    double horizontal_accuracy_meters = 0.0;
    double vertical_accuracy_meters = 0.0;
    int64_t timestamp_millis = 0;
};

class GnssConfigurationStub : public ::aidl::android::hardware::gnss::BnGnssConfiguration {
  public:
    ndk::ScopedAStatus setSuplVersion(int32_t /*version*/) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setSuplMode(int32_t /*mode*/) override { return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus setLppProfile(int32_t /*profile*/) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setGlonassPositioningProtocol(int32_t /*protocol*/) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setEmergencySuplPdn(bool /*enable*/) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setEsExtensionSec(int32_t /*seconds*/) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setBlocklist(
            const std::vector<::aidl::android::hardware::gnss::BlocklistedSource>& /*blocklist*/)
            override {
        return ndk::ScopedAStatus::ok();
    }
};

class GnssMeasurementStub
    : public ::aidl::android::hardware::gnss::BnGnssMeasurementInterface {
  public:
    ndk::ScopedAStatus setCallback(
            const std::shared_ptr<
                    ::aidl::android::hardware::gnss::IGnssMeasurementCallback>& /*callback*/,
            bool /*enableFullTracking*/, bool /*enableCorrVecOutputs*/) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus close() override { return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus setCallbackWithOptions(
            const std::shared_ptr<
                    ::aidl::android::hardware::gnss::IGnssMeasurementCallback>& /*callback*/,
            const ::aidl::android::hardware::gnss::IGnssMeasurementInterface::Options& /*options*/)
            override {
        return ndk::ScopedAStatus::ok();
    }
};

class GnssPowerIndicationStub
    : public ::aidl::android::hardware::gnss::BnGnssPowerIndication {
  public:
    ndk::ScopedAStatus setCallback(
            const std::shared_ptr<
                    ::aidl::android::hardware::gnss::IGnssPowerIndicationCallback>& callback)
            override;
    ndk::ScopedAStatus requestGnssPowerStats() override;

  private:
    std::mutex mutex_;
    std::shared_ptr<::aidl::android::hardware::gnss::IGnssPowerIndicationCallback> callback_;
};

class GnssDebugStub : public ::aidl::android::hardware::gnss::BnGnssDebug {
  public:
    explicit GnssDebugStub(std::shared_ptr<DebugState> state) : state_(std::move(state)) {}
    ndk::ScopedAStatus getDebugData(
            ::aidl::android::hardware::gnss::IGnssDebug::DebugData* debug_data) override;

  private:
    std::shared_ptr<DebugState> state_;
};

class AGnssStub : public ::aidl::android::hardware::gnss::BnAGnss {
  public:
    ndk::ScopedAStatus setCallback(
            const std::shared_ptr<::aidl::android::hardware::gnss::IAGnssCallback>& /*callback*/)
            override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus dataConnClosed() override { return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus dataConnFailed() override { return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus setServer(
            ::aidl::android::hardware::gnss::IAGnssCallback::AGnssType /*type*/,
            const std::string& /*hostname*/, int32_t /*port*/) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus dataConnOpen(
            int64_t /*network_handle*/, const std::string& /*apn*/,
            ::aidl::android::hardware::gnss::IAGnss::ApnIpType /*apn_ip_type*/) override {
        return ndk::ScopedAStatus::ok();
    }
};

class AGnssRilStub : public ::aidl::android::hardware::gnss::BnAGnssRil {
  public:
    ndk::ScopedAStatus setCallback(
            const std::shared_ptr<::aidl::android::hardware::gnss::IAGnssRilCallback>& /*cb*/)
            override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setRefLocation(
            const ::aidl::android::hardware::gnss::IAGnssRil::AGnssRefLocation& /*location*/)
            override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setSetId(
            ::aidl::android::hardware::gnss::IAGnssRil::SetIdType /*type*/,
            const std::string& /*setid*/) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus updateNetworkState(
            const ::aidl::android::hardware::gnss::IAGnssRil::NetworkAttributes& /*attrs*/)
            override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus injectNiSuplMessageData(const std::vector<uint8_t>& /*msg_data*/,
                                               int32_t /*slot_index*/) override {
        return ndk::ScopedAStatus::ok();
    }
};

class GnssVisibilityControlStub
    : public ::aidl::android::hardware::gnss::visibility_control::BnGnssVisibilityControl {
  public:
    ndk::ScopedAStatus enableNfwLocationAccess(
            const std::vector<std::string>& /*proxy_apps*/) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setCallback(
            const std::shared_ptr<::aidl::android::hardware::gnss::visibility_control::
                                          IGnssVisibilityControlCallback>& /*callback*/) override {
        return ndk::ScopedAStatus::ok();
    }
};

class GnssAntennaInfoStub
    : public ::aidl::android::hardware::gnss::BnGnssAntennaInfo {
  public:
    ndk::ScopedAStatus setCallback(
            const std::shared_ptr<
                    ::aidl::android::hardware::gnss::IGnssAntennaInfoCallback>& /*callback*/)
            override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus close() override { return ndk::ScopedAStatus::ok(); }
};

class GnssPsdsStub : public ::aidl::android::hardware::gnss::BnGnssPsds {
  public:
    ndk::ScopedAStatus setCallback(
            const std::shared_ptr<
                    ::aidl::android::hardware::gnss::IGnssPsdsCallback>& /*callback*/) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus injectPsdsData(
            ::aidl::android::hardware::gnss::PsdsType /*psds_type*/,
            const std::vector<uint8_t>& /*psds_data*/) override {
        return ndk::ScopedAStatus::ok();
    }
};

class GnssBatchingStub : public ::aidl::android::hardware::gnss::BnGnssBatching {
  public:
    ndk::ScopedAStatus init(
            const std::shared_ptr<
                    ::aidl::android::hardware::gnss::IGnssBatchingCallback>& /*callback*/)
            override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getBatchSize(int32_t* size) override {
        *size = 0;
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus start(
            const ::aidl::android::hardware::gnss::IGnssBatching::Options& /*options*/) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus flush() override { return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus stop() override { return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus cleanup() override { return ndk::ScopedAStatus::ok(); }
};

class GnssGeofenceStub : public ::aidl::android::hardware::gnss::BnGnssGeofence {
  public:
    ndk::ScopedAStatus setCallback(
            const std::shared_ptr<
                    ::aidl::android::hardware::gnss::IGnssGeofenceCallback>& /*callback*/)
            override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus addGeofence(int32_t /*geofence_id*/, double /*latitude_degrees*/,
                                   double /*longitude_degrees*/, double /*radius_meters*/,
                                   int32_t /*last_transition*/,
                                   int32_t /*monitor_transitions*/,
                                   int32_t /*notification_responsiveness_ms*/,
                                   int32_t /*unknown_timer_ms*/) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus pauseGeofence(int32_t /*geofence_id*/) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus resumeGeofence(int32_t /*geofence_id*/,
                                      int32_t /*monitor_transitions*/) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus removeGeofence(int32_t /*geofence_id*/) override {
        return ndk::ScopedAStatus::ok();
    }
};

class GnssNavigationMessageStub
    : public ::aidl::android::hardware::gnss::BnGnssNavigationMessageInterface {
  public:
    ndk::ScopedAStatus setCallback(
            const std::shared_ptr<::aidl::android::hardware::gnss::
                                          IGnssNavigationMessageCallback>& /*callback*/) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus close() override { return ndk::ScopedAStatus::ok(); }
};

class MeasurementCorrectionsStub
    : public ::aidl::android::hardware::gnss::measurement_corrections::
              BnMeasurementCorrectionsInterface {
  public:
    ndk::ScopedAStatus setCorrections(
            const ::aidl::android::hardware::gnss::measurement_corrections::
                    MeasurementCorrections& /*corrections*/) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setCallback(
            const std::shared_ptr<::aidl::android::hardware::gnss::measurement_corrections::
                                          IMeasurementCorrectionsCallback>& /*callback*/) override {
        return ndk::ScopedAStatus::ok();
    }
};

class GnssAssistanceStub
    : public ::aidl::android::hardware::gnss::gnss_assistance::BnGnssAssistanceInterface {
  public:
    ndk::ScopedAStatus setCallback(
            const std::shared_ptr<::aidl::android::hardware::gnss::gnss_assistance::
                                          IGnssAssistanceCallback>& /*callback*/) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus injectGnssAssistance(
            const ::aidl::android::hardware::gnss::gnss_assistance::GnssAssistance& /*data*/)
            override {
        return ndk::ScopedAStatus::ok();
    }
};

}  // namespace aidl::android::hardware::gnss::dby
