// SPDX-License-Identifier: GPL-2.0
/*
 * 读取 swapfile 首个数据块的物理块号，用作内核 resume_offset。
 *
 * resume_offset 以 PAGE_SIZE 为单位；f2fs 的块大小同样为 4096 字节，
 * FIBMAP 返回的块号可以直接作为 resume_offset。偏移在 swapon 之后读取：
 * f2fs 会在激活 swapfile 时迁移并按 section 边界整理数据块。
 */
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

	/* 0 表示首块未映射（稀疏文件），不能作为 resume_offset。 */
	if (block <= 0) {
		fprintf(stderr, "%s 的首块未映射，无法读取 resume_offset\n", path);
		close(fd);
		return 1;
	}

	printf("%d\n", block);
	close(fd);
	return 0;
}
