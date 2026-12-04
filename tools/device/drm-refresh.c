// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#define CARD "/dev/dri/card0"

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static unsigned int mode_vrefresh(const drmModeModeInfo *mode)
{
	uint64_t den = (uint64_t)mode->htotal * mode->vtotal;

	if (!den)
		return 0;
	return (unsigned int)(((uint64_t)mode->clock * 1000 + den / 2) / den);
}

/*
 * 找到第一个已连接且带 encoder 的连接器，并通过 encoder 取得 CRTC。
 * 返回的连接器由调用方释放。
 */
static drmModeConnector *find_connector(int fd, drmModeRes *res, uint32_t *crtc_id)
{
	int i;

	for (i = 0; i < res->count_connectors; i++) {
		drmModeConnector *conn = drmModeGetConnector(fd, res->connectors[i]);
		drmModeEncoder *enc;

		if (!conn)
			continue;
		if (conn->connection != DRM_MODE_CONNECTED || !conn->encoder_id) {
			drmModeFreeConnector(conn);
			continue;
		}
		enc = drmModeGetEncoder(fd, conn->encoder_id);
		if (enc) {
			*crtc_id = enc->crtc_id;
			drmModeFreeEncoder(enc);
		}
		if (*crtc_id)
			return conn;
		drmModeFreeConnector(conn);
	}
	return NULL;
}

/* 连续等待若干次 vblank，用单调时钟换算刷新率 */
static int measure_vblank(int fd, uint32_t crtc_id, int frames)
{
	drm_wait_vblank_t wait = { 0 };
	uint64_t start, end;
	int i;

	for (i = 0; i < 5; i++) {
		wait.request.type = (enum drm_vblank_seq_type)DRM_VBLANK_RELATIVE;
		wait.request.sequence = 1;
		if (ioctl(fd, DRM_IOCTL_WAIT_VBLANK, &wait)) {
			fprintf(stderr, "WAIT_VBLANK: %s\n", strerror(errno));
			return 1;
		}
	}

	start = now_ns();
	for (i = 0; i < frames; i++) {
		/* 内核会原地改写 request，每轮重新设置为相对等待 */
		wait.request.type = (enum drm_vblank_seq_type)DRM_VBLANK_RELATIVE;
		wait.request.sequence = 1;
		if (ioctl(fd, DRM_IOCTL_WAIT_VBLANK, &wait)) {
			fprintf(stderr, "WAIT_VBLANK: %s\n", strerror(errno));
			return 1;
		}
	}
	end = now_ns();

	printf("crtc=%u frames=%d elapsed=%.3f ms rate=%.2f Hz\n",
	       crtc_id, frames, (end - start) / 1e6,
	       frames * 1e9 / (double)(end - start));
	return 0;
}

/* 用 CRTC 序号在给定时间窗内测量刷新率 */
static int measure_sequence(int fd, uint32_t crtc_id, double seconds)
{
	uint64_t seq0 = 0, seq1 = 0, ns0 = 0, ns1 = 0;
	uint64_t start;
	double elapsed;

	if (drmCrtcGetSequence(fd, crtc_id, &seq0, &ns0)) {
		fprintf(stderr, "drmCrtcGetSequence: %s\n", strerror(errno));
		return 1;
	}

	start = now_ns();
	while ((double)(now_ns() - start) / 1e9 < seconds)
		usleep(10000);

	if (drmCrtcGetSequence(fd, crtc_id, &seq1, &ns1)) {
		fprintf(stderr, "drmCrtcGetSequence: %s\n", strerror(errno));
		return 1;
	}

	if (seq1 <= seq0) {
		fprintf(stderr, "vblank 序号没有推进: %llu -> %llu\n",
			(unsigned long long)seq0, (unsigned long long)seq1);
		return 1;
	}

	elapsed = (double)(now_ns() - start) / 1e9;
	printf("seq %llu -> %llu, %.3f s, %.2f Hz\n",
	       (unsigned long long)seq0, (unsigned long long)seq1,
	       elapsed, (double)(seq1 - seq0) / elapsed);
	return 0;
}

static uint32_t create_fb(int fd, uint32_t width, uint32_t height)
{
	struct drm_mode_create_dumb create = {
		.width = width,
		.height = height,
		.bpp = 32,
	};
	struct drm_mode_map_dumb map = { 0 };
	uint32_t fb_id = 0;
	void *ptr;

	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &create)) {
		fprintf(stderr, "CREATE_DUMB: %s\n", strerror(errno));
		return 0;
	}
	if (drmModeAddFB(fd, width, height, 24, 32, create.pitch,
			 create.handle, &fb_id)) {
		fprintf(stderr, "AddFB: %s\n", strerror(errno));
		return 0;
	}

	map.handle = create.handle;
	if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map)) {
		fprintf(stderr, "MAP_DUMB: %s\n", strerror(errno));
		return fb_id;
	}

	ptr = mmap(NULL, create.size, PROT_READ | PROT_WRITE, MAP_SHARED,
		   fd, map.offset);
	if (ptr != MAP_FAILED) {
		/* 灰色底便于目视确认新帧缓冲已经上屏 */
		memset(ptr, 0x40, create.size);
		munmap(ptr, create.size);
	}
	return fb_id;
}

static int switch_mode(int fd, drmModeRes *res, unsigned int want_hz, int hold)
{
	drmModeConnector *conn = NULL;
	drmModeCrtc *old = NULL;
	const drmModeModeInfo *chosen = NULL;
	uint32_t crtc_id = 0, fb_id = 0;
	int i, ret = 1;

	conn = find_connector(fd, res, &crtc_id);
	if (!conn) {
		fprintf(stderr, "没有已连接的连接器\n");
		goto out;
	}

	printf("connector=%u crtc=%u\n", conn->connector_id, crtc_id);

	for (i = 0; i < conn->count_modes; i++) {
		if (mode_vrefresh(&conn->modes[i]) == want_hz) {
			chosen = &conn->modes[i];
			break;
		}
	}
	if (!chosen) {
		fprintf(stderr, "没有 %u Hz 模式，可用模式：\n", want_hz);
		for (i = 0; i < conn->count_modes; i++) {
			const drmModeModeInfo *mode = &conn->modes[i];

			fprintf(stderr, "  %s %ux%u@%u\n", mode->name,
				mode->hdisplay, mode->vdisplay,
				mode_vrefresh(mode));
		}
		goto out;
	}

	/* 保存当前 CRTC 状态，测量结束后恢复 */
	old = drmModeGetCrtc(fd, crtc_id);
	if (!old) {
		fprintf(stderr, "drmModeGetCrtc: %s\n", strerror(errno));
		goto out;
	}

	fb_id = create_fb(fd, chosen->hdisplay, chosen->vdisplay);
	if (!fb_id) {
		fprintf(stderr, "创建帧缓冲失败\n");
		goto out;
	}

	printf("设置 %s@%u Hz，fb=%u\n", chosen->name, want_hz, fb_id);
	if (drmModeSetCrtc(fd, crtc_id, fb_id, 0, 0, &conn->connector_id, 1,
			   (drmModeModeInfo *)chosen)) {
		fprintf(stderr, "drmModeSetCrtc: %s\n", strerror(errno));
		goto out;
	}

	usleep(200000);
	if (measure_sequence(fd, crtc_id, 1.0))
		goto restore;

	printf("保持 %d 秒\n", hold);
	sleep((unsigned int)hold);

restore:
	/* 恢复失败时保留当前状态并明确报告，避免误以为已经还原 */
	if (old->mode_valid) {
		if (drmModeSetCrtc(fd, crtc_id, old->buffer_id, (uint32_t)old->x,
				   (uint32_t)old->y, &conn->connector_id, 1,
				   &old->mode)) {
			fprintf(stderr, "恢复 CRTC 状态: %s\n", strerror(errno));
			goto out;
		}
	} else if (!old->buffer_id) {
		if (drmModeSetCrtc(fd, crtc_id, 0, 0, 0, NULL, 0, NULL)) {
			fprintf(stderr, "恢复 CRTC 状态: %s\n", strerror(errno));
			goto out;
		}
	} else {
		fprintf(stderr, "原有 CRTC 状态无法恢复，请重新启动图形会话\n");
		goto out;
	}
	ret = 0;

out:
	if (old)
		drmModeFreeCrtc(old);
	if (conn)
		drmModeFreeConnector(conn);
	return ret;
}

int main(int argc, char **argv)
{
	drmModeRes *res;
	int fd, ret;

	fd = open(CARD, O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "打开 %s: %s\n", CARD, strerror(errno));
		return 1;
	}

	res = drmModeGetResources(fd);
	if (!res) {
		fprintf(stderr, "drmModeGetResources: %s\n", strerror(errno));
		close(fd);
		return 1;
	}

	if (argc == 1) {
		drmModeConnector *conn;
		uint32_t crtc_id = 0;

		conn = find_connector(fd, res, &crtc_id);
		if (!conn) {
			fprintf(stderr, "没有已连接的连接器\n");
			drmModeFreeResources(res);
			close(fd);
			return 1;
		}
		drmModeFreeConnector(conn);

		ret = measure_vblank(fd, crtc_id, 120);
	} else {
		char *end;
		unsigned long hz;
		int hold = 5;

		errno = 0;
		hz = strtoul(argv[1], &end, 10);
		if (errno || *end != '\0' || !hz) {
			fprintf(stderr, "刷新率不是合法数值: %s\n", argv[1]);
			drmModeFreeResources(res);
			close(fd);
			return 1;
		}
		if (argc > 2) {
			hold = atoi(argv[2]);
			if (hold < 0) {
				fprintf(stderr, "保持秒数不能为负: %s\n", argv[2]);
				drmModeFreeResources(res);
				close(fd);
				return 1;
			}
		}

		/* 合成器运行时无法取得 master，提示后继续尝试 */
		if (drmSetMaster(fd))
			fprintf(stderr, "drmSetMaster: %s（继续尝试）\n",
				strerror(errno));

		ret = switch_mode(fd, res, (unsigned int)hz, hold);
		drmDropMaster(fd);
	}

	drmModeFreeResources(res);
	close(fd);
	return ret;
}
