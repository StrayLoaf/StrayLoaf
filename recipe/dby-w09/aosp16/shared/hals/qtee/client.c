// SPDX-License-Identifier: GPL-2.0-only
/*
 * /dev/qseecom 客户端实现。每个函数就是一次 ioctl，错误统一转成 -errno。
 */
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <linux/qcom_qseecom.h>

#include "qseecom_client.h"

int qseecom_open(struct qseecom *q, const char *path)
{
	q->fd = open(path, O_RDWR | O_CLOEXEC);
	if (q->fd < 0)
		return -errno;
	return 0;
}

void qseecom_close(struct qseecom *q)
{
	if (q->fd >= 0)
		close(q->fd);
	q->fd = -1;
}

int qseecom_lookup(struct qseecom *q, const char *name, uint32_t *app_id)
{
	struct qseecm_lookup_req arg = {};

	if (strlen(name) >= sizeof(arg.name))
		return -ENAMETOOLONG;
	strcpy(arg.name, name);

	if (ioctl(q->fd, QSEECOM_IOC_LOOKUP, &arg))
		return -errno;

	*app_id = arg.app_id;
	return 0;
}

int qseecom_send(struct qseecom *q, uint32_t app_id, const void *req,
		 uint32_t req_len, void *rsp, uint32_t rsp_len,
		 struct qseecom_result *result)
{
	struct qseecm_send_req arg = {
		.req = (uintptr_t)req,
		.rsp = (uintptr_t)rsp,
		.req_len = req_len,
		.rsp_len = rsp_len,
		.app_id = app_id,
	};

	if (ioctl(q->fd, QSEECOM_IOC_SEND, &arg))
		return -errno;

	if (result) {
		result->result = arg.result;
		result->resp_type = arg.resp_type;
		result->data = arg.data;
	}
	return 0;
}

int qseecom_listener_register(struct qseecom *q, uint32_t id, uint32_t sb_size)
{
	struct qseecm_listener_req arg = {
		.listener_id = id,
		.sb_size = sb_size,
	};

	if (ioctl(q->fd, QSEECOM_IOC_LISTENER_REGISTER, &arg))
		return -errno;
	return 0;
}

int qseecom_listener_deregister(struct qseecom *q, uint32_t id)
{
	struct qseecm_listener_req arg = {
		.listener_id = id,
	};

	if (ioctl(q->fd, QSEECOM_IOC_LISTENER_DEREGISTER, &arg))
		return -errno;
	return 0;
}

int qseecom_listener_recv(struct qseecom *q, uint32_t id, void *buf,
			  uint32_t buf_len, uint32_t *out_len)
{
	struct qseecm_listener_req arg = {
		.listener_id = id,
		.buf = (uintptr_t)buf,
		.len = buf_len,
	};

	if (ioctl(q->fd, QSEECOM_IOC_LISTENER_RECV, &arg))
		return -errno;

	*out_len = arg.len;
	return 0;
}

int qseecom_listener_respond(struct qseecom *q, uint32_t id, const void *buf,
			     uint32_t len, uint32_t status)
{
	struct qseecm_listener_req arg = {
		.listener_id = id,
		.buf = (uintptr_t)buf,
		.len = len,
		.status = status,
	};

	if (ioctl(q->fd, QSEECOM_IOC_LISTENER_RESP, &arg))
		return -errno;
	return 0;
}

int qseecom_tzlog(struct qseecom *q, void *buf, uint32_t buf_len,
		  uint32_t *copied, uint32_t *total)
{
	struct qseecm_tzlog_req arg = {
		.buf = (uintptr_t)buf,
		.len = buf_len,
	};

	if (ioctl(q->fd, QSEECOM_IOC_TZLOG, &arg))
		return -errno;

	if (copied)
		*copied = arg.len;
	if (total)
		*total = arg.size;
	return 0;
}

int qseecom_prng_clk(struct qseecom *q, uint32_t op,
		     struct qseecm_prng_clk *info)
{
	struct qseecm_prng_clk arg = { .op = op };

	if (ioctl(q->fd, QSEECOM_IOC_PRNG_CLK, &arg))
		return -errno;

	*info = arg;
	return 0;
}

int qseecom_tzdiag(struct qseecom *q, void *buf, uint32_t buf_len,
		   uint32_t *copied, uint32_t *total)
{
	struct qseecm_tzlog_req arg = {
		.buf = (uintptr_t)buf,
		.len = buf_len,
	};

	if (ioctl(q->fd, QSEECOM_IOC_TZDIAG, &arg))
		return -errno;

	if (copied)
		*copied = arg.len;
	if (total)
		*total = arg.size;
	return 0;
}
