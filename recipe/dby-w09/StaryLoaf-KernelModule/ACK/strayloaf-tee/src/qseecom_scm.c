// SPDX-License-Identifier: GPL-2.0-only
#include <linux/device.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/firmware/qcom/qcom_tzmem.h>
#include <linux/kernel.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>

#ifndef QCOM_SCM_QSEECOM_CALL_RAW
#include <linux/arm-smccc.h>
#include <linux/delay.h>
#endif

#include "qseecom_scm.h"

#define QSEECOM_MAX_APP_NAME_SIZE	64

enum qseecom_tz_owner {
	QSEECOM_TZ_OWNER_SIP		= 2,
	QSEECOM_TZ_OWNER_TZ_APPS	= 48,
	QSEECOM_TZ_OWNER_QSEE_OS	= 50,
};

enum qseecom_tz_svc {
	QSEECOM_TZ_SVC_APP_ID_PLACEHOLDER	= 0,
	QSEECOM_TZ_SVC_APP_MGR			= 1,
	QSEECOM_TZ_SVC_LISTENER			= 2,
	QSEECOM_TZ_SVC_INFO			= 6,
};

enum qseecom_tz_cmd_app {
	QSEECOM_TZ_CMD_APP_SEND			= 1,
	QSEECOM_TZ_CMD_APP_LOOKUP		= 3,
	QSEECOM_TZ_CMD_APP_REGISTER_LOG_BUF	= 6,
};

enum qseecom_tz_cmd_listener {
	QSEECOM_TZ_CMD_LISTENER_REGISTER		= 1,
	QSEECOM_TZ_CMD_LISTENER_DEREGISTER		= 2,
	QSEECOM_TZ_CMD_LISTENER_SEND_RESP		= 3,
	QSEECOM_TZ_CMD_LISTENER_CONTINUE		= 4,
	QSEECOM_TZ_CMD_LISTENER_REGISTER_SMCINVOKE	= 6,
	QSEECOM_TZ_CMD_LISTENER_CONTINUE_SMCINVOKE	= 7,
};

enum qseecom_tz_cmd_info {
	QSEECOM_TZ_CMD_INFO_VERSION		= 3,
};

#define QSEECOM_SCM_ARGS_IMPL(num, a, b, c, d, e, f, g, h, i, j, ...) \
	((((a) & 0x3) << 4) | (((b) & 0x3) << 6) | \
	 (((c) & 0x3) << 8) | (((d) & 0x3) << 10) | \
	 (((e) & 0x3) << 12) | (((f) & 0x3) << 14) | \
	 (((g) & 0x3) << 16) | (((h) & 0x3) << 18) | \
	 (((i) & 0x3) << 20) | (((j) & 0x3) << 22) | \
	 ((num) & 0xf))
#define QSEECOM_SCM_ARGS(...) \
	QSEECOM_SCM_ARGS_IMPL(__VA_ARGS__, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)

#define QSEECOM_ARG_VAL		0
#define QSEECOM_ARG_RO		1
#define QSEECOM_ARG_RW		2

#define QSEECOM_MAX_ARGS	10

static DEFINE_MUTEX(qseecom_scm_lock);
static struct qcom_tzmem_pool *qseecom_scm_pool;
static struct device *qseecom_scm_dev;

static char *qseecom_probe_apps;
module_param_named(probe_apps, qseecom_probe_apps, charp, 0444);
MODULE_PARM_DESC(qseecom_probe_apps,
		 "逗号分隔的 QSEE app 名字，覆盖内置候选表");

static bool qseecom_probe_send;
module_param_named(probe_send, qseecom_probe_send, bool, 0444);
MODULE_PARM_DESC(qseecom_probe_send,
		 "向探到的 TA 发 GET_VERSION 与版本协商的冒烟请求");

static const char *const qseecom_probe_names[] = {
	"keymaster",
	"keymaster64",
	"km",
	"km4",
	"qcom.tz.keymaster",
	NULL,
};

static const u32 qseecom_probe_get_version[] = { 0x200 };
static const u32 qseecom_probe_negotiate[] = { 0x207, 4, 5, 4, 5, 0 };

void qseecom_scm_set_pool(struct qcom_tzmem_pool *pool, struct device *dev)
{
	qseecom_scm_pool = pool;
	qseecom_scm_dev = dev;
}

#ifdef QCOM_SCM_QSEECOM_CALL_RAW
static int qseecom_scm_call(u32 owner, u32 svc, u32 cmd, u32 arginfo,
			    const u64 args[QSEECOM_MAX_ARGS],
			    struct qcom_scm_qseecom_resp *resp)
{
	struct qcom_scm_qseecom_resp res = {};
	int ret;

	mutex_lock(&qseecom_scm_lock);
	ret = qcom_scm_qseecom_call_raw(owner, svc, cmd, arginfo, args,
					QSEECOM_MAX_ARGS, &res.result,
					&res.resp_type, &res.data);
	mutex_unlock(&qseecom_scm_lock);
	if (ret)
		return ret;
	if (resp)
		*resp = res;
	return ret;
}
#else
#define QSEECOM_N_REG_ARGS	4
#define QSEECOM_FIRST_EXT_IDX	3
#define QSEECOM_N_EXT_ARGS	(QSEECOM_MAX_ARGS - QSEECOM_N_REG_ARGS + 1)
#define QSEECOM_FIRST_REG_IDX	2
#define QSEECOM_LAST_REG_IDX	(QSEECOM_FIRST_REG_IDX + QSEECOM_N_REG_ARGS - 1)

#define QSEECOM_SCM_FNID(s, c)	((((s) & 0xFF) << 8) | ((c) & 0xFF))
#define QSEECOM_SMC_EBUSY_RETRY	20
#define QSEECOM_SMC_EBUSY_MS	30

#define QSEECOM_SCM_INTERRUPTED		1UL
#define QSEECOM_SCM_V2_EBUSY		(-12)
#define QSEECOM_SCM_ERROR		(-1)
#define QSEECOM_SCM_ENOMEM		(-5)
#define QSEECOM_SCM_EOPNOTSUPP		(-4)
#define QSEECOM_SCM_EINVAL_ADDR		(-3)
#define QSEECOM_SCM_EINVAL_ARG		(-2)

struct qseecom_scm_desc {
	u32 owner;
	u32 svc;
	u32 cmd;
	u32 arginfo;
	u64 args[QSEECOM_MAX_ARGS];
};

static int qseecom_scm_remap_error(int err)
{
	switch (err) {
	case QSEECOM_SCM_ERROR:
		return -EIO;
	case QSEECOM_SCM_EINVAL_ADDR:
	case QSEECOM_SCM_EINVAL_ARG:
		return -EINVAL;
	case QSEECOM_SCM_EOPNOTSUPP:
		return -EOPNOTSUPP;
	case QSEECOM_SCM_ENOMEM:
		return -ENOMEM;
	case QSEECOM_SCM_V2_EBUSY:
		return -EBUSY;
	}
	return -EINVAL;
}

static int qseecom_scm_raw_call(const struct qseecom_scm_desc *desc,
				struct qcom_scm_qseecom_resp *resp)
{
	int arglen = desc->arginfo & 0xf;
	struct arm_smccc_args {
		unsigned long args[8];
	} smc = { };
	struct arm_smccc_res res;
	struct arm_smccc_quirk quirk = { .id = ARM_SMCCC_QUIRK_QCOM_A6 };
	void *extra = NULL;
	int retry = 0;
	int i;
	int ret;

	smc.args[0] = ARM_SMCCC_CALL_VAL(ARM_SMCCC_STD_CALL,
					 ARM_SMCCC_SMC_64,
					 desc->owner,
					 QSEECOM_SCM_FNID(desc->svc, desc->cmd));
	smc.args[1] = desc->arginfo;
	for (i = 0; i < QSEECOM_N_REG_ARGS; i++)
		smc.args[i + QSEECOM_FIRST_REG_IDX] = desc->args[i];

	if (unlikely(arglen > QSEECOM_N_REG_ARGS)) {
		__le64 *ext;

		if (!qseecom_scm_pool)
			return -ENODEV;
		extra = qcom_tzmem_alloc(qseecom_scm_pool,
					 QSEECOM_N_EXT_ARGS * sizeof(u64),
					 GFP_KERNEL);
		if (!extra)
			return -ENOMEM;
		ext = extra;
		for (i = 0; i < QSEECOM_N_EXT_ARGS; i++)
			ext[i] = cpu_to_le64(desc->args[i +
						     QSEECOM_FIRST_EXT_IDX]);
		smc.args[QSEECOM_LAST_REG_IDX] = qcom_tzmem_to_phys(extra);
	}

	quirk.state.a6 = 0;
	do {
		unsigned long a0 = smc.args[0];

		do {
			arm_smccc_smc_quirk(a0, smc.args[1], smc.args[2],
					    smc.args[3], smc.args[4],
					    smc.args[5], quirk.state.a6,
					    smc.args[7], &res, &quirk);
			if (res.a0 == QSEECOM_SCM_INTERRUPTED)
				a0 = res.a0;
		} while (res.a0 == QSEECOM_SCM_INTERRUPTED);

		if (res.a0 == (unsigned long)QSEECOM_SCM_V2_EBUSY &&
		    retry++ <= QSEECOM_SMC_EBUSY_RETRY) {
			msleep(QSEECOM_SMC_EBUSY_MS);
			continue;
		}
		break;
	} while (true);

	if (extra)
		qcom_tzmem_free(extra);

	if (resp) {
		resp->result = res.a1;
		resp->resp_type = res.a2;
		resp->data = res.a3;
	}

	ret = (long)res.a0;
	if (ret)
		return qseecom_scm_remap_error(ret);
	return 0;
}

static int qseecom_scm_call(u32 owner, u32 svc, u32 cmd, u32 arginfo,
			    const u64 args[QSEECOM_MAX_ARGS],
			    struct qcom_scm_qseecom_resp *resp)
{
	struct qseecom_scm_desc desc = {
		.owner = owner,
		.svc = svc,
		.cmd = cmd,
		.arginfo = arginfo,
	};
	int ret;

	memcpy(desc.args, args, sizeof(desc.args));
	mutex_lock(&qseecom_scm_lock);
	ret = qseecom_scm_raw_call(&desc, resp);
	mutex_unlock(&qseecom_scm_lock);
	return ret;
}
#endif

int qseecom_scm_app_get_id(const char *app_name, u32 *app_id)
{
	unsigned long app_name_len = strlen(app_name);
	struct qcom_scm_qseecom_resp res = {};
	u64 args[QSEECOM_MAX_ARGS] = {};
	char *name_buf;
	int ret;

	if (app_name_len >= QSEECOM_MAX_APP_NAME_SIZE)
		return -EINVAL;
	if (!qseecom_scm_pool)
		return -ENODEV;

	name_buf = qcom_tzmem_alloc(qseecom_scm_pool, QSEECOM_MAX_APP_NAME_SIZE,
				    GFP_KERNEL);
	if (!name_buf)
		return -ENOMEM;

	memcpy(name_buf, app_name, app_name_len);
	args[0] = qcom_tzmem_to_phys(name_buf);
	args[1] = app_name_len;
	ret = qseecom_scm_call(QSEECOM_TZ_OWNER_QSEE_OS,
			       QSEECOM_TZ_SVC_APP_MGR,
			       QSEECOM_TZ_CMD_APP_LOOKUP,
			       QSEECOM_SCM_ARGS(2, QSEECOM_ARG_RW,
						QSEECOM_ARG_VAL),
			       args, &res);
	qcom_tzmem_free(name_buf);
	if (ret)
		return ret;

	if (res.result == QCOM_SCM_QSEECOM_RESULT_FAILURE)
		return -ENOENT;
	if (res.result != QCOM_SCM_QSEECOM_RESULT_SUCCESS)
		return -EINVAL;
	if (res.resp_type != QCOM_SCM_QSEECOM_RES_APP_ID)
		return -EINVAL;

	*app_id = res.data;
	return 0;
}

int qseecom_scm_app_send_raw(u32 app_id, void *req, size_t req_size,
			     void *rsp, size_t rsp_size,
			     struct qcom_scm_qseecom_resp *resp)
{
	u64 args[QSEECOM_MAX_ARGS] = {
		app_id,
		qcom_tzmem_to_phys(req),
		req_size,
		qcom_tzmem_to_phys(rsp),
		rsp_size,
	};

	return qseecom_scm_call(QSEECOM_TZ_OWNER_TZ_APPS,
				QSEECOM_TZ_SVC_APP_ID_PLACEHOLDER,
				QSEECOM_TZ_CMD_APP_SEND,
				QSEECOM_SCM_ARGS(5, QSEECOM_ARG_VAL,
						 QSEECOM_ARG_RW,
						 QSEECOM_ARG_VAL,
						 QSEECOM_ARG_RW,
						 QSEECOM_ARG_VAL),
				args, resp);
}

int qseecom_scm_listener_register(u32 listener_id, phys_addr_t sb_phys,
				  size_t sb_size)
{
	struct qcom_scm_qseecom_resp res = {};
	u64 args[QSEECOM_MAX_ARGS] = { listener_id, sb_phys, sb_size };
	int ret;

	ret = qseecom_scm_call(QSEECOM_TZ_OWNER_QSEE_OS,
			       QSEECOM_TZ_SVC_LISTENER,
			       QSEECOM_TZ_CMD_LISTENER_REGISTER_SMCINVOKE,
			       QSEECOM_SCM_ARGS(3, QSEECOM_ARG_VAL,
						QSEECOM_ARG_RW,
						QSEECOM_ARG_VAL),
			       args, &res);
	if (ret)
		return ret;
	if (res.result != QCOM_SCM_QSEECOM_RESULT_SUCCESS) {
		dev_warn(qseecom_scm_dev,
			 "qseecom: listener %u register: result 0x%llx type 0x%llx data 0x%llx\n",
			 listener_id, res.result, res.resp_type, res.data);
		return -EIO;
	}
	if (res.resp_type != QCOM_SCM_QSEECOM_RES_LISTENER_ID)
		dev_info(qseecom_scm_dev,
			 "qseecom: listener %u registered with resp_type 0x%llx data 0x%llx\n",
			 listener_id, res.resp_type, res.data);
	return 0;
}

int qseecom_scm_listener_deregister(u32 listener_id)
{
	struct qcom_scm_qseecom_resp res = {};
	u64 args[QSEECOM_MAX_ARGS] = { listener_id };
	int ret;

	ret = qseecom_scm_call(QSEECOM_TZ_OWNER_QSEE_OS,
			       QSEECOM_TZ_SVC_LISTENER,
			       QSEECOM_TZ_CMD_LISTENER_DEREGISTER,
			       QSEECOM_SCM_ARGS(1, QSEECOM_ARG_VAL),
			       args, &res);
	if (ret)
		return ret;
	if (res.result != QCOM_SCM_QSEECOM_RESULT_SUCCESS)
		return -EIO;
	return 0;
}

int qseecom_scm_listener_send_resp(u32 listener_id, u32 status,
				   struct qcom_scm_qseecom_resp *resp)
{
	struct qcom_scm_qseecom_resp res = {};
	u64 args[QSEECOM_MAX_ARGS] = { listener_id, status };
	int ret;

	ret = qseecom_scm_call(QSEECOM_TZ_OWNER_QSEE_OS,
			       QSEECOM_TZ_SVC_LISTENER,
			       QSEECOM_TZ_CMD_LISTENER_SEND_RESP,
			       QSEECOM_SCM_ARGS(2, QSEECOM_ARG_VAL,
						QSEECOM_ARG_VAL),
			       args, &res);
	if (ret)
		return ret;
	*resp = res;
	return 0;
}

int qseecom_scm_listener_continue(u32 session_id,
				  struct qcom_scm_qseecom_resp *resp)
{
	struct qcom_scm_qseecom_resp res = {};
	u64 args[QSEECOM_MAX_ARGS] = { session_id };
	int ret;

	ret = qseecom_scm_call(QSEECOM_TZ_OWNER_QSEE_OS,
			       QSEECOM_TZ_SVC_LISTENER,
			       QSEECOM_TZ_CMD_LISTENER_CONTINUE_SMCINVOKE,
			       QSEECOM_SCM_ARGS(1, QSEECOM_ARG_VAL),
			       args, &res);
	if (ret)
		return ret;
	*resp = res;
	return 0;
}

int qseecom_scm_get_feature_version(u32 feature, u32 *version)
{
	struct qcom_scm_qseecom_resp res = {};
	u64 args[QSEECOM_MAX_ARGS] = { feature };
	int ret;

	ret = qseecom_scm_call(QSEECOM_TZ_OWNER_SIP,
			       QSEECOM_TZ_SVC_INFO,
			       QSEECOM_TZ_CMD_INFO_VERSION,
			       QSEECOM_SCM_ARGS(1, QSEECOM_ARG_VAL),
			       args, &res);
	if (ret)
		return ret;
	*version = res.result;
	return 0;
}

int qseecom_scm_register_log_buf(phys_addr_t buf_phys, size_t buf_size)
{
	struct qcom_scm_qseecom_resp res = {};
	u64 args[QSEECOM_MAX_ARGS] = { buf_phys, buf_size };
	int ret;

	ret = qseecom_scm_call(QSEECOM_TZ_OWNER_QSEE_OS,
			       QSEECOM_TZ_SVC_APP_MGR,
			       QSEECOM_TZ_CMD_APP_REGISTER_LOG_BUF,
			       QSEECOM_SCM_ARGS(2, QSEECOM_ARG_RW,
						QSEECOM_ARG_VAL),
			       args, &res);
	if (ret)
		return ret;
	if (res.result != QCOM_SCM_QSEECOM_RESULT_SUCCESS) {
		dev_warn(qseecom_scm_dev,
			 "qseecom: log buffer registration: result 0x%llx type 0x%llx data 0x%llx\n",
			 res.result, res.resp_type, res.data);
		return -EIO;
	}
	return 0;
}

static void qseecom_scm_probe_smoke(u32 app_id, const char *label,
				    const u32 *cmd, size_t words)
{
	struct qcom_scm_qseecom_resp res = {};
	void *req;
	void *rsp;
	__le32 *word;
	size_t i;
	int ret;

	if (!qseecom_scm_pool)
		return;

	req = qcom_tzmem_alloc(qseecom_scm_pool, PAGE_SIZE, GFP_KERNEL);
	rsp = qcom_tzmem_alloc(qseecom_scm_pool, PAGE_SIZE, GFP_KERNEL);
	if (!req || !rsp) {
		dev_warn(qseecom_scm_dev, "qseecom: smoke %s: out of TZ memory\n",
			 label);
		goto free;
	}

	memset(rsp, 0, PAGE_SIZE);
	word = req;
	for (i = 0; i < words; i++)
		word[i] = cpu_to_le32(cmd[i]);

	ret = qseecom_scm_app_send_raw(app_id, req, words * sizeof(u32), rsp,
				       PAGE_SIZE, &res);
	dev_info(qseecom_scm_dev,
		 "qseecom: smoke %s: ret %d result 0x%llx type 0x%llx data 0x%llx\n",
		 label, ret, res.result, res.resp_type, res.data);

	word = rsp;
	for (i = 0; i < 8; i++)
		dev_info(qseecom_scm_dev, "qseecom: smoke %s: rsp[%zu] = 0x%08x\n",
			 label, i, le32_to_cpu(word[i]));

free:
	if (req)
		qcom_tzmem_free(req);
	if (rsp)
		qcom_tzmem_free(rsp);
}

static void qseecom_scm_probe_one(const char *app_name)
{
	u32 app_id;
	int ret;

	ret = qseecom_scm_app_get_id(app_name, &app_id);
	if (ret == -ENOENT) {
		dev_info(qseecom_scm_dev, "qseecom: probe %s: not loaded\n",
			 app_name);
		return;
	}
	if (ret) {
		dev_info(qseecom_scm_dev, "qseecom: probe %s: failed with %d\n",
			 app_name, ret);
		return;
	}

	dev_info(qseecom_scm_dev, "qseecom: probe %s: app id 0x%x\n",
		 app_name, app_id);
	if (!qseecom_probe_send)
		return;

	qseecom_scm_probe_smoke(app_id, "get_version",
				qseecom_probe_get_version,
				ARRAY_SIZE(qseecom_probe_get_version));
	qseecom_scm_probe_smoke(app_id, "negotiate",
				qseecom_probe_negotiate,
				ARRAY_SIZE(qseecom_probe_negotiate));
	qseecom_scm_probe_smoke(app_id, "get_version2",
				qseecom_probe_get_version,
				ARRAY_SIZE(qseecom_probe_get_version));
}

void qseecom_scm_probe(void)
{
	const char *const *app;
	char *list;
	char *cursor;
	char *app_name;

	if (!qseecom_scm_dev)
		return;

	if (!qseecom_probe_apps) {
		for (app = qseecom_probe_names; *app; app++)
			qseecom_scm_probe_one(*app);
		return;
	}

	list = kstrdup(qseecom_probe_apps, GFP_KERNEL);
	if (!list)
		return;

	cursor = list;
	while ((app_name = strsep(&cursor, ",")))
		if (*app_name)
			qseecom_scm_probe_one(app_name);
	kfree(list);
}
