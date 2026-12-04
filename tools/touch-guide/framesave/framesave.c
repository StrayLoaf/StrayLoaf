// SPDX-License-Identifier: GPL-2.0
/*
 * 把触摸驱动的原始帧按驱动给出的帧率存成文件。
 *
 * 驱动从 6.18 线新增两个只读属性：frame_seq（自增序号）与 last_frame
 * （最近一帧原始数据）。本程序按毫秒级轮询序号，序号变化后读一帧，读前
 * 读后各取一次序号，两次不同说明中断线程在读的过程中改写了缓冲区，丢弃
 * 这次结果。记录格式为小端：u64 单调时钟微秒、u32 长度、随后是帧内容。
 *
 * 用法：framesave -i <spi 设备目录> -d <秒数> -o <文件>
 */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define FRAME_MAX 4096

static uint64_t mono_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static int read_file(const char *path, char *buf, size_t cap, ssize_t *got)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = read(fd, buf, cap);
	close(fd);
	if (n < 0)
		return -1;
	*got = n;
	return 0;
}

static int read_seq(const char *path, uint64_t *seq)
{
	char buf[64];
	ssize_t n;

	if (read_file(path, buf, sizeof(buf) - 1, &n))
		return -1;
	buf[n] = '\0';
	*seq = strtoull(buf, NULL, 10);
	return 0;
}

int main(int argc, char **argv)
{
	const char *dir = NULL, *out = NULL;
	double seconds = 10;
	char seq_path[512], frame_path[512];
	uint8_t frame[FRAME_MAX];
	uint64_t t_end, t_start, prev = 0;
	unsigned long saved = 0;
	FILE *file;
	int opt;

	while ((opt = getopt(argc, argv, "i:d:o:")) != -1) {
		switch (opt) {
		case 'i':
			dir = optarg;
			break;
		case 'd':
			seconds = atof(optarg);
			break;
		case 'o':
			out = optarg;
			break;
		default:
			fprintf(stderr, "用法: %s -i <sysfs 设备目录> -d <秒> -o <文件>\n",
				argv[0]);
			return 2;
		}
	}
	if (!dir || !out) {
		fprintf(stderr, "用法: %s -i <sysfs 设备目录> -d <秒> -o <文件>\n",
			argv[0]);
		return 2;
	}

	snprintf(seq_path, sizeof(seq_path), "%s/frame_seq", dir);
	snprintf(frame_path, sizeof(frame_path), "%s/last_frame", dir);

	file = fopen(out, "wb");
	if (!file) {
		fprintf(stderr, "打开输出失败 %s: %s\n", out, strerror(errno));
		return 1;
	}
	if (read_seq(seq_path, &prev)) {
		fprintf(stderr, "读取 frame_seq 失败: %s\n", strerror(errno));
		fclose(file);
		return 1;
	}

	t_start = mono_us();
	t_end = t_start + (uint64_t)(seconds * 1e6);

	while (mono_us() < t_end) {
		uint64_t before, after, now;
		ssize_t n;
		uint32_t len;

		if (read_seq(seq_path, &before)) {
			fprintf(stderr, "读取 frame_seq 失败: %s\n", strerror(errno));
			break;
		}
		if (before == prev) {
			struct timespec ts = { 0, 200000 };

			nanosleep(&ts, NULL);
			continue;
		}
		if (read_file(frame_path, (char *)frame, sizeof(frame), &n)) {
			fprintf(stderr, "读取 last_frame 失败: %s\n", strerror(errno));
			break;
		}
		if (read_seq(seq_path, &after) || after != before) {
			/* 读取期间又被改写，这一帧不完整 */
			continue;
		}
		prev = before;
		now = mono_us();
		len = (uint32_t)n;
		fwrite(&now, sizeof(now), 1, file);
		fwrite(&len, sizeof(len), 1, file);
		fwrite(frame, 1, len, file);
		saved++;
	}

	fclose(file);
	printf("保存 %lu 帧，%.2f 秒，%.1f 帧/秒 → %s\n", saved,
	       (mono_us() - t_start) / 1e6, saved / ((mono_us() - t_start) / 1e6),
	       out);
	return 0;
}
