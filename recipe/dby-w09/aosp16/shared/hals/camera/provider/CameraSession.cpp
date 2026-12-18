// SPDX-License-Identifier: GPL-3.0-or-later
// AIDL CameraDeviceSession 实现：请求、缓冲区、fence 与结果回调在 AIDL 与
// camera3 HAL 之间转换。快速消息队列不启用，元数据以内联方式传递。

#include "CameraSession.h"

#include <aidl/android/hardware/camera/device/BufferStatus.h>
#include <aidl/android/hardware/camera/device/ErrorCode.h>
#include <aidl/android/hardware/camera/device/ErrorMsg.h>
#include <aidl/android/hardware/camera/device/NotifyMsg.h>
#include <aidl/android/hardware/camera/device/ShutterMsg.h>
#include <aidl/android/hardware/camera/device/StreamBuffer.h>
#include <aidl/android/hardware/graphics/common/BufferUsage.h>
#include <aidl/android/hardware/graphics/common/Dataspace.h>
#include <aidl/android/hardware/graphics/common/PixelFormat.h>

#include <android/log.h>
#include <cutils/native_handle.h>
#include <fcntl.h>
#include <inttypes.h>
#include <system/camera_metadata.h>
#include <system/graphics.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <set>
#include <utility>

#define LOG_TAG "DbyCameraSession"

using ::aidl::android::hardware::camera::device::BufferStatus;
using ::aidl::android::hardware::camera::device::ErrorCode;
using ::aidl::android::hardware::camera::device::ErrorMsg;
using ::aidl::android::hardware::camera::device::NotifyMsg;
using ::aidl::android::hardware::camera::device::ShutterMsg;
using ::aidl::android::hardware::camera::device::StreamBuffer;
using ::aidl::android::hardware::graphics::common::BufferUsage;
using ::aidl::android::hardware::graphics::common::Dataspace;
using ::aidl::android::hardware::graphics::common::PixelFormat;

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

void freeNativeHandle(buffer_handle_t handle) {
    if (handle == nullptr) {
        return;
    }
    native_handle_t* h = const_cast<native_handle_t*>(handle);
    for (int i = 0; i < h->numFds; ++i) {
        if (h->data[i] >= 0) {
            ::close(h->data[i]);
        }
    }
    std::free(h);
}

native_handle_t* cloneNativeHandle(const NativeHandle& handle) {
    if (handle.fds.empty() && handle.ints.empty()) {
        return nullptr;
    }

    size_t size = sizeof(native_handle_t) +
                  sizeof(int32_t) * (handle.fds.size() + handle.ints.size());
    native_handle_t* h = static_cast<native_handle_t*>(std::calloc(1, size));
    if (h == nullptr) {
        return nullptr;
    }
    h->version = static_cast<int>(sizeof(native_handle_t));
    h->numFds = static_cast<int>(handle.fds.size());
    h->numInts = static_cast<int>(handle.ints.size());

    for (size_t i = 0; i < handle.fds.size(); ++i) {
        int fd = handle.fds[i].get();
        int dup_fd = fd < 0 ? -1 : fcntl(fd, F_DUPFD_CLOEXEC, 0);
        if (dup_fd < 0) {
            for (size_t j = 0; j < i; ++j) {
                ::close(h->data[j]);
            }
            std::free(h);
            return nullptr;
        }
        h->data[i] = dup_fd;
    }
    if (!handle.ints.empty()) {
        std::memcpy(h->data + handle.fds.size(), handle.ints.data(),
                    handle.ints.size() * sizeof(int32_t));
    }
    return h;
}

int dupFence(const NativeHandle& fence) {
    if (fence.fds.empty()) {
        return -1;
    }
    int fd = fence.fds[0].get();
    if (fd < 0) {
        return -1;
    }
    return fcntl(fd, F_DUPFD_CLOEXEC, 0);
}

NativeHandle fenceToHandle(int fd) {
    NativeHandle handle;
    if (fd >= 0) {
        handle.fds.emplace_back();
        handle.fds.back().set(fd);
    }
    return handle;
}

const camera_metadata_t* metadataFromAidl(const CameraMetadata& metadata,
                                          size_t* size_out = nullptr) {
    if (metadata.metadata.empty()) {
        return nullptr;
    }
    const auto* raw = reinterpret_cast<const camera_metadata_t*>(
        metadata.metadata.data());
    const size_t size = get_camera_metadata_size(raw);
    if (size != metadata.metadata.size()) {
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG,
                            "metadata size mismatch: %zu != %zu", size,
                            metadata.metadata.size());
        return nullptr;
    }
    if (size_out != nullptr) {
        *size_out = size;
    }
    return raw;
}

void metadataToAidl(const camera_metadata_t* metadata, CameraMetadata* out) {
    out->metadata.clear();
    if (metadata == nullptr) {
        return;
    }
    const size_t size = get_camera_metadata_size(metadata);
    const auto* bytes = reinterpret_cast<const uint8_t*>(metadata);
    out->metadata.assign(bytes, bytes + size);
}

}  // namespace

CameraSession::CameraSession(
    camera3_device_t* device, const camera_metadata_t* info,
    const std::shared_ptr<ICameraDeviceCallback>& callback)
    : device_(device), deviceInfo_(info), callback_(callback) {
    process_capture_result = &CameraSession::sProcessCaptureResult;
    notify = &CameraSession::sNotify;

    if (device_ == nullptr || device_->ops == nullptr ||
        device_->ops->initialize == nullptr) {
        init_failed_ = true;
        closed_ = true;
        return;
    }

    int ret = device_->ops->initialize(device_, this);
    if (ret != 0) {
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG,
                            "camera3 initialize failed: %d", ret);
        closeDeviceLocked();
        init_failed_ = true;
    }
}

CameraSession::~CameraSession() {
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (!closed_) {
        closeDeviceLocked();
    }
}

bool CameraSession::isClosed() {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return closed_;
}

Status CameraSession::initStatus() const {
    if (init_failed_) {
        return Status::INTERNAL_ERROR;
    }
    if (closed_) {
        return Status::INTERNAL_ERROR;
    }
    if (device_ == nullptr) {
        return Status::INTERNAL_ERROR;
    }
    return Status::OK;
}

void CameraSession::clearAllBuffers() {
    std::lock_guard<std::mutex> lock(bufferMutex_);
    for (auto& [stream_id, buffers] : buffers_) {
        for (auto& [buffer_id, handle] : buffers) {
            (void)buffer_id;
            freeNativeHandle(handle);
        }
    }
    buffers_.clear();
}

void CameraSession::clearStreamBuffers(int32_t streamId) {
    std::lock_guard<std::mutex> lock(bufferMutex_);
    auto it = buffers_.find(streamId);
    if (it == buffers_.end()) {
        return;
    }
    for (auto& [buffer_id, handle] : it->second) {
        (void)buffer_id;
        freeNativeHandle(handle);
    }
    buffers_.erase(it);
}

void CameraSession::closeDeviceLocked() {
    if (closed_) {
        return;
    }
    closed_ = true;
    if (device_ != nullptr) {
        device_->common.close(&device_->common);
        device_ = nullptr;
    }
    clearAllBuffers();
}

ndk::ScopedAStatus CameraSession::close() {
    std::lock_guard<std::mutex> lock(stateMutex_);
    closeDeviceLocked();
    return fromStatus(Status::OK);
}

void CameraSession::updateBufferCaches(const std::vector<BufferCache>& caches) {
    std::lock_guard<std::mutex> lock(bufferMutex_);
    for (const auto& cache : caches) {
        auto stream_it = buffers_.find(cache.streamId);
        if (stream_it == buffers_.end()) {
            continue;
        }
        auto buffer_it = stream_it->second.find(cache.bufferId);
        if (buffer_it == stream_it->second.end()) {
            continue;
        }
        freeNativeHandle(buffer_it->second);
        stream_it->second.erase(buffer_it);
        if (stream_it->second.empty()) {
            buffers_.erase(stream_it);
        }
    }
}

buffer_handle_t* CameraSession::importBuffer(int32_t streamId,
                                             uint64_t bufferId,
                                             const NativeHandle& handle,
                                             Status* status) {
    std::lock_guard<std::mutex> lock(bufferMutex_);
    auto& stream_buffers = buffers_[streamId];
    auto it = stream_buffers.find(bufferId);
    if (it == stream_buffers.end()) {
        native_handle_t* cloned = cloneNativeHandle(handle);
        if (cloned == nullptr) {
            __android_log_print(ANDROID_LOG_ERROR, LOG_TAG,
                                "stream %d buffer %" PRIu64 " has no handle",
                                streamId, bufferId);
            if (stream_buffers.empty()) {
                buffers_.erase(streamId);
            }
            *status = Status::ILLEGAL_ARGUMENT;
            return nullptr;
        }
        buffer_handle_t stored = cloned;
        it = stream_buffers.emplace(bufferId, stored).first;
    }
    *status = Status::OK;
    return &it->second;
}

ndk::ScopedAStatus CameraSession::configureStreams(
    const StreamConfiguration& in_requestedConfiguration,
    std::vector<HalStream>* _aidl_return) {
    if (_aidl_return == nullptr) {
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }
    _aidl_return->clear();

    Status status = initStatus();
    if (status != Status::OK) {
        return fromStatus(status);
    }

    std::lock_guard<std::mutex> stream_lock(streamMutex_);
    std::vector<camera3_stream_t*> hal_streams;
    hal_streams.reserve(in_requestedConfiguration.streams.size());
    std::set<int32_t> active_ids;
    std::set<int32_t> created_ids;

    for (const auto& stream : in_requestedConfiguration.streams) {
        if (stream.streamType !=
            ::aidl::android::hardware::camera::device::StreamType::OUTPUT) {
            __android_log_print(ANDROID_LOG_ERROR, LOG_TAG,
                                "stream %d: only output streams supported",
                                stream.id);
            for (int32_t id : created_ids) {
                streams_.erase(id);
            }
            return fromStatus(Status::OPERATION_NOT_SUPPORTED);
        }
        if (stream.rotation !=
            ::aidl::android::hardware::camera::device::StreamRotation::ROTATION_0) {
            __android_log_print(ANDROID_LOG_ERROR, LOG_TAG,
                                "stream %d: rotation not supported", stream.id);
            for (int32_t id : created_ids) {
                streams_.erase(id);
            }
            return fromStatus(Status::ILLEGAL_ARGUMENT);
        }
        if (stream.width <= 0 || stream.height <= 0) {
            for (int32_t id : created_ids) {
                streams_.erase(id);
            }
            return fromStatus(Status::ILLEGAL_ARGUMENT);
        }

        auto it = streams_.find(stream.id);
        if (it == streams_.end()) {
            Camera3Stream cs;
            cs.id = stream.id;
            it = streams_.emplace(stream.id, std::move(cs)).first;
            created_ids.insert(stream.id);
        }

        Camera3Stream& cs = it->second;
        cs.id = stream.id;
        cs.physicalCameraId = stream.physicalCameraId;
        cs.stream.stream_type = static_cast<camera3_stream_type_t>(
            static_cast<int32_t>(stream.streamType));
        cs.stream.width = static_cast<uint32_t>(stream.width);
        cs.stream.height = static_cast<uint32_t>(stream.height);
        cs.stream.format = static_cast<int>(stream.format);
        cs.stream.data_space = static_cast<android_dataspace_t>(
            static_cast<int32_t>(stream.dataSpace));
        cs.stream.usage = static_cast<uint32_t>(
            static_cast<int64_t>(stream.usage));
        cs.stream.rotation = static_cast<int>(stream.rotation);
        cs.stream.physical_camera_id = cs.physicalCameraId.c_str();
        cs.stream.max_buffers = 0;
        cs.stream.priv = nullptr;

        hal_streams.push_back(&cs.stream);
        active_ids.insert(stream.id);
    }

    camera3_stream_configuration_t stream_list{};
    stream_list.num_streams = static_cast<uint32_t>(hal_streams.size());
    stream_list.streams = hal_streams.data();
    stream_list.operation_mode =
        static_cast<uint32_t>(in_requestedConfiguration.operationMode);

    int ret = device_->ops->configure_streams(device_, &stream_list);
    if (ret != 0) {
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG,
                            "camera3 configure_streams failed: %d", ret);
        for (int32_t id : created_ids) {
            streams_.erase(id);
        }
        return fromStatus(statusFromErrno(ret));
    }

    for (auto it = streams_.begin(); it != streams_.end();) {
        if (active_ids.count(it->first) == 0) {
            clearStreamBuffers(it->first);
            it = streams_.erase(it);
        } else {
            ++it;
        }
    }

    _aidl_return->reserve(in_requestedConfiguration.streams.size());
    for (const auto& requested : in_requestedConfiguration.streams) {
        auto it = streams_.find(requested.id);
        if (it == streams_.end()) {
            return fromStatus(Status::INTERNAL_ERROR);
        }
        const Camera3Stream& cs = it->second;
        HalStream out;
        out.id = cs.id;
        int format = cs.stream.format;
        if (format == HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED) {
            out.overrideFormat =
                static_cast<PixelFormat>(HAL_PIXEL_FORMAT_YCbCr_420_888);
        } else {
            out.overrideFormat = static_cast<PixelFormat>(format);
        }
        out.maxBuffers = static_cast<int32_t>(cs.stream.max_buffers);
        if (format == HAL_PIXEL_FORMAT_BLOB ||
            format == HAL_PIXEL_FORMAT_YCbCr_420_888 ||
            format == HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED) {
            out.overrideDataSpace = Dataspace::JFIF;
        } else {
            out.overrideDataSpace = static_cast<Dataspace>(
                static_cast<int32_t>(cs.stream.data_space));
        }
        if (cs.stream.stream_type == CAMERA3_STREAM_OUTPUT) {
            out.producerUsage = static_cast<BufferUsage>(
                static_cast<int64_t>(cs.stream.usage));
            out.consumerUsage = static_cast<BufferUsage>(static_cast<int64_t>(0));
        } else {
            out.producerUsage = static_cast<BufferUsage>(static_cast<int64_t>(0));
            out.consumerUsage = static_cast<BufferUsage>(
                static_cast<int64_t>(cs.stream.usage));
        }
        _aidl_return->push_back(std::move(out));
    }

    return fromStatus(Status::OK);
}

ndk::ScopedAStatus CameraSession::constructDefaultRequestSettings(
    RequestTemplate in_type, CameraMetadata* _aidl_return) {
    if (_aidl_return == nullptr) {
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }
    _aidl_return->metadata.clear();

    Status status = initStatus();
    if (status != Status::OK) {
        return fromStatus(status);
    }
    if (device_->ops->construct_default_request_settings == nullptr) {
        return fromStatus(Status::OPERATION_NOT_SUPPORTED);
    }

    const camera_metadata_t* settings =
        device_->ops->construct_default_request_settings(
            device_, static_cast<int>(in_type));
    if (settings == nullptr) {
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }
    metadataToAidl(settings, _aidl_return);
    return fromStatus(Status::OK);
}

ndk::ScopedAStatus CameraSession::flush() {
    Status status = initStatus();
    if (status != Status::OK) {
        return fromStatus(status);
    }
    if (device_->ops->flush == nullptr) {
        return fromStatus(Status::OPERATION_NOT_SUPPORTED);
    }
    int ret = device_->ops->flush(device_);
    return fromStatus(ret == 0 ? Status::OK : Status::INTERNAL_ERROR);
}

ndk::ScopedAStatus CameraSession::getCaptureRequestMetadataQueue(
    MQDescriptor* _aidl_return) {
    if (_aidl_return == nullptr) {
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }
    *_aidl_return = MQDescriptor();
    return fromStatus(Status::OK);
}

ndk::ScopedAStatus CameraSession::getCaptureResultMetadataQueue(
    MQDescriptor* _aidl_return) {
    if (_aidl_return == nullptr) {
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }
    *_aidl_return = MQDescriptor();
    return fromStatus(Status::OK);
}

ndk::ScopedAStatus CameraSession::isReconfigurationRequired(
    const CameraMetadata& in_oldSessionParams,
    const CameraMetadata& in_newSessionParams, bool* _aidl_return) {
    (void)in_oldSessionParams;
    (void)in_newSessionParams;
    if (_aidl_return == nullptr) {
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }
    *_aidl_return = false;
    return fromStatus(Status::OK);
}

Status CameraSession::processOneRequest(const CaptureRequest& request) {
    if (request.fmqSettingsSize > 0) {
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG,
                            "FMQ settings are not supported");
        return Status::OPERATION_NOT_SUPPORTED;
    }
    if (request.outputBuffers.empty()) {
        return Status::ILLEGAL_ARGUMENT;
    }
    bool has_input = request.inputBuffer.streamId != -1 &&
                     request.inputBuffer.bufferId != 0;
    if (has_input) {
        return Status::OPERATION_NOT_SUPPORTED;
    }

    const camera_metadata_t* settings =
        metadataFromAidl(request.settings);

    std::lock_guard<std::mutex> stream_lock(streamMutex_);
    std::vector<camera3_stream_buffer_t> hal_buffers(request.outputBuffers.size());
    std::vector<int> acquired_fences;
    acquired_fences.reserve(request.outputBuffers.size());

    for (size_t i = 0; i < request.outputBuffers.size(); ++i) {
        const StreamBuffer& buffer = request.outputBuffers[i];
        auto stream_it = streams_.find(buffer.streamId);
        if (stream_it == streams_.end()) {
            for (int fd : acquired_fences) {
                ::close(fd);
            }
            __android_log_print(ANDROID_LOG_ERROR, LOG_TAG,
                                "request %d: unknown stream %d",
                                request.frameNumber, buffer.streamId);
            return Status::ILLEGAL_ARGUMENT;
        }

        Status import_status = Status::OK;
        buffer_handle_t* handle =
            importBuffer(buffer.streamId, buffer.bufferId, buffer.buffer,
                         &import_status);
        if (handle == nullptr || *handle == nullptr) {
            for (int fd : acquired_fences) {
                ::close(fd);
            }
            return import_status != Status::OK ? import_status
                                               : Status::ILLEGAL_ARGUMENT;
        }

        camera3_stream_buffer_t& hal_buffer = hal_buffers[i];
        std::memset(&hal_buffer, 0, sizeof(hal_buffer));
        hal_buffer.stream = &stream_it->second.stream;
        hal_buffer.buffer = handle;
        hal_buffer.status = buffer.status == BufferStatus::OK
                                ? CAMERA3_BUFFER_STATUS_OK
                                : CAMERA3_BUFFER_STATUS_ERROR;

        if (!buffer.acquireFence.fds.empty()) {
            int fd = dupFence(buffer.acquireFence);
            if (fd < 0) {
                for (int old_fd : acquired_fences) {
                    ::close(old_fd);
                }
                return Status::ILLEGAL_ARGUMENT;
            }
            hal_buffer.acquire_fence = fd;
            acquired_fences.push_back(fd);
        } else {
            hal_buffer.acquire_fence = -1;
        }
        hal_buffer.release_fence = -1;
    }

    camera3_capture_request_t hal_request{};
    hal_request.frame_number = static_cast<uint32_t>(request.frameNumber);
    hal_request.settings = settings;
    hal_request.input_buffer = nullptr;
    hal_request.num_output_buffers =
        static_cast<uint32_t>(hal_buffers.size());
    hal_request.output_buffers = hal_buffers.data();
    hal_request.num_physcam_settings = 0;

    int ret = device_->ops->process_capture_request(device_, &hal_request);
    if (ret != 0) {
        for (int fd : acquired_fences) {
            ::close(fd);
        }
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG,
                            "process_capture_request failed: %d", ret);
        return statusFromErrno(ret) == Status::OK
                   ? Status::INTERNAL_ERROR
                   : statusFromErrno(ret);
    }

    return Status::OK;
}

ndk::ScopedAStatus CameraSession::processCaptureRequest(
    const std::vector<CaptureRequest>& in_requests,
    const std::vector<BufferCache>& in_cachesToRemove,
    int32_t* _aidl_return) {
    if (_aidl_return == nullptr) {
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }
    *_aidl_return = 0;

    updateBufferCaches(in_cachesToRemove);

    Status status = initStatus();
    if (status != Status::OK) {
        return fromStatus(status);
    }

    uint32_t processed = 0;
    for (const auto& request : in_requests) {
        status = processOneRequest(request);
        if (status != Status::OK) {
            break;
        }
        ++processed;
    }
    *_aidl_return = static_cast<int32_t>(processed);
    return fromStatus(status);
}

ndk::ScopedAStatus CameraSession::signalStreamFlush(
    const std::vector<int32_t>& in_streamIds, int32_t in_streamConfigCounter) {
    (void)in_streamIds;
    (void)in_streamConfigCounter;
    return fromStatus(Status::OK);
}

ndk::ScopedAStatus CameraSession::switchToOffline(
    const std::vector<int32_t>& in_streamsToKeep,
    CameraOfflineSessionInfo* out_offlineSessionInfo,
    std::shared_ptr<ICameraOfflineSession>* _aidl_return) {
    (void)in_streamsToKeep;
    if (out_offlineSessionInfo != nullptr) {
        out_offlineSessionInfo->offlineStreams.clear();
        out_offlineSessionInfo->offlineRequests.clear();
    }
    if (_aidl_return != nullptr) {
        *_aidl_return = nullptr;
    }
    return fromStatus(Status::OPERATION_NOT_SUPPORTED);
}

ndk::ScopedAStatus CameraSession::repeatingRequestEnd(
    int32_t in_frameNumber, const std::vector<int32_t>& in_streamIds) {
    (void)in_frameNumber;
    (void)in_streamIds;
    return fromStatus(Status::OK);
}

void CameraSession::processCaptureResult(
    const camera3_capture_result_t* hal_result) {
    CaptureResult result;
    result.frameNumber = static_cast<int32_t>(hal_result->frame_number);
    result.fmqResultSize = 0;
    if (hal_result->result != nullptr) {
        metadataToAidl(hal_result->result, &result.result);
    } else {
        result.result.metadata.clear();
    }
    result.partialResult = static_cast<int32_t>(hal_result->partial_result);

    result.outputBuffers.reserve(hal_result->num_output_buffers);
    for (uint32_t i = 0; i < hal_result->num_output_buffers; ++i) {
        const camera3_stream_buffer_t& hal_buffer =
            hal_result->output_buffers[i];
        StreamBuffer buffer;
        const Camera3Stream* stream = hal_buffer.stream != nullptr
                                          ? fromAidlStream(hal_buffer.stream)
                                          : nullptr;
        buffer.streamId = stream != nullptr ? stream->id : -1;
        buffer.bufferId = 0;
        buffer.buffer = NativeHandle();
        buffer.status = hal_buffer.status == CAMERA3_BUFFER_STATUS_OK
                            ? BufferStatus::OK
                            : BufferStatus::ERROR;
        buffer.acquireFence = NativeHandle();
        buffer.releaseFence = fenceToHandle(hal_buffer.release_fence);
        result.outputBuffers.push_back(std::move(buffer));
    }

    result.inputBuffer.streamId = -1;
    result.inputBuffer.bufferId = 0;
    result.inputBuffer.buffer = NativeHandle();
    result.inputBuffer.status = BufferStatus::OK;
    result.inputBuffer.acquireFence = NativeHandle();
    result.inputBuffer.releaseFence = NativeHandle();

    if (callback_ != nullptr) {
        std::vector<CaptureResult> results;
        results.push_back(std::move(result));
        ndk::ScopedAStatus ret = callback_->processCaptureResult(results);
        if (!ret.isOk()) {
            __android_log_print(ANDROID_LOG_ERROR, LOG_TAG,
                                "processCaptureResult failed: %s",
                                ret.getMessage());
        }
    }
}

void CameraSession::handleNotify(const camera3_notify_msg_t* msg) {
    NotifyMsg out;
    if (msg->type == CAMERA3_MSG_ERROR) {
        ErrorMsg error;
        error.frameNumber = static_cast<int32_t>(msg->message.error.frame_number);
        const Camera3Stream* stream =
            msg->message.error.error_stream != nullptr
                ? fromAidlStream(msg->message.error.error_stream)
                : nullptr;
        error.errorStreamId = stream != nullptr ? stream->id : -1;
        error.errorCode =
            static_cast<ErrorCode>(msg->message.error.error_code);
        out.set<NotifyMsg::Tag::error>(error);
    } else if (msg->type == CAMERA3_MSG_SHUTTER) {
        ShutterMsg shutter;
        shutter.frameNumber = static_cast<int32_t>(msg->message.shutter.frame_number);
        shutter.timestamp = static_cast<int64_t>(msg->message.shutter.timestamp);
        out.set<NotifyMsg::Tag::shutter>(shutter);
    } else {
        return;
    }

    if (callback_ != nullptr) {
        std::vector<NotifyMsg> msgs;
        msgs.push_back(std::move(out));
        ndk::ScopedAStatus ret = callback_->notify(msgs);
        if (!ret.isOk()) {
            __android_log_print(ANDROID_LOG_ERROR, LOG_TAG,
                                "notify failed: %s", ret.getMessage());
        }
    }
}

void CameraSession::sProcessCaptureResult(
    const camera3_callback_ops* cb, const camera3_capture_result_t* result) {
    CameraSession* self =
        const_cast<CameraSession*>(static_cast<const CameraSession*>(cb));
    self->processCaptureResult(result);
}

void CameraSession::sNotify(const camera3_callback_ops* cb,
                            const camera3_notify_msg_t* msg) {
    CameraSession* self =
        const_cast<CameraSession*>(static_cast<const CameraSession*>(cb));
    self->handleNotify(msg);
}

}  // namespace dby::camera
