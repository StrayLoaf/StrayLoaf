// SPDX-License-Identifier: GPL-3.0-or-later
#include "Thermal.h"

#include <android/log.h>

#include <dirent.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string_view>
#include <utility>

namespace aidl::android::hardware::thermal::impl::strayloaf {

namespace {

constexpr const char* kTag = "thermal_strayloaf";
constexpr const char* kThermalClass = "/sys/class/thermal";

void LogError(const std::string& message) {
    __android_log_print(ANDROID_LOG_ERROR, kTag, "%s", message.c_str());
}

std::string ReadAttr(const std::string& path) {
    std::ifstream file(path);
    if (!file) return {};
    std::string value;
    std::getline(file, value);
    const size_t first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const size_t last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

std::optional<int64_t> ParseInt(const std::string& text) {
    if (text.empty()) return std::nullopt;
    errno = 0;
    char* end = nullptr;
    const long long value = std::strtoll(text.c_str(), &end, 10);
    if (errno != 0 || end == text.c_str() || *end != '\0') return std::nullopt;
    return static_cast<int64_t>(value);
}

std::vector<std::string> ListEntries(std::string_view prefix) {
    std::vector<std::string> entries;
    DIR* dir = opendir(kThermalClass);
    if (dir == nullptr) {
        LogError(std::string("open ") + kThermalClass + " failed: " + std::strerror(errno));
        return entries;
    }
    while (const dirent* entry = readdir(dir)) {
        const std::string_view name(entry->d_name);
        if (name.starts_with(prefix)) entries.emplace_back(name);
    }
    closedir(dir);
    std::sort(entries.begin(), entries.end());
    return entries;
}

TemperatureType SensorType(std::string_view type) {
    if (type.find("battery") != std::string_view::npos) return TemperatureType::BATTERY;
    if (type.find("gpu") != std::string_view::npos) return TemperatureType::GPU;
    if (type.find("cpu") != std::string_view::npos ||
        type.find("cpuss") != std::string_view::npos ||
        type.find("soc") != std::string_view::npos)
        return TemperatureType::SOC;
    if (type.find("skin") != std::string_view::npos) return TemperatureType::SKIN;
    if (type.find("camera") != std::string_view::npos) return TemperatureType::CAMERA;
    if (type.find("npu") != std::string_view::npos) return TemperatureType::NPU;
    if (type.find("wifi") != std::string_view::npos ||
        type.find("ath11k") != std::string_view::npos)
        return TemperatureType::WIFI;
    return TemperatureType::UNKNOWN;
}

CoolingType CoolingDeviceType(std::string_view type) {
    if (type.find("cpu") != std::string_view::npos) return CoolingType::CPU;
    if (type.find("gpu") != std::string_view::npos) return CoolingType::GPU;
    if (type.find("wifi") != std::string_view::npos ||
        type.find("ath11k") != std::string_view::npos)
        return CoolingType::WIFI;
    if (type.find("battery") != std::string_view::npos) return CoolingType::BATTERY;
    return CoolingType::COMPONENT;
}

std::optional<float> ReadTemperature(const std::string& path) {
    const auto value = ParseInt(ReadAttr(path + "/temp"));
    if (!value) return std::nullopt;
    return static_cast<float>(*value) / 1000.0f;
}

std::optional<int64_t> ReadCurState(const std::string& path) {
    return ParseInt(ReadAttr(path + "/cur_state"));
}

bool SameCallback(const std::shared_ptr<IThermalChangedCallback>& left,
                  const std::shared_ptr<IThermalChangedCallback>& right) {
    return left->asBinder() == right->asBinder();
}

bool SameCallback(const std::shared_ptr<ICoolingDeviceChangedCallback>& left,
                  const std::shared_ptr<ICoolingDeviceChangedCallback>& right) {
    return left->asBinder() == right->asBinder();
}

}

Thermal::Thermal() {
    for (const std::string& name : ListEntries("thermal_zone")) {
        const std::string path = std::string(kThermalClass) + "/" + name;
        const std::string type = ReadAttr(path + "/type");
        if (type.empty()) continue;
        sensors_.push_back(Sensor{path, type, SensorType(type)});
    }
    for (const std::string& name : ListEntries("cooling_device")) {
        const std::string path = std::string(kThermalClass) + "/" + name;
        const std::string type = ReadAttr(path + "/type");
        if (type.empty()) continue;
        coolings_.push_back(Cooling{path, type, CoolingDeviceType(type)});
    }
    __android_log_print(ANDROID_LOG_INFO, kTag, "thermal sysfs: %zu sensors, %zu cooling devices",
                        sensors_.size(), coolings_.size());
}

ndk::ScopedAStatus Thermal::getTemperatures(std::vector<Temperature>* out_temperatures) {
    out_temperatures->clear();
    for (const Sensor& sensor : sensors_) {
        Temperature item{};
        item.type = sensor.type;
        item.name = sensor.name;
        item.value = ReadTemperature(sensor.path).value_or(NAN);
        item.throttlingStatus = ThrottlingSeverity::NONE;
        out_temperatures->push_back(std::move(item));
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Thermal::getTemperaturesWithType(
        TemperatureType in_type, std::vector<Temperature>* out_temperatures) {
    out_temperatures->clear();
    for (const Sensor& sensor : sensors_) {
        if (sensor.type != in_type) continue;
        Temperature item{};
        item.type = sensor.type;
        item.name = sensor.name;
        item.value = ReadTemperature(sensor.path).value_or(NAN);
        item.throttlingStatus = ThrottlingSeverity::NONE;
        out_temperatures->push_back(std::move(item));
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Thermal::getCoolingDevices(std::vector<CoolingDevice>* out_devices) {
    out_devices->clear();
    for (const Cooling& cooling : coolings_) {
        CoolingDevice item{};
        item.type = cooling.type;
        item.name = cooling.name;
        item.value = ReadCurState(cooling.path).value_or(0);
        out_devices->push_back(std::move(item));
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Thermal::getCoolingDevicesWithType(
        CoolingType in_type, std::vector<CoolingDevice>* out_devices) {
    out_devices->clear();
    for (const Cooling& cooling : coolings_) {
        if (cooling.type != in_type) continue;
        CoolingDevice item{};
        item.type = cooling.type;
        item.name = cooling.name;
        item.value = ReadCurState(cooling.path).value_or(0);
        out_devices->push_back(std::move(item));
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Thermal::getTemperatureThresholds(
        std::vector<TemperatureThreshold>* out_thresholds) {
    out_thresholds->clear();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Thermal::getTemperatureThresholdsWithType(
        TemperatureType, std::vector<TemperatureThreshold>* out_thresholds) {
    out_thresholds->clear();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Thermal::registerThermalCallbackLocked(
        const std::shared_ptr<IThermalChangedCallback>& callback) {
    if (callback == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    for (const auto& existing : thermalCallbacks_) {
        if (SameCallback(existing, callback)) {
            return ndk::ScopedAStatus::fromExceptionCodeWithMessage(
                    EX_ILLEGAL_ARGUMENT, "Callback already registered");
        }
    }
    thermalCallbacks_.push_back(callback);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Thermal::unregisterThermalCallbackLocked(
        const std::shared_ptr<IThermalChangedCallback>& callback) {
    if (callback == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    const auto it = std::find_if(thermalCallbacks_.begin(), thermalCallbacks_.end(),
                                 [&](const auto& existing) {
                                     return SameCallback(existing, callback);
                                 });
    if (it == thermalCallbacks_.end()) {
        return ndk::ScopedAStatus::fromExceptionCodeWithMessage(
                EX_ILLEGAL_ARGUMENT, "Callback not registered");
    }
    thermalCallbacks_.erase(it);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Thermal::registerThermalChangedCallback(
        const std::shared_ptr<IThermalChangedCallback>& in_callback) {
    std::lock_guard lock(thermalCallbackMutex_);
    return registerThermalCallbackLocked(in_callback);
}

ndk::ScopedAStatus Thermal::registerThermalChangedCallbackWithType(
        const std::shared_ptr<IThermalChangedCallback>& in_callback, TemperatureType) {
    std::lock_guard lock(thermalCallbackMutex_);
    return registerThermalCallbackLocked(in_callback);
}

ndk::ScopedAStatus Thermal::unregisterThermalChangedCallback(
        const std::shared_ptr<IThermalChangedCallback>& in_callback) {
    std::lock_guard lock(thermalCallbackMutex_);
    return unregisterThermalCallbackLocked(in_callback);
}

ndk::ScopedAStatus Thermal::registerCoolingCallbackLocked(
        const std::shared_ptr<ICoolingDeviceChangedCallback>& callback) {
    if (callback == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    for (const auto& existing : coolingCallbacks_) {
        if (SameCallback(existing, callback)) {
            return ndk::ScopedAStatus::fromExceptionCodeWithMessage(
                    EX_ILLEGAL_ARGUMENT, "Callback already registered");
        }
    }
    coolingCallbacks_.push_back(callback);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Thermal::unregisterCoolingCallbackLocked(
        const std::shared_ptr<ICoolingDeviceChangedCallback>& callback) {
    if (callback == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    const auto it = std::find_if(coolingCallbacks_.begin(), coolingCallbacks_.end(),
                                 [&](const auto& existing) {
                                     return SameCallback(existing, callback);
                                 });
    if (it == coolingCallbacks_.end()) {
        return ndk::ScopedAStatus::fromExceptionCodeWithMessage(
                EX_ILLEGAL_ARGUMENT, "Callback not registered");
    }
    coolingCallbacks_.erase(it);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Thermal::registerCoolingDeviceChangedCallbackWithType(
        const std::shared_ptr<ICoolingDeviceChangedCallback>& in_callback, CoolingType) {
    std::lock_guard lock(coolingCallbackMutex_);
    return registerCoolingCallbackLocked(in_callback);
}

ndk::ScopedAStatus Thermal::unregisterCoolingDeviceChangedCallback(
        const std::shared_ptr<ICoolingDeviceChangedCallback>& in_callback) {
    std::lock_guard lock(coolingCallbackMutex_);
    return unregisterCoolingCallbackLocked(in_callback);
}

ndk::ScopedAStatus Thermal::forecastSkinTemperature(int32_t forecastSeconds, float* aidl_return) {
    if (forecastSeconds < 0) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    *aidl_return = NAN;
    return ndk::ScopedAStatus::fromExceptionCodeWithMessage(
            EX_UNSUPPORTED_OPERATION, "Skin temperature forecast unsupported");
}

}
