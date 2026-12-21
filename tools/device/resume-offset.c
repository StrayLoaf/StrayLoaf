// SPDX-License-Identifier: GPL-2.0
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <linux/fs.h>

int main(int argc, char **argv)
{
	const char *path;
	int fd, block = 0;

	if (argc != 2) {
		fprintf(stderr, "用法: %s <swapfile>\n", argv[0]);
		return 1;
	}
	path = argv[1];

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "打开 %s 失败: %s\n", path, strerror(errno));
		return 1;
	}

	if (ioctl(fd, FIBMAP, &block) < 0) {
		fprintf(stderr, "读取 %s 的块映射失败: %s\n", path, strerror(errno));
		close(fd);
		return 1;
	}

	if (block <= 0) {
		fprintf(stderr, "%s 的首块未映射，无法读取 resume_offset\n", path);
		close(fd);
		return 1;
	}

	printf("%d\n", block);
	close(fd);
	return 0;
}
