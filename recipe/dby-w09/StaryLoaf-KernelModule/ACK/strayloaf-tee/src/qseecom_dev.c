// SPDX-License-Identifier: GPL-2.0-only
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fs.h>
#include "qseecom_scm.h"
#include <linux/firmware/qcom/qcom_tzmem.h>
#include <linux/io.h>
#include <linux/ioctl.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include "qcom_qseecom.h"

#define QSEECOM_MAX_TRANSFER	SZ_1M
#define QSEECOM_SB_MIN_SIZE	PAGE_SIZE
#define QSEECOM_LISTENER_TIMEOUT_MS	5000
/* TZ 应用加载期间 SCM 返回 -EINVAL；30 次 40ms 重试覆盖该就绪时序 */
#define QSEECOM_SEND_ATTEMPTS	30
#define QSEECOM_SEND_RETRY_MS	40

static unsigned long qseecom_tz_diag_phys;
module_param_named(tz_diag_phys, qseecom_tz_diag_phys, ulong, 0444);
MODULE_PARM_DESC(qseecom_tz_diag_phys,
		 "TZ 诊断区的物理地址，0 表示不映射（默认 0）");
#define QSEECOM_TZ_DIAG_SIZE	0x3000

#define QSEECOM_LOG_BUF_SIZE_LEGACY	SZ_1M
#define QSEECOM_LOG_BUF_SIZE_V2		SZ_128K

#define QSEECOM_PRNG_POLL_US		200
#define QSEECOM_PRNG_POLL_TIMES		25
#define QSEECOM_PRNG_DATA_OUT		0x00
#define QSEECOM_PRNG_STATUS		0x04
#define QSEECOM_PRNG_STATUS_DATA_AVAIL	BIT(0)

#define QSEECOM_TZ_FEATURE_LOG		0x0a
#define QSEECOM_TZ_FEATURE_DIAG		0x06

struct qseecom_dev;

struct qseecom_listener {
	struct list_head list;
	struct qseecom_dev *qdev;
	struct file *owner;

	u32 id;
	u32 sb_size;
	void *sb;
	phys_addr_t sb_phys;

	bool has_req;
	bool in_use;
	bool aborted;
	bool removed;

	/* 列表持有基础引用；serve 期间临时引用保障对象存活至响应完成 */
	struct kref refs;

	u32 resp_status;
	struct completion resp_done;
	wait_queue_head_t req_wq;
};

struct qseecom_dev {
	struct miscdevice misc;
	struct device *dev;
	struct qcom_tzmem_pool *pool;

	struct mutex scm_lock;
	struct mutex listeners_lock;
	struct list_head listeners;

	void *log_buf;
	phys_addr_t log_phys;
	size_t log_size;
	bool log_ready;

	void *diag_base;
	size_t diag_offset;
	size_t diag_size;

	struct mutex prng_lock;
	struct clk *prng_clk;
	void __iomem *prng_base;
	bool prng_held;
};

static struct qseecom_listener *qseecom_listener_find_locked(struct qseecom_dev *qdev,
							     u32 listener_id)
{
	struct qseecom_listener *lstnr;

	lockdep_assert_held(&qdev->listeners_lock);

	list_for_each_entry(lstnr, &qdev->listeners, list)
		if (lstnr->id == listener_id)
			return lstnr;

	return NULL;
}

static void qseecom_listener_release(struct kref *ref)
{
	struct qseecom_listener *lstnr =
		container_of(ref, struct qseecom_listener, refs);

	qcom_tzmem_free(lstnr->sb);
	kfree(lstnr);
}

static void qseecom_listener_put(struct qseecom_listener *lstnr)
{
	kref_put(&lstnr->refs, qseecom_listener_release);
}

static struct qseecom_listener *qseecom_listener_get(struct qseecom_dev *qdev,
						     u32 listener_id)
{
	struct qseecom_listener *lstnr;

	mutex_lock(&qdev->listeners_lock);
	lstnr = qseecom_listener_find_locked(qdev, listener_id);
	if (lstnr)
		kref_get(&lstnr->refs);
	mutex_unlock(&qdev->listeners_lock);

	return lstnr;
}

static bool qseecom_listener_serve(struct qseecom_listener *lstnr)
{
	long ret;

	/* 用户态响应侧同样获取 listeners_lock，等待完成期间持锁将形成死锁 */
	lockdep_assert_not_held(&lstnr->qdev->listeners_lock);

	mutex_lock(&lstnr->qdev->listeners_lock);
	if (lstnr->removed || lstnr->aborted) {
		mutex_unlock(&lstnr->qdev->listeners_lock);
		return false;
	}
	lstnr->resp_status = QSEECOM_LISTENER_STATUS_FAILURE;
	lstnr->in_use = true;
	reinit_completion(&lstnr->resp_done);
	mutex_unlock(&lstnr->qdev->listeners_lock);

	WRITE_ONCE(lstnr->has_req, true);
	wake_up_interruptible(&lstnr->req_wq);

	ret = wait_for_completion_interruptible_timeout(&lstnr->resp_done,
			msecs_to_jiffies(QSEECOM_LISTENER_TIMEOUT_MS));

	WRITE_ONCE(lstnr->has_req, false);
	mutex_lock(&lstnr->qdev->listeners_lock);
	lstnr->in_use = false;
	mutex_unlock(&lstnr->qdev->listeners_lock);

	if (ret <= 0) {
		dev_warn(lstnr->qdev->dev,
			 "listener %u: no response (%ld), answering failure\n",
			 lstnr->id, ret);
		return false;
	}

	return lstnr->resp_status == QSEECOM_LISTENER_STATUS_SUCCESS;
}

static int qseecom_send_one(struct qseecom_dev *qdev,
			    struct qseecm_send_req *arg,
			    void *req, void *rsp)
{
	struct qcom_scm_qseecom_resp res = {};
	struct qseecom_listener *lstnr;
	unsigned int attempt;
	bool ok;
	int ret;

	for (attempt = 1;; attempt++) {
		ret = qseecom_scm_app_send_raw(arg->app_id, req,
						    arg->req_len, rsp,
						    arg->rsp_len, &res);
		if (ret == -EINVAL && attempt < QSEECOM_SEND_ATTEMPTS) {
			if (attempt == 1)
				dev_warn(qdev->dev,
					 "app %u: TZ rejected the request (-EINVAL), retrying\n",
					 arg->app_id);
			msleep(QSEECOM_SEND_RETRY_MS);
			continue;
		}
		if (ret)
			return ret;
		break;
	}

	for (;;) {
		arg->result = res.result;
		arg->resp_type = res.resp_type;
		arg->data = res.data;

		switch (res.result) {
		case QCOM_SCM_QSEECOM_RESULT_SUCCESS:
			return 0;

		case QCOM_SCM_QSEECOM_RESULT_INCOMPLETE:
			lstnr = qseecom_listener_get(qdev, res.data);

			if (!lstnr) {
				dev_warn(qdev->dev,
					 "listener %llu not registered\n",
					 res.data);
				return -ENODEV;
			}

			ok = qseecom_listener_serve(lstnr);
			ret = qseecom_scm_listener_send_resp(
				lstnr->id,
				ok ? QSEECOM_LISTENER_STATUS_SUCCESS :
				     QSEECOM_LISTENER_STATUS_FAILURE, &res);
			qseecom_listener_put(lstnr);
			if (ret)
				return ret;
			break;

		case QCOM_SCM_QSEECOM_RESULT_BLOCKED_ON_LISTENER:
			lstnr = qseecom_listener_get(qdev, res.data);

			if (!lstnr) {
				dev_warn(qdev->dev,
					 "blocked on unknown listener %llu\n",
					 res.data);
				return -ENODEV;
			}
			qseecom_listener_put(lstnr);
			ret = qseecom_scm_listener_continue(
				(u32)res.resp_type, &res);
			if (ret)
				return ret;
			break;

		default:
			dev_warn(qdev->dev, "app %u: result 0x%llx type 0x%llx\n",
				 arg->app_id, res.result, res.resp_type);
			return -EIO;
		}
	}
}

static long qseecom_ioctl_lookup(struct qseecom_dev *qdev,
				 void __user *argp)
{
	struct qseecm_lookup_req arg;
	int ret;

	if (copy_from_user(&arg, argp, sizeof(arg)))
		return -EFAULT;

	if (memchr(arg.name, '\0', sizeof(arg.name)) == NULL)
		return -EINVAL;

	mutex_lock(&qdev->scm_lock);
	ret = qseecom_scm_app_get_id(arg.name, &arg.app_id);
	mutex_unlock(&qdev->scm_lock);
	if (ret)
		return ret;

	if (copy_to_user(argp, &arg, sizeof(arg)))
		return -EFAULT;

	return 0;
}

static long qseecom_ioctl_send(struct qseecom_dev *qdev, void __user *argp)
{
	struct qseecm_send_req arg;
	void *req __free(qcom_tzmem) = NULL;
	void *rsp __free(qcom_tzmem) = NULL;
	int ret;

	if (copy_from_user(&arg, argp, sizeof(arg)))
		return -EFAULT;

	if (!arg.req || !arg.rsp)
		return -EINVAL;
	if (!arg.req_len || arg.req_len > QSEECOM_MAX_TRANSFER ||
	    !arg.rsp_len || arg.rsp_len > QSEECOM_MAX_TRANSFER)
		return -EINVAL;

	req = qcom_tzmem_alloc(qdev->pool, arg.req_len, GFP_KERNEL);
	rsp = qcom_tzmem_alloc(qdev->pool, arg.rsp_len, GFP_KERNEL);
	if (!req || !rsp)
		return -ENOMEM;

	memset(rsp, 0, arg.rsp_len);
	if (copy_from_user(req, u64_to_user_ptr(arg.req), arg.req_len))
		return -EFAULT;

	mutex_lock(&qdev->scm_lock);
	ret = qseecom_send_one(qdev, &arg, req, rsp);
	mutex_unlock(&qdev->scm_lock);

	if (ret)
		return ret;

	if (copy_to_user(u64_to_user_ptr(arg.rsp), rsp, arg.rsp_len))
		return -EFAULT;

	if (copy_to_user(argp, &arg, sizeof(arg)))
		return -EFAULT;

	return 0;
}

static long qseecom_ioctl_listener_register(struct qseecom_dev *qdev,
					    struct file *file,
					    void __user *argp)
{
	struct qseecm_listener_req arg;
	struct qseecom_listener *lstnr;
	u32 sb_size;
	int ret;

	if (copy_from_user(&arg, argp, sizeof(arg)))
		return -EFAULT;

	sb_size = max(arg.sb_size, (u32)QSEECOM_SB_MIN_SIZE);
	if (sb_size > QSEECOM_MAX_TRANSFER)
		return -EINVAL;

	lstnr = kzalloc(sizeof(*lstnr), GFP_KERNEL);
	if (!lstnr)
		return -ENOMEM;

	lstnr->qdev = qdev;
	lstnr->owner = file;
	lstnr->id = arg.listener_id;
	lstnr->sb_size = sb_size;
	kref_init(&lstnr->refs);
	init_completion(&lstnr->resp_done);
	init_waitqueue_head(&lstnr->req_wq);

	lstnr->sb = qcom_tzmem_alloc(qdev->pool, sb_size, GFP_KERNEL);
	if (!lstnr->sb) {
		ret = -ENOMEM;
		goto err_free;
	}

	lstnr->sb_phys = qcom_tzmem_to_phys(lstnr->sb);
	if (!lstnr->sb_phys) {
		ret = -EIO;
		goto err_sb;
	}

	mutex_lock(&qdev->listeners_lock);
	if (qseecom_listener_find_locked(qdev, arg.listener_id)) {
		mutex_unlock(&qdev->listeners_lock);
		ret = -EBUSY;
		goto err_sb;
	}
	mutex_unlock(&qdev->listeners_lock);

	mutex_lock(&qdev->scm_lock);
	ret = qseecom_scm_listener_register(lstnr->id, lstnr->sb_phys,
						 lstnr->sb_size);
	mutex_unlock(&qdev->scm_lock);
	if (ret)
		goto err_sb;

	mutex_lock(&qdev->listeners_lock);
	list_add_tail(&lstnr->list, &qdev->listeners);
	mutex_unlock(&qdev->listeners_lock);

	dev_info(qdev->dev, "listener %u registered (%u bytes)\n",
		 lstnr->id, lstnr->sb_size);

	return 0;

err_sb:
	qcom_tzmem_free(lstnr->sb);
err_free:
	kfree(lstnr);
	return ret;
}

static int qseecom_listener_remove(struct qseecom_dev *qdev,
				   struct qseecom_listener *lstnr,
				   bool force)
{
	mutex_lock(&qdev->listeners_lock);
	if (lstnr->removed) {
		mutex_unlock(&qdev->listeners_lock);
		return 0;
	}
	if (lstnr->in_use && !force) {
		mutex_unlock(&qdev->listeners_lock);
		return -EBUSY;
	}
	lstnr->removed = true;
	list_del(&lstnr->list);
	lstnr->aborted = true;
	wake_up_interruptible_all(&lstnr->req_wq);
	mutex_unlock(&qdev->listeners_lock);

	if (lstnr->in_use)
		complete(&lstnr->resp_done);

	mutex_lock(&qdev->scm_lock);
	qseecom_scm_listener_deregister(lstnr->id);
	mutex_unlock(&qdev->scm_lock);

	dev_info(qdev->dev, "listener %u deregistered\n", lstnr->id);

	qseecom_listener_put(lstnr);
	return 0;
}

static long qseecom_ioctl_listener_deregister(struct qseecom_dev *qdev,
					      struct file *file,
					      void __user *argp)
{
	struct qseecm_listener_req arg;
	struct qseecom_listener *lstnr;
	int ret;

	if (copy_from_user(&arg, argp, sizeof(arg)))
		return -EFAULT;

	lstnr = qseecom_listener_get(qdev, arg.listener_id);
	if (!lstnr)
		return -EINVAL;
	if (lstnr->owner != file) {
		qseecom_listener_put(lstnr);
		return -EINVAL;
	}

	ret = qseecom_listener_remove(qdev, lstnr, false);
	qseecom_listener_put(lstnr);
	return ret;
}

static long qseecom_ioctl_listener_recv(struct qseecom_dev *qdev,
					struct file *file,
					void __user *argp)
{
	struct qseecm_listener_req arg;
	struct qseecom_listener *lstnr;
	u32 len;
	int ret;

	if (copy_from_user(&arg, argp, sizeof(arg)))
		return -EFAULT;

	lstnr = qseecom_listener_get(qdev, arg.listener_id);
	if (!lstnr)
		return -EINVAL;
	if (lstnr->owner != file) {
		qseecom_listener_put(lstnr);
		return -EINVAL;
	}

	ret = wait_event_interruptible(lstnr->req_wq,
				       READ_ONCE(lstnr->has_req) ||
				       READ_ONCE(lstnr->aborted));
	if (ret) {
		qseecom_listener_put(lstnr);
		return ret;
	}
	if (READ_ONCE(lstnr->aborted)) {
		qseecom_listener_put(lstnr);
		return -ENODEV;
	}

	len = min(arg.len, lstnr->sb_size);
	if (copy_to_user(u64_to_user_ptr(arg.buf), lstnr->sb, len)) {
		qseecom_listener_put(lstnr);
		return -EFAULT;
	}

	WRITE_ONCE(lstnr->has_req, false);

	arg.len = len;
	arg.sb_size = lstnr->sb_size;
	qseecom_listener_put(lstnr);
	if (copy_to_user(argp, &arg, sizeof(arg)))
		return -EFAULT;

	return 0;
}

static long qseecom_ioctl_listener_resp(struct qseecom_dev *qdev,
					struct file *file,
					void __user *argp)
{
	struct qseecm_listener_req arg;
	struct qseecom_listener *lstnr;
	u32 len;
	int ret = 0;

	if (copy_from_user(&arg, argp, sizeof(arg)))
		return -EFAULT;

	lstnr = qseecom_listener_get(qdev, arg.listener_id);
	if (!lstnr)
		return -EINVAL;
	if (lstnr->owner != file) {
		ret = -EINVAL;
		goto out;
	}
	if (!lstnr->in_use || lstnr->removed) {
		ret = -EINVAL;
		goto out;
	}

	len = min(arg.len, lstnr->sb_size);
	if (arg.len && copy_from_user(lstnr->sb, u64_to_user_ptr(arg.buf), len)) {
		ret = -EFAULT;
		goto out;
	}

	lstnr->resp_status = arg.status;
	complete(&lstnr->resp_done);

out:
	qseecom_listener_put(lstnr);
	return ret;
}

static long qseecom_ioctl_tzlog(struct qseecom_dev *qdev, void __user *argp)
{
	struct qseecm_tzlog_req arg;
	u32 len;

	if (!qdev->log_ready)
		return -ENODEV;

	if (copy_from_user(&arg, argp, sizeof(arg)))
		return -EFAULT;

	len = min_t(u32, arg.len, qdev->log_size);
	if (len && copy_to_user(u64_to_user_ptr(arg.buf), qdev->log_buf, len))
		return -EFAULT;

	arg.len = len;
	arg.size = qdev->log_size;
	if (copy_to_user(argp, &arg, sizeof(arg)))
		return -EFAULT;

	return 0;
}

static long qseecom_ioctl_tzdiag(struct qseecom_dev *qdev, void __user *argp)
{
	struct qseecm_tzlog_req arg;
	u32 len;

	if (!qdev->diag_base)
		return -ENODEV;

	if (copy_from_user(&arg, argp, sizeof(arg)))
		return -EFAULT;

	len = min_t(u32, arg.len, qdev->diag_size);
	if (len && copy_to_user(u64_to_user_ptr(arg.buf),
				qdev->diag_base + qdev->diag_offset, len))
		return -EFAULT;

	arg.len = len;
	arg.size = qdev->diag_size;
	if (copy_to_user(argp, &arg, sizeof(arg)))
		return -EFAULT;

	return 0;
}

static int qseecom_prng_acquire(struct qseecom_dev *qdev)
{
	static const char *const compatibles[] = {
		"qcom,prng-ee", "qcom,prng", "qcom,trng",
	};
	struct device_node *np = NULL;
	struct resource res;
	size_t i;

	lockdep_assert_held(&qdev->prng_lock);

	if (qdev->prng_clk)
		return 0;

	for (i = 0; i < ARRAY_SIZE(compatibles) && !np; i++)
		np = of_find_compatible_node(NULL, NULL, compatibles[i]);
	if (!np)
		return -ENODEV;

	qdev->prng_clk = of_clk_get(np, 0);
	if (IS_ERR(qdev->prng_clk)) {
		int ret = PTR_ERR(qdev->prng_clk);

		qdev->prng_clk = NULL;
		of_node_put(np);
		return ret;
	}

	if (!of_address_to_resource(np, 0, &res))
		qdev->prng_base = devm_ioremap(qdev->dev, res.start,
					       resource_size(&res));
	of_node_put(np);

	if (!qdev->prng_base)
		dev_warn(qdev->dev,
			 "PRNG 寄存器未映射，只报告时钟状态\n");

	return 0;
}

static long qseecom_ioctl_prng_clk(struct qseecom_dev *qdev, void __user *argp)
{
	struct qseecm_prng_clk arg;
	u32 status = 0;
	int ret;
	int i;

	if (copy_from_user(&arg, argp, sizeof(arg)))
		return -EFAULT;

	mutex_lock(&qdev->prng_lock);

	arg.flags = 0;
	arg.clk_ret = 0;
	arg.hold = 0;
	arg.rate_hz = 0;
	arg.status = 0;
	arg.data = 0;

	ret = qseecom_prng_acquire(qdev);
	if (ret)
		goto out;

	arg.flags = QSEECOM_PRNG_CLK_CLOCK;
	if (qdev->prng_base)
		arg.flags |= QSEECOM_PRNG_CLK_MAPPED;

	switch (arg.op) {
	case QSEECOM_PRNG_CLK_STATUS:
		ret = 0;
		break;
	case QSEECOM_PRNG_CLK_ENABLE:
		if (qdev->prng_held) {
			ret = 0;
			break;
		}
		ret = clk_prepare_enable(qdev->prng_clk);
		if (!ret)
			qdev->prng_held = true;
		dev_info(qdev->dev, "PRNG 时钟使能：%d\n", ret);
		break;
	case QSEECOM_PRNG_CLK_RELEASE:
		if (qdev->prng_held) {
			clk_disable_unprepare(qdev->prng_clk);
			qdev->prng_held = false;
		}
		ret = 0;
		break;
	default:
		ret = -EINVAL;
		goto out;
	}

	arg.clk_ret = ret;
	arg.hold = qdev->prng_held;
	arg.rate_hz = clk_get_rate(qdev->prng_clk);

	if (qdev->prng_base) {
		/* DATA_AVAIL 置位期间 DATA_OUT 才携带有效随机数，轮询上限覆盖硬件就绪延迟 */
		for (i = 0; i < QSEECOM_PRNG_POLL_TIMES; i++) {
			status = readl(qdev->prng_base + QSEECOM_PRNG_STATUS);
			if (status & QSEECOM_PRNG_STATUS_DATA_AVAIL)
				break;
			usleep_range(QSEECOM_PRNG_POLL_US, QSEECOM_PRNG_POLL_US + 100);
		}
		arg.status = status;
		if (status & QSEECOM_PRNG_STATUS_DATA_AVAIL) {
			arg.flags |= QSEECOM_PRNG_CLK_DATA_AVAIL;
			arg.data = readl(qdev->prng_base + QSEECOM_PRNG_DATA_OUT);
		}
	}

	ret = 0;
out:
	arg.ret = ret;
	mutex_unlock(&qdev->prng_lock);

	if (copy_to_user(argp, &arg, sizeof(arg)))
		return -EFAULT;

	return 0;
}

static long qseecom_dev_ioctl(struct file *file, unsigned int cmd,
			      unsigned long arg)
{
	struct qseecom_dev *qdev = file->private_data;
	void __user *argp = (void __user *)arg;

	switch (cmd) {
	case QSEECOM_IOC_LOOKUP:
		return qseecom_ioctl_lookup(qdev, argp);
	case QSEECOM_IOC_SEND:
		return qseecom_ioctl_send(qdev, argp);
	case QSEECOM_IOC_LISTENER_REGISTER:
		return qseecom_ioctl_listener_register(qdev, file, argp);
	case QSEECOM_IOC_LISTENER_DEREGISTER:
		return qseecom_ioctl_listener_deregister(qdev, file, argp);
	case QSEECOM_IOC_LISTENER_RECV:
		return qseecom_ioctl_listener_recv(qdev, file, argp);
	case QSEECOM_IOC_LISTENER_RESP:
		return qseecom_ioctl_listener_resp(qdev, file, argp);
	case QSEECOM_IOC_TZLOG:
		return qseecom_ioctl_tzlog(qdev, argp);
	case QSEECOM_IOC_TZDIAG:
		return qseecom_ioctl_tzdiag(qdev, argp);
	case QSEECOM_IOC_PRNG_CLK:
		return qseecom_ioctl_prng_clk(qdev, argp);
	default:
		return -ENOTTY;
	}
}

static struct qseecom_dev *qseecom_dev_instance;

static int qseecom_dev_open(struct inode *inode, struct file *file)
{
	if (!qseecom_dev_instance)
		return -ENODEV;

	file->private_data = qseecom_dev_instance;
	return 0;
}

static int qseecom_dev_release(struct inode *inode, struct file *file)
{
	struct qseecom_dev *qdev = file->private_data;
	struct qseecom_listener *lstnr, *candidate;

	for (;;) {
		lstnr = NULL;
		mutex_lock(&qdev->listeners_lock);
		list_for_each_entry(candidate, &qdev->listeners, list) {
			if (candidate->owner == file) {
				kref_get(&candidate->refs);
				lstnr = candidate;
				break;
			}
		}
		mutex_unlock(&qdev->listeners_lock);
		if (!lstnr)
			break;

		qseecom_listener_remove(qdev, lstnr, true);
		qseecom_listener_put(lstnr);
	}

	mutex_lock(&qdev->prng_lock);
	if (qdev->prng_held) {
		clk_disable_unprepare(qdev->prng_clk);
		qdev->prng_held = false;
	}
	mutex_unlock(&qdev->prng_lock);

	return 0;
}

static const struct file_operations qseecom_dev_fops = {
	.owner = THIS_MODULE,
	.open = qseecom_dev_open,
	.release = qseecom_dev_release,
	.unlocked_ioctl = qseecom_dev_ioctl,
	.compat_ioctl = qseecom_dev_ioctl,
	.llseek = noop_llseek,
};

static int qseecom_log_init(struct qseecom_dev *qdev)
{
	u32 log_version = 0;
	u32 diag_version = 0;
	u32 major, minor;
	size_t size = QSEECOM_LOG_BUF_SIZE_LEGACY;
	int ret;

	ret = qseecom_scm_get_feature_version(QSEECOM_TZ_FEATURE_LOG,
						&log_version);
	if (ret)
		return ret;

	ret = qseecom_scm_get_feature_version(QSEECOM_TZ_FEATURE_DIAG,
						&diag_version);
	if (ret)
		return ret;

	major = (diag_version >> 22) & 0x3ff;
	minor = (diag_version >> 12) & 0x3ff;
	/* diag 特性版本 9.2 与 9.3 对应 128KiB 日志缓冲区，其余版本沿用 1MiB */
	if (major == 9 && (minor == 2 || minor == 3))
		size = QSEECOM_LOG_BUF_SIZE_V2;

	dev_info(qdev->dev,
		 "TZ log feature 0x%x, diag 0x%x (major %u minor %u), log buffer %zu KiB\n",
		 log_version, diag_version, major, minor, size / SZ_1K);

	qdev->log_buf = qcom_tzmem_alloc(qdev->pool, size, GFP_KERNEL);
	if (!qdev->log_buf)
		return -ENOMEM;

	memset(qdev->log_buf, 0, size);
	qdev->log_phys = qcom_tzmem_to_phys(qdev->log_buf);
	qdev->log_size = size;

	ret = qseecom_scm_register_log_buf(qdev->log_phys, size);
	if (ret) {
		qcom_tzmem_free(qdev->log_buf);
		qdev->log_buf = NULL;
		return ret;
	}

	qdev->log_ready = true;
	return 0;
}

static int qseecom_diag_init(struct qseecom_dev *qdev)
{
	phys_addr_t base;
	size_t offset;
	size_t len;

	if (!qseecom_tz_diag_phys)
		return -ENODEV;

	base = round_down(qseecom_tz_diag_phys, PAGE_SIZE);
	offset = qseecom_tz_diag_phys - base;
	len = ALIGN(offset + QSEECOM_TZ_DIAG_SIZE, PAGE_SIZE);

	qdev->diag_base = memremap(base, len, MEMREMAP_WB);
	if (!qdev->diag_base)
		return -ENOMEM;

	qdev->diag_offset = offset;
	qdev->diag_size = QSEECOM_TZ_DIAG_SIZE;

	dev_info(qdev->dev, "TZ diag area 0x%lx+0x%x mapped (%zu bytes)\n",
		 qseecom_tz_diag_phys, QSEECOM_TZ_DIAG_SIZE, len);

	return 0;
}

static int qseecom_dev_probe(struct platform_device *pdev)
{
	struct qcom_tzmem_pool_config pool_config = {
		.policy = QCOM_TZMEM_POLICY_ON_DEMAND,
		.max_size = SZ_8M,
	};
	struct qseecom_dev *qdev;
	int ret;

	qdev = devm_kzalloc(&pdev->dev, sizeof(*qdev), GFP_KERNEL);
	if (!qdev)
		return -ENOMEM;

	qdev->dev = &pdev->dev;
	mutex_init(&qdev->scm_lock);
	mutex_init(&qdev->listeners_lock);
	mutex_init(&qdev->prng_lock);
	INIT_LIST_HEAD(&qdev->listeners);

	qdev->pool = devm_qcom_tzmem_pool_new(&pdev->dev, &pool_config);
	if (IS_ERR(qdev->pool))
		return dev_err_probe(&pdev->dev, PTR_ERR(qdev->pool),
				     "failed to create TZ memory pool\n");
	qdev->misc.minor = MISC_DYNAMIC_MINOR;
	qdev->misc.name = "qseecom";
	qdev->misc.fops = &qseecom_dev_fops;
	qdev->misc.parent = &pdev->dev;
	qdev->misc.mode = 0600;

	ret = misc_register(&qdev->misc);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, qdev);
	qseecom_dev_instance = qdev;
	qseecom_scm_set_pool(qdev->pool, &pdev->dev);

	dev_info(&pdev->dev, "/dev/%s ready\n", qdev->misc.name);

	qseecom_scm_probe();

	ret = qseecom_log_init(qdev);
	if (ret)
		dev_warn(&pdev->dev,
			 "TZ log buffer unavailable (%d), TZLOG disabled\n", ret);

	ret = qseecom_diag_init(qdev);
	if (ret)
		dev_warn(&pdev->dev,
			 "TZ diag area unavailable (%d), TZDIAG disabled\n", ret);

	return 0;
}

static void qseecom_dev_remove(struct platform_device *pdev)
{
	struct qseecom_dev *qdev = platform_get_drvdata(pdev);

	qseecom_dev_instance = NULL;
	misc_deregister(&qdev->misc);
	qseecom_scm_set_pool(NULL, NULL);

	if (qdev->log_buf)
		qcom_tzmem_free(qdev->log_buf);

	if (qdev->diag_base)
		memunmap(qdev->diag_base);

	if (qdev->prng_held)
		clk_disable_unprepare(qdev->prng_clk);
	if (qdev->prng_clk)
		clk_put(qdev->prng_clk);
}

static struct platform_driver qseecom_dev_driver = {
	.driver = {
		.name = "qcom_qseecom_dev",
	},
	.probe = qseecom_dev_probe,
	.remove = qseecom_dev_remove,
};

static struct platform_device *qseecom_dev_pdev;

static int __init qseecom_dev_init(void)
{
	int ret;

	ret = platform_driver_register(&qseecom_dev_driver);
	if (ret)
		return ret;

	qseecom_dev_pdev = platform_device_register_simple("qcom_qseecom_dev",
							   PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(qseecom_dev_pdev)) {
		ret = PTR_ERR(qseecom_dev_pdev);
		platform_driver_unregister(&qseecom_dev_driver);
		return ret;
	}

	return 0;
}

static void __exit qseecom_dev_exit(void)
{
	platform_device_unregister(qseecom_dev_pdev);
	platform_driver_unregister(&qseecom_dev_driver);
}

module_init(qseecom_dev_init);
module_exit(qseecom_dev_exit);

MODULE_DESCRIPTION("Qualcomm QSEECOM character device");
MODULE_LICENSE("GPL");
