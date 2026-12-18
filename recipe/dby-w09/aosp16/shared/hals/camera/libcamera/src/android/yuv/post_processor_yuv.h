/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Copyright (C) 2021, Google Inc.
 *
 * Post Processor using libyuv
 */

#pragma once

#include <vector>

#include "../post_processor.h"

#include <libcamera/geometry.h>
#include <libcamera/pixel_format.h>

class PostProcessorYuv : public PostProcessor
{
public:
	PostProcessorYuv() = default;

	int configure(const libcamera::StreamConfiguration &incfg,
		      const libcamera::StreamConfiguration &outcfg) override;
	void process(Camera3RequestDescriptor::StreamBuffer *streamBuffer) override;

private:
	libcamera::PixelFormat sourceFormat_;
	libcamera::Size sourceSize_;
	libcamera::Size destinationSize_;
	unsigned int sourceLength_[2] = {};
	unsigned int destinationLength_[2] = {};
	unsigned int sourceStride_ = {};
	unsigned int destinationStride_[2] = {};
	std::vector<uint8_t> sourceArgb_;
	std::vector<uint8_t> scaledArgb_;
};

