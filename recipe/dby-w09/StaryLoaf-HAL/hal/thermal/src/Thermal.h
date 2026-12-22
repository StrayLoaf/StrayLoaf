// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aidl/android/hardware/thermal/BnThermal.h>

#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace aidl::android::hardware::thermal::impl::strayloaf {

class Thermal final : public BnThermal {
  public:
    Thermal();

    ndk::ScopedAStatus getCoolingDevices(std::vector<CoolingDevice>* out_devices) override;
    ndk::ScopedAStatus getCoolingDevicesWithType(
            CoolingType in_type, std::vector<CoolingDevice>* out_devices) override;
    ndk::ScopedAStatus getTemperatures(std::vector<Temperature>* out_temperatures) override;
    ndk::ScopedAStatus getTemperaturesWithType(
            TemperatureType in_type, std::vector<Temperature>* out_temperatures) override;
    ndk::ScopedAStatus getTemperatureThresholds(
            std::vector<TemperatureThreshold>* out_thresholds) override;
    ndk::ScopedAStatus getTemperatureThresholdsWithType(
            TemperatureType in_type, std::vector<TemperatureThreshold>* out_thresholds) override;
    ndk::ScopedAStatus registerThermalChangedCallback(
            const std::shared_ptr<IThermalChangedCallback>& in_callback) override;
    ndk::ScopedAStatus registerThermalChangedCallbackWithType(
            const std::shared_ptr<IThermalChangedCallback>& in_callback,
            TemperatureType in_type) override;
    ndk::ScopedAStatus unregisterThermalChangedCallback(
            const std::shared_ptr<IThermalChangedCallback>& in_callback) override;
    ndk::ScopedAStatus registerCoolingDeviceChangedCallbackWithType(
            const std::shared_ptr<ICoolingDeviceChangedCallback>& in_callback,
            CoolingType in_type) override;
    ndk::ScopedAStatus unregisterCoolingDeviceChangedCallback(
            const std::shared_ptr<ICoolingDeviceChangedCallback>& in_callback) override;
    ndk::ScopedAStatus forecastSkinTemperature(int32_t forecastSeconds,
                                               float* aidl_return) override;

  private:
    struct Sensor {
        std::string path;
        std::string name;
        TemperatureType type;
    };
    struct Cooling {
        std::string path;
        std::string name;
        CoolingType type;
    };

    ndk::ScopedAStatus registerThermalCallbackLocked(
            const std::shared_ptr<IThermalChangedCallback>& callback);
    ndk::ScopedAStatus unregisterThermalCallbackLocked(
            const std::shared_ptr<IThermalChangedCallback>& callback);
    ndk::ScopedAStatus registerCoolingCallbackLocked(
            const std::shared_ptr<ICoolingDeviceChangedCallback>& callback);
    ndk::ScopedAStatus unregisterCoolingCallbackLocked(
            const std::shared_ptr<ICoolingDeviceChangedCallback>& callback);

    std::vector<Sensor> sensors_;
    std::vector<Cooling> coolings_;
    std::mutex thermalCallbackMutex_;
    std::vector<std::shared_ptr<IThermalChangedCallback>> thermalCallbacks_;
    std::mutex coolingCallbackMutex_;
    std::vector<std::shared_ptr<ICoolingDeviceChangedCallback>> coolingCallbacks_;
};

}
