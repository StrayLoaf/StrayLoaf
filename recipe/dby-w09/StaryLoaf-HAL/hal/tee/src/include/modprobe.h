/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef QTEE_MODPROBE_H
#define QTEE_MODPROBE_H

typedef void (*modprobe_log)(const char *fmt, ...);

struct modprobe_stat {
	unsigned int requested;
	unsigned int loaded;
	unsigned int present;
	unsigned int failed;
};

struct modprobe_stat modprobe_load(const char *dir, modprobe_log log);

#endif
