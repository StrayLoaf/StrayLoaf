// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aidl/android/hardware/usb/BnUsb.h>
#include <aidl/android/hardware/usb/IUsbCallback.h>
#include <aidl/android/hardware/usb/PortRole.h>
#include <aidl/android/hardware/usb/PortStatus.h>

#include <mutex>
#include <string>

namespace aidl::android::hardware::usb {

class UsbPorts : public BnUsb {
  public:
    static std::shared_ptr<UsbPorts> create() { return ndk::SharedRefBase::make<UsbPorts>(); }

    UsbPorts() = default;

    ndk::ScopedAStatus setCallback(const std::shared_ptr<IUsbCallback>& callback) override;
    ndk::ScopedAStatus queryPortStatus(int64_t transactionId) override;
    ndk::ScopedAStatus switchRole(const std::string& portName, const PortRole& role,
                                  int64_t transactionId) override;
    ndk::ScopedAStatus enableUsbData(const std::string& portName, bool enable,
                                     int64_t transactionId) override;
    ndk::ScopedAStatus enableUsbDataWhileDocked(const std::string& portName,
                                                int64_t transactionId) override;
    ndk::ScopedAStatus enableContaminantPresenceDetection(const std::string& portName, bool enable,
                                                          int64_t transactionId) override;
    ndk::ScopedAStatus limitPowerTransfer(const std::string& portName, bool limit,
                                         int64_t transactionId) override;
    ndk::ScopedAStatus resetUsbPort(const std::string& portName, int64_t transactionId) override;

  private:
    PortStatus portStatus() const;

    std::mutex mMutex;
    std::shared_ptr<IUsbCallback> mCallback;
};

}
