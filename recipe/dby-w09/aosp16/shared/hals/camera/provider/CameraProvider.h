// SPDX-License-Identifier: GPL-3.0-or-later
// Android AIDL CameraProvider 的最小实现，桥接 libcamera 的 camera3 HAL 模块。

#pragma once

#include <aidl/android/hardware/camera/common/CameraDeviceStatus.h>
#include <aidl/android/hardware/camera/common/Status.h>
#include <aidl/android/hardware/camera/common/VendorTagSection.h>
#include <aidl/android/hardware/camera/device/ICameraDevice.h>
#include <aidl/android/hardware/camera/provider/BnCameraProvider.h>
#include <aidl/android/hardware/camera/provider/CameraIdAndStreamCombination.h>
#include <aidl/android/hardware/camera/provider/ConcurrentCameraIdCombination.h>
#include <aidl/android/hardware/camera/provider/ICameraProviderCallback.h>
#include <hardware/camera_common.h>

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace dby::camera {

using ::aidl::android::hardware::camera::common::Status;
using ::aidl::android::hardware::camera::common::VendorTagSection;
using ::aidl::android::hardware::camera::device::ICameraDevice;
using ::aidl::android::hardware::camera::provider::BnCameraProvider;
using ::aidl::android::hardware::camera::provider::CameraIdAndStreamCombination;
using ::aidl::android::hardware::camera::provider::ConcurrentCameraIdCombination;
using ::aidl::android::hardware::camera::provider::ICameraProviderCallback;

// 相机名格式沿用 AIDL 约定，类型固定为 internal，编号即 camera3 模块里的 id。
constexpr char kDeviceNamePrefix[] = "device@1.0/internal/";

class CameraProvider final : public BnCameraProvider {
public:
    CameraProvider();
    ~CameraProvider() override = default;

    bool isInitFailed() const { return init_failed_; }

    ndk::ScopedAStatus setCallback(
        const std::shared_ptr<ICameraProviderCallback>& in_callback) override;
    ndk::ScopedAStatus getVendorTags(std::vector<VendorTagSection>* _aidl_return) override;
    ndk::ScopedAStatus getCameraIdList(std::vector<std::string>* _aidl_return) override;
    ndk::ScopedAStatus getCameraDeviceInterface(
        const std::string& in_cameraDeviceName,
        std::shared_ptr<ICameraDevice>* _aidl_return) override;
    ndk::ScopedAStatus notifyDeviceStateChange(int64_t in_deviceState) override;
    ndk::ScopedAStatus getConcurrentCameraIds(
        std::vector<ConcurrentCameraIdCombination>* _aidl_return) override;
    ndk::ScopedAStatus isConcurrentStreamCombinationSupported(
        const std::vector<CameraIdAndStreamCombination>& in_configs,
        bool* _aidl_return) override;

    camera_module_t* module() { return module_; }
    int cameraCount() const { return camera_count_; }
    bool hasCamera(int id) const { return id >= 0 && id < camera_count_; }

private:
    bool initialize();

    camera_module_t* module_ = nullptr;
    camera_module_callbacks_t callbacks_{};
    int camera_count_ = 0;
    bool init_failed_ = false;
    std::shared_ptr<ICameraProviderCallback> callback_;

    static void sCameraDeviceStatusChange(const camera_module_callbacks* callbacks,
                                          int camera_id, int new_status);
    static void sTorchModeStatusChange(const camera_module_callbacks* callbacks,
                                       const char* camera_id, int new_status);
};

}  // namespace dby::camera
