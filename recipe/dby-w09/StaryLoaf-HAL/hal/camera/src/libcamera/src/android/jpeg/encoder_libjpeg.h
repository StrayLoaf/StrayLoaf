/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Copyright (C) 2020, Google Inc.
 *
 * JPEG encoding using libjpeg
 */

#pragma once

#include "encoder.h"

#include <vector>

#include "libcamera/internal/formats.h"

#include <jpeglib.h>

class EncoderLibJpeg : public Encoder
{
public:
	EncoderLibJpeg();
	~EncoderLibJpeg();

	int configure(const libcamera::StreamConfiguration &inCfg,
		      const libcamera::StreamConfiguration &outCfg) override;
	int encode(Camera3RequestDescriptor::StreamBuffer *buffer,
		   std::span<const uint8_t> exifData,
		   unsigned int quality) override;
	int encode(const std::vector<std::span<uint8_t>> &planes,
		   std::span<uint8_t> destination,
		   std::span<const uint8_t> exifData,
		   unsigned int quality);

private:
	int compressRGB(const uint8_t *src);
	int compressNV(const std::vector<std::span<uint8_t>> &planes);

	struct jpeg_compress_struct compress_;
	struct jpeg_error_mgr jerr_;

	const libcamera::PixelFormatInfo *pixelFormatInfo_ = nullptr;
	libcamera::PixelFormat sourceFormat_;
	libcamera::StreamConfiguration sourceCfg_;
	libcamera::Size destinationSize_;

	bool nv_ = false;
	bool nvSwap_ = false;
	std::vector<uint8_t> sourceArgb_;
	std::vector<uint8_t> scaledArgb_;
};
