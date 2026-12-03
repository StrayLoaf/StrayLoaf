/* SPDX-License-Identifier: GPL-2.0-only
 *
 * 首阶段设备节点，接口见 include/devnode.h。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include "devnode.h"

/*
 * sysfs 的类目录与对应的 inode 类型。block 之外的设备节点都是字符设备。
 * mem 类下是 /dev/mem、/dev/kmem 这类直接访问物理内存的节点，探针用 /dev/mem
 * 读写 GCC 寄存器（内核需要 CONFIG_DEVMEM）。
 */
static const struct {
	const char *cls;
	mode_t type;
} dev_classes[] = {
	{ "block", S_IFBLK },
	{ "misc", S_IFCHR },
	{ "mem", S_IFCHR },
	{ "tty", S_IFCHR },
};

static int read_dev_numbers(const char *syspath, unsigned int *major,
			    unsigned int *minor)
{
	FILE *fp;
	int ret;

	fp = fopen(syspath, "re");
	if (!fp)
		return -errno;
	ret = fscanf(fp, "%u:%u", major, minor);
	fclose(fp);
	return ret == 2 ? 0 : -ENOENT;
}

static int make_node(const char *path, unsigned int major, unsigned int minor,
		     mode_t mode)
{
	if (!mknod(path, mode, makedev(major, minor)) || errno == EEXIST)
		return 0;
	return -errno;
}

int devnode_setup(void)
{
	/* 挂载失败多半是已经挂过（EBUSY），交给后面的 open 去判断 */
	mkdir("/dev", 0755);
	mkdir("/proc", 0755);
	mkdir("/sys", 0755);
	mkdir("/sys/kernel/debug", 0755);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	/* 延迟 probe 名单、DRM 与时钟状态都在 debugfs 下，首阶段没人帮我们挂 */
	mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
	if (mount("tmpfs", "/dev", "tmpfs", 0, "mode=0755"))
		return -errno;

	/* kmsg 不在任何类目录里，内核固定给 1:11，权限与 Android 的 ueventd 一致 */
	return make_node("/dev/kmsg", 1, 11, S_IFCHR | 0600);
}

int devnode_ensure(const char *path)
{
	const char *name;
	char syspath[PATH_MAX];
	size_t i;

	if (!access(path, F_OK))
		return 0;

	name = strrchr(path, '/');
	name = name ? name + 1 : path;
	for (i = 0; i < sizeof(dev_classes) / sizeof(dev_classes[0]); i++) {
		unsigned int major, minor;

		snprintf(syspath, sizeof(syspath), "/sys/class/%s/%s/dev",
			 dev_classes[i].cls, name);
		if (read_dev_numbers(syspath, &major, &minor))
			continue;
		return make_node(path, major, minor,
				 dev_classes[i].type | 0600);
	}
	return -ENOENT;
}
