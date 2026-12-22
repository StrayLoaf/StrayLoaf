/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Copyright (C) 2021, Google Inc.
 *
 * Post Processor using libyuv
 */

#include "post_processor_yuv.h"

#include <libyuv/convert_argb.h>
#include <libyuv/convert_from_argb.h>
#include <libyuv/scale.h>
#include <libyuv/scale_argb.h>

#include <libcamera/base/log.h>

#include <libcamera/formats.h>
#include <libcamera/geometry.h>
#include <libcamera/pixel_format.h>

#include "libcamera/internal/formats.h"
#include "libcamera/internal/mapped_framebuffer.h"

using namespace libcamera;

LOG_DEFINE_CATEGORY(YUV)

namespace {

bool isRgbFormat(const PixelFormat &format)
{
	return format == formats::ARGB8888 ||
	       format == formats::XRGB8888 ||
	       format == formats::RGB888;
}

} /* namespace */

int PostProcessorYuv::configure(const StreamConfiguration &inCfg,
				const StreamConfiguration &outCfg)
{
	if (outCfg.pixelFormat != formats::NV12) {
		LOG(YUV, Error) << "Unsupported output format "
				<< outCfg.pixelFormat << " (only NV12 is supported)";
		return -EINVAL;
	}

	sourceFormat_ = inCfg.pixelFormat;
	if (sourceFormat_ != formats::NV12 && !isRgbFormat(sourceFormat_)) {
		LOG(YUV, Error) << "Unsupported source format " << sourceFormat_;
		return -EINVAL;
	}

	if (outCfg.size.width == 0 || outCfg.size.height == 0 ||
	    (outCfg.size.width & 1) || (outCfg.size.height & 1)) {
		LOG(YUV, Error) << "Invalid NV12 output size " << outCfg.size;
		return -EINVAL;
	}

	sourceSize_ = inCfg.size;
	destinationSize_ = outCfg.size;
	sourceStride_ = inCfg.stride;

	const PixelFormatInfo &nv12 = PixelFormatInfo::info(formats::NV12);
	for (unsigned int i = 0; i < 2; i++) {
		destinationStride_[i] = nv12.stride(destinationSize_.width, i, 1);
		destinationLength_[i] =
			nv12.planeSize(destinationSize_.height, i,
				       destinationStride_[i]);
		sourceLength_[i] = nv12.planeSize(sourceSize_.height, i,
						  sourceStride_);
	}

	return 0;
}

void PostProcessorYuv::process(Camera3RequestDescriptor::StreamBuffer *streamBuffer)
{
	const FrameBuffer &source = *streamBuffer->srcBuffer;
	CameraBuffer *destination = streamBuffer->dstBuffer.get();

	if (destination->numPlanes() != 2) {
		LOG(YUV, Error) << "Invalid number of destination planes: "
				<< destination->numPlanes();
		processComplete.emit(streamBuffer, PostProcessor::Status::Error);
		return;
	}

	if (destination->plane(0).size() < destinationLength_[0] ||
	    destination->plane(1).size() < destinationLength_[1]) {
		LOG(YUV, Error) << "Destination planes are too small";
		processComplete.emit(streamBuffer, PostProcessor::Status::Error);
		return;
	}

	const MappedFrameBuffer sourceMapped(&source, MappedFrameBuffer::MapFlag::Read);
	if (!sourceMapped.isValid()) {
		LOG(YUV, Error) << "Failed to mmap camera frame buffer";
		processComplete.emit(streamBuffer, PostProcessor::Status::Error);
		return;
	}

	uint8_t *dstY = destination->plane(0).data();
	uint8_t *dstUV = destination->plane(1).data();
	const unsigned int dstStrideY = destination->stride(0);
	const unsigned int dstStrideUV = destination->stride(1);
	int ret;

	if (sourceFormat_ == formats::NV12) {
		if (sourceMapped.planes().size() != 2) {
			LOG(YUV, Error) << "Invalid number of source planes: "
					<< sourceMapped.planes().size();
			processComplete.emit(streamBuffer, PostProcessor::Status::Error);
			return;
		}

		ret = libyuv::NV12Scale(sourceMapped.planes()[0].data(),
					sourceStride_,
					sourceMapped.planes()[1].data(),
					sourceStride_,
					sourceSize_.width, sourceSize_.height,
					dstY, dstStrideY, dstUV, dstStrideUV,
					destinationSize_.width,
					destinationSize_.height,
					libyuv::FilterMode::kFilterBilinear);
	} else {
		const uint8_t *src = sourceMapped.planes()[0].data();
		unsigned int srcStride = sourceStride_;

		if (sourceFormat_ == formats::RGB888) {
			sourceArgb_.resize(static_cast<size_t>(sourceSize_.width) *
					   sourceSize_.height * 4);
			ret = libyuv::RGB24ToARGB(src, srcStride,
						  sourceArgb_.data(),
						  sourceSize_.width * 4,
						  sourceSize_.width,
						  sourceSize_.height);
			if (ret) {
				LOG(YUV, Error) << "Failed to convert RGB24 to ARGB: " << ret;
				processComplete.emit(streamBuffer, PostProcessor::Status::Error);
				return;
			}
			src = sourceArgb_.data();
			srcStride = sourceSize_.width * 4;
		}

		if (sourceSize_ == destinationSize_) {
			ret = libyuv::ARGBToNV12(src, srcStride, dstY, dstStrideY,
						 dstUV, dstStrideUV,
						 destinationSize_.width,
						 destinationSize_.height);
		} else {
			scaledArgb_.resize(static_cast<size_t>(destinationSize_.width) *
					   destinationSize_.height * 4);
			ret = libyuv::ARGBScale(src, srcStride,
						sourceSize_.width, sourceSize_.height,
						scaledArgb_.data(),
						destinationSize_.width * 4,
						destinationSize_.width,
						destinationSize_.height,
						libyuv::FilterMode::kFilterBilinear);
			if (ret) {
				LOG(YUV, Error) << "Failed to scale ARGB: " << ret;
				processComplete.emit(streamBuffer, PostProcessor::Status::Error);
				return;
			}

			ret = libyuv::ARGBToNV12(scaledArgb_.data(),
						 destinationSize_.width * 4,
						 dstY, dstStrideY, dstUV, dstStrideUV,
						 destinationSize_.width,
						 destinationSize_.height);
		}
	}

	if (ret) {
		LOG(YUV, Error) << "Failed NV12 conversion: " << ret;
		processComplete.emit(streamBuffer, PostProcessor::Status::Error);
		return;
	}

	processComplete.emit(streamBuffer, PostProcessor::Status::Success);
}
