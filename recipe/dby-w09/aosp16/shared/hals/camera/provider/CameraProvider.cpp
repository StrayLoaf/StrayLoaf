// SPDX-License-Identifier: GPL-3.0-or-later
// AIDL CameraProvider 实现：加载 libcamera 的 camera3 HAL 模块并枚举相机。

#include "CameraProvider.h"

#include <android/log.h>
#include <hardware/hardware.h>

#include "CameraDevice.h"

#include <string>

#define LOG_TAG "DbyCameraProvider"

namespace dby::camera {

namespace {

ndk::ScopedAStatus fromStatus(Status status) {
    return status == Status::OK
               ? ndk::ScopedAStatus::ok()
               : ndk::ScopedAStatus::fromServiceSpecificError(static_cast<int32_t>(status));
}

}  // namespace

void CameraProvider::sCameraDeviceStatusChange(const camera_module_callbacks*,
                                               int, int) {}

void CameraProvider::sTorchModeStatusChange(const camera_module_callbacks*,
                                            const char*, int) {}

CameraProvider::CameraProvider() { init_failed_ = !initialize(); }

bool CameraProvider::initialize() {
    const hw_module_t* hw_module = nullptr;
    int err = hw_get_module(CAMERA_HARDWARE_MODULE_ID, &hw_module);
    if (err != 0 || hw_module == nullptr) {
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG,
                            "hw_get_module(camera) failed: %d", err);
        return false;
    }
    module_ = reinterpret_cast<camera_module_t*>(const_cast<hw_module_t*>(hw_module));
    if (module_->init != nullptr) {
        err = module_->init();
        if (err != 0) {
            __android_log_print(ANDROID_LOG_ERROR, LOG_TAG,
                                "camera module init failed: %d", err);
            return false;
        }
    }

    callbacks_.camera_device_status_change = &CameraProvider::sCameraDeviceStatusChange;
    callbacks_.torch_mode_status_change = &CameraProvider::sTorchModeStatusChange;
    if (module_->set_callbacks != nullptr) {
        module_->set_callbacks(&callbacks_);
    }

    camera_count_ = module_->get_number_of_cameras();
    __android_log_print(ANDROID_LOG_INFO, LOG_TAG,
                        "camera module ready: %d camera(s)", camera_count_);
    return camera_count_ > 0;
}

ndk::ScopedAStatus CameraProvider::setCallback(
    const std::shared_ptr<ICameraProviderCallback>& in_callback) {
    if (in_callback == nullptr) {
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }
    callback_ = in_callback;
    return fromStatus(Status::OK);
}

ndk::ScopedAStatus CameraProvider::getVendorTags(
    std::vector<VendorTagSection>* _aidl_return) {
    if (_aidl_return == nullptr) {
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }
    _aidl_return->clear();
    return fromStatus(Status::OK);
}

ndk::ScopedAStatus CameraProvider::getCameraIdList(
    std::vector<std::string>* _aidl_return) {
    if (_aidl_return == nullptr) {
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }
    _aidl_return->clear();
    for (int id = 0; id < camera_count_; ++id) {
        _aidl_return->push_back(std::string(kDeviceNamePrefix) + std::to_string(id));
    }
    return fromStatus(Status::OK);
}

ndk::ScopedAStatus CameraProvider::getCameraDeviceInterface(
    const std::string& in_cameraDeviceName,
    std::shared_ptr<ICameraDevice>* _aidl_return) {
    if (_aidl_return == nullptr) {
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }
    const std::string prefix(kDeviceNamePrefix);
    if (in_cameraDeviceName.rfind(prefix, 0) != 0) {
        *_aidl_return = nullptr;
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }
    const std::string suffix = in_cameraDeviceName.substr(prefix.size());
    int id = -1;
    try {
        size_t used = 0;
        id = std::stoi(suffix, &used);
        if (used != suffix.size()) {
            id = -1;
        }
    } catch (...) {
        id = -1;
    }
    if (!hasCamera(id)) {
        *_aidl_return = nullptr;
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }
    *_aidl_return = ndk::SharedRefBase::make<CameraDevice>(module_, id);
    return fromStatus(Status::OK);
}

ndk::ScopedAStatus CameraProvider::notifyDeviceStateChange(int64_t in_deviceState) {
    (void)in_deviceState;
    return fromStatus(Status::OK);
}

ndk::ScopedAStatus CameraProvider::getConcurrentCameraIds(
    std::vector<ConcurrentCameraIdCombination>* _aidl_return) {
    if (_aidl_return == nullptr) {
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }
    _aidl_return->clear();
    return fromStatus(Status::OK);
}

ndk::ScopedAStatus CameraProvider::isConcurrentStreamCombinationSupported(
    const std::vector<CameraIdAndStreamCombination>& in_configs,
    bool* _aidl_return) {
    (void)in_configs;
    if (_aidl_return == nullptr) {
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }
    *_aidl_return = false;
    return fromStatus(Status::OK);
}

}  // namespace dby::camera
