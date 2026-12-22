// SPDX-License-Identifier: GPL-2.0-only

#include <linux/clk.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/interconnect.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/ktime.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/poll.h>
#include <linux/reset.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/soc/qcom/llcc-qcom.h>
#include <linux/soc/qcom/mdt_loader.h>
#include <linux/soc/qcom/qcom_aoss.h>
#include <linux/soc/qcom/qcom_npucc.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include <dt-bindings/power/qcom,rpmhpd.h>
#include <uapi/linux/msm_npu.h>

#define NPU_PAS_ID			23

#define NPU_HW_VERSION			0x000
#define NPU_GPR0			0x100
#define NPU_GPR1			0x104
#define NPU_GPR2			0x108
#define NPU_GPR3			0x10c
#define NPU_GPR4			0x110
#define NPU_GPR13			0x134
#define NPU_CACHEMAP0_ATTR_IDn(n)	(0x800 + 4 * (n))
#define NPU_CACHEMAP0_ATTR_METADATA_IDn(n) (0x814 + 4 * (n))
#define NPU_CACHEMAP1_ATTR_IDn(n)	(0x830 + 4 * (n))
#define NPU_CACHEMAP1_ATTR_METADATA_IDn(n) (0x844 + 4 * (n))
#define NPU_CACHEMAP_SCID_MASK		0x1f
#define NPU_SYS_CACHE_SCID		23

#define NPU_CC_NPU_CPC_RSC_CTRL		0x11c8
#define Q6SS_RSC_BRINGUP_ACK_EN		BIT(0)
#define Q6SS_RSC_SHUTDOWN_ACK_EN	BIT(1)
#define NPU_CC_GENERAL_IRQ_OWNER0	0x6030
#define NPU_CC_GENERAL_IRQ_STATUS0	0x9050
#define NPU_CC_GENERAL_IRQ_ENABLE0	0x9058
#define NPU_CC_GENERAL_IRQ_CLEAR0	0x905c
#define NPU_CC_ERROR_IRQ_STATUS0	0x9010
#define NPU_CC_ERROR_IRQ_CLEAR0		0x901c
#define NPU_CC_WDOG_IRQ_STATUS0		0x9030
#define RSC_SHUTDOWN_REQ		BIT(11)
#define RSC_BRINGUP_REQ			BIT(12)

#define APSS_SHARED_IPC_INTERRUPT_1	0x10
#define TCSR_NPU_CPC_PWR_ON		0x3700c
#define NPU_CPC_PWR_ON			BIT(0)

#define FW_CTRL_STATUS_MAIN_THREAD_READY	BIT(3)
#define FW_CTRL_STATUS_PWR_NOTIFY_DONE		BIT(16)
#define FW_CTRL_STATUS_PWR_NOTIFY_ERR		BIT(17)
#define HOST_CTRL_STATUS_IPC_ADDRESS_READY	BIT(0)

#define IPC_MEM_OFFSET_FROM_SSTCM	0x18000
#define QUEUE_TBL_VERSION		0x87654321
#define TX_HDR_TYPE			0x01000000
#define RX_HDR_TYPE			0x00010000
#define IPC_BUF_LEN			4096

enum {
	Q_CMD_HIGH,
	Q_APPS_EXEC,
	Q_DSP_EXEC,
	Q_APPS_RSP,
	Q_DSP_RSP,
	Q_LOG,
	NUM_Q,
};

static const u32 npu_queue_size[NUM_Q] = { 1024, 4096, 4096, 4096, 4096, 1024 };

#define NPU_IPC_CMD_UNLOAD		0x02
#define NPU_IPC_CMD_LOOPBACK		0x08
#define NPU_IPC_CMD_LOAD_V2		0x09
#define NPU_IPC_CMD_EXECUTE_V2		0x0a
#define NPU_IPC_CMD_NOTIFY_PWR		0x0b
#define NPU_IPC_CMD_SET_PROPERTY	0x0c
#define NPU_IPC_CMD_GET_PROPERTY	0x0d

#define NPU_IPC_MSG_LOAD_DONE		0x10001
#define NPU_IPC_MSG_UNLOAD_DONE		0x10002
#define NPU_IPC_MSG_LOOPBACK_DONE	0x10005
#define NPU_IPC_MSG_EXECUTE_V2_DONE	0x10006
#define NPU_IPC_MSG_NOTIFY_PWR_DONE	0x10007
#define NPU_IPC_MSG_SET_PROPERTY_DONE	0x10008
#define NPU_IPC_MSG_GET_PROPERTY_DONE	0x10009
#define NPU_IPC_MSG_GENERAL_NOTIFY	0x10010

#define NPU_POWER_PRE_NOTIFY		1
#define NPU_POWER_POST_NOTIFY		2

#define NPU_FW_VERSION			0x00001000
#define MAX_NETWORKS			32
#define MAX_PATCH			160
#define MAX_STATS			16384
#define CMD_TIMEOUT			(20 * HZ)

#define NPU_NUM_PWRLEVELS		6
#define NPU_NUM_CLKS			28

static const u32 npu_level_vreg[NPU_NUM_PWRLEVELS] = {
	1, 2, 3, 4, 6, 7,
};

#define M 1000000UL
static const unsigned long npu_rates[NPU_NUM_PWRLEVELS][NPU_NUM_CLKS] = {
	{ 0, 100 * M, 300 * M, 300 * M, 300 * M, 300 * M, 0, 0, 0, 100 * M,
	  0, 50 * M, 50 * M, 100 * M, 100 * M, 100 * M, 0, 0, 0, 0,
	  200 * M, 200 * M, 0, 0, 0, 0, 0, 300 * M },
	{ 0, 200 * M, 406 * M, 406 * M, 406 * M, 406 * M, 0, 0, 0, 200 * M,
	  0, 50 * M, 50 * M, 200 * M, 200 * M, 200 * M, 0, 0, 0, 0,
	  406 * M, 406 * M, 0, 0, 0, 0, 0, 400 * M },
	{ 0, 333 * M, 533 * M, 533 * M, 533 * M, 533 * M, 0, 0, 0, 214 * M,
	  0, 50 * M, 100 * M, 214 * M, 214 * M, 214 * M, 0, 0, 0, 0,
	  533 * M, 533 * M, 0, 0, 0, 0, 0, 500 * M },
	{ 0, 428 * M, 730 * M, 730 * M, 730 * M, 730 * M, 0, 0, 0, 300 * M,
	  0, 100 * M, 200 * M, 300 * M, 300 * M, 300 * M, 0, 0, 0, 0,
	  730 * M, 730 * M, 0, 0, 0, 0, 0, 660 * M },
	{ 0, 500 * M, 920 * M, 920 * M, 920 * M, 920 * M, 0, 0, 0, 300 * M,
	  0, 100 * M, 200 * M, 300 * M, 300 * M, 300 * M, 0, 0, 0, 0,
	  920 * M, 920 * M, 0, 0, 0, 0, 0, 800 * M },
	{ 0, 500 * M, 1000 * M, 1000 * M, 1000 * M, 1000 * M, 0, 0, 0, 300 * M,
	  0, 100 * M, 200 * M, 300 * M, 300 * M, 300 * M, 0, 0, 0, 0,
	  1000 * M, 1000 * M, 0, 0, 0, 0, 0, 800 * M },
};

static const struct {
	const char *name;
	bool reset;
} npu_clks[NPU_NUM_CLKS] = {
	{ "xo_clk", false },
	{ "npu_core_clk", false },
	{ "cal_hm0_clk", false },
	{ "cal_hm1_clk", false },
	{ "cal_hm0_cdc_clk", false },
	{ "cal_hm1_cdc_clk", false },
	{ "axi_clk", false },
	{ "ahb_clk", false },
	{ "dma_clk", false },
	{ "llm_clk", false },
	{ "llm_xo_clk", false },
	{ "llm_temp_clk", true },
	{ "llm_curr_clk", true },
	{ "dl_llm_clk", false },
	{ "isense_clk", false },
	{ "dpm_clk", false },
	{ "dpm_xo_clk", false },
	{ "dl_dpm_clk", false },
	{ "rsc_xo_clk", false },
	{ "dpm_temp_clk", true },
	{ "cal_hm0_dpm_ip_clk", false },
	{ "cal_hm1_dpm_ip_clk", false },
	{ "s2p_clk", false },
	{ "bwmon_clk", false },
	{ "cal_hm0_perf_cnt_clk", false },
	{ "cal_hm1_perf_cnt_clk", false },
	{ "bto_core_clk", false },
	{ "dsp_core_clk_src", false },
};

static unsigned int pwrlevel;
module_param(pwrlevel, uint, 0644);
MODULE_PARM_DESC(pwrlevel, "NPU 上电使用的功耗档位，0 最低，5 最高");

static unsigned int ddr_mbps;
module_param(ddr_mbps, uint, 0644);
MODULE_PARM_DESC(ddr_mbps, "NPU 到 DDR 的带宽投票（MB/s），0 表示按功耗档位取值");

static const unsigned int npu_ddr_mbps[NPU_NUM_PWRLEVELS] = {
	2000, 3000, 4500, 6000, 7600, 7600,
};

struct hfi_queue_tbl_header {
	u32 version;
	u32 size;
	u32 qhdr0_offset;
	u32 qhdr_size;
	u32 num_q;
	u32 num_active_q;
};

struct hfi_queue_header {
	u32 status;
	u32 start_offset;
	u32 type;
	u32 q_size;
	u32 pkt_size;
	u32 pkt_drop_cnt;
	u32 rx_wm;
	u32 tx_wm;
	u32 rx_req;
	u32 tx_req;
	u32 rx_irq_status;
	u32 tx_irq_status;
	u32 read_idx;
	u32 write_idx;
};

struct ipc_cmd_header {
	u32 size;
	u32 cmd_type;
	u32 trans_id;
	u32 flags;
};

struct ipc_msg_header {
	u32 size;
	u32 msg_type;
	u32 status;
	u32 trans_id;
	u32 flags;
};

enum npu_fw_state {
	FW_UNLOADED = 0,
	FW_LOADED = 1,
	FW_ENABLED = 2,
};

enum npu_state {
	ST_OFF,
	ST_POWERED,
	ST_LOADED,
	ST_RUNNING,
};

static const char *const npu_state_name[] = {
	"off", "powered", "fw-loaded", "running",
};

struct npu_device;
struct npu_stage2;
struct npu_client;

struct npu_cmd {
	struct list_head list;
	u32 trans_id;
	u32 type;
	struct completion done;
	bool answered;
	bool consumed;
	s32 status;
	u32 net_hdl;
	u32 prop_num;
	u32 *data;
	u32 data_len;
	bool async;
	struct npu_client *client;
	u32 user_net_hdl;
	u64 stats_user;
	u32 stats_user_size;
};

struct npu_net {
	bool used;
	u32 id;
	u32 hdl;
	u32 num_layers;
	u64 phys;
	struct npu_client *client;
	bool async;
};

struct npu_buf {
	struct list_head list;
	s32 fd;
	struct dma_buf *db;
	struct dma_buf_attachment *at;
	struct sg_table *sgt;
	dma_addr_t iova;
	size_t size;
};

struct npu_kevent {
	struct list_head list;
	struct msm_npu_event ev;
	u32 *stats;
	u32 stats_len;
	u64 stats_user;
};

struct npu_client {
	struct npu_device *npu;
	struct mutex lock;
	struct list_head bufs;
	struct list_head events;
	wait_queue_head_t wait;
};

struct npu_device {
	struct device *dev;
	void __iomem *tcm;
	void __iomem *core;
	void __iomem *cc;
	void __iomem *apss;
	void __iomem *tcsr;
	phys_addr_t tcm_phys;

	struct clk *clk[NPU_NUM_CLKS];
	struct reset_control *rst[NPU_NUM_CLKS];
	struct clk *gcc_axi;
	struct clk *gcc_dma;

	struct device *pd_cx;
	struct device *pd_gdsc;
	struct icc_path *icc_ddr;
	struct icc_path *icc_cfg;
	struct qmp *qmp;
	struct llcc_slice_desc *llcc;

	phys_addr_t mem_phys;
	size_t mem_size;
	void *mem;

	int irq_ipc;
	int irq_general;
	int irq_err;
	int irq_wdg;
	bool irq_on;

	enum npu_state state;
	u32 trans_id;
	unsigned int level;
	u32 hw_version;
	u32 err_sts;
	u32 wdg_sts;
	bool pinned;
	unsigned int dsp_sid_mapped;

	wait_queue_head_t wq;
	atomic_t ipc_irqs;
	atomic_t rsc_down;
	atomic_t rsc_up;
	ktime_t t_boot;

	struct mutex lock;
	struct dentry *dbg;

	struct npu_stage2 *s2;
};

struct npu_stage2 {
	struct miscdevice misc;
	struct npu_device *npu;
	spinlock_t cmd_lock;
	struct list_head cmds;
	struct mutex ipc_lock;
	struct work_struct rx_work;
	struct delayed_work poll_work;
	struct npu_net nets[MAX_NETWORKS];
	int clients;
};

static bool trace_ioctl;
module_param(trace_ioctl, bool, 0644);
MODULE_PARM_DESC(trace_ioctl, "记录 /dev/msm_npu 的属性请求与执行延迟");

static void npu_notify_off_locked(struct npu_device *npu);
static void npu_power_off(struct npu_device *npu);
static void npu_step_loopback(struct npu_device *npu);

static u32 npu_rd(struct npu_device *npu, u32 off)
{
	return readl(npu->core + off);
}

static void npu_wr(struct npu_device *npu, u32 off, u32 val)
{
	writel(val, npu->core + off);
}

static u32 npu_cc_rd(struct npu_device *npu, u32 off)
{
	return readl(npu->cc + off);
}

static void npu_cc_wr(struct npu_device *npu, u32 off, u32 val)
{
	writel(val, npu->cc + off);
}


static void npu_tcm_write(struct npu_device *npu, u32 off, const void *src, u32 len)
{
	const u32 *s = src;
	u32 i;

	for (i = 0; i < len / 4; i++)
		writel_relaxed(s[i], npu->tcm + off + 4 * i);
	wmb();
}

static void npu_tcm_read(struct npu_device *npu, u32 off, void *dst, u32 len)
{
	u32 *d = dst;
	u32 i;

	rmb();
	for (i = 0; i < len / 4; i++)
		d[i] = readl_relaxed(npu->tcm + off + 4 * i);
}

#define QHDR(q) (IPC_MEM_OFFSET_FROM_SSTCM + sizeof(struct hfi_queue_tbl_header) + \
		 (q) * sizeof(struct hfi_queue_header))
#define QFIELD(q, f) (QHDR(q) + offsetof(struct hfi_queue_header, f))

static void npu_ipc_init(struct npu_device *npu)
{
	struct {
		struct hfi_queue_tbl_header t;
		struct hfi_queue_header q[NUM_Q];
	} tbl = {};
	u32 off = sizeof(tbl);
	u32 i;

	tbl.t = (struct hfi_queue_tbl_header) {
		.version = QUEUE_TBL_VERSION,
		.size = sizeof(tbl),
		.qhdr0_offset = sizeof(tbl.t),
		.qhdr_size = sizeof(tbl.q[0]),
		.num_q = NUM_Q,
		.num_active_q = NUM_Q,
	};
	for (i = 0; i < NUM_Q; i++) {
		tbl.q[i] = (struct hfi_queue_header) {
			.status = 1,
			.start_offset = off,
			.type = i | TX_HDR_TYPE | RX_HDR_TYPE,
			.q_size = npu_queue_size[i],
			.rx_wm = 1,
			.tx_wm = 1,
			.rx_req = 1,
		};
		off += npu_queue_size[i];
	}
	npu_tcm_write(npu, IPC_MEM_OFFSET_FROM_SSTCM, &tbl, sizeof(tbl));
	npu_wr(npu, NPU_GPR2, lower_32_bits(npu->tcm_phys + IPC_MEM_OFFSET_FROM_SSTCM));
	npu_wr(npu, NPU_GPR1, npu_rd(npu, NPU_GPR1) | HOST_CTRL_STATUS_IPC_ADDRESS_READY);
}

static void npu_raise_irq(struct npu_device *npu)
{
	writel(0x40, npu->apss + APSS_SHARED_IPC_INTERRUPT_1);
}

static int npu_ipc_write(struct npu_device *npu, int q, const void *pkt)
{
	struct hfi_queue_header h;
	u32 size = *(const u32 *)pkt;
	u32 space, widx, first;

	npu_tcm_read(npu, QHDR(q), &h, sizeof(h));
	if (!size || size % 4 || size >= h.q_size)
		return -EINVAL;
	space = h.write_idx >= h.read_idx ? h.q_size - (h.write_idx - h.read_idx) :
					    h.read_idx - h.write_idx;
	if (space <= size)
		return -ENOSPC;
	first = min(size, h.q_size - h.write_idx);
	npu_tcm_write(npu, IPC_MEM_OFFSET_FROM_SSTCM + h.start_offset + h.write_idx,
		      pkt, first);
	if (first < size)
		npu_tcm_write(npu, IPC_MEM_OFFSET_FROM_SSTCM + h.start_offset,
			      (const u8 *)pkt + first, size - first);
	widx = (h.write_idx + size) % h.q_size;
	writel(0, npu->tcm + QFIELD(q, tx_req));
	writel(widx, npu->tcm + QFIELD(q, write_idx));
	wmb();
	if (readl(npu->tcm + QFIELD(q, rx_req)) == 1)
		npu_raise_irq(npu);
	return 0;
}

static int npu_ipc_read(struct npu_device *npu, int q, void *buf)
{
	struct hfi_queue_header h;
	u32 size, first, ridx;

	npu_tcm_read(npu, QHDR(q), &h, sizeof(h));
	if (h.read_idx == h.write_idx) {
		writel(1, npu->tcm + QFIELD(q, rx_req));
		return -EAGAIN;
	}
	size = readl(npu->tcm + IPC_MEM_OFFSET_FROM_SSTCM + h.start_offset + h.read_idx);
	if (!size || size > IPC_BUF_LEN || size % 4)
		return -EINVAL;
	first = min(size, h.q_size - h.read_idx);
	npu_tcm_read(npu, IPC_MEM_OFFSET_FROM_SSTCM + h.start_offset + h.read_idx,
		     buf, first);
	if (first < size)
		npu_tcm_read(npu, IPC_MEM_OFFSET_FROM_SSTCM + h.start_offset,
			     (u8 *)buf + first, size - first);
	ridx = (h.read_idx + size) % h.q_size;
	writel(ridx == h.write_idx ? 1 : 0, npu->tcm + QFIELD(q, rx_req));
	writel(ridx, npu->tcm + QFIELD(q, read_idx));
	wmb();
	if (h.tx_req == 1)
		npu_raise_irq(npu);
	return 0;
}


static void npu2_kick(struct npu_device *npu)
{
	if (npu->s2)
		queue_work(system_highpri_wq, &npu->s2->rx_work);
}

static irqreturn_t npu_ipc_irq(int irq, void *p)
{
	struct npu_device *npu = p;

	atomic_inc(&npu->ipc_irqs);
	wake_up(&npu->wq);
	npu2_kick(npu);
	return IRQ_HANDLED;
}

static irqreturn_t npu_general_irq(int irq, void *p)
{
	struct npu_device *npu = p;
	u32 st = npu_cc_rd(npu, NPU_CC_GENERAL_IRQ_STATUS0) &
		 (RSC_SHUTDOWN_REQ | RSC_BRINGUP_REQ);
	u32 ack = npu_cc_rd(npu, NPU_CC_NPU_CPC_RSC_CTRL);

	if (st & RSC_SHUTDOWN_REQ) {
		ack |= Q6SS_RSC_SHUTDOWN_ACK_EN;
		atomic_inc(&npu->rsc_down);
	}
	if (st & RSC_BRINGUP_REQ) {
		ack |= Q6SS_RSC_BRINGUP_ACK_EN;
		atomic_inc(&npu->rsc_up);
	}
	npu_cc_wr(npu, NPU_CC_NPU_CPC_RSC_CTRL, ack);
	npu_cc_wr(npu, NPU_CC_GENERAL_IRQ_CLEAR0, st);
	dev_dbg(npu->dev, "general irq %08x\n", st);
	return IRQ_HANDLED;
}

static irqreturn_t npu_err_irq(int irq, void *p)
{
	struct npu_device *npu = p;

	npu->err_sts = npu_cc_rd(npu, NPU_CC_ERROR_IRQ_STATUS0);
	npu_cc_wr(npu, NPU_CC_ERROR_IRQ_CLEAR0, npu->err_sts);
	dev_err(npu->dev, "NPU error irq, status %08x, fw debug %08x\n",
		npu->err_sts, npu_rd(npu, NPU_GPR13));
	wake_up(&npu->wq);
	return IRQ_HANDLED;
}

static irqreturn_t npu_wdg_irq(int irq, void *p)
{
	struct npu_device *npu = p;

	npu->wdg_sts = npu_cc_rd(npu, NPU_CC_WDOG_IRQ_STATUS0);
	dev_err(npu->dev, "NPU watchdog bite, status %08x\n", npu->wdg_sts);
	wake_up(&npu->wq);
	return IRQ_HANDLED;
}

static void npu_irqs_enable(struct npu_device *npu, bool on)
{
	u32 mask = RSC_SHUTDOWN_REQ | RSC_BRINGUP_REQ;

	if (on == npu->irq_on)
		return;

	if (on) {
		npu_cc_wr(npu, NPU_CC_GENERAL_IRQ_CLEAR0, mask);
		npu_cc_wr(npu, NPU_CC_GENERAL_IRQ_OWNER0,
			  npu_cc_rd(npu, NPU_CC_GENERAL_IRQ_OWNER0) | mask);
		npu_cc_wr(npu, NPU_CC_GENERAL_IRQ_ENABLE0,
			  npu_cc_rd(npu, NPU_CC_GENERAL_IRQ_ENABLE0) | mask);
		enable_irq(npu->irq_ipc);
		enable_irq(npu->irq_general);
		enable_irq(npu->irq_err);
		enable_irq(npu->irq_wdg);
	} else {
		disable_irq(npu->irq_ipc);
		disable_irq(npu->irq_general);
		disable_irq(npu->irq_err);
		disable_irq(npu->irq_wdg);
		npu_cc_wr(npu, NPU_CC_GENERAL_IRQ_OWNER0,
			  npu_cc_rd(npu, NPU_CC_GENERAL_IRQ_OWNER0) & ~mask);
		npu_cc_wr(npu, NPU_CC_GENERAL_IRQ_ENABLE0,
			  npu_cc_rd(npu, NPU_CC_GENERAL_IRQ_ENABLE0) & ~mask);
		npu_cc_wr(npu, NPU_CC_GENERAL_IRQ_CLEAR0, mask);
	}
	npu->irq_on = on;
}


static void npu_set_pinned(struct npu_device *npu, bool on)
{
	if (on && !npu->pinned) {
		npu->pinned = true;
		__module_get(THIS_MODULE);
	} else if (!on && npu->pinned) {
		npu->pinned = false;
		module_put(THIS_MODULE);
	}
}

static void npu_power_off(struct npu_device *npu)
{
	int i;

	npu_irqs_enable(npu, false);
	if (npu->llcc) {
		llcc_slice_deactivate(npu->llcc);
		llcc_slice_putd(npu->llcc);
		npu->llcc = NULL;
	}
	for (i = NPU_NUM_CLKS - 1; i >= 0; i--)
		clk_disable_unprepare(npu->clk[i]);
	if (npu->gcc_dma)
		clk_disable_unprepare(npu->gcc_dma);
	if (npu->gcc_axi)
		clk_disable_unprepare(npu->gcc_axi);
	if (npu->pd_gdsc)
		pm_runtime_put_sync(npu->pd_gdsc);
	if (npu->pd_cx) {
		dev_pm_genpd_set_performance_state(npu->pd_cx, 0);
		pm_runtime_put_sync(npu->pd_cx);
	}
	if (npu->qmp)
		qmp_send(npu->qmp, "{class: bcm, res: npu_on, val: 0}");
	if (npu->icc_ddr)
		icc_set_bw(npu->icc_ddr, 0, 0);
	if (npu->icc_cfg)
		icc_set_bw(npu->icc_cfg, 0, 0);
	npu->state = ST_OFF;
}

static int npu_power_on(struct npu_device *npu)
{
	u32 v;
	int i, ret;

	if (npu->state != ST_OFF)
		return 0;

	npu->level = min(pwrlevel, (unsigned int)(NPU_NUM_PWRLEVELS - 1));
	qcom_npucc_reconfigure();

	ret = icc_set_bw(npu->icc_ddr,
			 MBps_to_icc(ddr_mbps ?: npu_ddr_mbps[npu->level]),
			 MBps_to_icc(ddr_mbps ?: npu_ddr_mbps[npu->level]));
	if (!ret)
		ret = icc_set_bw(npu->icc_cfg, 1, 1);
	if (ret) {
		dev_err(npu->dev, "互连带宽投票失败: %d\n", ret);
		goto err_bw;
	}
	if (npu->qmp) {
		ret = qmp_send(npu->qmp, "{class: bcm, res: npu_on, val: 1}");
		if (ret)
			dev_warn(npu->dev, "AOP npu_on 失败: %d\n", ret);
	}
	ret = pm_runtime_resume_and_get(npu->pd_cx);
	if (!ret)
		ret = dev_pm_genpd_set_performance_state(npu->pd_cx,
							 RPMH_REGULATOR_LEVEL_TURBO);
	if (ret) {
		dev_err(npu->dev, "CX 电源域打开失败: %d\n", ret);
		goto err_cx;
	}
	ret = pm_runtime_resume_and_get(npu->pd_gdsc);
	if (ret) {
		dev_err(npu->dev, "NPU core GDSC 打开失败: %d\n", ret);
		goto err_gdsc;
	}
	if (npu->gcc_axi) {
		ret = clk_prepare_enable(npu->gcc_axi);
		if (ret)
			goto err_gdsc;
	}
	if (npu->gcc_dma) {
		ret = clk_prepare_enable(npu->gcc_dma);
		if (ret)
			goto err_gcc;
	}
	for (i = 0; i < NPU_NUM_CLKS; i++) {
		if (npu->rst[i]) {
			ret = reset_control_deassert(npu->rst[i]);
			if (ret)
				dev_warn(npu->dev, "释放 %s 复位失败: %d\n",
					 npu_clks[i].name, ret);
		}
		ret = clk_prepare_enable(npu->clk[i]);
		if (ret) {
			dev_err(npu->dev, "打开时钟 %s 失败: %d\n",
				npu_clks[i].name, ret);
			goto err_clk;
		}
		if (npu_rates[npu->level][i] &&
		    clk_set_rate(npu->clk[i], npu_rates[npu->level][i]))
			dev_warn(npu->dev, "设置 %s 频率 %lu 失败，保留 %lu\n",
				 npu_clks[i].name, npu_rates[npu->level][i],
				 clk_get_rate(npu->clk[i]));
	}
	ret = qcom_npucc_sync_rcgs();
	if (ret)
		dev_warn(npu->dev, "同步 NPU RCG 失败: %d\n", ret);

	npu->llcc = llcc_slice_getd(LLCC_NPU);
	if (IS_ERR_OR_NULL(npu->llcc)) {
		npu->llcc = NULL;
		dev_dbg(npu->dev, "未取得 LLCC NPU slice\n");
	} else {
		v = (npu_rd(npu, NPU_CACHEMAP0_ATTR_IDn(0)) & ~NPU_CACHEMAP_SCID_MASK) |
		    NPU_SYS_CACHE_SCID;
		for (i = 0; i < 5; i++) {
			npu_wr(npu, NPU_CACHEMAP0_ATTR_IDn(i), v);
			npu_wr(npu, NPU_CACHEMAP0_ATTR_METADATA_IDn(i), v);
			npu_wr(npu, NPU_CACHEMAP1_ATTR_IDn(i), v);
			npu_wr(npu, NPU_CACHEMAP1_ATTR_METADATA_IDn(i), v);
		}
		if (llcc_slice_activate(npu->llcc)) {
			llcc_slice_putd(npu->llcc);
			npu->llcc = NULL;
		}
	}

	npu_cc_wr(npu, NPU_CC_NPU_CPC_RSC_CTRL, 3);
	npu_wr(npu, NPU_GPR0, 0);
	npu_wr(npu, NPU_GPR2, 0);
	npu_wr(npu, NPU_GPR3, 0);
	npu_wr(npu, NPU_GPR1, 0);
	npu_rd(npu, NPU_GPR1);
	npu_ipc_init(npu);
	npu->state = ST_POWERED;
	npu_set_pinned(npu, true);
	dev_info(npu->dev, "NPU 已上电，档位 %u，core %lu Hz，cal_hm0 %lu Hz，dsp %lu Hz\n",
		 npu->level, clk_get_rate(npu->clk[1]),
		 clk_get_rate(npu->clk[2]),
		 clk_get_rate(npu->clk[NPU_NUM_CLKS - 1]));
	return 0;

err_clk:
	while (--i >= 0)
		clk_disable_unprepare(npu->clk[i]);
err_gcc:
	if (npu->gcc_dma)
		clk_disable_unprepare(npu->gcc_dma);
	if (npu->gcc_axi)
		clk_disable_unprepare(npu->gcc_axi);
	if (npu->pd_gdsc)
		pm_runtime_put_sync(npu->pd_gdsc);
err_gdsc:
	if (npu->pd_cx) {
		dev_pm_genpd_set_performance_state(npu->pd_cx, 0);
		pm_runtime_put_sync(npu->pd_cx);
	}
err_cx:
	if (npu->qmp)
		qmp_send(npu->qmp, "{class: bcm, res: npu_on, val: 0}");
err_bw:
	if (npu->icc_ddr)
		icc_set_bw(npu->icc_ddr, 0, 0);
	if (npu->icc_cfg)
		icc_set_bw(npu->icc_cfg, 0, 0);
	return ret;
}

static int npu_load_firmware(struct npu_device *npu)
{
	const struct firmware *fw;
	const char *name = "qcom/sm8250/dby-w09/npu.mdt";
	phys_addr_t reloc;
	int ret;

	if (npu->state >= ST_LOADED)
		return 0;

	of_property_read_string(npu->dev->of_node, "firmware-name", &name);
	ret = request_firmware(&fw, name, npu->dev);
	if (ret) {
		dev_err(npu->dev, "请求固件 %s 失败: %d\n", name, ret);
		return ret;
	}
	if (npu->state == ST_OFF && (ret = npu_power_on(npu))) {
		release_firmware(fw);
		return ret;
	}
	if (!qcom_scm_pas_supported(NPU_PAS_ID))
		dev_info(npu->dev, "TZ 报告不支持 PAS %d，继续尝试加载\n",
			 NPU_PAS_ID);
	ret = qcom_mdt_load(npu->dev, fw, name, NPU_PAS_ID, npu->mem,
			    npu->mem_phys, npu->mem_size, &reloc);
	release_firmware(fw);
	if (!ret)
		ret = qcom_scm_pas_auth_and_reset(NPU_PAS_ID);
	if (ret) {
		dev_err(npu->dev, "NPU 固件加载或认证失败: %d\n", ret);
		return ret;
	}
	npu->state = ST_LOADED;
	npu_set_pinned(npu, false);
	dev_info(npu->dev, "NPU 固件 %s 已加载，重定位地址 %pa，区段大小 0x%zx\n",
		 name, &reloc, npu->mem_size);
	return 0;
}

static int npu_boot_firmware(struct npu_device *npu)
{
	struct {
		struct ipc_cmd_header h;
		u32 pwr_level;
		u32 notify_type;
	} pkt;
	u32 v;
	int ret;

	if (npu->state < ST_LOADED && (ret = npu_load_firmware(npu)))
		return ret;
	if (npu->state == ST_RUNNING)
		return 0;

	ret = readl_poll_timeout(npu->core + NPU_GPR0, v,
				 v & FW_CTRL_STATUS_MAIN_THREAD_READY,
				 10000, 15000000);
	if (ret) {
		dev_err(npu->dev, "NPU 主线程 15 秒内未就绪: GPR0=%08x GPR13=%08x CPC=%08x\n",
			v, npu_rd(npu, NPU_GPR13),
			readl(npu->tcsr + TCSR_NPU_CPC_PWR_ON));
		return ret;
	}
	npu_irqs_enable(npu, true);
	pkt.h = (struct ipc_cmd_header) {
		.size = sizeof(pkt),
		.cmd_type = NPU_IPC_CMD_NOTIFY_PWR,
		.trans_id = ++npu->trans_id,
		.flags = 0,
	};
	pkt.pwr_level = npu_level_vreg[npu->level];
	pkt.notify_type = NPU_POWER_POST_NOTIFY;
	ret = npu_ipc_write(npu, Q_CMD_HIGH, &pkt);
	if (ret) {
		dev_err(npu->dev, "发送 NOTIFY_PWR 失败: %d\n", ret);
		return ret;
	}
	ret = readl_poll_timeout(npu->core + NPU_GPR0, v,
				 v & (FW_CTRL_STATUS_PWR_NOTIFY_DONE |
				      FW_CTRL_STATUS_PWR_NOTIFY_ERR),
				 1000, 5000000);
	if (ret || (v & FW_CTRL_STATUS_PWR_NOTIFY_ERR)) {
		dev_err(npu->dev, "NOTIFY_PWR 失败: GPR0=%08x\n", v);
		return ret ?: -EIO;
	}
	npu->state = ST_RUNNING;
	dev_info(npu->dev, "NPU 固件运行中: GPR0=%08x\n", v);
	return 0;
}


static int npu_send(struct npu_device *npu, int q, void *pkt)
{
	int ret, tries = 5;

	mutex_lock(&npu->s2->ipc_lock);
	while ((ret = npu_ipc_write(npu, q, pkt)) == -ENOSPC && --tries) {
		mutex_unlock(&npu->s2->ipc_lock);
		msleep(20);
		mutex_lock(&npu->s2->ipc_lock);
	}
	mutex_unlock(&npu->s2->ipc_lock);
	if (!ret)
		mod_delayed_work(system_highpri_wq, &npu->s2->poll_work,
				 msecs_to_jiffies(20));
	return ret;
}

static struct npu_cmd *npu_cmd_new(struct npu_device *npu, u32 type)
{
	struct npu_cmd *cmd;
	unsigned long flags;

	cmd = kzalloc(sizeof(*cmd), GFP_KERNEL);
	if (!cmd)
		return NULL;
	init_completion(&cmd->done);
	cmd->type = type;
	spin_lock_irqsave(&npu->s2->cmd_lock, flags);
	cmd->trans_id = ++npu->trans_id;
	list_add_tail(&cmd->list, &npu->s2->cmds);
	spin_unlock_irqrestore(&npu->s2->cmd_lock, flags);
	return cmd;
}

static void npu_cmd_free(struct npu_device *npu, struct npu_cmd *cmd)
{
	unsigned long flags;
	bool taken;

	spin_lock_irqsave(&npu->s2->cmd_lock, flags);
	taken = list_empty(&cmd->list);
	if (!taken)
		list_del_init(&cmd->list);
	spin_unlock_irqrestore(&npu->s2->cmd_lock, flags);
	if (taken && !cmd->consumed &&
	    !wait_for_completion_timeout(&cmd->done, HZ))
		dev_warn(npu->dev, "命令 %u 的应答仍未到达\n", cmd->trans_id);
	kfree(cmd->data);
	kfree(cmd);
}

static int npu_cmd_wait(struct npu_device *npu, struct npu_cmd *cmd,
			const char *what)
{
	long ret;

	ret = wait_for_completion_interruptible_timeout(&cmd->done, CMD_TIMEOUT);
	if (ret > 0) {
		cmd->consumed = true;
		if (cmd->status)
			dev_err(npu->dev, "%s: 固件状态 %d (trans %u)\n",
				what, cmd->status, cmd->trans_id);
		return cmd->status ? -EIO : 0;
	}
	dev_err(npu->dev, "%s: %s (GPR0=%08x)\n", what,
		ret ? "被中断" : "超时", npu_rd(npu, NPU_GPR0));
	return ret ? (int)ret : -ETIMEDOUT;
}

static void npu_rx_work(struct work_struct *work)
{
	struct npu_stage2 *s2 = container_of(work, struct npu_stage2, rx_work);
	struct npu_device *npu = s2->npu;
	struct ipc_msg_header *m;
	struct npu_cmd *cmd, *found;
	u32 *buf;
	unsigned long flags;
	int ret;

	buf = kmalloc(IPC_BUF_LEN, GFP_KERNEL);
	if (!buf)
		return;
	m = (void *)buf;
	for (;;) {
		mutex_lock(&s2->ipc_lock);
		ret = npu->state == ST_RUNNING ?
			npu_ipc_read(npu, Q_APPS_RSP, buf) : -EAGAIN;
		mutex_unlock(&s2->ipc_lock);
		if (ret) {
			if (ret != -EAGAIN)
				dev_err(npu->dev, "读取应答队列失败: %d\n", ret);
			break;
		}
		if (trace_ioctl)
			dev_info(npu->dev, "应答 type=%08x trans=%u status=%d size=%u\n",
				 m->msg_type, m->trans_id, m->status, m->size);
		if (m->msg_type == NPU_IPC_MSG_GENERAL_NOTIFY)
			continue;
		if (m->msg_type == NPU_IPC_MSG_NOTIFY_PWR_DONE)
			continue;

		found = NULL;
		spin_lock_irqsave(&s2->cmd_lock, flags);
		list_for_each_entry(cmd, &s2->cmds, list) {
			if (cmd->trans_id == m->trans_id) {
				found = cmd;
				list_del_init(&cmd->list);
				break;
			}
		}
		spin_unlock_irqrestore(&s2->cmd_lock, flags);
		if (!found) {
			dev_warn(npu->dev, "应答 %08x trans %u 没有等待中的命令\n",
				 m->msg_type, m->trans_id);
			continue;
		}
		found->status = m->status;
		if (trace_ioctl && found->type == NPU_IPC_CMD_EXECUTE_V2)
			dev_info(npu->dev, "执行命令 %u 已应答\n",
				 found->trans_id);
		if (m->size > sizeof(*m)) {
			u32 words = (m->size - sizeof(*m)) / 4;
			u32 *p = buf + sizeof(*m) / 4;

			found->net_hdl = p[0];
			if (m->msg_type == NPU_IPC_MSG_EXECUTE_V2_DONE &&
			    words > 1) {
				found->data_len = min_t(u32, (words - 1) * 4,
							MAX_STATS);
				found->data = kmemdup(p + 1, found->data_len,
						      GFP_KERNEL);
			} else if ((m->msg_type == NPU_IPC_MSG_GET_PROPERTY_DONE ||
				    m->msg_type == NPU_IPC_MSG_SET_PROPERTY_DONE) &&
				   words >= 3) {
				found->prop_num = p[1];
				found->data_len = min_t(u32, words - 3, 8) * 4;
				found->data = kmemdup(p + 3, found->data_len,
						      GFP_KERNEL);
			}
		}
		if (found->async) {
			struct npu_client *cl = found->client;
			struct npu_kevent *e = kzalloc(sizeof(*e), GFP_KERNEL);

			if (e) {
				e->ev.type = MSM_NPU_EVENT_TYPE_EXEC_V2_DONE;
				e->ev.u.exec_v2_done.network_hdl = found->user_net_hdl;
				e->ev.u.exec_v2_done.exec_result = found->status;
				e->stats = found->data;
				e->stats_len = min(found->data_len,
						   found->stats_user_size);
				e->ev.u.exec_v2_done.stats_buf_size = e->stats_len;
				e->stats_user = found->stats_user;
				found->data = NULL;
				mutex_lock(&cl->lock);
				list_add_tail(&e->list, &cl->events);
				mutex_unlock(&cl->lock);
				wake_up(&cl->wait);
			}
			kfree(found->data);
			kfree(found);
		} else {
			found->answered = true;
			complete(&found->done);
		}
	}
	kfree(buf);
	spin_lock_irqsave(&s2->cmd_lock, flags);
	ret = !list_empty(&s2->cmds);
	spin_unlock_irqrestore(&s2->cmd_lock, flags);
	if (ret)
		mod_delayed_work(system_highpri_wq, &s2->poll_work,
				 msecs_to_jiffies(20));
}

static void npu_poll_work(struct work_struct *work)
{
	struct npu_stage2 *s2 = container_of(to_delayed_work(work),
					     struct npu_stage2, poll_work);

	queue_work(system_highpri_wq, &s2->rx_work);
}

static struct npu_buf *npu_buf_by_addr(struct npu_client *cl, u64 addr, u32 len)
{
	struct npu_buf *b;

	list_for_each_entry(b, &cl->bufs, list) {
		if (addr >= b->iova && addr + len <= b->iova + b->size)
			return b;
	}
	return NULL;
}

static struct npu_net *npu_net_by_hdl(struct npu_device *npu,
				      struct npu_client *cl, u32 hdl)
{
	int i;

	for (i = 0; i < MAX_NETWORKS; i++) {
		if (npu->s2->nets[i].used && npu->s2->nets[i].hdl == hdl &&
		    npu->s2->nets[i].client == cl)
			return &npu->s2->nets[i];
	}
	return NULL;
}

static int npu_ioc_map(struct npu_client *cl, struct msm_npu_map_buf_ioctl *a)
{
	struct npu_device *npu = cl->npu;
	struct npu_buf *b;
	struct scatterlist *sg;
	dma_addr_t next;
	int i, ret;

	b = kzalloc(sizeof(*b), GFP_KERNEL);
	if (!b)
		return -ENOMEM;
	b->db = dma_buf_get(a->buf_ion_hdl);
	if (IS_ERR(b->db)) {
		ret = PTR_ERR(b->db);
		goto err_free;
	}
	b->at = dma_buf_attach(b->db, npu->dev);
	if (IS_ERR(b->at)) {
		ret = PTR_ERR(b->at);
		goto err_put;
	}
	b->sgt = dma_buf_map_attachment_unlocked(b->at, DMA_BIDIRECTIONAL);
	if (IS_ERR(b->sgt)) {
		ret = PTR_ERR(b->sgt);
		goto err_detach;
	}
	b->iova = sg_dma_address(b->sgt->sgl);
	next = b->iova;
	b->size = 0;
	for_each_sgtable_dma_sg(b->sgt, sg, i) {
		if (sg_dma_address(sg) != next) {
			dev_err(npu->dev, "NPU 缓冲设备地址不连续\n");
			ret = -EINVAL;
			goto err_unmap;
		}
		next += sg_dma_len(sg);
		b->size += sg_dma_len(sg);
	}
	if (b->iova + b->size > SZ_4G) {
		ret = -ERANGE;
		goto err_unmap;
	}
	b->fd = a->buf_ion_hdl;
	a->npu_phys_addr = b->iova;
	mutex_lock(&cl->lock);
	list_add(&b->list, &cl->bufs);
	mutex_unlock(&cl->lock);
	return 0;

err_unmap:
	dma_buf_unmap_attachment_unlocked(b->at, b->sgt, DMA_BIDIRECTIONAL);
err_detach:
	dma_buf_detach(b->db, b->at);
err_put:
	dma_buf_put(b->db);
err_free:
	kfree(b);
	return ret;
}

static void npu_buf_release(struct npu_buf *b)
{
	dma_buf_unmap_attachment_unlocked(b->at, b->sgt, DMA_BIDIRECTIONAL);
	dma_buf_detach(b->db, b->at);
	dma_buf_put(b->db);
	kfree(b);
}

static int npu_ioc_unmap(struct npu_client *cl,
			 struct msm_npu_unmap_buf_ioctl *a)
{
	struct npu_buf *b, *t;

	mutex_lock(&cl->lock);
	list_for_each_entry_safe(b, t, &cl->bufs, list) {
		if (b->iova == a->npu_phys_addr && b->fd == a->buf_ion_hdl) {
			list_del(&b->list);
			mutex_unlock(&cl->lock);
			npu_buf_release(b);
			return 0;
		}
	}
	mutex_unlock(&cl->lock);
	return -EINVAL;
}

static int npu_send_prop(struct npu_device *npu, u32 cmd_type,
			 struct msm_npu_property *p)
{
	struct {
		struct ipc_cmd_header h;
		u32 prop_id;
		u32 num_params;
		u32 network_hdl;
		u32 param[PROP_PARAM_MAX_SIZE];
	} pkt = {};
	u32 np = min_t(u32, p->num_of_params, PROP_PARAM_MAX_SIZE);
	struct npu_cmd *cmd;
	int ret;

	cmd = npu_cmd_new(npu, cmd_type);
	if (!cmd)
		return -ENOMEM;
	pkt.h = (struct ipc_cmd_header) {
		.size = sizeof(pkt.h) + 12 + 4 * np,
		.cmd_type = cmd_type,
		.trans_id = cmd->trans_id,
	};
	pkt.prop_id = p->prop_id;
	pkt.num_params = np;
	pkt.network_hdl = p->network_hdl;
	memcpy(pkt.param, p->prop_param, 4 * np);
	ret = npu_send(npu, Q_APPS_EXEC, &pkt);
	if (!ret)
		ret = npu_cmd_wait(npu, cmd, "属性命令");
	if (!ret && cmd->data) {
		u32 count = min_t(u32, cmd->data_len / 4, PROP_PARAM_MAX_SIZE);

		memcpy(p->prop_param, cmd->data, count * 4);
		if (cmd->prop_num)
			p->num_of_params = min_t(u32, cmd->prop_num,
						 PROP_PARAM_MAX_SIZE);
	}
	npu_cmd_free(npu, cmd);
	return ret;
}

static int npu_ioc_load(struct npu_client *cl,
			struct msm_npu_load_network_ioctl_v2 *a)
{
	struct npu_device *npu = cl->npu;
	struct npu_net *net = NULL;
	struct npu_cmd *cmd;
	struct {
		struct ipc_cmd_header h;
		u32 network_id;
		u32 buf_size;
		u32 address;
		u32 num_layers;
		u32 num_patch;
		struct msm_npu_patch_info_v2 p[];
	} *pkt;
	size_t sz;
	int i, ret;

	if (a->patch_info_num > MAX_PATCH)
		return -EINVAL;
	mutex_lock(&cl->lock);
	ret = !!npu_buf_by_addr(cl, a->buf_phys_addr, a->first_block_size);
	mutex_unlock(&cl->lock);
	if (!ret) {
		dev_err(npu->dev, "加载地址 %llx 未由本客户端映射\n",
			a->buf_phys_addr);
		return -EINVAL;
	}
	sz = sizeof(*pkt) + a->patch_info_num * sizeof(pkt->p[0]);
	pkt = kzalloc(sz, GFP_KERNEL);
	if (!pkt)
		return -ENOMEM;
	if (a->patch_info_num &&
	    copy_from_user(pkt->p, u64_to_user_ptr(a->patch_info),
			   a->patch_info_num * sizeof(pkt->p[0]))) {
		kfree(pkt);
		return -EFAULT;
	}
	mutex_lock(&npu->lock);
	for (i = 0; i < MAX_NETWORKS; i++) {
		if (!npu->s2->nets[i].used) {
			net = &npu->s2->nets[i];
			break;
		}
	}
	if (!net) {
		mutex_unlock(&npu->lock);
		kfree(pkt);
		return -EBUSY;
	}
	*net = (struct npu_net) {
		.used = true,
		.id = i + 1,
		.num_layers = a->num_layers,
		.phys = a->buf_phys_addr,
		.client = cl,
	};
	mutex_unlock(&npu->lock);
	cmd = npu_cmd_new(npu, NPU_IPC_CMD_LOAD_V2);
	if (!cmd) {
		net->used = false;
		kfree(pkt);
		return -ENOMEM;
	}
	pkt->h = (struct ipc_cmd_header) {
		.size = sz,
		.cmd_type = NPU_IPC_CMD_LOAD_V2,
		.trans_id = cmd->trans_id,
		.flags = a->flags,
	};
	pkt->network_id = net->id;
	pkt->buf_size = a->first_block_size;
	pkt->address = (u32)a->buf_phys_addr;
	pkt->num_layers = a->num_layers;
	pkt->num_patch = a->patch_info_num;
	ret = npu_send(npu, Q_APPS_EXEC, pkt);
	if (!ret)
		ret = npu_cmd_wait(npu, cmd, "加载网络");
	if (!ret) {
		net->hdl = cmd->net_hdl;
		a->network_hdl = net->hdl;
	} else {
		dev_err(npu->dev, "加载网络失败: %d (固件状态 %d)\n",
			ret, cmd->status);
		net->used = false;
	}
	npu_cmd_free(npu, cmd);
	kfree(pkt);
	return ret;
}

static int npu_unload_net(struct npu_device *npu, struct npu_net *net)
{
	struct {
		struct ipc_cmd_header h;
		u32 network_hdl;
	} pkt;
	struct npu_cmd *cmd;
	int ret;

	cmd = npu_cmd_new(npu, NPU_IPC_CMD_UNLOAD);
	if (!cmd)
		return -ENOMEM;
	pkt.h = (struct ipc_cmd_header) {
		.size = sizeof(pkt),
		.cmd_type = NPU_IPC_CMD_UNLOAD,
		.trans_id = cmd->trans_id,
	};
	pkt.network_hdl = net->hdl;
	ret = npu_send(npu, Q_APPS_EXEC, &pkt);
	if (!ret)
		ret = npu_cmd_wait(npu, cmd, "卸载网络");
	npu_cmd_free(npu, cmd);
	net->used = false;
	return ret;
}

static int npu_ioc_exec(struct npu_client *cl,
			struct msm_npu_exec_network_ioctl_v2 *a)
{
	struct npu_device *npu = cl->npu;
	struct npu_net *net = npu_net_by_hdl(npu, cl, a->network_hdl);
	struct msm_npu_patch_buf_info *pb;
	struct npu_cmd *cmd;
	struct {
		struct ipc_cmd_header h;
		u32 network_hdl;
		u32 num_patch;
		struct {
			u32 value;
			u32 id;
		} p[];
	} *pkt;
	size_t sz;
	int i, ret;

	if (!net)
		return -EINVAL;
	if (a->patch_buf_info_num > MAX_PATCH ||
	    a->stats_buf_size > MAX_STATS)
		return -EINVAL;
	if (net->async && !a->async)
		return -EINVAL;
	pb = kcalloc(a->patch_buf_info_num ?: 1, sizeof(*pb), GFP_KERNEL);
	sz = sizeof(*pkt) + a->patch_buf_info_num * sizeof(pkt->p[0]);
	pkt = kzalloc(sz, GFP_KERNEL);
	if (!pb || !pkt) {
		kfree(pb);
		kfree(pkt);
		return -ENOMEM;
	}
	if (a->patch_buf_info_num &&
	    copy_from_user(pb, u64_to_user_ptr(a->patch_buf_info),
			   a->patch_buf_info_num * sizeof(*pb))) {
		ret = -EFAULT;
		goto out;
	}
	for (i = 0; i < a->patch_buf_info_num; i++) {
		pkt->p[i].value = (u32)pb[i].buf_phys_addr;
		pkt->p[i].id = pb[i].buf_id;
	}
	net->async = !!a->async;
	cmd = npu_cmd_new(npu, NPU_IPC_CMD_EXECUTE_V2);
	if (!cmd) {
		ret = -ENOMEM;
		goto out;
	}
	cmd->async = net->async;
	cmd->client = cl;
	cmd->user_net_hdl = a->network_hdl;
	cmd->stats_user = a->stats_buf_addr;
	cmd->stats_user_size = a->stats_buf_size;
	pkt->h = (struct ipc_cmd_header) {
		.size = sz,
		.cmd_type = NPU_IPC_CMD_EXECUTE_V2,
		.trans_id = cmd->trans_id,
		.flags = a->flags,
	};
	pkt->network_hdl = net->hdl;
	pkt->num_patch = a->patch_buf_info_num;
	ret = npu_send(npu, Q_APPS_EXEC, pkt);
	if (ret) {
		npu_cmd_free(npu, cmd);
		goto out;
	}
	if (cmd->async)
		goto out;
	ret = npu_cmd_wait(npu, cmd, "执行网络");
	a->stats_buf_size = min_t(u32, cmd->data_len, a->stats_buf_size);
	if (cmd->answered && a->stats_buf_size &&
	    copy_to_user(u64_to_user_ptr(a->stats_buf_addr), cmd->data,
			 a->stats_buf_size))
		a->stats_buf_size = 0;
	if (ret)
		dev_err(npu->dev, "执行网络失败: %d (固件状态 %d)\n",
			ret, cmd->status);
	npu_cmd_free(npu, cmd);
out:
	kfree(pb);
	kfree(pkt);
	return ret;
}

static int npu_ioc_event(struct npu_client *cl, struct msm_npu_event *ev)
{
	struct npu_kevent *e;

	mutex_lock(&cl->lock);
	e = list_first_entry_or_null(&cl->events, struct npu_kevent, list);
	if (e)
		list_del(&e->list);
	mutex_unlock(&cl->lock);
	if (!e)
		return -EINVAL;
	*ev = e->ev;
	if (e->stats_len &&
	    copy_to_user(u64_to_user_ptr(e->stats_user), e->stats, e->stats_len))
		ev->u.exec_v2_done.stats_buf_size = 0;
	kfree(e->stats);
	kfree(e);
	return 0;
}

static int npu_ioc_prop(struct npu_client *cl, unsigned int cmd,
			struct msm_npu_property *p)
{
	struct npu_device *npu = cl->npu;

	if (cmd == MSM_NPU_SET_PROP) {
		if (p->prop_id == MSM_NPU_PROP_ID_FW_STATE ||
		    p->prop_id == MSM_NPU_PROP_ID_PERF_MODE)
			return 0;
		return npu_send_prop(npu, NPU_IPC_CMD_SET_PROPERTY, p);
	}
	switch (p->prop_id) {
	case MSM_NPU_PROP_ID_FW_STATE:
		p->prop_param[0] = npu->state == ST_RUNNING ? FW_ENABLED :
				   npu->state == ST_LOADED ? FW_LOADED :
				   FW_UNLOADED;
		return 0;
	case MSM_NPU_PROP_ID_PERF_MODE:
		p->prop_param[0] = npu->level + 1;
		return 0;
	case MSM_NPU_PROP_ID_PERF_MODE_MAX:
		p->prop_param[0] = NPU_NUM_PWRLEVELS;
		return 0;
	case MSM_NPU_PROP_ID_DRV_VERSION:
		p->prop_param[0] = 0;
		return 0;
	case MSM_NPU_PROP_ID_HARDWARE_VERSION:
		p->prop_param[0] = npu->hw_version;
		return 0;
	case MSM_NPU_PROP_ID_IPC_QUEUE_INFO:
		if (p->prop_param[0] >= NUM_Q)
			return -EINVAL;
		p->prop_param[1] = npu_queue_size[p->prop_param[0]];
		return 0;
	case MSM_NPU_PROP_ID_DRV_FEATURE:
		p->prop_param[0] = MSM_NPU_FEATURE_MULTI_EXECUTE |
				   MSM_NPU_FEATURE_ASYNC_EXECUTE;
		if (npu->dsp_sid_mapped)
			p->prop_param[0] |= MSM_NPU_FEATURE_DSP_SID_MAPPED;
		return 0;
	default:
		return npu_send_prop(npu, NPU_IPC_CMD_GET_PROPERTY, p);
	}
}

static long npu_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct npu_client *cl = file->private_data;
	void __user *u = (void __user *)arg;
	union {
		struct msm_npu_get_info_ioctl info;
		struct msm_npu_map_buf_ioctl map;
		struct msm_npu_unmap_buf_ioctl unmap;
		struct msm_npu_load_network_ioctl_v2 load;
		struct msm_npu_unload_network_ioctl unload;
		struct msm_npu_exec_network_ioctl_v2 exec;
		struct msm_npu_event ev;
		struct msm_npu_property prop;
	} a;
	int ret;

	if (_IOC_SIZE(cmd) > sizeof(a))
		return -ENOTTY;
	if ((_IOC_DIR(cmd) & _IOC_WRITE) &&
	    copy_from_user(&a, u, _IOC_SIZE(cmd)))
		return -EFAULT;
	switch (cmd) {
	case MSM_NPU_GET_INFO:
		a.info.firmware_version = NPU_FW_VERSION;
		a.info.flags = NPU_NUM_PWRLEVELS;
		ret = 0;
		break;
	case MSM_NPU_MAP_BUF:
		ret = npu_ioc_map(cl, &a.map);
		break;
	case MSM_NPU_UNMAP_BUF:
		ret = npu_ioc_unmap(cl, &a.unmap);
		break;
	case MSM_NPU_LOAD_NETWORK_V2:
		ret = npu_ioc_load(cl, &a.load);
		break;
	case MSM_NPU_UNLOAD_NETWORK: {
		struct npu_net *net = npu_net_by_hdl(cl->npu, cl,
						     a.unload.network_hdl);

		ret = net ? npu_unload_net(cl->npu, net) : -EINVAL;
		break;
	}
	case MSM_NPU_EXEC_NETWORK_V2:
		ret = npu_ioc_exec(cl, &a.exec);
		break;
	case MSM_NPU_RECEIVE_EVENT:
		ret = npu_ioc_event(cl, &a.ev);
		break;
	case MSM_NPU_GET_PROP:
	case MSM_NPU_SET_PROP:
		ret = npu_ioc_prop(cl, cmd, &a.prop);
		if (trace_ioctl)
			dev_info(cl->npu->dev, "%s prop %#x -> %d\n",
				 cmd == MSM_NPU_GET_PROP ? "get" : "set",
				 a.prop.prop_id, ret);
		break;
	default:
		return -ENOTTY;
	}
	if (!ret && (cmd == MSM_NPU_GET_PROP ||
		     (_IOC_DIR(cmd) & _IOC_READ)) &&
	    copy_to_user(u, &a, _IOC_SIZE(cmd)))
		return -EFAULT;
	return ret;
}

static __poll_t npu_poll(struct file *file, poll_table *wait)
{
	struct npu_client *cl = file->private_data;
	__poll_t ret = 0;

	poll_wait(file, &cl->wait, wait);
	mutex_lock(&cl->lock);
	if (!list_empty(&cl->events))
		ret = EPOLLIN | EPOLLRDNORM;
	mutex_unlock(&cl->lock);
	return ret;
}

static int npu_fops_open(struct inode *inode, struct file *file)
{
	struct npu_stage2 *s2 = container_of(file->private_data,
					     struct npu_stage2, misc);
	struct npu_device *npu = s2->npu;
	struct npu_client *cl;
	int ret;

	mutex_lock(&npu->lock);
	ret = npu->state == ST_RUNNING ? 0 : npu_boot_firmware(npu);
	if (!ret && !npu->hw_version)
		npu->hw_version = npu_rd(npu, NPU_HW_VERSION);
	if (!ret)
		s2->clients++;
	mutex_unlock(&npu->lock);
	if (ret)
		return ret;

	cl = kzalloc(sizeof(*cl), GFP_KERNEL);
	if (!cl) {
		mutex_lock(&npu->lock);
		s2->clients--;
		mutex_unlock(&npu->lock);
		return -ENOMEM;
	}
	cl->npu = npu;
	mutex_init(&cl->lock);
	INIT_LIST_HEAD(&cl->bufs);
	INIT_LIST_HEAD(&cl->events);
	init_waitqueue_head(&cl->wait);
	file->private_data = cl;
	return 0;
}

static int npu_fops_release(struct inode *inode, struct file *file)
{
	struct npu_client *cl = file->private_data;
	struct npu_device *npu = cl->npu;
	struct npu_buf *b, *tb;
	struct npu_kevent *e, *te;
	int i;

	for (i = 0; i < MAX_NETWORKS; i++) {
		if (npu->s2->nets[i].used &&
		    npu->s2->nets[i].client == cl)
			npu_unload_net(npu, &npu->s2->nets[i]);
	}
	list_for_each_entry_safe(b, tb, &cl->bufs, list) {
		list_del(&b->list);
		npu_buf_release(b);
	}
	list_for_each_entry_safe(e, te, &cl->events, list) {
		list_del(&e->list);
		kfree(e->stats);
		kfree(e);
	}
	mutex_lock(&npu->lock);
	npu->s2->clients--;
	mutex_unlock(&npu->lock);
	kfree(cl);
	return 0;
}

static const struct file_operations npu_fops = {
	.owner = THIS_MODULE,
	.open = npu_fops_open,
	.release = npu_fops_release,
	.unlocked_ioctl = npu_ioctl,
	.compat_ioctl = npu_ioctl,
	.poll = npu_poll,
};

static int npu2_init(struct npu_device *npu)
{
	struct npu_stage2 *s2;
	int ret;

	s2 = devm_kzalloc(npu->dev, sizeof(*s2), GFP_KERNEL);
	if (!s2)
		return -ENOMEM;
	s2->npu = npu;
	spin_lock_init(&s2->cmd_lock);
	INIT_LIST_HEAD(&s2->cmds);
	mutex_init(&s2->ipc_lock);
	INIT_WORK(&s2->rx_work, npu_rx_work);
	INIT_DELAYED_WORK(&s2->poll_work, npu_poll_work);
	s2->misc = (struct miscdevice) {
		.minor = MISC_DYNAMIC_MINOR,
		.name = "msm_npu",
		.fops = &npu_fops,
		.mode = 0660,
		.parent = npu->dev,
	};
	npu->s2 = s2;

	ret = dma_set_mask_and_coherent(npu->dev, DMA_BIT_MASK(32));
	if (ret)
		dev_warn(npu->dev, "设置 32 位 DMA 掩码失败: %d\n", ret);
	if (!device_iommu_mapped(npu->dev))
		dev_warn(npu->dev, "NPU 未绑定 SMMU，MAP_BUF 只接受物理连续缓冲\n");
	ret = misc_register(&s2->misc);
	if (ret)
		npu->s2 = NULL;
	return ret;
}

static void npu2_exit(struct npu_device *npu)
{
	if (!npu->s2)
		return;
	misc_deregister(&npu->s2->misc);
	cancel_delayed_work_sync(&npu->s2->poll_work);
	cancel_work_sync(&npu->s2->rx_work);
	npu->s2 = NULL;
}


static int npu_stop_fw_poll(struct npu_device *npu)
{
	u32 val;
	int ret;

	ret = readl_poll_timeout(npu->core + NPU_GPR0, val,
				 val & (FW_CTRL_STATUS_PWR_NOTIFY_DONE |
					FW_CTRL_STATUS_PWR_NOTIFY_ERR),
				 1000, 5000000);
	if (ret || (val & FW_CTRL_STATUS_PWR_NOTIFY_ERR)) {
		dev_warn(npu->dev, "NOTIFY_PWR(off) 失败: GPR0=%08x\n", val);
		return ret ?: -EIO;
	}
	ret = readl_poll_timeout(npu->tcsr + TCSR_NPU_CPC_PWR_ON, val,
				 !(val & NPU_CPC_PWR_ON), 1000, 5000000);
	if (ret)
		dev_warn(npu->dev, "NOTIFY_PWR(off) 后 CPC 仍上电: %08x\n", val);
	return ret;
}

static void npu_notify_off_locked(struct npu_device *npu)
{
	struct {
		struct ipc_cmd_header h;
		u32 pwr_level;
		u32 notify_type;
	} pkt;

	npu_wr(npu, NPU_GPR0, npu_rd(npu, NPU_GPR0) &
	       ~(FW_CTRL_STATUS_PWR_NOTIFY_DONE | FW_CTRL_STATUS_PWR_NOTIFY_ERR));
	npu_rd(npu, NPU_GPR0);
	npu_cc_wr(npu, NPU_CC_NPU_CPC_RSC_CTRL, 3);
	pkt.h = (struct ipc_cmd_header) {
		.size = sizeof(pkt),
		.cmd_type = NPU_IPC_CMD_NOTIFY_PWR,
		.trans_id = ++npu->trans_id,
	};
	pkt.pwr_level = 0xffffffff;
	pkt.notify_type = NPU_POWER_PRE_NOTIFY;
	if (npu_ipc_write(npu, Q_CMD_HIGH, &pkt)) {
		dev_warn(npu->dev, "发送 NOTIFY_PWR(off) 失败\n");
		return;
	}
	npu_stop_fw_poll(npu);
}

static void npu_step_loopback(struct npu_device *npu)
{
	struct {
		struct ipc_cmd_header h;
		u32 param;
	} cmd_pkt;
	struct npu_cmd *cmd;
	int ret;

	if (npu->state != ST_RUNNING && (ret = npu_boot_firmware(npu))) {
		dev_err(npu->dev, "回环测试前启动固件失败: %d\n", ret);
		return;
	}
	cmd = npu_cmd_new(npu, NPU_IPC_CMD_LOOPBACK);
	if (!cmd)
		return;
	cmd_pkt.h = (struct ipc_cmd_header) {
		.size = sizeof(cmd_pkt),
		.cmd_type = NPU_IPC_CMD_LOOPBACK,
		.trans_id = cmd->trans_id,
	};
	cmd_pkt.param = 15;
	ret = npu_send(npu, Q_APPS_EXEC, &cmd_pkt);
	if (!ret)
		ret = npu_cmd_wait(npu, cmd, "回环测试");
	dev_info(npu->dev, "回环测试: ret=%d status=%d param=%u\n",
		 ret, cmd->status, cmd->net_hdl);
	npu_cmd_free(npu, cmd);
}

static void npu_step_off(struct npu_device *npu)
{
	if (npu->s2 && npu->s2->clients) {
		dev_warn(npu->dev, "仍有 %d 个客户端打开 /dev/msm_npu\n",
			 npu->s2->clients);
		return;
	}
	if (npu->state == ST_POWERED) {
		dev_warn(npu->dev, "已上电但未加载固件，保持上电\n");
		return;
	}
	if (npu->state == ST_RUNNING)
		npu_notify_off_locked(npu);
	if (npu->state >= ST_LOADED) {
		int ret = qcom_scm_pas_shutdown(NPU_PAS_ID);

		if (ret)
			dev_warn(npu->dev, "PAS 关闭失败: %d\n", ret);
	}
	if (npu->state >= ST_POWERED)
		npu_power_off(npu);
}

static ssize_t npu_dbg_write(struct file *file, const char __user *ubuf,
			     size_t len, loff_t *pos)
{
	struct npu_device *npu = ((struct seq_file *)file->private_data)->private;
	const char *name = file->f_path.dentry->d_name.name;

	mutex_lock(&npu->lock);
	if (!strcmp(name, "power"))
		npu_power_on(npu);
	else if (!strcmp(name, "fw_load"))
		npu_load_firmware(npu);
	else if (!strcmp(name, "boot"))
		npu_boot_firmware(npu);
	else if (!strcmp(name, "loopback"))
		npu_step_loopback(npu);
	else if (!strcmp(name, "off"))
		npu_step_off(npu);
	mutex_unlock(&npu->lock);
	return len;
}

static int npu_dbg_show(struct seq_file *seq, void *unused)
{
	struct npu_device *npu = seq->private;

	mutex_lock(&npu->lock);
	if (!strcmp(seq->file->f_path.dentry->d_name.name, "status"))
		seq_printf(seq, "state %s GPR0 %08x GPR1 %08x GPR13 %08x err %08x wdg %08x ipc_irqs %d rsc %d/%d\n",
			   npu_state_name[npu->state],
			   npu->state ? npu_rd(npu, NPU_GPR0) : 0,
			   npu->state ? npu_rd(npu, NPU_GPR1) : 0,
			   npu->state ? npu_rd(npu, NPU_GPR13) : 0,
			   npu->err_sts, npu->wdg_sts,
			   atomic_read(&npu->ipc_irqs),
			   atomic_read(&npu->rsc_down),
			   atomic_read(&npu->rsc_up));
	mutex_unlock(&npu->lock);
	return 0;
}

static int npu_dbg_open(struct inode *inode, struct file *file)
{
	return single_open(file, npu_dbg_show, inode->i_private);
}

static const struct file_operations npu_dbg_fops = {
	.owner = THIS_MODULE,
	.open = npu_dbg_open,
	.read = seq_read,
	.write = npu_dbg_write,
	.llseek = seq_lseek,
	.release = single_release,
};


static void __iomem *npu_map(struct npu_device *npu, const char *name,
			     phys_addr_t *phys)
{
	struct platform_device *pdev = to_platform_device(npu->dev);
	struct resource *res;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, name);
	if (!res)
		return IOMEM_ERR_PTR(-EINVAL);
	if (phys)
		*phys = res->start;
	return devm_ioremap(npu->dev, res->start, resource_size(res)) ?:
	       IOMEM_ERR_PTR(-ENOMEM);
}

static int npu_probe(struct platform_device *pdev)
{
	static const char *const dbg_files[] = {
		"power", "fw_load", "boot", "loopback", "off", "status",
	};
	struct device *dev = &pdev->dev;
	struct npu_device *npu;
	struct resource mem;
	int i, ret;

	npu = devm_kzalloc(dev, sizeof(*npu), GFP_KERNEL);
	if (!npu)
		return -ENOMEM;
	npu->dev = dev;
	mutex_init(&npu->lock);
	init_waitqueue_head(&npu->wq);
	npu->t_boot = ktime_get();

	npu->tcm = npu_map(npu, "tcm", &npu->tcm_phys);
	npu->core = npu_map(npu, "core", NULL);
	npu->cc = npu_map(npu, "cc", NULL);
	npu->apss = npu_map(npu, "apss_shared", NULL);
	npu->tcsr = npu_map(npu, "tcsr", NULL);
	if (IS_ERR(npu->tcm) || IS_ERR(npu->core) || IS_ERR(npu->cc) ||
	    IS_ERR(npu->apss) || IS_ERR(npu->tcsr))
		return dev_err_probe(dev, -EINVAL,
				     "缺少 NPU 寄存器区 tcm/core/cc/apss_shared/tcsr\n");

	for (i = 0; i < NPU_NUM_CLKS; i++) {
		npu->clk[i] = devm_clk_get(dev, npu_clks[i].name);
		if (IS_ERR(npu->clk[i]))
			return dev_err_probe(dev, PTR_ERR(npu->clk[i]),
					     "无法取得时钟 %s\n",
					     npu_clks[i].name);
		if (npu_clks[i].reset) {
			npu->rst[i] = devm_reset_control_get_optional_exclusive(dev,
										 npu_clks[i].name);
			if (IS_ERR(npu->rst[i]))
				return dev_err_probe(dev, PTR_ERR(npu->rst[i]),
						     "无法取得复位 %s\n",
						     npu_clks[i].name);
		}
	}
	npu->gcc_axi = devm_clk_get_optional(dev, "gcc_axi");
	npu->gcc_dma = devm_clk_get_optional(dev, "gcc_dma");
	if (IS_ERR(npu->gcc_axi) || IS_ERR(npu->gcc_dma))
		return dev_err_probe(dev, -EINVAL, "无法取得 GCC NPU 时钟\n");

	npu->pd_cx = dev_pm_domain_attach_by_name(dev, "cx");
	if (IS_ERR_OR_NULL(npu->pd_cx))
		return dev_err_probe(dev, npu->pd_cx ? PTR_ERR(npu->pd_cx) :
				     -ENODEV, "无法绑定 CX 电源域\n");
	npu->pd_gdsc = dev_pm_domain_attach_by_name(dev, "gdsc");
	if (IS_ERR_OR_NULL(npu->pd_gdsc)) {
		ret = npu->pd_gdsc ? PTR_ERR(npu->pd_gdsc) : -ENODEV;
		goto err_pd_cx;
	}
	npu->icc_ddr = devm_of_icc_get(dev, "npu-ddr");
	npu->icc_cfg = devm_of_icc_get(dev, "cpu-cfg");
	if (IS_ERR(npu->icc_ddr) || IS_ERR(npu->icc_cfg)) {
		ret = dev_err_probe(dev, -EPROBE_DEFER, "无法取得 NPU 互连路径\n");
		goto err_pd;
	}
	npu->qmp = qmp_get(dev);
	if (IS_ERR(npu->qmp)) {
		if (PTR_ERR(npu->qmp) == -EPROBE_DEFER) {
			ret = -EPROBE_DEFER;
			goto err_pd;
		}
		npu->qmp = NULL;
	}
	ret = of_reserved_mem_region_to_resource(dev->of_node, 0, &mem);
	if (ret) {
		dev_err(dev, "无法解析 memory-region: %d\n", ret);
		goto err_qmp;
	}
	npu->mem_phys = mem.start;
	npu->mem_size = resource_size(&mem);
	npu->mem = devm_ioremap_wc(dev, npu->mem_phys, npu->mem_size);
	if (!npu->mem) {
		ret = -ENOMEM;
		goto err_qmp;
	}
	npu->irq_ipc = platform_get_irq_byname(pdev, "ipc_irq");
	npu->irq_general = platform_get_irq_byname(pdev, "general_irq");
	npu->irq_err = platform_get_irq_byname(pdev, "error_irq");
	npu->irq_wdg = platform_get_irq_byname(pdev, "wdg_bite_irq");
	if (npu->irq_ipc < 0 || npu->irq_general < 0 ||
	    npu->irq_err < 0 || npu->irq_wdg < 0) {
		ret = -EINVAL;
		goto err_qmp;
	}
	ret = devm_request_irq(dev, npu->irq_ipc, npu_ipc_irq,
			       IRQF_NO_AUTOEN, "qcom-npu-ipc", npu);
	if (ret)
		goto err_qmp;
	ret = devm_request_threaded_irq(dev, npu->irq_general, NULL,
					npu_general_irq,
					IRQF_ONESHOT | IRQF_NO_AUTOEN,
					"qcom-npu-general", npu);
	if (ret)
		goto err_qmp;
	ret = devm_request_threaded_irq(dev, npu->irq_err, NULL, npu_err_irq,
					IRQF_ONESHOT | IRQF_NO_AUTOEN,
					"qcom-npu-error", npu);
	if (ret)
		goto err_qmp;
	ret = devm_request_threaded_irq(dev, npu->irq_wdg, NULL, npu_wdg_irq,
					IRQF_ONESHOT | IRQF_NO_AUTOEN,
					"qcom-npu-wdog", npu);
	if (ret)
		goto err_qmp;

	npu->dsp_sid_mapped = of_property_read_bool(dev->of_node,
						   "qcom,npu-dsp-sid-mapped");
	platform_set_drvdata(pdev, npu);

	npu->dbg = debugfs_create_dir("qcom-npu", NULL);
	for (i = 0; i < ARRAY_SIZE(dbg_files); i++)
		debugfs_create_file(dbg_files[i], 0600, npu->dbg, npu,
				    &npu_dbg_fops);
	ret = npu2_init(npu);
	if (ret)
		dev_warn(dev, "注册 /dev/msm_npu 失败: %d\n", ret);
	dev_info(dev, "NPU 已就绪，固件区物理地址 %pa，大小 0x%zx 字节\n",
		 &npu->mem_phys, npu->mem_size);
	return 0;

err_qmp:
	if (npu->qmp)
		qmp_put(npu->qmp);
err_pd:
	dev_pm_domain_detach(npu->pd_gdsc, false);
err_pd_cx:
	dev_pm_domain_detach(npu->pd_cx, false);
	return ret;
}

static void npu_remove(struct platform_device *pdev)
{
	struct npu_device *npu = platform_get_drvdata(pdev);

	npu2_exit(npu);
	debugfs_remove_recursive(npu->dbg);
	mutex_lock(&npu->lock);
	npu_step_off(npu);
	mutex_unlock(&npu->lock);
	if (npu->qmp)
		qmp_put(npu->qmp);
	dev_pm_domain_detach(npu->pd_gdsc, false);
	dev_pm_domain_detach(npu->pd_cx, false);
}

static const struct of_device_id npu_of_match[] = {
	{ .compatible = "qcom,sm8250-npu" },
	{ }
};
MODULE_DEVICE_TABLE(of, npu_of_match);

static struct platform_driver npu_driver = {
	.probe = npu_probe,
	.remove = npu_remove,
	.driver = {
		.name = "qcom-npu",
		.of_match_table = npu_of_match,
	},
};
module_platform_driver(npu_driver);

MODULE_DESCRIPTION("Qualcomm SM8250 NPU driver");
MODULE_IMPORT_NS("DMA_BUF");
MODULE_LICENSE("GPL");
