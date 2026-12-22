// SPDX-License-Identifier: GPL-3.0-or-later
#include "PowerSupply.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/strings.h>

#include <cerrno>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace aidl::android::hardware::health {

namespace {

constexpr const char* kSysfsRoot = "/sys/class/power_supply";

ReadStatus ReadText(const std::string& path, std::string* out) {
    if (!::android::base::ReadFileToString(path, out)) {
        const int err = errno;
        if (err == ENOENT || err == ENOTDIR) return ReadStatus::kMissing;
        LOG(WARNING) << "读取 " << path << " 失败：" << strerror(err);
        return ReadStatus::kError;
    }
    *out = ::android::base::Trim(*out);
    return ReadStatus::kOk;
}

ReadStatus ReadInt(const std::string& path, int64_t* out) {
    std::string text;
    const ReadStatus status = ReadText(path, &text);
    if (status != ReadStatus::kOk) return status;
    if (!::android::base::ParseInt(text, out)) {
        LOG(WARNING) << path << " 的内容不是整数：" << text;
        return ReadStatus::kError;
    }
    return ReadStatus::kOk;
}

std::optional<BatteryStatus> MapStatus(std::string_view text) {
    if (text == "Unknown") return BatteryStatus::UNKNOWN;
    if (text == "Charging") return BatteryStatus::CHARGING;
    if (text == "Discharging") return BatteryStatus::DISCHARGING;
    if (text == "Not charging") return BatteryStatus::NOT_CHARGING;
    if (text == "Full") return BatteryStatus::FULL;
    LOG(WARNING) << "未知的电池状态：" << text;
    return std::nullopt;
}

std::optional<BatteryHealth> MapHealth(std::string_view text) {
    if (text == "Unknown") return BatteryHealth::UNKNOWN;
    if (text == "Good" || text == "Warm" || text == "Cool") return BatteryHealth::GOOD;
    if (text == "Overheat" || text == "Hot") return BatteryHealth::OVERHEAT;
    if (text == "Dead") return BatteryHealth::DEAD;
    if (text == "Over voltage") return BatteryHealth::OVER_VOLTAGE;
    if (text == "Unspecified failure") return BatteryHealth::UNSPECIFIED_FAILURE;
    if (text == "Cold") return BatteryHealth::COLD;
    if (text == "Calibration required") return BatteryHealth::INCONSISTENT;
    LOG(WARNING) << "未知的电池健康状态：" << text;
    return std::nullopt;
}

}

PowerSupply::PowerSupply()
    : battery_dir_(std::string(kSysfsRoot) + "/battery"),
      usb_dir_(std::string(kSysfsRoot) + "/usb") {}

HealthInfo PowerSupply::Read() const {
    HealthInfo info{};
    info.batteryCapacityLevel = BatteryCapacityLevel::UNSUPPORTED;
    info.batteryChargeTimeToFullNowSeconds =
            HealthInfo::BATTERY_CHARGE_TIME_TO_FULL_NOW_SECONDS_UNSUPPORTED;
    info.batteryStatus = BatteryStatus::UNKNOWN;
    info.batteryHealth = BatteryHealth::UNKNOWN;
    info.batteryHealthData = std::nullopt;

    int64_t value = 0;
    std::string text;

    if (ReadInt(battery_dir_ + "/present", &value) == ReadStatus::kOk) {
        info.batteryPresent = value != 0;
    }
    if (ReadInt(battery_dir_ + "/capacity", &value) == ReadStatus::kOk) {
        info.batteryLevel = static_cast<int32_t>(value);
    }
    if (ReadInt(battery_dir_ + "/voltage_now", &value) == ReadStatus::kOk) {
        info.batteryVoltageMillivolts = static_cast<int32_t>(value / 1000);
    }
    if (ReadInt(battery_dir_ + "/current_now", &value) == ReadStatus::kOk) {
        info.batteryCurrentMicroamps = static_cast<int32_t>(value);
    }
    if (ReadInt(battery_dir_ + "/temp", &value) == ReadStatus::kOk) {
        info.batteryTemperatureTenthsCelsius = static_cast<int32_t>(value);
    }
    if (ReadInt(battery_dir_ + "/charge_now", &value) == ReadStatus::kOk) {
        info.batteryChargeCounterUah = static_cast<int32_t>(value);
    }
    if (ReadInt(battery_dir_ + "/charge_full", &value) == ReadStatus::kOk) {
        info.batteryFullChargeUah = static_cast<int32_t>(value);
    }
    if (ReadInt(battery_dir_ + "/charge_full_design", &value) == ReadStatus::kOk &&
        value >= 100000 && value < 100000000) {
        info.batteryFullChargeDesignCapacityUah = static_cast<int32_t>(value);
    }
    if (ReadText(battery_dir_ + "/status", &text) == ReadStatus::kOk) {
        if (auto status = MapStatus(text)) info.batteryStatus = *status;
    }
    if (ReadText(battery_dir_ + "/health", &text) == ReadStatus::kOk) {
        if (auto health = MapHealth(text)) info.batteryHealth = *health;
    }
    if (ReadText(battery_dir_ + "/technology", &text) == ReadStatus::kOk) {
        info.batteryTechnology = text;
    }
    if (ReadInt(usb_dir_ + "/online", &value) == ReadStatus::kOk) {
        info.chargerUsbOnline = value != 0;
    }

    return info;
}

ReadStatus PowerSupply::ChargeCounterUah(int32_t* out) const {
    int64_t value = 0;
    const ReadStatus status = ReadInt(battery_dir_ + "/charge_now", &value);
    if (status == ReadStatus::kOk) *out = static_cast<int32_t>(value);
    return status;
}

ReadStatus PowerSupply::CurrentNowMicroamps(int32_t* out) const {
    int64_t value = 0;
    const ReadStatus status = ReadInt(battery_dir_ + "/current_now", &value);
    if (status == ReadStatus::kOk) *out = static_cast<int32_t>(value);
    return status;
}

ReadStatus PowerSupply::Capacity(int32_t* out) const {
    int64_t value = 0;
    const ReadStatus status = ReadInt(battery_dir_ + "/capacity", &value);
    if (status == ReadStatus::kOk) *out = static_cast<int32_t>(value);
    return status;
}

ReadStatus PowerSupply::EnergyCounterNwh(int64_t* out) const {
    int64_t value = 0;
    const ReadStatus status = ReadInt(battery_dir_ + "/energy_now", &value);
    if (status == ReadStatus::kOk) *out = value * 1000;
    return status;
}

ReadStatus PowerSupply::ChargeStatus(BatteryStatus* out) const {
    std::string text;
    const ReadStatus status = ReadText(battery_dir_ + "/status", &text);
    if (status != ReadStatus::kOk) return status;
    auto mapped = MapStatus(text);
    if (!mapped) return ReadStatus::kError;
    *out = *mapped;
    return ReadStatus::kOk;
}

}
