// SPDX-License-Identifier: GPL-3.0-or-later
// android.hardware.usb.IUsb/default 的实现。
//
// 只有一个 port0，能力固定为 UFP/sink。理由是硬件本身如此：dwc3 的 dr_mode 是
// peripheral，板级设备树没有启用 PM8150B 的 Type-C 区，内核也没有注册 usb_role
// 端口，因此不存在可观测的角色切换。把所有切换请求回报为 NOT_SUPPORTED，比回报
// 成功后让框架以为角色已改更接近真实。
#include "UsbPorts.h"

#include <android-base/logging.h>

namespace aidl::android::hardware::usb {

namespace {

// 端口名由本实现自定，框架只把它当作标识，贯穿 UsbPort 的 id 与日志。
constexpr char kPortName[] = "port0";

}  // namespace

PortStatus UsbPorts::portStatus() const {
    PortStatus status;
    status.portName = kPortName;
    status.currentDataRole = PortDataRole::DEVICE;
    status.currentPowerRole = PortPowerRole::SINK;
    // isConnected() 在框架侧按 currentMode != NONE 判定，Settings 只挑已连接的端口。
    status.currentMode = PortMode::UFP;
    status.canChangeMode = false;
    status.canChangeDataRole = false;
    status.canChangePowerRole = false;
    status.supportedModes = {PortMode::UFP};
    status.supportedContaminantProtectionModes = {};
    status.supportsEnableContaminantPresenceProtection = false;
    status.supportsEnableContaminantPresenceDetection = false;
    status.usbDataStatus = {UsbDataStatus::ENABLED};
    status.powerTransferLimited = false;
    status.powerBrickStatus = PowerBrickStatus::UNKNOWN;
    status.supportsComplianceWarnings = false;
    status.complianceWarnings = {};
    status.plugOrientation = PlugOrientation::UNKNOWN;
    status.supportedAltModes = {};
    return status;
}

ndk::ScopedAStatus UsbPorts::setCallback(const std::shared_ptr<IUsbCallback>& callback) {
    std::lock_guard<std::mutex> lock(mMutex);
    mCallback = callback;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus UsbPorts::queryPortStatus(int64_t transactionId) {
    std::lock_guard<std::mutex> lock(mMutex);
    if (mCallback == nullptr) {
        // 框架先 setCallback 再 queryPortStatus；这里只记录，不构造错误路径。
        LOG(WARNING) << "queryPortStatus 时回调尚未注册，跳过上报";
        return ndk::ScopedAStatus::ok();
    }
    std::vector<PortStatus> ports{portStatus()};
    auto ret = mCallback->notifyPortStatusChange(ports, Status::SUCCESS);
    if (!ret.isOk()) {
        LOG(ERROR) << "notifyPortStatusChange 失败: " << ret.getDescription();
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus UsbPorts::switchRole(const std::string& portName, const PortRole& role,
                                        int64_t transactionId) {
    std::lock_guard<std::mutex> lock(mMutex);
    LOG(INFO) << "忽略角色切换请求: port=" << portName;
    if (mCallback != nullptr) {
        mCallback->notifyRoleSwitchStatus(portName, role, Status::NOT_SUPPORTED, transactionId);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus UsbPorts::enableUsbData(const std::string& portName, bool enable,
                                           int64_t transactionId) {
    std::lock_guard<std::mutex> lock(mMutex);
    if (mCallback != nullptr) {
        mCallback->notifyEnableUsbDataStatus(portName, enable, Status::NOT_SUPPORTED,
                                            transactionId);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus UsbPorts::enableUsbDataWhileDocked(const std::string& portName,
                                                      int64_t transactionId) {
    std::lock_guard<std::mutex> lock(mMutex);
    if (mCallback != nullptr) {
        mCallback->notifyEnableUsbDataWhileDockedStatus(portName, Status::NOT_SUPPORTED,
                                                       transactionId);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus UsbPorts::enableContaminantPresenceDetection(const std::string& portName,
                                                                bool enable,
                                                                int64_t transactionId) {
    std::lock_guard<std::mutex> lock(mMutex);
    if (mCallback != nullptr) {
        mCallback->notifyContaminantEnabledStatus(portName, enable, Status::NOT_SUPPORTED,
                                                 transactionId);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus UsbPorts::limitPowerTransfer(const std::string& portName, bool limit,
                                                int64_t transactionId) {
    std::lock_guard<std::mutex> lock(mMutex);
    if (mCallback != nullptr) {
        mCallback->notifyLimitPowerTransferStatus(portName, limit, Status::NOT_SUPPORTED,
                                                 transactionId);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus UsbPorts::resetUsbPort(const std::string& portName, int64_t transactionId) {
    std::lock_guard<std::mutex> lock(mMutex);
    if (mCallback != nullptr) {
        mCallback->notifyResetUsbPortStatus(portName, Status::NOT_SUPPORTED, transactionId);
    }
    return ndk::ScopedAStatus::ok();
}

}  // namespace aidl::android::hardware::usb
