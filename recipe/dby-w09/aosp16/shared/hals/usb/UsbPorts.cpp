// SPDX-License-Identifier: GPL-3.0-or-later
// android.hardware.usb.IUsb/default 的实现。
//
// 只有一个 port0，能力固定为 UFP/sink。理由是硬件本身如此：dwc3 的 dr_mode 是
// peripheral，板级设备树没有启用 PM8150B 的 Type-C 区，内核也没有注册 usb_role
// 端口，因此不存在可观测的角色切换。角色切换、数据使能、污染物检测与功率限制
// 统一回报 EX_UNSUPPORTED_OPERATION，未知端口名与未知事务回报 EX_ILLEGAL_ARGUMENT，
// 避免框架以为这些请求已经执行。
#include "UsbPorts.h"

#include <android-base/logging.h>

namespace aidl::android::hardware::usb {

namespace {

// 端口名由本实现自定，框架只把它当作标识，贯穿 UsbPort 的 id 与日志。
constexpr char kPortName[] = "port0";

// 事务号由框架在每次请求时分配，均为非负值。本实现不保存事务状态，无法识别
// 迟到的旧事务，只能把负值当成参数错误拒绝。
bool isKnownTransaction(int64_t transactionId) {
    return transactionId >= 0;
}

// 端口名与事务号都有效时才进入回调上报路径；非法取值不触碰回调。
bool isKnownRequest(const std::string& portName, int64_t transactionId) {
    return portName == kPortName && isKnownTransaction(transactionId);
}

}  // namespace

PortStatus UsbPorts::portStatus() const {
    PortStatus status;
    // 端口名为固定值：内核没有 usb_role 端口，框架侧只能看到这一个标识。
    status.portName = kPortName;
    // dwc3 以 peripheral 模式工作，数据角色只有 device 一种。
    status.currentDataRole = PortDataRole::DEVICE;
    // 设备侧从主机取电，板级没有向外供电的路径。
    status.currentPowerRole = PortPowerRole::SINK;
    // currentMode 与 DEVICE/SINK 一致，选 UFP 表达同一事实。
    // isConnected() 在框架侧按 currentMode != NONE 判定，Settings 只列出已连接的端口。
    status.currentMode = PortMode::UFP;
    // 没有 Type-C 控制器，模式无法切换。
    status.canChangeMode = false;
    // 没有 role switch 节点，数据角色无法切换。
    status.canChangeDataRole = false;
    // 没有 source 能力，功率角色无法切换。
    status.canChangePowerRole = false;
    // 只上报实际支持的模式，UFP 是唯一一项。
    status.supportedModes = {PortMode::UFP};
    // PM8150B 的 Type-C 区未启用，没有污染物保护模式可选。
    status.supportedContaminantProtectionModes = {};
    // 没有污染物保护的控制节点。
    status.supportsEnableContaminantPresenceProtection = false;
    // 没有污染物检测的控制节点。
    status.supportsEnableContaminantPresenceDetection = false;
    // 端口始终连接、数据通路打开，框架据此显示数据已启用。
    status.usbDataStatus = {UsbDataStatus::ENABLED};
    // 没有 PD 协商，不存在功率限制状态。
    status.powerTransferLimited = false;
    // 充电器类型读取不到，只能回报 UNKNOWN。
    status.powerBrickStatus = PowerBrickStatus::UNKNOWN;
    // 没有 PD 协议栈，无法产生合规告警。
    status.supportsComplianceWarnings = false;
    // 合规告警列表随 supportsComplianceWarnings=false 保持为空。
    status.complianceWarnings = {};
    // 没有 CC 引脚状态可读，插头方向无法判定。
    status.plugOrientation = PlugOrientation::UNKNOWN;
    // 没有 DP alt mode 支持。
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

}  // namespace aidl::android::hardware::usb
