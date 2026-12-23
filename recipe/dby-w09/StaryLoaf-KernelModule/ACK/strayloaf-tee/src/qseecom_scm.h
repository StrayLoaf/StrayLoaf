/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __QSEECOM_SCM_H
#define __QSEECOM_SCM_H

#include <linux/device.h>
#include <linux/firmware/qcom/qcom_tzmem.h>
#include <linux/types.h>

struct qcom_scm_qseecom_resp {
	u64 result;
	u64 resp_type;
	u64 data;
};

#define QCOM_SCM_QSEECOM_RESULT_SUCCESS			0
#define QCOM_SCM_QSEECOM_RESULT_INCOMPLETE		1
#define QCOM_SCM_QSEECOM_RESULT_BLOCKED_ON_LISTENER	2
#define QCOM_SCM_QSEECOM_RESULT_FAILURE			0xFFFFFFFF

#define QCOM_SCM_QSEECOM_RES_APP_ID		0xEE01
#define QCOM_SCM_QSEECOM_RES_LISTENER_ID	0xEE02

void qseecom_scm_set_pool(struct qcom_tzmem_pool *pool, struct device *dev);
int qseecom_scm_app_get_id(const char *app_name, u32 *app_id);
int qseecom_scm_app_send_raw(u32 app_id, void *req, size_t req_size,
			     void *rsp, size_t rsp_size,
			     struct qcom_scm_qseecom_resp *resp);
int qseecom_scm_listener_register(u32 listener_id, phys_addr_t sb_phys,
				  size_t sb_size);
int qseecom_scm_listener_deregister(u32 listener_id);
int qseecom_scm_listener_send_resp(u32 listener_id, u32 status,
				   struct qcom_scm_qseecom_resp *resp);
int qseecom_scm_listener_continue(u32 session_id,
				  struct qcom_scm_qseecom_resp *resp);
int qseecom_scm_get_feature_version(u32 feature, u32 *version);
int qseecom_scm_register_log_buf(phys_addr_t buf_phys, size_t buf_size);
void qseecom_scm_probe(void);

#endif
