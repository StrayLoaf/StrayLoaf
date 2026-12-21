// SPDX-License-Identifier: GPL-3.0-or-later

#include <errno.h>
#include <fcntl.h>
#include <misc/fastrpc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define MAX_DSP_ATTRS 256

static void usage(const char *program)
{
	fprintf(stderr, "用法: %s [--device 节点] [--attrs 数量]\n", program);
}

int main(int argc, char **argv)
{
	const char *device = "/dev/fastrpc-cdsp";
	unsigned int attrs = 32;
	unsigned int i;
	int fd;
	int attach_ok;
	int info_ok = 0;
	int nonzero = 0;

	for (i = 1; i < (unsigned int)argc; i++) {
		if (strcmp(argv[i], "--device") == 0 && i + 1 < (unsigned int)argc) {
			device = argv[++i];
		} else if (strcmp(argv[i], "--attrs") == 0 && i + 1 < (unsigned int)argc) {
			char *end = NULL;

			errno = 0;
			attrs = (unsigned int)strtoul(argv[++i], &end, 0);
			if (errno || !end || *end || attrs == 0 || attrs > MAX_DSP_ATTRS) {
				fprintf(stderr, "非法属性数量: %s（范围 1..%d）\n",
					argv[i], MAX_DSP_ATTRS);
				return 2;
			}
		} else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
			usage(argv[0]);
			return 0;
		} else {
			usage(argv[0]);
			return 2;
		}
	}

	fd = open(device, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "打开 %s 失败: %s\n", device, strerror(errno));
		return 1;
	}
	printf("设备 %s 已打开\n", device);

	attach_ok = ioctl(fd, FASTRPC_IOCTL_INIT_ATTACH) == 0;
	if (attach_ok) {
		printf("INIT_ATTACH: 成功\n");
	} else {
		fprintf(stderr, "INIT_ATTACH: 失败: %s\n", strerror(errno));
	}

	for (i = 0; i < attrs; i++) {
		struct fastrpc_ioctl_capability cap = {
			.unused = 0,
			.attribute_id = i,
			.capability = 0,
		};

		if (ioctl(fd, FASTRPC_IOCTL_GET_DSP_INFO, &cap) < 0) {
			fprintf(stderr, "GET_DSP_INFO[%u]: 失败: %s\n", i, strerror(errno));
			continue;
		}
		info_ok = 1;
		if (cap.capability) {
			nonzero++;
			printf("attr[%u] = 0x%08x\n", i, cap.capability);
		}
	}

	if (!info_ok) {
		fprintf(stderr, "GET_DSP_INFO: 全部属性读取失败\n");
	} else {
		printf("GET_DSP_INFO: 读取 %u 项，非零 %d 项\n", attrs, nonzero);
	}
	close(fd);

	return attach_ok && info_ok ? 0 : 1;
}
