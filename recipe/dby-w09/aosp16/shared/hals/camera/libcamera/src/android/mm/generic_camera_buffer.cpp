/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Copyright (C) 2021, Google Inc.
 *
 * Generic Android frame buffer backend
 */

#include "../camera_buffer.h"

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <limits>

#include <libcamera/base/log.h>

#include "libcamera/internal/formats.h"
#include "libcamera/internal/mapped_framebuffer.h"

using namespace libcamera;

LOG_DECLARE_CATEGORY(HAL)

namespace {

/*
 * minigbm 的 gralloc handle 元数据；多平面 YUV 缓冲由 gralloc 拆成每平面
 * 一个 fd 并指向同一 dmabuf，同时附带可选的 metadata fd。这里直接按
 * ABI 读取平面布局，避免把 metadata fd 误判成独立平面。
 */
struct MinigbmHandle {
	int32_t version;
	int32_t numFds;
	int32_t numInts;
	int32_t fds[5];
	uint32_t strides[4];
	uint32_t offsets[4];
	uint32_t sizes[4];
	uint32_t id;
	uint32_t width;
	uint32_t height;
	uint32_t format;
	uint32_t tiling;
	uint64_t formatModifier;
	uint64_t useFlags;
	uint32_t magic;
	int32_t pixelStride;
	int32_t droidFormat;
	int64_t usage;
	uint32_t numPlanes;
	uint64_t reservedRegionSize;
	uint64_t totalSize;
} __attribute__((packed));

constexpr uint32_t kMinigbmMagic = 0xABCDDCBA;
constexpr size_t kMinigbmHandleSize = 156;

static_assert(sizeof(MinigbmHandle) == kMinigbmHandleSize,
	      "minigbm handle layout mismatch");

const MinigbmHandle *asMinigbmHandle(buffer_handle_t handle)
{
	const size_t words = static_cast<size_t>(handle->numFds) +
			     static_cast<size_t>(handle->numInts);
	if (sizeof(native_handle_t) + sizeof(int32_t) * words !=
	    sizeof(MinigbmHandle))
		return nullptr;

	const auto *hnd = reinterpret_cast<const MinigbmHandle *>(handle);
	if (hnd->magic != kMinigbmMagic || hnd->numPlanes == 0 ||
	    hnd->numPlanes > 4)
		return nullptr;

	return hnd;
}

} /* namespace */

class CameraBuffer::Private : public Extensible::Private,
			      public MappedBuffer
{
	LIBCAMERA_DECLARE_PUBLIC(CameraBuffer)

public:
	Private(CameraBuffer *cameraBuffer, buffer_handle_t camera3Buffer,
		PixelFormat pixelFormat, const Size &size, int flags);
	~Private();

	unsigned int numPlanes() const;

	std::span<uint8_t> plane(unsigned int plane);

	unsigned int stride(unsigned int plane) const;
	unsigned int offset(unsigned int plane) const;
	unsigned int size(unsigned int plane) const;

	size_t jpegBufferSize(size_t maxJpegBufferSize) const;

private:
	struct PlaneInfo {
		unsigned int stride;
		unsigned int offset;
		unsigned int size;
	};

	void map();

	int fd_;
	int flags_;
	off_t bufferLength_;
	bool mapped_;
	std::vector<PlaneInfo> planeInfo_;
};

CameraBuffer::Private::Private([[maybe_unused]] CameraBuffer *cameraBuffer,
			       buffer_handle_t camera3Buffer,
			       PixelFormat pixelFormat,
			       const Size &size, int flags)
	: fd_(-1), flags_(flags), bufferLength_(-1), mapped_(false)
{
	error_ = 0;

	const auto &info = PixelFormatInfo::info(pixelFormat);
	if (!info.isValid()) {
		error_ = -EINVAL;
		LOG(HAL, Error) << "Invalid pixel format: " << pixelFormat;
		return;
	}

	/*
	 * As Android doesn't offer an API to query buffer layouts, assume for
	 * now that the buffer is backed by a single dmabuf, with planes being
	 * stored contiguously.
	 */
	const auto *gbm = asMinigbmHandle(camera3Buffer);
	if (gbm != nullptr) {
		planeInfo_.resize(gbm->numPlanes);
		uint64_t dataLength = 0;
		for (uint32_t i = 0; i < gbm->numPlanes; ++i) {
			planeInfo_[i].stride = gbm->strides[i];
			planeInfo_[i].offset = gbm->offsets[i];
			planeInfo_[i].size = gbm->sizes[i];
			dataLength = std::max<uint64_t>(
				dataLength,
				static_cast<uint64_t>(gbm->offsets[i]) + gbm->sizes[i]);
		}
		if (dataLength > static_cast<uint64_t>(std::numeric_limits<off_t>::max())) {
			error_ = -EOVERFLOW;
			return;
		}
		fd_ = camera3Buffer->data[0];
		bufferLength_ = static_cast<off_t>(dataLength);
		return;
	}

	for (int i = 0; i < camera3Buffer->numFds; i++) {
		if (camera3Buffer->data[i] == -1 || camera3Buffer->data[i] == fd_)
			continue;

		if (fd_ != -1) {
			error_ = -EINVAL;
			LOG(HAL, Error) << "Discontiguous planes are not supported";
			return;
		}

		fd_ = camera3Buffer->data[i];
	}

	if (fd_ == -1) {
		error_ = -EINVAL;
		LOG(HAL, Error) << "No valid file descriptor";
		return;
	}

	bufferLength_ = lseek(fd_, 0, SEEK_END);
	if (bufferLength_ < 0) {
		error_ = -errno;
		LOG(HAL, Error) << "Failed to get buffer length";
		return;
	}

	const unsigned int numPlanes = info.numPlanes();
	planeInfo_.resize(numPlanes);

	unsigned int offset = 0;
	for (unsigned int i = 0; i < numPlanes; ++i) {
		const unsigned int planeSize = info.planeSize(size, i);

		planeInfo_[i].stride = info.stride(size.width, i, 1u);
		planeInfo_[i].offset = offset;
		planeInfo_[i].size = planeSize;

		if (bufferLength_ < offset + planeSize) {
			LOG(HAL, Error) << "Plane " << i << " is out of buffer:"
					<< " plane offset=" << offset
					<< ", plane size=" << planeSize
					<< ", buffer length=" << bufferLength_;
			return;
		}

		offset += planeSize;
	}
}

CameraBuffer::Private::~Private()
{
}

unsigned int CameraBuffer::Private::numPlanes() const
{
	return planeInfo_.size();
}

std::span<uint8_t> CameraBuffer::Private::plane(unsigned int plane)
{
	if (!mapped_)
		map();
	if (!mapped_)
		return {};

	return planes_[plane];
}

unsigned int CameraBuffer::Private::stride(unsigned int plane) const
{
	if (plane >= planeInfo_.size())
		return 0;

	return planeInfo_[plane].stride;
}

unsigned int CameraBuffer::Private::offset(unsigned int plane) const
{
	if (plane >= planeInfo_.size())
		return 0;

	return planeInfo_[plane].offset;
}

unsigned int CameraBuffer::Private::size(unsigned int plane) const
{
	if (plane >= planeInfo_.size())
		return 0;

	return planeInfo_[plane].size;
}

size_t CameraBuffer::Private::jpegBufferSize(size_t maxJpegBufferSize) const
{
	ASSERT(bufferLength_ >= 0);

	return std::min<unsigned int>(bufferLength_, maxJpegBufferSize);
}

void CameraBuffer::Private::map()
{
	ASSERT(fd_ != -1);
	ASSERT(bufferLength_ >= 0);

	void *address = mmap(nullptr, bufferLength_, flags_, MAP_SHARED, fd_, 0);
	if (address == MAP_FAILED) {
		error_ = -errno;
		LOG(HAL, Error) << "Failed to mmap plane";
		return;
	}
	maps_.emplace_back(static_cast<uint8_t *>(address), bufferLength_);

	planes_.reserve(planeInfo_.size());
	for (const auto &info : planeInfo_) {
		planes_.emplace_back(
			static_cast<uint8_t *>(address) + info.offset, info.size);
	}

	mapped_ = true;
}

PUBLIC_CAMERA_BUFFER_IMPLEMENTATION
