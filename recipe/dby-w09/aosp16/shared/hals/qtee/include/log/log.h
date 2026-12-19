// SPDX-License-Identifier: GPL-2.0-only
#pragma once
/*
 * 最小 log/log.h 垫片：NDK 只提供 android/log.h，而 AOSP 的 HIDL 头
 * 会引用 log/log.h。宏与 camera 构建脚本里的同名垫片一致。
 */
#include <android/log.h>

#ifndef LOG_TAG
#define LOG_TAG "qtee"
#endif

#ifndef ALOGE
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define ALOGD(...) __android_log_print(ANDROID_LOG_DEBUG, LOG_TAG, __VA_ARGS__)
#define ALOGV(...) __android_log_print(ANDROID_LOG_VERBOSE, LOG_TAG, __VA_ARGS__)
#endif

#define android_errorWriteLog(tag, msg) ((void)0)
