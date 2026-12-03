/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * 首阶段最简模块装载。
 *
 * qtee-smoke 以 rdinit=/qtee-smoke 充当 PID 1 时，init 的 LoadKernelModules()
 * 不会执行，而 UFS 与它的 QMP PHY 都是模块，块设备因此不会出现。这里按 init
 * 的 libmodprobe 行为补上装载：读 modules.load 得到请求清单，按 modules.dep
 * 递归先装依赖，用 finit_module 装载，参数留空。
 *
 * 别名（modalias）、黑名单与软依赖都没有实现：探测只用到本机构建的同版本模块。
 */
#ifndef QTEE_MODPROBE_H
#define QTEE_MODPROBE_H

/* 与 klogf 同形，便于把模块装载记录进 /dev/kmsg 的同一路日志。 */
typedef void (*modprobe_log)(const char *fmt, ...);

struct modprobe_stat {
	unsigned int requested; /* modules.load 的行数 */
	unsigned int loaded;    /* finit_module 成功 */
	unsigned int present;   /* 已在位，finit_module 返回 EEXIST */
	unsigned int failed;    /* 装载失败，每条另有日志 */
};

/*
 * 从 dir（形如 /lib/modules）装载模块，返回统计。失败不阻断调用者：qseecom
 * 通道不依赖 UFS，块设备缺席只影响日志落盘，由调用者按统计决定后续动作。
 */
struct modprobe_stat modprobe_load(const char *dir, modprobe_log log);

#endif
