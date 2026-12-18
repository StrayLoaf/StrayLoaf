// SPDX-License-Identifier: GPL-3.0-or-later
// AIDL ICameraDeviceSession 实现：把 AIDL 请求、缓冲区与回调桥接到 libcamera
// 的 camera3 HAL 模块，提供预览、JPEG 拍摄与 RAW 输出通路。

#pragma once

#include <aidl/android/hardware/camera/common/Status.h>
#include <aidl/android/hardware/camera/device/BnCameraDeviceSession.h>
#include <aidl/android/hardware/camera/device/BufferCache.h>
#include <aidl/android/hardware/camera/device/CameraMetadata.h>
#include <aidl/android/hardware/camera/device/CameraOfflineSessionInfo.h>
#include <aidl/android/hardware/camera/device/CaptureRequest.h>
#include <aidl/android/hardware/camera/device/CaptureResult.h>
#include <aidl/android/hardware/camera/device/HalStream.h>
#include <aidl/android/hardware/camera/device/ICameraDeviceCallback.h>
#include <aidl/android/hardware/camera/device/ICameraOfflineSession.h>
#include <aidl/android/hardware/camera/device/RequestTemplate.h>
#include <aidl/android/hardware/camera/device/StreamConfiguration.h>
#include <aidl/android/hardware/common/NativeHandle.h>
#include <aidl/android/hardware/common/fmq/MQDescriptor.h>
#include <aidl/android/hardware/common/fmq/SynchronizedReadWrite.h>
#include <hardware/camera3.h>

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace dby::camera {

using ::aidl::android::hardware::camera::common::Status;
using ::aidl::android::hardware::camera::device::BnCameraDeviceSession;
using ::aidl::android::hardware::camera::device::BufferCache;
using ::aidl::android::hardware::camera::device::CameraMetadata;
using ::aidl::android::hardware::camera::device::CameraOfflineSessionInfo;
using ::aidl::android::hardware::camera::device::CaptureRequest;
using ::aidl::android::hardware::camera::device::CaptureResult;
using ::aidl::android::hardware::camera::device::HalStream;
using ::aidl::android::hardware::camera::device::ICameraDeviceCallback;
using ::aidl::android::hardware::camera::device::ICameraOfflineSession;
using ::aidl::android::hardware::camera::device::RequestTemplate;
using ::aidl::android::hardware::camera::device::StreamConfiguration;
using ::aidl::android::hardware::common::NativeHandle;
using MQDescriptor = ::aidl::android::hardware::common::fmq::MQDescriptor<
    int8_t, ::aidl::android::hardware::common::fmq::SynchronizedReadWrite>;

class CameraSession final : public BnCameraDeviceSession, protected camera3_callback_ops {
public:
    CameraSession(camera3_device_t* device, const camera_metadata_t* info,
                  const std::shared_ptr<ICameraDeviceCallback>& callback);
    ~CameraSession() override;

    bool isInitFailed() const { return init_failed_; }
    bool isClosed();

    ndk::ScopedAStatus close() override;
    ndk::ScopedAStatus configureStreams(
        const StreamConfiguration& in_requestedConfiguration,
        std::vector<HalStream>* _aidl_return) override;
    ndk::ScopedAStatus constructDefaultRequestSettings(
        RequestTemplate in_type, CameraMetadata* _aidl_return) override;
    ndk::ScopedAStatus flush() override;
    ndk::ScopedAStatus getCaptureRequestMetadataQueue(
        MQDescriptor* _aidl_return) override;
    ndk::ScopedAStatus getCaptureResultMetadataQueue(
        MQDescriptor* _aidl_return) override;
    ndk::ScopedAStatus isReconfigurationRequired(
        const CameraMetadata& in_oldSessionParams,
        const CameraMetadata& in_newSessionParams, bool* _aidl_return) override;
    ndk::ScopedAStatus processCaptureRequest(
        const std::vector<CaptureRequest>& in_requests,
        const std::vector<BufferCache>& in_cachesToRemove,
        int32_t* _aidl_return) override;
    ndk::ScopedAStatus signalStreamFlush(
        const std::vector<int32_t>& in_streamIds,
        int32_t in_streamConfigCounter) override;
    ndk::ScopedAStatus switchToOffline(
        const std::vector<int32_t>& in_streamsToKeep,
        CameraOfflineSessionInfo* out_offlineSessionInfo,
        std::shared_ptr<ICameraOfflineSession>* _aidl_return) override;
    ndk::ScopedAStatus repeatingRequestEnd(
        int32_t in_frameNumber, const std::vector<int32_t>& in_streamIds) override;

private:
    struct Camera3Stream {
        camera3_stream_t stream{};
        int32_t id = -1;
        std::string physicalCameraId;
    };

    struct BufferHandle {
        buffer_handle_t handle = nullptr;
    };

    static Camera3Stream* fromAidlStream(camera3_stream_t* stream) {
        return reinterpret_cast<Camera3Stream*>(stream);
    }

    static const Camera3Stream* fromAidlStream(const camera3_stream_t* stream) {
        return reinterpret_cast<const Camera3Stream*>(stream);
    }

    Status initStatus() const;
    void closeDeviceLocked();
    void updateBufferCaches(const std::vector<BufferCache>& caches);
    void clearStreamBuffers(int32_t streamId);
    void clearAllBuffers();
    std::map<uint64_t, buffer_handle_t>* getStreamBufferMap(int32_t streamId);
    buffer_handle_t* importBuffer(int32_t streamId, uint64_t bufferId,
                                  const NativeHandle& handle, Status* status);
    Status processOneRequest(const CaptureRequest& request);
    void processCaptureResult(const camera3_capture_result_t* hal_result);
    void handleNotify(const camera3_notify_msg_t* msg);

    static void sProcessCaptureResult(const camera3_callback_ops* cb,
                                      const camera3_capture_result_t* result);
    static void sNotify(const camera3_callback_ops* cb,
                        const camera3_notify_msg_t* msg);

    camera3_device_t* device_;
    const camera_metadata_t* deviceInfo_;
    std::shared_ptr<ICameraDeviceCallback> callback_;

    mutable std::mutex stateMutex_;
    bool closed_ = false;
    bool init_failed_ = false;

    std::mutex streamMutex_;
    std::map<int32_t, Camera3Stream> streams_;

    std::mutex bufferMutex_;
    std::map<int32_t, std::map<uint64_t, buffer_handle_t>> buffers_;
};

}  // namespace dby::camera
