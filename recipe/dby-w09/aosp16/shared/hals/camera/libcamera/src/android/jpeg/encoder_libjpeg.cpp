/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Copyright (C) 2020, Google Inc.
 *
 * JPEG encoding using libjpeg native API
 */

#include "encoder_libjpeg.h"

#include <fcntl.h>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string.h>
#include <unistd.h>
#include <vector>

#include <libyuv/convert_argb.h>
#include <libyuv/scale_argb.h>

#include <libcamera/base/log.h>

#include <libcamera/camera.h>
#include <libcamera/formats.h>
#include <libcamera/pixel_format.h>

#include "libcamera/internal/formats.h"
#include "libcamera/internal/mapped_framebuffer.h"

#include "../camera_buffer.h"

using namespace libcamera;

LOG_DECLARE_CATEGORY(JPEG)

namespace {

struct JPEGPixelFormatInfo {
	J_COLOR_SPACE colorSpace;
	const PixelFormatInfo &pixelFormatInfo;
	bool nvSwap;
};

const std::map<PixelFormat, JPEGPixelFormatInfo> pixelInfo{
	{ formats::R8, { JCS_GRAYSCALE, PixelFormatInfo::info(formats::R8), false } },

	{ formats::RGB888, { JCS_EXT_BGR, PixelFormatInfo::info(formats::RGB888), false } },
	{ formats::BGR888, { JCS_EXT_RGB, PixelFormatInfo::info(formats::BGR888), false } },

	{ formats::NV12, { JCS_YCbCr, PixelFormatInfo::info(formats::NV12), false } },
	{ formats::NV21, { JCS_YCbCr, PixelFormatInfo::info(formats::NV21), true } },
	{ formats::NV16, { JCS_YCbCr, PixelFormatInfo::info(formats::NV16), false } },
	{ formats::NV61, { JCS_YCbCr, PixelFormatInfo::info(formats::NV61), true } },
	{ formats::NV24, { JCS_YCbCr, PixelFormatInfo::info(formats::NV24), false } },
	{ formats::NV42, { JCS_YCbCr, PixelFormatInfo::info(formats::NV42), true } },
};

const struct JPEGPixelFormatInfo &findPixelInfo(const PixelFormat &format)
{
	static const struct JPEGPixelFormatInfo invalidPixelFormat {
		JCS_UNKNOWN, PixelFormatInfo(), false
	};

	const auto iter = pixelInfo.find(format);
	if (iter == pixelInfo.end()) {
		LOG(JPEG, Error) << "Unsupported pixel format for JPEG encoder: "
				 << format;
		return invalidPixelFormat;
	}

	return iter->second;
}

} /* namespace */

EncoderLibJpeg::EncoderLibJpeg()
{
	/* \todo Expand error handling coverage with a custom handler. */
	compress_.err = jpeg_std_error(&jerr_);

	jpeg_create_compress(&compress_);
}

EncoderLibJpeg::~EncoderLibJpeg()
{
	jpeg_destroy_compress(&compress_);
}

int EncoderLibJpeg::configure(const StreamConfiguration &inCfg,
			      const StreamConfiguration &outCfg)
{
	sourceCfg_ = inCfg;
	sourceFormat_ = inCfg.pixelFormat;
	destinationSize_ = outCfg.size;
	nv_ = false;
	nvSwap_ = false;

	compress_.image_width = outCfg.size.width;
	compress_.image_height = outCfg.size.height;

	if (sourceFormat_ == formats::NV12 || sourceFormat_ == formats::NV21) {
		if (inCfg.size != outCfg.size) {
			LOG(JPEG, Error) << "NV12 JPEG encoding does not scale";
			return -EINVAL;
		}

		const struct JPEGPixelFormatInfo info = findPixelInfo(sourceFormat_);
		if (info.colorSpace == JCS_UNKNOWN)
			return -ENOTSUP;

		compress_.in_color_space = info.colorSpace;
		compress_.input_components = 3;
		jpeg_set_defaults(&compress_);

		pixelFormatInfo_ = &info.pixelFormatInfo;
		nv_ = true;
		nvSwap_ = info.nvSwap;
		return 0;
	}

	if (sourceFormat_ == formats::ARGB8888 ||
	    sourceFormat_ == formats::XRGB8888 ||
	    sourceFormat_ == formats::RGB888) {
		/*
		 * 软件 ISP 的 RGB 输出按 BGR 字节序排列。libjpeg-turbo
		 * 的 BGRX 输入每像素读取 4 字节并忽略第 4 字节；24 位
		 * RGB888 先由 libyuv 展开成 ARGB 再走同一条路径。
		 */
		compress_.in_color_space = JCS_EXT_BGRX;
		compress_.input_components = 4;
		jpeg_set_defaults(&compress_);

		pixelFormatInfo_ = &PixelFormatInfo::info(sourceFormat_);
		return 0;
	}

	LOG(JPEG, Error) << "Unsupported pixel format for JPEG: " << sourceFormat_;
	return -ENOTSUP;
}

int EncoderLibJpeg::compressRGB(const uint8_t *src)
{
	const unsigned int srcWidth = sourceCfg_.size.width;
	const unsigned int srcHeight = sourceCfg_.size.height;
	const unsigned int dstWidth = destinationSize_.width;
	const unsigned int dstHeight = destinationSize_.height;
	const uint8_t *rows = src;
	unsigned int rowStride = sourceCfg_.stride;

	if (sourceFormat_ == formats::RGB888) {
		sourceArgb_.resize(static_cast<size_t>(srcWidth) * srcHeight * 4);
		int ret = libyuv::RGB24ToARGB(src, sourceCfg_.stride,
					      sourceArgb_.data(), srcWidth * 4,
					      srcWidth, srcHeight);
		if (ret) {
			LOG(JPEG, Error) << "Failed to convert RGB24 to ARGB: " << ret;
			return ret;
		}
		rows = sourceArgb_.data();
		rowStride = srcWidth * 4;
	}

	if (srcWidth != dstWidth || srcHeight != dstHeight) {
		scaledArgb_.resize(static_cast<size_t>(dstWidth) * dstHeight * 4);
		int ret = libyuv::ARGBScale(rows, rowStride, srcWidth, srcHeight,
					    scaledArgb_.data(), dstWidth * 4,
					    dstWidth, dstHeight,
					    libyuv::FilterMode::kFilterBilinear);
		if (ret) {
			LOG(JPEG, Error) << "Failed to scale ARGB: " << ret;
			return ret;
		}
		rows = scaledArgb_.data();
		rowStride = dstWidth * 4;
	}

	while (compress_.next_scanline < compress_.image_height) {
		JSAMPROW row_pointer[1] = {
			const_cast<JSAMPROW>(rows + compress_.next_scanline * rowStride)
		};
		jpeg_write_scanlines(&compress_, row_pointer, 1);
	}

	return 0;
}

/*
 * Compress the incoming buffer from a supported NV format.
 * This naively unpacks the semi-planar NV12 to a YUV888 format for libjpeg.
 */
int EncoderLibJpeg::compressNV(const std::vector<std::span<uint8_t>> &planes)
{
	std::vector<uint8_t> tmprowbuf(compress_.image_width * 3);

	unsigned int y_stride = pixelFormatInfo_->stride(compress_.image_width, 0);
	unsigned int c_stride = pixelFormatInfo_->stride(compress_.image_width, 1);

	unsigned int horzSubSample = 2 * compress_.image_width / c_stride;
	unsigned int vertSubSample = pixelFormatInfo_->planes[1].verticalSubSampling;

	unsigned int c_inc = horzSubSample == 1 ? 2 : 0;
	unsigned int cb_pos = nvSwap_ ? 1 : 0;
	unsigned int cr_pos = nvSwap_ ? 0 : 1;

	const unsigned char *src = planes[0].data();
	const unsigned char *src_c = planes[1].data();

	JSAMPROW row_pointer[1];
	row_pointer[0] = tmprowbuf.data();

	for (unsigned int y = 0; y < compress_.image_height; y++) {
		unsigned char *dst = tmprowbuf.data();

		const unsigned char *src_y = src + y * y_stride;
		const unsigned char *src_cb = src_c + (y / vertSubSample) * c_stride + cb_pos;
		const unsigned char *src_cr = src_c + (y / vertSubSample) * c_stride + cr_pos;

		for (unsigned int x = 0; x < compress_.image_width; x += 2) {
			dst[0] = *src_y;
			dst[1] = *src_cb;
			dst[2] = *src_cr;
			src_y++;
			src_cb += c_inc;
			src_cr += c_inc;
			dst += 3;

			dst[0] = *src_y;
			dst[1] = *src_cb;
			dst[2] = *src_cr;
			src_y++;
			src_cb += 2;
			src_cr += 2;
			dst += 3;
		}

		jpeg_write_scanlines(&compress_, row_pointer, 1);
	}

	return 0;
}

int EncoderLibJpeg::encode(Camera3RequestDescriptor::StreamBuffer *buffer,
			   std::span<const uint8_t> exifData,
			   unsigned int quality)
{
	MappedFrameBuffer frame(buffer->srcBuffer,
				MappedFrameBuffer::MapFlag::Read);
	if (!frame.isValid()) {
		LOG(JPEG, Error) << "Failed to map FrameBuffer : "
				 << strerror(frame.error());
		return frame.error();
	}

	std::vector<std::span<uint8_t>> planes;
	for (auto &plane : frame.planes())
		planes.emplace_back(plane);

	return encode(planes, buffer->dstBuffer->plane(0), exifData, quality);
}

int EncoderLibJpeg::encode(const std::vector<std::span<uint8_t>> &src,
			   std::span<uint8_t> dest, std::span<const uint8_t> exifData,
			   unsigned int quality)
{
	unsigned char *destination = dest.data();
	unsigned long size = dest.size();

	jpeg_set_quality(&compress_, quality, TRUE);

	/*
	 * The jpeg_mem_dest will reallocate if the required size is not
	 * sufficient. That means the output won't be written to the correct
	 * buffers.
	 *
	 * \todo Implement our own custom memory destination to prevent
	 * reallocation and prefer failure with correct reporting.
	 */
	jpeg_mem_dest(&compress_, &destination, &size);

	jpeg_start_compress(&compress_, TRUE);

	if (exifData.size())
		/* Store Exif data in the JPEG_APP1 data block. */
		jpeg_write_marker(&compress_, JPEG_APP0 + 1,
				  static_cast<const JOCTET *>(exifData.data()),
				  exifData.size());

	LOG(JPEG, Debug) << "JPEG Encode Starting:" << compress_.image_width
			 << "x" << compress_.image_height;

	int ret;
	if (nv_) {
		ret = compressNV(src);
	} else {
		if (src.empty())
			return -EINVAL;
		ret = compressRGB(src[0].data());
	}
	if (ret)
		return ret;

	jpeg_finish_compress(&compress_);

	return size;
}
