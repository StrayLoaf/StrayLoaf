// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aidl/android/hardware/health/HealthInfo.h>

#include <cstdint>
#include <string>

namespace aidl::android::hardware::health {

enum class ReadStatus { kOk, kMissing, kError };

class PowerSupply {
  public:
    PowerSupply();

    HealthInfo Read() const;

    ReadStatus ChargeCounterUah(int32_t* out) const;
    ReadStatus CurrentNowMicroamps(int32_t* out) const;
    ReadStatus Capacity(int32_t* out) const;
    ReadStatus EnergyCounterNwh(int64_t* out) const;
    ReadStatus ChargeStatus(BatteryStatus* out) const;

  private:
    std::string battery_dir_;
    std::string usb_dir_;
};

}
