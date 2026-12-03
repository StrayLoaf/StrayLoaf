/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * 首阶段的设备节点。
 *
 * 内核没有开 CONFIG_DEVTMPFS：正常启动时首阶段 init 把 tmpfs 挂到 /dev，由
 * ueventd 按 uevent 逐个 mknod。探针以 rdinit 直接当 PID 1 时这两者都不在，
 * /dev 是空的，open("/dev/kmsg") 与 open("/dev/qseecom") 全部失败，日志只剩
 * 内核给 init 打开的 fd 2（console），落不了盘。
 *
 * 这里做两件事：挂一份 tmpfs 到 /dev 并造好 kmsg，再按名字到 sysfs 的类目录
 * 里取主次设备号，按需补出其余的节点。只覆盖 block、misc、tty 三类，够探针用。
 */
#ifndef QTEE_DEVNODE_H
#define QTEE_DEVNODE_H

/* 挂 proc、sysfs 与 tmpfs /dev，并造出 /dev/kmsg。返回 0 或 -errno。 */
int devnode_setup(void);

/*
 * 确保 path 存在：不存在就到 /sys/class/<类>/<name>/dev 取主次号后 mknod。
 * 返回 0、-ENOENT（sysfs 里也没有）或 -errno。调用者仍应照常尝试 open。
 */
int devnode_ensure(const char *path);

#endif
