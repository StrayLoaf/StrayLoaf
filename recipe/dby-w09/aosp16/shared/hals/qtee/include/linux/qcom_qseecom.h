/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
/*
 * /dev/qseecom 的用户态 UAPI 副本。
 *
 * Soong 构建路径拿不到内核源码树，因此这里放一份与内核补丁
 * 0014-qseecom-add-char-device.patch 中 include/uapi/linux/qcom_qseecom.h
 * 逐字一致的副本；修改 ioctl 结构时两处必须同步。
 */
#ifndef _UAPI_LINUX_QCOM_QSEECOM_H
#define _UAPI_LINUX_QCOM_QSEECOM_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define QSEECOM_APP_NAME_MAX	64

/* 监听者应答的状态数值，与 SCM 侧一致 */
#define QSEECOM_LISTENER_STATUS_SUCCESS	0
#define QSEECOM_LISTENER_STATUS_FAILURE	0xFFFFFFFF

struct qseecm_lookup_req {
	char name[QSEECOM_APP_NAME_MAX];
	__u32 app_id;
	__u32 reserved;
};

struct qseecm_send_req {
	__u64 req;
	__u64 rsp;
	__u32 req_len;
	__u32 rsp_len;
	__u32 app_id;
	__u32 result;
	__u64 resp_type;
	__u64 data;
};

struct qseecm_listener_req {
	__u32 listener_id;
	__u32 sb_size;
	__u32 len;
	__u32 status;
	__u64 buf;
};

struct qseecm_tzlog_req {
	__u64 buf;
	__u32 len;
	__u32 size;
};

struct qseecm_prng_clk {
	__u32 op;
	__s32 ret;
	__s32 clk_ret;
	__u32 hold;
	__u32 flags;
	__u32 rate_hz;
	__u32 status;
	__u32 data;
};

/* qseecm_prng_clk.op */
#define QSEECOM_PRNG_CLK_STATUS		0
#define QSEECOM_PRNG_CLK_ENABLE		1
#define QSEECOM_PRNG_CLK_RELEASE	2

/* qseecm_prng_clk.flags */
#define QSEECOM_PRNG_CLK_CLOCK		(1u << 0)
#define QSEECOM_PRNG_CLK_MAPPED		(1u << 1)
#define QSEECOM_PRNG_CLK_DATA_AVAIL	(1u << 2)

#define QSEECOM_IOC_LOOKUP		_IOWR('q', 0x01, struct qseecm_lookup_req)
#define QSEECOM_IOC_SEND		_IOWR('q', 0x02, struct qseecm_send_req)
#define QSEECOM_IOC_LISTENER_REGISTER	_IOW('q', 0x10, struct qseecm_listener_req)
#define QSEECOM_IOC_LISTENER_DEREGISTER	_IOW('q', 0x11, struct qseecm_listener_req)
#define QSEECOM_IOC_LISTENER_RECV	_IOWR('q', 0x12, struct qseecm_listener_req)
#define QSEECOM_IOC_LISTENER_RESP	_IOW('q', 0x13, struct qseecm_listener_req)
#define QSEECOM_IOC_TZLOG		_IOWR('q', 0x20, struct qseecm_tzlog_req)
#define QSEECOM_IOC_TZDIAG		_IOWR('q', 0x21, struct qseecm_tzlog_req)
#define QSEECOM_IOC_PRNG_CLK		_IOWR('q', 0x22, struct qseecm_prng_clk)

#endif /* _UAPI_LINUX_QCOM_QSEECOM_H */
