// SPDX-License-Identifier: GPL-3.0-or-later
// android.hardware.usb.IUsb/default 的端口 HAL 实现。
//
// 框架的 UsbPortManager 通过它读取端口状态，Settings 的 USB 偏好设置页据
// dataRole 决定功能选项是否可点。本机没有可用的端口来源：dwc3 只有 peripheral
// 模式（设备树 dr_mode），PM8150B 的 Type-C 区未启用，/sys/class/usb_role 为空。
// 因此这里上报一个固定的 UFP/sink 端口，与该硬件的实际能力一致。
//
// 端口角色、数据使能、污染物检测与功率限制在本机都不适用，相应请求经回调
// 回报 NOT_SUPPORTED，AIDL 调用本身返回 EX_UNSUPPORTED_OPERATION；端口名与事务号
// 未知时返回 EX_ILLEGAL_ARGUMENT，避免框架以为请求已经执行。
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

    // 公开只因为 ndk::SharedRefBase::make<>() 要在自己的上下文里构造，外部入口是 create()。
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

    // 回调由框架在启动时注册，查询与上报都经过它。锁保护回调指针的读写。
    std::mutex mMutex;
    std::shared_ptr<IUsbCallback> mCallback;
};

}  // namespace aidl::android::hardware::usb
