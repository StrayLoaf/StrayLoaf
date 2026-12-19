// SPDX-License-Identifier: GPL-2.0-only
/*
 * qtee-daemon：常驻的 TEE 监听者。
 *
 * Keymaster TA 在生成密钥与计算签名时会经安全世界的服务 0x30 向 HLOS
 * 监听者 0xb 询问 UTC 时间；安全存储走监听者 0x3000，帧格式与同代
 * libssd 相同（8 字节请求头 + 8 KiB 数据，12 字节应答头 + 数据）。
 * 监听者注册必须由同一个进程只做一次：当前 TZ 在注销后重新注册同一 id
 * 不会恢复服务，只有重启才能清理。
 *
 * 进程在 early-fs 启动，先打开 /dev/qseecom 并注册监听者，随后阻塞在
 * 每个监听者的 RECV 上。Keymaster HAL 在 early_hal 启动，依赖这些
 * 监听者已经就位，因此这里不退出；注册失败时进程退出由 init 重启。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <android/log.h>

#include "qseecom_client.h"

#define TAG "qtee-daemon"
#define DEV_QSEECOM "/dev/qseecom"
#define LISTENER_SB_SIZE 20480
#define SSD_SIZE 0x2000
#define SSD_REQUEST_HDR 8
#define SSD_RESPONSE_HDR 12
#define SSD_READ_CMD 0x202
#define SSD_WRITE_CMD 0x203

static struct qseecom q;
static uint32_t app_id;

static uint32_t rd32(const uint8_t *p)
{
	uint32_t v;

	memcpy(&v, p, sizeof(v));
	return v;
}

static void wr32(uint8_t *p, uint32_t v)
{
	memcpy(p, &v, sizeof(v));
}

static void *time_listener(void *arg)
{
	uint32_t id = (uint32_t)(uintptr_t)arg;
	uint8_t *req = malloc(LISTENER_SB_SIZE);
	uint8_t *rsp = malloc(LISTENER_SB_SIZE);
	unsigned long served = 0;

	if (!req || !rsp) {
		__android_log_print(ANDROID_LOG_FATAL, TAG, "时间监听者分配缓冲区失败");
		exit(1);
	}

	for (;;) {
		uint32_t req_len = LISTENER_SB_SIZE;
		uint32_t rsp_len = 0;
		uint32_t cmd;
		struct timespec ts;
		int ret;

		ret = qseecom_listener_recv(&q, id, req, LISTENER_SB_SIZE, &req_len);
		if (ret) {
			__android_log_print(ANDROID_LOG_ERROR, TAG,
					    "listener %u 接收失败: %s", id, strerror(-ret));
			exit(1);
		}
		if (req_len < 4)
			continue;

		cmd = rd32(req);
		memset(rsp, 0, 48);
		wr32(rsp, cmd);
		switch (cmd) {
		case 0x302:
		case 0x305:
			if (clock_gettime(CLOCK_REALTIME, &ts)) {
				wr32(rsp + 4, 0xffffffff);
				rsp_len = 8;
				break;
			}
			wr32(rsp + 4, (uint32_t)ts.tv_sec);
			wr32(rsp + 8, (uint32_t)ts.tv_nsec);
			rsp_len = 16;
			break;
		case 0x303: {
			time_t sec = time(NULL);
			struct tm tm;

			if (!localtime_r(&sec, &tm)) {
				wr32(rsp + 4, 0xffffffff);
				rsp_len = 8;
				break;
			}
			wr32(rsp + 4, (uint32_t)tm.tm_sec);
			wr32(rsp + 8, (uint32_t)tm.tm_min);
			wr32(rsp + 12, (uint32_t)tm.tm_hour);
			wr32(rsp + 16, (uint32_t)tm.tm_mday);
			wr32(rsp + 20, (uint32_t)tm.tm_mon);
			wr32(rsp + 24, (uint32_t)tm.tm_year);
			wr32(rsp + 28, (uint32_t)tm.tm_wday);
			wr32(rsp + 32, (uint32_t)tm.tm_yday);
			wr32(rsp + 36, (uint32_t)tm.tm_isdst);
			rsp_len = 44;
			break;
		}
		case 0x304: {
			uint64_t ms;

			if (clock_gettime(CLOCK_REALTIME, &ts)) {
				wr32(rsp + 4, 0xffffffff);
				rsp_len = 8;
				break;
			}
			ms = (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
			memcpy(rsp + 4, &ms, sizeof(ms));
			rsp_len = 12;
			break;
		}
		case 0x306:
			rsp_len = 8;
			break;
		default:
			wr32(rsp + 4, 0xffffffff);
			rsp_len = 8;
			__android_log_print(ANDROID_LOG_WARN, TAG,
					    "时间服务未知命令 0x%08x", cmd);
			break;
		}

		ret = qseecom_listener_respond(&q, id, rsp, rsp_len,
					       QSEECOM_LISTENER_STATUS_SUCCESS);
		if (ret) {
			__android_log_print(ANDROID_LOG_ERROR, TAG,
					    "listener %u 应答失败: %s", id, strerror(-ret));
			exit(1);
		}
		served++;
		if (served <= 4 || (served % 64) == 0)
			__android_log_print(ANDROID_LOG_DEBUG, TAG,
					    "时间服务已应答 %lu 次，最后命令 0x%08x", served, cmd);
	}
	return NULL;
}

/*
 * 安全存储监听者。协议与 libssd 保持一致：
 *   请求头 8 字节，首字是命令；0x202 读、0x203 写，数据区固定 8 KiB，偏移恒 0。
 *   应答头 12 字节：{命令, 状态, 长度}；读请求无论成败都交回完整 12+8192 字节，
 *   写请求只交回 12 字节头。状态字 0 表示成功，读失败为 3、写失败为 2。
 */
static void *ssd_listener(void *arg)
{
	uint32_t id = (uint32_t)(uintptr_t)arg;
	uint8_t *req = malloc(LISTENER_SB_SIZE);
	uint8_t *rsp = malloc(LISTENER_SB_SIZE);
	int part = -1;
	unsigned long served = 0;
	static const char *const paths[] = {
		"/dev/block/by-name/ssd",
		"/dev/block/platform/soc/1d84000.ufshc/by-name/ssd",
		"/dev/disk/by-partlabel/ssd",
	};

	if (!req || !rsp) {
		__android_log_print(ANDROID_LOG_FATAL, TAG, "SSD 监听者分配缓冲区失败");
		exit(1);
	}

	for (;;) {
		uint32_t req_len = LISTENER_SB_SIZE;
		uint32_t cmd, status = 0, out_len = 0;
		uint32_t rsp_total;
		ssize_t got;
		int ret;

		ret = qseecom_listener_recv(&q, id, req, LISTENER_SB_SIZE, &req_len);
		if (ret) {
			__android_log_print(ANDROID_LOG_ERROR, TAG,
					    "listener %u 接收失败: %s", id, strerror(-ret));
			exit(1);
		}
		if (req_len < SSD_REQUEST_HDR)
			continue;

		cmd = rd32(req);
		memset(rsp, 0, SSD_RESPONSE_HDR + SSD_SIZE);
		wr32(rsp, cmd);
		rsp_total = SSD_RESPONSE_HDR + SSD_SIZE;

		if (part < 0) {
			for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
				part = open(paths[i], O_RDWR | O_CLOEXEC);
				if (part >= 0)
					break;
			}
			if (part < 0)
				__android_log_print(ANDROID_LOG_ERROR, TAG,
						    "打开 ssd 分区失败: %s", strerror(errno));
		}

		if (cmd == SSD_READ_CMD) {
			if (part >= 0)
				got = pread(part, rsp + SSD_RESPONSE_HDR, SSD_SIZE, 0);
			else
				got = -1;
			if (got == SSD_SIZE) {
				status = 0;
				out_len = SSD_SIZE;
			} else {
				status = 3;
				out_len = 0;
				if (got >= 0)
					__android_log_print(ANDROID_LOG_WARN, TAG,
							    "ssd 读取不足: %zd", got);
				else
					__android_log_print(ANDROID_LOG_ERROR, TAG,
							    "ssd 读取失败: %s", strerror(errno));
			}
		} else if (cmd == SSD_WRITE_CMD) {
			got = -1;
			if (part >= 0 && req_len >= SSD_REQUEST_HDR + SSD_SIZE)
				got = pwrite(part, req + SSD_REQUEST_HDR, SSD_SIZE, 0);
			if (got == SSD_SIZE) {
				status = 0;
				out_len = SSD_SIZE;
			} else {
				status = 2;
				out_len = 0;
				if (part < 0 || req_len < SSD_REQUEST_HDR + SSD_SIZE)
					__android_log_print(ANDROID_LOG_ERROR, TAG,
							    "ssd 写请求不完整: %u", req_len);
				else
					__android_log_print(ANDROID_LOG_ERROR, TAG,
							    "ssd 写入失败: %s", strerror(errno));
			}
			rsp_total = SSD_RESPONSE_HDR;
		} else {
			status = 0xffffffff;
			out_len = 0;
			rsp_total = SSD_RESPONSE_HDR;
			__android_log_print(ANDROID_LOG_WARN, TAG,
					    "SSD 监听者未知命令 0x%08x", cmd);
		}

		wr32(rsp + 4, status);
		wr32(rsp + 8, out_len);
		ret = qseecom_listener_respond(&q, id, rsp, rsp_total,
					       QSEECOM_LISTENER_STATUS_SUCCESS);
		if (ret) {
			__android_log_print(ANDROID_LOG_ERROR, TAG,
					    "listener %u 应答失败: %s", id, strerror(-ret));
			exit(1);
		}
		served++;
		if (served <= 4 || (served % 32) == 0)
			__android_log_print(ANDROID_LOG_INFO, TAG,
					    "SSD 已应答 %lu 次，最后命令 0x%x 状态 %u 长度 %u",
					    served, cmd, status, out_len);
	}
	return NULL;
}

static pthread_t start_listener(uint32_t id, void *(*fn)(void *))
{
	pthread_t thread;
	int ret;

	ret = qseecom_listener_register(&q, id, LISTENER_SB_SIZE);
	if (ret) {
		__android_log_print(ANDROID_LOG_FATAL, TAG,
				    "注册 listener %u 失败: %s", id, strerror(-ret));
		exit(1);
	}
	ret = pthread_create(&thread, NULL, fn, (void *)(uintptr_t)id);
	if (ret) {
		__android_log_print(ANDROID_LOG_FATAL, TAG,
				    "启动 listener %u 线程失败: %s", id, strerror(ret));
		exit(1);
	}
	__android_log_print(ANDROID_LOG_INFO, TAG, "listener %u 已注册", id);
	return thread;
}

int main(void)
{
	pthread_t time_thread, ssd_thread;
	int ret;

	memset(&q, 0, sizeof(q));
	q.fd = -1;

	/* /dev/qseecom 由内建驱动创建；节点晚于 early-fs 出现时等一会儿 */
	for (int attempt = 0; attempt < 100; attempt++) {
		ret = qseecom_open(&q, DEV_QSEECOM);
		if (!ret)
			break;
		usleep(50000);
	}
	if (ret) {
		__android_log_print(ANDROID_LOG_FATAL, TAG,
				    "打开 %s 失败: %s", DEV_QSEECOM, strerror(-ret));
		return 1;
	}

	ret = qseecom_lookup(&q, "keymaster64", &app_id);
	if (ret) {
		__android_log_print(ANDROID_LOG_FATAL, TAG,
				    "查询 keymaster64 失败: %s", strerror(-ret));
		return 1;
	}
	__android_log_print(ANDROID_LOG_INFO, TAG, "keymaster64 app id 0x%x", app_id);

	time_thread = start_listener(0xb, time_listener);
	ssd_thread = start_listener(0x3000, ssd_listener);

	pthread_join(time_thread, NULL);
	pthread_join(ssd_thread, NULL);
	return 0;
}
