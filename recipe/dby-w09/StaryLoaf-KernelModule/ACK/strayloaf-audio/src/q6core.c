// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2011-2017, The Linux Foundation. All rights reserved.
// Copyright (c) 2018, Linaro Limited

#include <linux/slab.h>
#include <linux/wait.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_platform.h>
#include <linux/jiffies.h>
#include <linux/sizes.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/soc/qcom/apr.h>
#include "q6core.h"
#include "q6dsp-errno.h"

#define ADSP_STATE_READY_TIMEOUT_MS    3000
#define Q6_READY_TIMEOUT_MS 100
#define Q6_TOPO_LOAD_TIMEOUT_MS 1000
#define AVCS_CMD_ADSP_EVENT_GET_STATE		0x0001290C
#define AVCS_CMDRSP_ADSP_EVENT_GET_STATE	0x0001290D
#define AVCS_GET_VERSIONS       0x00012905
#define AVCS_GET_VERSIONS_RSP   0x00012906
#define AVCS_CMD_GET_FWK_VERSION	0x001292c
#define AVCS_CMDRSP_GET_FWK_VERSION	0x001292d
#define AVCS_CMD_LOAD_TOPO_MODULES	0x0001296C

#define AVCS_CMD_REGISTER_TOPOLOGIES		0x00012923
#define AVCS_CMD_SHARED_MEM_MAP_REGIONS		0x00012924
#define AVCS_CMDRSP_SHARED_MEM_MAP_REGIONS	0x00012925
#define AVCS_CMD_SHARED_MEM_UNMAP_REGIONS	0x00012926
#define AVCS_CMD_DEREGISTER_TOPOLOGIES		0x0001292a

#define ADSP_MEMORY_MAP_SHMEM8_4K_POOL		3
#define AVCS_MODE_DEREGISTER_ALL_CUSTOM_TOPOLOGIES 2

#define Q6CORE_SMMU_SID_MASK	0xF

#define Q6CORE_FW_CUSTOM_TOPO \
	"qcom/sm8250/dby-w09/audio/core_custom_topologies.bin"

struct avcs_cmd_load_unload_topo_modules {
	struct apr_hdr hdr;
	u32 topology_id;
} __packed;

struct avcs_cmd_shared_mem_map_regions {
	struct apr_hdr hdr;
	u16 mem_pool_id;
	u16 num_regions;
	u32 property_flag;
} __packed;

struct avcs_shared_map_region_payload {
	u32 shm_addr_lsw;
	u32 shm_addr_msw;
	u32 mem_size_bytes;
} __packed;

struct avcs_cmd_shared_mem_unmap_regions {
	struct apr_hdr hdr;
	u32 mem_map_handle;
} __packed;

struct avcs_cmd_register_topologies {
	struct apr_hdr hdr;
	u32 payload_addr_lsw;
	u32 payload_addr_msw;
	u32 mem_map_handle;
	u32 payload_size;
} __packed;

struct avcs_cmd_deregister_topologies {
	struct apr_hdr hdr;
	u32 payload_addr_lsw;
	u32 payload_addr_msw;
	u32 mem_map_handle;
	u32 payload_size;
	u32 mode;
} __packed;

struct avcs_svc_info {
	uint32_t service_id;
	uint32_t version;
} __packed;

struct avcs_cmdrsp_get_version {
	uint32_t build_id;
	uint32_t num_services;
	struct avcs_svc_info svc_api_info[];
} __packed;

/* for ADSP2.8 and above */
struct avcs_svc_api_info {
	uint32_t service_id;
	uint32_t api_version;
	uint32_t api_branch_version;
} __packed;

struct avcs_cmdrsp_get_fwk_version {
	uint32_t build_major_version;
	uint32_t build_minor_version;
	uint32_t build_branch_version;
	uint32_t build_subbranch_version;
	uint32_t num_services;
	struct avcs_svc_api_info svc_api_info[];
} __packed;

struct q6core {
	struct apr_device *adev;
	wait_queue_head_t wait;
	uint32_t avcs_state;
	struct mutex lock;
	bool resp_received;
	uint32_t num_services;
	struct avcs_cmdrsp_get_fwk_version *fwk_version;
	struct avcs_cmdrsp_get_version *svc_version;
	bool fwk_version_supported;
	bool get_state_supported;
	bool get_version_supported;
	bool is_version_requested;
	bool topo_load_done;
	uint32_t topo_load_status;
	bool topo_rsp_done;
	uint32_t topo_rsp_status;
	uint32_t topo_map_handle;
};

static struct q6core *g_core;

static int q6core_callback(struct apr_device *adev, struct apr_resp_pkt *data)
{
	struct q6core *core = dev_get_drvdata(&adev->dev);
	struct aprv2_ibasic_rsp_result_t *result;
	struct apr_hdr *hdr = &data->hdr;

	result = data->payload;
	switch (hdr->opcode) {
	case APR_BASIC_RSP_RESULT:{
		result = data->payload;
		switch (result->opcode) {
		case AVCS_GET_VERSIONS:
			if (result->status == ADSP_EUNSUPPORTED)
				core->get_version_supported = false;
			core->resp_received = true;
			break;
		case AVCS_CMD_GET_FWK_VERSION:
			if (result->status == ADSP_EUNSUPPORTED)
				core->fwk_version_supported = false;
			core->resp_received = true;
			break;
		case AVCS_CMD_ADSP_EVENT_GET_STATE:
			if (result->status == ADSP_EUNSUPPORTED)
				core->get_state_supported = false;
			core->resp_received = true;
			break;
		case AVCS_CMD_LOAD_TOPO_MODULES:
			core->topo_load_status = result->status;
			core->topo_load_done = true;
			wake_up(&core->wait);
			break;
		case AVCS_CMD_DEREGISTER_TOPOLOGIES:
		case AVCS_CMD_SHARED_MEM_MAP_REGIONS:
		case AVCS_CMD_SHARED_MEM_UNMAP_REGIONS:
		case AVCS_CMD_REGISTER_TOPOLOGIES:
			core->topo_rsp_status = result->status;
			core->topo_rsp_done = true;
			wake_up(&core->wait);
			break;
		}
		break;
	}
	case AVCS_CMDRSP_GET_FWK_VERSION: {
		struct avcs_cmdrsp_get_fwk_version *fwk;

		fwk = data->payload;

		core->fwk_version = kmemdup(data->payload,
					    struct_size(fwk, svc_api_info,
							fwk->num_services),
					    GFP_ATOMIC);
		if (!core->fwk_version)
			return -ENOMEM;

		core->fwk_version_supported = true;
		core->resp_received = true;

		break;
	}
	case AVCS_GET_VERSIONS_RSP: {
		struct avcs_cmdrsp_get_version *v;

		v = data->payload;

		core->svc_version = kmemdup(data->payload,
					    struct_size(v, svc_api_info,
							v->num_services),
					    GFP_ATOMIC);
		if (!core->svc_version)
			return -ENOMEM;

		core->get_version_supported = true;
		core->resp_received = true;

		break;
	}
	case AVCS_CMDRSP_ADSP_EVENT_GET_STATE:
		core->get_state_supported = true;
		core->avcs_state = result->opcode;

		core->resp_received = true;
		break;
	case AVCS_CMDRSP_SHARED_MEM_MAP_REGIONS:
		if (data->payload_size < sizeof(uint32_t)) {
			dev_err(&adev->dev, "map response too short: %d\n",
				data->payload_size);
			return -EINVAL;
		}
		core->topo_map_handle = *(uint32_t *)data->payload;
		core->topo_rsp_done = true;
		wake_up(&core->wait);
		break;
	default:
		dev_err(&adev->dev, "Message id from adsp core svc: 0x%x\n",
			hdr->opcode);
		break;
	}

	if (core->resp_received)
		wake_up(&core->wait);

	return 0;
}

static int q6core_get_fwk_versions(struct q6core *core)
{
	struct apr_device *adev = core->adev;
	struct apr_pkt pkt;
	int rc;

	pkt.hdr.hdr_field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD,
				      APR_HDR_LEN(APR_HDR_SIZE), APR_PKT_VER);
	pkt.hdr.pkt_size = APR_HDR_SIZE;
	pkt.hdr.opcode = AVCS_CMD_GET_FWK_VERSION;

	rc = apr_send_pkt(adev, &pkt);
	if (rc < 0)
		return rc;

	rc = wait_event_timeout(core->wait, (core->resp_received),
				msecs_to_jiffies(Q6_READY_TIMEOUT_MS));
	if (rc > 0 && core->resp_received) {
		core->resp_received = false;

		if (!core->fwk_version_supported)
			return -ENOTSUPP;
		else
			return 0;
	}


	return rc;
}

static int q6core_get_svc_versions(struct q6core *core)
{
	struct apr_device *adev = core->adev;
	struct apr_pkt pkt;
	int rc;

	pkt.hdr.hdr_field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD,
				      APR_HDR_LEN(APR_HDR_SIZE), APR_PKT_VER);
	pkt.hdr.pkt_size = APR_HDR_SIZE;
	pkt.hdr.opcode = AVCS_GET_VERSIONS;

	rc = apr_send_pkt(adev, &pkt);
	if (rc < 0)
		return rc;

	rc = wait_event_timeout(core->wait, (core->resp_received),
				msecs_to_jiffies(Q6_READY_TIMEOUT_MS));
	if (rc > 0 && core->resp_received) {
		core->resp_received = false;
		return 0;
	}

	return rc;
}

static bool __q6core_is_adsp_ready(struct q6core *core)
{
	struct apr_device *adev = core->adev;
	struct apr_pkt pkt;
	int rc;

	core->get_state_supported = false;

	pkt.hdr.hdr_field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD,
				      APR_HDR_LEN(APR_HDR_SIZE), APR_PKT_VER);
	pkt.hdr.pkt_size = APR_HDR_SIZE;
	pkt.hdr.opcode = AVCS_CMD_ADSP_EVENT_GET_STATE;

	rc = apr_send_pkt(adev, &pkt);
	if (rc < 0)
		return false;

	rc = wait_event_timeout(core->wait, (core->resp_received),
				msecs_to_jiffies(Q6_READY_TIMEOUT_MS));
	if (rc > 0 && core->resp_received) {
		core->resp_received = false;

		if (core->avcs_state)
			return true;
	}

	/* assume that the adsp is up if we not support this command */
	if (!core->get_state_supported)
		return true;

	return false;
}

/**
 * q6core_get_svc_api_info() - Get version number of a service.
 *
 * @svc_id: service id of the service.
 * @ainfo: Valid struct pointer to fill svc api information.
 *
 * Return: zero on success and error code on failure or unsupported
 */
int q6core_get_svc_api_info(int svc_id, struct q6core_svc_api_info *ainfo)
{
	int i;
	int ret = -ENOTSUPP;

	if (!g_core || !ainfo)
		return 0;

	mutex_lock(&g_core->lock);
	if (!g_core->is_version_requested) {
		if (q6core_get_fwk_versions(g_core) == -ENOTSUPP)
			q6core_get_svc_versions(g_core);
		g_core->is_version_requested = true;
	}

	if (g_core->fwk_version_supported) {
		for (i = 0; i < g_core->fwk_version->num_services; i++) {
			struct avcs_svc_api_info *info;

			info = &g_core->fwk_version->svc_api_info[i];
			if (svc_id != info->service_id)
				continue;

			ainfo->api_version = info->api_version;
			ainfo->api_branch_version = info->api_branch_version;
			ret = 0;
			break;
		}
	} else if (g_core->get_version_supported) {
		for (i = 0; i < g_core->svc_version->num_services; i++) {
			struct avcs_svc_info *info;

			info = &g_core->svc_version->svc_api_info[i];
			if (svc_id != info->service_id)
				continue;

			ainfo->api_version = info->version;
			ainfo->api_branch_version = 0;
			ret = 0;
			break;
		}
	}

	mutex_unlock(&g_core->lock);

	return ret;
}
EXPORT_SYMBOL_GPL(q6core_get_svc_api_info);

int q6core_load_topo_modules(u32 topology_id)
{
	struct avcs_cmd_load_unload_topo_modules cmd = { };
	struct q6core *core = g_core;
	int ret;

	if (!core)
		return -ENODEV;

	cmd.hdr.hdr_field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD,
					  APR_HDR_LEN(APR_HDR_SIZE),
					  APR_PKT_VER);
	cmd.hdr.pkt_size = sizeof(cmd);
	cmd.hdr.opcode = AVCS_CMD_LOAD_TOPO_MODULES;
	cmd.topology_id = topology_id;

	mutex_lock(&core->lock);
	core->topo_load_done = false;
	core->topo_load_status = 0;

	ret = apr_send_pkt(core->adev, (struct apr_pkt *)&cmd);
	if (ret < 0) {
		mutex_unlock(&core->lock);
		return ret;
	}

	ret = wait_event_timeout(core->wait, core->topo_load_done,
				 msecs_to_jiffies(Q6_TOPO_LOAD_TIMEOUT_MS));
	if (!ret) {
		dev_err(&core->adev->dev, "load topology 0x%x timed out\n",
			topology_id);
		mutex_unlock(&core->lock);
		return -ETIMEDOUT;
	}

	ret = core->topo_load_status;
	mutex_unlock(&core->lock);

	if (ret) {
		dev_err(&core->adev->dev,
			"load topology 0x%x rejected, status %d\n",
			topology_id, ret);
		return -EIO;
	}

	dev_info(&core->adev->dev, "load topology 0x%x accepted\n",
		 topology_id);
	return 0;
}
EXPORT_SYMBOL_GPL(q6core_load_topo_modules);

static int q6core_check_custom_topo(const u8 *data, size_t size, u32 *count_out)
{
	size_t off = sizeof(u32);
	u32 count, i;

	if (size < sizeof(u32))
		return -EINVAL;

	memcpy(&count, data, sizeof(count));
	if (!count || count > (size - off) / (4 * sizeof(u32)))
		return -EINVAL;

	for (i = 0; i < count; i++) {
		u32 entry[4], num_modules;

		if (size - off < sizeof(entry))
			return -EINVAL;
		memcpy(entry, data + off, sizeof(entry));
		off += sizeof(entry);

		num_modules = entry[3];
		if (num_modules > (size - off) / (2 * sizeof(u32)))
			return -EINVAL;
		off += num_modules * 2 * sizeof(u32);
	}

	if (off != size)
		return -EINVAL;

	*count_out = count;
	return 0;
}

int q6core_smmu_sid(struct device *dev, u32 *sid)
{
	struct of_phandle_args spec;
	int ret;

	ret = of_parse_phandle_with_args(dev->of_node, "iommus",
					 "#iommu-cells", 0, &spec);
	if (ret)
		return ret;

	*sid = spec.args[0] & Q6CORE_SMMU_SID_MASK;
	of_node_put(spec.np);

	return 0;
}
EXPORT_SYMBOL_GPL(q6core_smmu_sid);

int q6core_register_custom_topologies(void)
{
	struct q6core *core = g_core;
	struct avcs_cmd_deregister_topologies dereg = { };
	struct avcs_cmd_shared_mem_map_regions *map;
	struct avcs_shared_map_region_payload *region;
	struct avcs_cmd_register_topologies reg = { };
	struct avcs_cmd_shared_mem_unmap_regions unmap = { };
	const struct firmware *fw;
	struct device *dev;
	dma_addr_t paddr;
	void *vaddr;
	size_t map_size, payload_size;
	u32 count, handle = 0, sid;
	int ret, send_ret, pkt_size;

	if (!core)
		return -ENODEV;

	dev = &core->adev->dev;

	if (!device_iommu_mapped(dev)) {
		dev_err(dev, "no IOMMU stream for CORE topologies\n");
		return -ENODEV;
	}

	ret = q6core_smmu_sid(dev, &sid);
	if (ret) {
		dev_err(dev, "CORE SMMU SID unavailable %d\n", ret);
		return ret;
	}

	ret = request_firmware(&fw, Q6CORE_FW_CUSTOM_TOPO, dev);
	if (ret) {
		dev_err(dev, "firmware %s unavailable %d\n",
			Q6CORE_FW_CUSTOM_TOPO, ret);
		return ret;
	}

	ret = q6core_check_custom_topo(fw->data, fw->size, &count);
	if (ret) {
		dev_err(dev, "topology table malformed, size %zu\n", fw->size);
		release_firmware(fw);
		return ret;
	}

	payload_size = fw->size;
	map_size = ALIGN(fw->size, SZ_4K);
	vaddr = dma_alloc_coherent(dev, map_size, &paddr, GFP_KERNEL);
	if (!vaddr) {
		dev_err(dev, "alloc topology table failed, size %zu\n",
			map_size);
		release_firmware(fw);
		return -ENOMEM;
	}
	memcpy(vaddr, fw->data, fw->size);
	release_firmware(fw);

	pkt_size = sizeof(*map) + sizeof(*region);
	map = kzalloc(pkt_size, GFP_KERNEL);
	if (!map) {
		ret = -ENOMEM;
		goto free_buf;
	}
	region = (void *)(map + 1);

	map->hdr.hdr_field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD,
					   APR_HDR_LEN(APR_HDR_SIZE),
					   APR_PKT_VER);
	map->hdr.pkt_size = pkt_size;
	map->hdr.opcode = AVCS_CMD_SHARED_MEM_MAP_REGIONS;
	map->mem_pool_id = ADSP_MEMORY_MAP_SHMEM8_4K_POOL;
	map->num_regions = 1;
	map->property_flag = 0;
	region->shm_addr_lsw = lower_32_bits(paddr);
	region->shm_addr_msw = sid;
	region->mem_size_bytes = map_size;

	mutex_lock(&core->lock);

	dereg.hdr.hdr_field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD,
					    APR_HDR_LEN(APR_HDR_SIZE),
					    APR_PKT_VER);
	dereg.hdr.pkt_size = sizeof(dereg);
	dereg.hdr.opcode = AVCS_CMD_DEREGISTER_TOPOLOGIES;
	dereg.mode = AVCS_MODE_DEREGISTER_ALL_CUSTOM_TOPOLOGIES;

	core->topo_rsp_done = false;
	core->topo_rsp_status = 0;

	ret = apr_send_pkt(core->adev, (struct apr_pkt *)&dereg);
	if (ret < 0) {
		dev_err(dev, "CORE deregister send failed %d\n", ret);
		ret = -EIO;
		goto unlock;
	}

	ret = wait_event_timeout(core->wait, core->topo_rsp_done,
				 msecs_to_jiffies(Q6_TOPO_LOAD_TIMEOUT_MS));
	if (!ret) {
		dev_warn(dev, "CORE deregister timed out\n");
	} else {
		dev_info(dev, "CORE deregistered topologies, status %u\n",
			 core->topo_rsp_status);
	}

	core->topo_rsp_done = false;
	core->topo_rsp_status = 0;
	core->topo_map_handle = 0;

	ret = apr_send_pkt(core->adev, (struct apr_pkt *)map);
	if (ret < 0) {
		dev_err(dev, "CORE map send failed %d\n", ret);
		ret = -EIO;
		goto unlock;
	}

	ret = wait_event_timeout(core->wait, core->topo_rsp_done,
				 msecs_to_jiffies(Q6_TOPO_LOAD_TIMEOUT_MS));
	if (!ret) {
		dev_err(dev, "CORE map timed out, paddr %pad size %zu\n",
			&paddr, map_size);
		ret = -ETIMEDOUT;
		goto unlock;
	}

	handle = core->topo_map_handle;
	if (!handle) {
		dev_err(dev, "CORE map rejected, status %u\n",
			core->topo_rsp_status);
		ret = -EIO;
		goto unlock;
	}

	dev_info(dev, "CORE topology table mapped size=%zu handle=0x%x\n",
		 map_size, handle);

	reg.hdr.hdr_field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD,
					  APR_HDR_LEN(APR_HDR_SIZE),
					  APR_PKT_VER);
	reg.hdr.pkt_size = sizeof(reg);
	reg.hdr.opcode = AVCS_CMD_REGISTER_TOPOLOGIES;
	reg.payload_addr_lsw = lower_32_bits(paddr);
	reg.payload_addr_msw = sid;
	reg.mem_map_handle = handle;
	reg.payload_size = payload_size;

	core->topo_rsp_done = false;
	core->topo_rsp_status = 0;

	ret = apr_send_pkt(core->adev, (struct apr_pkt *)&reg);
	if (ret < 0) {
		dev_err(dev, "CORE register send failed %d\n", ret);
		ret = -EIO;
		goto unmap;
	}

	ret = wait_event_timeout(core->wait, core->topo_rsp_done,
				 msecs_to_jiffies(Q6_TOPO_LOAD_TIMEOUT_MS));
	if (!ret) {
		dev_err(dev, "CORE register timed out\n");
		ret = -ETIMEDOUT;
		goto unmap;
	}

	if (core->topo_rsp_status) {
		dev_err(dev, "CORE register rejected, status %u\n",
			core->topo_rsp_status);
		ret = -EIO;
		goto unmap;
	}

	dev_info(dev, "CORE registered %u topologies, %zu bytes\n",
		 count, payload_size);
	ret = 0;

unmap:
	unmap.hdr.hdr_field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD,
					    APR_HDR_LEN(APR_HDR_SIZE),
					    APR_PKT_VER);
	unmap.hdr.pkt_size = sizeof(unmap);
	unmap.hdr.opcode = AVCS_CMD_SHARED_MEM_UNMAP_REGIONS;
	unmap.mem_map_handle = handle;

	core->topo_rsp_done = false;
	core->topo_rsp_status = 0;

	send_ret = apr_send_pkt(core->adev, (struct apr_pkt *)&unmap);
	if (send_ret < 0) {
		dev_err(dev, "CORE unmap send failed\n");
		if (!ret)
			ret = -EIO;
		goto unlock;
	}

	if (!wait_event_timeout(core->wait, core->topo_rsp_done,
				msecs_to_jiffies(Q6_TOPO_LOAD_TIMEOUT_MS))) {
		dev_err(dev, "CORE unmap timed out\n");
		if (!ret)
			ret = -ETIMEDOUT;
		goto unlock;
	}

	if (core->topo_rsp_status) {
		dev_err(dev, "CORE unmap rejected, status %u\n",
			core->topo_rsp_status);
		if (!ret)
			ret = -EIO;
	}

unlock:
	mutex_unlock(&core->lock);
	kfree(map);
free_buf:
	dma_free_coherent(dev, map_size, vaddr, paddr);
	return ret;
}
EXPORT_SYMBOL_GPL(q6core_register_custom_topologies);

/**
 * q6core_is_adsp_ready() - Get status of adsp
 *
 * Return: Will be an true if adsp is ready and false if not.
 */
bool q6core_is_adsp_ready(void)
{
	unsigned long  timeout;
	bool ret = false;

	if (!g_core)
		return false;

	mutex_lock(&g_core->lock);
	timeout = jiffies + msecs_to_jiffies(ADSP_STATE_READY_TIMEOUT_MS);
	for (;;) {
		if (__q6core_is_adsp_ready(g_core)) {
			ret = true;
			break;
		}

		if (!time_after(timeout, jiffies)) {
			ret = false;
			break;
		}
	}

	mutex_unlock(&g_core->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(q6core_is_adsp_ready);

static int q6core_probe(struct apr_device *adev)
{
	struct device *dev = &adev->dev;

	g_core = kzalloc(sizeof(*g_core), GFP_KERNEL);
	if (!g_core)
		return -ENOMEM;

	dev_set_drvdata(dev, g_core);

	mutex_init(&g_core->lock);
	g_core->adev = adev;
	init_waitqueue_head(&g_core->wait);
	return 0;
}

static void q6core_exit(struct apr_device *adev)
{
	struct q6core *core = dev_get_drvdata(&adev->dev);

	if (core->fwk_version_supported)
		kfree(core->fwk_version);
	if (core->get_version_supported)
		kfree(core->svc_version);

	g_core = NULL;
	kfree(core);
}

#ifdef CONFIG_OF
static const struct of_device_id q6core_device_id[]  = {
	{ .compatible = "qcom,q6core" },
	{},
};
MODULE_DEVICE_TABLE(of, q6core_device_id);
#endif

static struct apr_driver qcom_q6core_driver = {
	.probe = q6core_probe,
	.remove = q6core_exit,
	.callback = q6core_callback,
	.driver = {
		.name = "qcom-q6core",
		.of_match_table = of_match_ptr(q6core_device_id),
	},
};

module_apr_driver(qcom_q6core_driver);
MODULE_DESCRIPTION("q6 core");
MODULE_LICENSE("GPL v2");
