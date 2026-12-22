/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef QTEE_QSEECOM_CLIENT_H
#define QTEE_QSEECOM_CLIENT_H

#include <linux/qcom_qseecom.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct qseecom {
	int fd;
};

struct qseecom_result {
	uint32_t result;
	uint64_t resp_type;
	uint64_t data;
};

int qseecom_open(struct qseecom *q, const char *path);
void qseecom_close(struct qseecom *q);

int qseecom_lookup(struct qseecom *q, const char *name, uint32_t *app_id);

int qseecom_send(struct qseecom *q, uint32_t app_id, const void *req,
		 uint32_t req_len, void *rsp, uint32_t rsp_len,
		 struct qseecom_result *result);

int qseecom_listener_register(struct qseecom *q, uint32_t id, uint32_t sb_size);
int qseecom_listener_deregister(struct qseecom *q, uint32_t id);

int qseecom_listener_recv(struct qseecom *q, uint32_t id, void *buf,
			  uint32_t buf_len, uint32_t *out_len);

int qseecom_listener_respond(struct qseecom *q, uint32_t id, const void *buf,
			     uint32_t len, uint32_t status);

int qseecom_tzlog(struct qseecom *q, void *buf, uint32_t buf_len,
		  uint32_t *copied, uint32_t *total);

int qseecom_tzdiag(struct qseecom *q, void *buf, uint32_t buf_len,
		   uint32_t *copied, uint32_t *total);

int qseecom_prng_clk(struct qseecom *q, uint32_t op,
		     struct qseecm_prng_clk *info);

#ifdef __cplusplus
}
#endif

#endif
