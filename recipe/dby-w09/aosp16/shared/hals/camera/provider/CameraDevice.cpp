// SPDX-License-Identifier: GPL-3.0-or-later
// AIDL ICameraDevice 实现：静态元数据来自 camera3 HAL，open 时创建会话。

#include "CameraDevice.h"

#include <android/log.h>
#include <hardware/camera3.h>
#include <system/camera_metadata.h>

#include "CameraSession.h"

#define LOG_TAG "DbyCameraDevice"

namespace dby::camera {

namespace {

ndk::ScopedAStatus fromStatus(Status status) {
    return status == Status::OK
               ? ndk::ScopedAStatus::ok()
               : ndk::ScopedAStatus::fromServiceSpecificError(static_cast<int32_t>(status));
}

Status statusFromErrno(int err) {
    switch (err) {
    case 0:
        return Status::OK;
    case -EINVAL:
        return Status::ILLEGAL_ARGUMENT;
    case -EBUSY:
        return Status::CAMERA_IN_USE;
    case -EUSERS:
        return Status::MAX_CAMERAS_IN_USE;
    case -ENOSYS:
    case -ENOTSUP:
        return Status::OPERATION_NOT_SUPPORTED;
    case -ENODEV:
        return Status::CAMERA_DISCONNECTED;
    default:
        return Status::INTERNAL_ERROR;
    }
}

}  // namespace

CameraDevice::CameraDevice(camera_module_t* module, int id)
    : module_(module), id_(id) {}

ndk::ScopedAStatus CameraDevice::getInfo(camera_info* info) const {
    if (module_ == nullptr || module_->get_camera_info == nullptr) {
        return fromStatus(Status::INTERNAL_ERROR);
    }
    int err = module_->get_camera_info(id_, info);
    if (err != 0) {
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG,
                            "get_camera_info(%d) failed: %d", id_, err);
        return fromStatus(Status::INTERNAL_ERROR);
    }
    return fromStatus(Status::OK);
}

ndk::ScopedAStatus CameraDevice::getCameraCharacteristics(CameraMetadata* _aidl_return) {
    if (_aidl_return == nullptr) {
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }
    camera_info info{};
    ndk::ScopedAStatus status = getInfo(&info);
    if (!status.isOk()) {
        return status;
    }
    const camera_metadata_t* metadata = info.static_camera_characteristics;
    if (metadata == nullptr) {
        return fromStatus(Status::INTERNAL_ERROR);
    }
    const size_t size = get_camera_metadata_size(metadata);
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(metadata);
    _aidl_return->metadata.assign(bytes, bytes + size);
    return fromStatus(Status::OK);
}

ndk::ScopedAStatus CameraDevice::getPhysicalCameraCharacteristics(
    const std::string& in_physicalCameraId, CameraMetadata* _aidl_return) {
    (void)in_physicalCameraId;
    if (_aidl_return != nullptr) {
        _aidl_return->metadata.clear();
    }
    return fromStatus(Status::ILLEGAL_ARGUMENT);
}

ndk::ScopedAStatus CameraDevice::getResourceCost(CameraResourceCost* _aidl_return) {
    if (_aidl_return == nullptr) {
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }
    camera_info info{};
    ndk::ScopedAStatus status = getInfo(&info);
    if (!status.isOk()) {
        return status;
    }
    _aidl_return->resourceCost = info.resource_cost;
    _aidl_return->conflictingDevices.clear();
    return fromStatus(Status::OK);
}

ndk::ScopedAStatus CameraDevice::isStreamCombinationSupported(
    const StreamConfiguration& in_streams, bool* _aidl_return) {
    (void)in_streams;
    if (_aidl_return == nullptr) {
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }
    *_aidl_return = false;
    return fromStatus(Status::OK);
}

ndk::ScopedAStatus CameraDevice::open(
    const std::shared_ptr<ICameraDeviceCallback>& in_callback,
    std::shared_ptr<ICameraDeviceSession>* _aidl_return) {
    if (_aidl_return == nullptr) {
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }
    *_aidl_return = nullptr;
    if (in_callback == nullptr) {
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }
    if (module_ == nullptr || module_->common.methods == nullptr ||
        module_->common.methods->open == nullptr) {
        return fromStatus(Status::INTERNAL_ERROR);
    }

    std::lock_guard<std::mutex> lock(session_mutex_);
    if (session_ != nullptr) {
        auto current = std::static_pointer_cast<CameraSession>(session_);
        if (current != nullptr && !current->isClosed()) {
            return fromStatus(Status::CAMERA_IN_USE);
        }
    }

    camera_info info{};
    ndk::ScopedAStatus status = getInfo(&info);
    if (!status.isOk()) {
        return status;
    }

    hw_device_t* hw_device = nullptr;
    const std::string camera_id = std::to_string(id_);
    int ret = module_->common.methods->open(&module_->common, camera_id.c_str(),
                                            &hw_device);
    if (ret != 0 || hw_device == nullptr) {
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG,
                            "open camera %d failed: %d", id_, ret);
        return fromStatus(statusFromErrno(ret));
    }

    auto* device = reinterpret_cast<camera3_device_t*>(hw_device);
    if (device->common.version < CAMERA_DEVICE_API_VERSION_3_2) {
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG,
                            "camera %d HAL version too old: 0x%x", id_,
                            device->common.version);
        device->common.close(&device->common);
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }

    std::shared_ptr<CameraSession> session =
        ndk::SharedRefBase::make<CameraSession>(
            device, info.static_camera_characteristics, in_callback);
    if (session == nullptr || session->isInitFailed()) {
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG,
                            "create camera %d session failed", id_);
        return fromStatus(Status::INTERNAL_ERROR);
    }

    session_ = session;
    *_aidl_return = session;
    return fromStatus(Status::OK);
}

ndk::ScopedAStatus CameraDevice::openInjectionSession(
    const std::shared_ptr<ICameraDeviceCallback>& in_callback,
    std::shared_ptr<ICameraInjectionSession>* _aidl_return) {
    (void)in_callback;
    if (_aidl_return != nullptr) {
        *_aidl_return = nullptr;
    }
    return fromStatus(Status::OPERATION_NOT_SUPPORTED);
}

ndk::ScopedAStatus CameraDevice::setTorchMode(bool in_on) {
    (void)in_on;
    return fromStatus(Status::OPERATION_NOT_SUPPORTED);
}

ndk::ScopedAStatus CameraDevice::turnOnTorchWithStrengthLevel(int32_t in_torchStrength) {
    (void)in_torchStrength;
    return fromStatus(Status::OPERATION_NOT_SUPPORTED);
}

ndk::ScopedAStatus CameraDevice::getTorchStrengthLevel(int32_t* _aidl_return) {
    if (_aidl_return != nullptr) {
        *_aidl_return = 0;
    }
    return fromStatus(Status::OPERATION_NOT_SUPPORTED);
}

}  // namespace dby::camera
