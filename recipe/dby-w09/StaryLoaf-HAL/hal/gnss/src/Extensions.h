// SPDX-License-Identifier: GPL-3.0-or-later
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

namespace aidl::android::hardware::gnss::strayloaf {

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
    ndk::ScopedAStatus setSuplVersion(int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setSuplMode(int32_t) override { return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus setLppProfile(int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setGlonassPositioningProtocol(int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setEmergencySuplPdn(bool) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setEsExtensionSec(int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setBlocklist(
            const std::vector<::aidl::android::hardware::gnss::BlocklistedSource>&)
            override {
        return ndk::ScopedAStatus::ok();
    }
};

class GnssMeasurementStub
    : public ::aidl::android::hardware::gnss::BnGnssMeasurementInterface {
  public:
    ndk::ScopedAStatus setCallback(
            const std::shared_ptr<
                    ::aidl::android::hardware::gnss::IGnssMeasurementCallback>&,
            bool, bool) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus close() override { return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus setCallbackWithOptions(
            const std::shared_ptr<
                    ::aidl::android::hardware::gnss::IGnssMeasurementCallback>&,
            const ::aidl::android::hardware::gnss::IGnssMeasurementInterface::Options&)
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
            const std::shared_ptr<::aidl::android::hardware::gnss::IAGnssCallback>&)
            override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus dataConnClosed() override { return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus dataConnFailed() override { return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus setServer(
            ::aidl::android::hardware::gnss::IAGnssCallback::AGnssType,
            const std::string&, int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus dataConnOpen(
            int64_t, const std::string&,
            ::aidl::android::hardware::gnss::IAGnss::ApnIpType) override {
        return ndk::ScopedAStatus::ok();
    }
};

class AGnssRilStub : public ::aidl::android::hardware::gnss::BnAGnssRil {
  public:
    ndk::ScopedAStatus setCallback(
            const std::shared_ptr<::aidl::android::hardware::gnss::IAGnssRilCallback>&)
            override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setRefLocation(
            const ::aidl::android::hardware::gnss::IAGnssRil::AGnssRefLocation&)
            override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setSetId(
            ::aidl::android::hardware::gnss::IAGnssRil::SetIdType,
            const std::string&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus updateNetworkState(
            const ::aidl::android::hardware::gnss::IAGnssRil::NetworkAttributes&)
            override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus injectNiSuplMessageData(const std::vector<uint8_t>&,
                                               int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
};

class GnssVisibilityControlStub
    : public ::aidl::android::hardware::gnss::visibility_control::BnGnssVisibilityControl {
  public:
    ndk::ScopedAStatus enableNfwLocationAccess(
            const std::vector<std::string>&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setCallback(
            const std::shared_ptr<::aidl::android::hardware::gnss::visibility_control::
                                          IGnssVisibilityControlCallback>&) override {
        return ndk::ScopedAStatus::ok();
    }
};

class GnssAntennaInfoStub
    : public ::aidl::android::hardware::gnss::BnGnssAntennaInfo {
  public:
    ndk::ScopedAStatus setCallback(
            const std::shared_ptr<
                    ::aidl::android::hardware::gnss::IGnssAntennaInfoCallback>&)
            override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus close() override { return ndk::ScopedAStatus::ok(); }
};

class GnssPsdsStub : public ::aidl::android::hardware::gnss::BnGnssPsds {
  public:
    ndk::ScopedAStatus setCallback(
            const std::shared_ptr<
                    ::aidl::android::hardware::gnss::IGnssPsdsCallback>&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus injectPsdsData(
            ::aidl::android::hardware::gnss::PsdsType,
            const std::vector<uint8_t>&) override {
        return ndk::ScopedAStatus::ok();
    }
};

class GnssBatchingStub : public ::aidl::android::hardware::gnss::BnGnssBatching {
  public:
    ndk::ScopedAStatus init(
            const std::shared_ptr<
                    ::aidl::android::hardware::gnss::IGnssBatchingCallback>&)
            override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getBatchSize(int32_t* size) override {
        *size = 0;
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus start(
            const ::aidl::android::hardware::gnss::IGnssBatching::Options&) override {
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
                    ::aidl::android::hardware::gnss::IGnssGeofenceCallback>&)
            override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus addGeofence(int32_t, double,
                                   double, double,
                                   int32_t,
                                   int32_t,
                                   int32_t,
                                   int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus pauseGeofence(int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus resumeGeofence(int32_t,
                                      int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus removeGeofence(int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
};

class GnssNavigationMessageStub
    : public ::aidl::android::hardware::gnss::BnGnssNavigationMessageInterface {
  public:
    ndk::ScopedAStatus setCallback(
            const std::shared_ptr<::aidl::android::hardware::gnss::
                                          IGnssNavigationMessageCallback>&) override {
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
                    MeasurementCorrections&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setCallback(
            const std::shared_ptr<::aidl::android::hardware::gnss::measurement_corrections::
                                          IMeasurementCorrectionsCallback>&) override {
        return ndk::ScopedAStatus::ok();
    }
};

class GnssAssistanceStub
    : public ::aidl::android::hardware::gnss::gnss_assistance::BnGnssAssistanceInterface {
  public:
    ndk::ScopedAStatus setCallback(
            const std::shared_ptr<::aidl::android::hardware::gnss::gnss_assistance::
                                          IGnssAssistanceCallback>&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus injectGnssAssistance(
            const ::aidl::android::hardware::gnss::gnss_assistance::GnssAssistance&)
            override {
        return ndk::ScopedAStatus::ok();
    }
};

}
