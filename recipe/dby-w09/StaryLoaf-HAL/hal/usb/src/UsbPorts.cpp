// SPDX-License-Identifier: GPL-3.0-or-later
#include "UsbPorts.h"

#include <android-base/logging.h>

namespace aidl::android::hardware::usb {

namespace {

constexpr char kPortName[] = "port0";

bool isKnownTransaction(int64_t transactionId) {
    return transactionId >= 0;
}

bool isKnownRequest(const std::string& portName, int64_t transactionId) {
    return portName == kPortName && isKnownTransaction(transactionId);
}

}

PortStatus UsbPorts::portStatus() const {
    PortStatus status;
    status.portName = kPortName;
    status.currentDataRole = PortDataRole::DEVICE;
    status.currentPowerRole = PortPowerRole::SINK;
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
    if (!isKnownTransaction(transactionId)) {
        LOG(ERROR) << "未知事务 " << transactionId;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    std::lock_guard<std::mutex> lock(mMutex);
    if (mCallback == nullptr) {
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
    if (!isKnownRequest(portName, transactionId)) {
        LOG(ERROR) << "未知端口或事务: port=" << portName << " transaction=" << transactionId;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    std::lock_guard<std::mutex> lock(mMutex);
    LOG(INFO) << "角色切换不受支持: port=" << portName;
    if (mCallback != nullptr) {
        mCallback->notifyRoleSwitchStatus(portName, role, Status::NOT_SUPPORTED, transactionId);
    }
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus UsbPorts::enableUsbData(const std::string& portName, bool enable,
                                           int64_t transactionId) {
    if (!isKnownRequest(portName, transactionId)) {
        LOG(ERROR) << "未知端口或事务: port=" << portName << " transaction=" << transactionId;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    std::lock_guard<std::mutex> lock(mMutex);
    if (mCallback != nullptr) {
        mCallback->notifyEnableUsbDataStatus(portName, enable, Status::NOT_SUPPORTED,
                                             transactionId);
    }
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus UsbPorts::enableUsbDataWhileDocked(const std::string& portName,
                                                      int64_t transactionId) {
    if (!isKnownRequest(portName, transactionId)) {
        LOG(ERROR) << "未知端口或事务: port=" << portName << " transaction=" << transactionId;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    std::lock_guard<std::mutex> lock(mMutex);
    if (mCallback != nullptr) {
        mCallback->notifyEnableUsbDataWhileDockedStatus(portName, Status::NOT_SUPPORTED,
                                                       transactionId);
    }
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus UsbPorts::enableContaminantPresenceDetection(const std::string& portName,
                                                                bool enable,
                                                                int64_t transactionId) {
    if (!isKnownRequest(portName, transactionId)) {
        LOG(ERROR) << "未知端口或事务: port=" << portName << " transaction=" << transactionId;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    std::lock_guard<std::mutex> lock(mMutex);
    if (mCallback != nullptr) {
        mCallback->notifyContaminantEnabledStatus(portName, enable, Status::NOT_SUPPORTED,
                                                 transactionId);
    }
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus UsbPorts::limitPowerTransfer(const std::string& portName, bool limit,
                                                int64_t transactionId) {
    if (!isKnownRequest(portName, transactionId)) {
        LOG(ERROR) << "未知端口或事务: port=" << portName << " transaction=" << transactionId;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    std::lock_guard<std::mutex> lock(mMutex);
    if (mCallback != nullptr) {
        mCallback->notifyLimitPowerTransferStatus(portName, limit, Status::NOT_SUPPORTED,
                                                 transactionId);
    }
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus UsbPorts::resetUsbPort(const std::string& portName, int64_t transactionId) {
    if (!isKnownRequest(portName, transactionId)) {
        LOG(ERROR) << "未知端口或事务: port=" << portName << " transaction=" << transactionId;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    std::lock_guard<std::mutex> lock(mMutex);
    if (mCallback != nullptr) {
        mCallback->notifyResetUsbPortStatus(portName, Status::NOT_SUPPORTED, transactionId);
    }
    return ndk::ScopedAStatus::ok();
}

}
