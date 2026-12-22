// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aidl/android/hardware/usb/gadget/BnUsbGadget.h>
#include <aidl/android/hardware/usb/gadget/GadgetFunction.h>
#include <aidl/android/hardware/usb/gadget/IUsbGadgetCallback.h>

#include <chrono>
#include <mutex>
#include <string>
#include <thread>

namespace aidl::android::hardware::usb::gadget {

class UsbGadget : public BnUsbGadget {
  public:
    static std::shared_ptr<UsbGadget> create() {
        auto gadget = ndk::SharedRefBase::make<UsbGadget>();
        gadget->startMonitor();
        return gadget;
    }

    UsbGadget() = default;

    ndk::ScopedAStatus setCurrentUsbFunctions(int64_t functions,
                                              const std::shared_ptr<IUsbGadgetCallback>& callback,
                                              int64_t timeoutMs, int64_t transactionId) override;
    ndk::ScopedAStatus getCurrentUsbFunctions(
        const std::shared_ptr<IUsbGadgetCallback>& callback, int64_t transactionId) override;
    ndk::ScopedAStatus getUsbSpeed(const std::shared_ptr<IUsbGadgetCallback>& callback,
                                   int64_t transactionId) override;
    ndk::ScopedAStatus reset(const std::shared_ptr<IUsbGadgetCallback>& callback,
                             int64_t transactionId) override;

  private:
    Status applyFunctions(int64_t functions,
                          std::chrono::steady_clock::time_point deadline);
    Status tearDown();
    Status writeUdc(const std::string& value, std::chrono::steady_clock::time_point deadline);
    void startMonitor();
    void monitorLoop();

    std::mutex mMutex;
    int64_t mFunctions = GadgetFunction::NONE;
    bool mApplied = false;
    std::string mUdc;
};

}
