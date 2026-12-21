// SPDX-License-Identifier: GPL-3.0-or-later

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define MSM_NPU_IOCTL_MAGIC 'n'
#define PROP_PARAM_MAX_SIZE 8

struct msm_npu_get_info_ioctl {
	uint32_t firmware_version;
	uint32_t flags;
};

struct msm_npu_property {
	uint32_t prop_id;
	uint32_t num_of_params;
	uint32_t network_hdl;
	uint32_t prop_param[PROP_PARAM_MAX_SIZE];
};

struct msm_npu_map_buf_ioctl {
	int32_t buf_ion_hdl;
	uint32_t size;
	uint64_t npu_phys_addr;
};

struct msm_npu_unmap_buf_ioctl {
	int32_t buf_ion_hdl;
	uint64_t npu_phys_addr;
};

struct dma_heap_allocation_data {
	uint64_t len;
	uint32_t fd;
	uint32_t fd_flags;
	uint64_t heap_flags;
};

#define MSM_NPU_GET_INFO \
	_IOWR(MSM_NPU_IOCTL_MAGIC, 1, struct msm_npu_get_info_ioctl)
#define MSM_NPU_MAP_BUF \
	_IOWR(MSM_NPU_IOCTL_MAGIC, 2, struct msm_npu_map_buf_ioctl)
#define MSM_NPU_UNMAP_BUF \
	_IOWR(MSM_NPU_IOCTL_MAGIC, 3, struct msm_npu_unmap_buf_ioctl)
#define MSM_NPU_GET_PROP \
	_IOW(MSM_NPU_IOCTL_MAGIC, 11, struct msm_npu_property)

#define DMA_HEAP_IOC_MAGIC 'H'
#define DMA_HEAP_IOCTL_ALLOC \
	_IOWR(DMA_HEAP_IOC_MAGIC, 0, struct dma_heap_allocation_data)

#define MSM_NPU_PROP_ID_FW_STATE 0x100
#define MSM_NPU_PROP_ID_PERF_MODE 0x101
#define MSM_NPU_PROP_ID_PERF_MODE_MAX 0x102
#define MSM_NPU_PROP_ID_DRV_VERSION 0x103
#define MSM_NPU_PROP_ID_HARDWARE_VERSION 0x104
#define MSM_NPU_PROP_ID_IPC_QUEUE_INFO 0x105
#define MSM_NPU_PROP_ID_DRV_FEATURE 0x106
#define MSM_NPU_PROP_ID_DCVS_MODE 0x1000
#define MSM_NPU_PROP_ID_DCVS_MODE_MAX 0x1001
#define MSM_NPU_PROP_ID_FW_GETCAPS 0x1005

#define NUM_IPC_QUEUES 6

static void usage(const char *program)
{
	fprintf(stderr, "用法: %s [--device 节点]\n", program);
}

static int get_prop(int fd, struct msm_npu_property *prop)
{
	if (ioctl(fd, MSM_NPU_GET_PROP, prop) < 0)
		return -1;
	return 0;
}

static int probe_map_buf(int fd)
{
	struct dma_heap_allocation_data alloc = {
		.len = 4096,
		.fd_flags = O_RDWR | O_CLOEXEC,
	};
	struct msm_npu_map_buf_ioctl map = {};
	struct msm_npu_unmap_buf_ioctl unmap = {};
	int heap_fd;

	heap_fd = open("/dev/dma_heap/system", O_RDWR | O_CLOEXEC);
	if (heap_fd < 0) {
		fprintf(stderr, "打开 /dev/dma_heap/system 失败: %s\n",
			strerror(errno));
		return -1;
	}
	if (ioctl(heap_fd, DMA_HEAP_IOCTL_ALLOC, &alloc) < 0) {
		fprintf(stderr, "分配 dma-buf 失败: %s\n", strerror(errno));
		close(heap_fd);
		return -1;
	}
	close(heap_fd);

	map.buf_ion_hdl = alloc.fd;
	map.size = alloc.len;
	if (ioctl(fd, MSM_NPU_MAP_BUF, &map) < 0) {
		fprintf(stderr, "MAP_BUF 失败: %s\n", strerror(errno));
		close(alloc.fd);
		return -1;
	}
	printf("MAP_BUF: fd=%d size=%llu -> npu_phys_addr=0x%llx\n",
	       alloc.fd, (unsigned long long)alloc.len,
	       (unsigned long long)map.npu_phys_addr);

	unmap.buf_ion_hdl = alloc.fd;
	unmap.npu_phys_addr = map.npu_phys_addr;
	if (ioctl(fd, MSM_NPU_UNMAP_BUF, &unmap) < 0) {
		fprintf(stderr, "UNMAP_BUF 失败: %s\n", strerror(errno));
		close(alloc.fd);
		return -1;
	}
	printf("UNMAP_BUF: 成功\n");
	close(alloc.fd);
	return 0;
}

int main(int argc, char **argv)
{
	const char *device = "/dev/msm_npu";
	struct msm_npu_get_info_ioctl info = {};
	struct msm_npu_property prop = {};
	unsigned int i;
	int fd, ok = 0;

	for (i = 1; i < (unsigned int)argc; i++) {
		if (strcmp(argv[i], "--device") == 0 && i + 1 < (unsigned int)argc) {
			device = argv[++i];
		} else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
			usage(argv[0]);
			return 0;
		} else {
			usage(argv[0]);
			return 2;
		}
	}

	fd = open(device, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "打开 %s 失败: %s\n", device, strerror(errno));
		return 1;
	}
	printf("设备 %s 已打开\n", device);

	info.firmware_version = 0;
	info.flags = 0;
	if (ioctl(fd, MSM_NPU_GET_INFO, &info) < 0) {
		fprintf(stderr, "GET_INFO 失败: %s\n", strerror(errno));
		goto out;
	}
	printf("GET_INFO: firmware_version=0x%08x flags=%u\n",
	       info.firmware_version, info.flags);

	memset(&prop, 0, sizeof(prop));
	prop.prop_id = MSM_NPU_PROP_ID_HARDWARE_VERSION;
	prop.num_of_params = 1;
	if (get_prop(fd, &prop) < 0) {
		fprintf(stderr, "GET_PROP(HARDWARE_VERSION) 失败: %s\n", strerror(errno));
		goto out;
	}
	printf("HARDWARE_VERSION: 0x%08x\n", prop.prop_param[0]);

	memset(&prop, 0, sizeof(prop));
	prop.prop_id = MSM_NPU_PROP_ID_FW_STATE;
	prop.num_of_params = 1;
	if (get_prop(fd, &prop) < 0) {
		fprintf(stderr, "GET_PROP(FW_STATE) 失败: %s\n", strerror(errno));
		goto out;
	}
	printf("FW_STATE: %u\n", prop.prop_param[0]);

	memset(&prop, 0, sizeof(prop));
	prop.prop_id = MSM_NPU_PROP_ID_PERF_MODE_MAX;
	prop.num_of_params = 1;
	if (get_prop(fd, &prop) < 0) {
		fprintf(stderr, "GET_PROP(PERF_MODE_MAX) 失败: %s\n", strerror(errno));
		goto out;
	}
	printf("PERF_MODE_MAX: %u\n", prop.prop_param[0]);

	memset(&prop, 0, sizeof(prop));
	prop.prop_id = MSM_NPU_PROP_ID_DRV_FEATURE;
	prop.num_of_params = 1;
	if (get_prop(fd, &prop) < 0) {
		fprintf(stderr, "GET_PROP(DRV_FEATURE) 失败: %s\n", strerror(errno));
		goto out;
	}
	printf("DRV_FEATURE: 0x%08x\n", prop.prop_param[0]);

	for (i = 0; i < NUM_IPC_QUEUES; i++) {
		memset(&prop, 0, sizeof(prop));
		prop.prop_id = MSM_NPU_PROP_ID_IPC_QUEUE_INFO;
		prop.num_of_params = 1;
		prop.prop_param[0] = i;
		if (get_prop(fd, &prop) < 0) {
			fprintf(stderr, "GET_PROP(IPC_QUEUE_INFO %u) 失败: %s\n",
				i, strerror(errno));
			goto out;
		}
		printf("IPC_QUEUE[%u]: %u 字节\n", i, prop.prop_param[1]);
	}

	{
		static const uint32_t fw_props[] = {
			MSM_NPU_PROP_ID_DCVS_MODE,
			MSM_NPU_PROP_ID_DCVS_MODE_MAX,
			MSM_NPU_PROP_ID_FW_GETCAPS,
		};
		unsigned int n;

		for (n = 0; n < sizeof(fw_props) / sizeof(fw_props[0]); n++) {
			memset(&prop, 0, sizeof(prop));
			prop.prop_id = fw_props[n];
			prop.num_of_params = PROP_PARAM_MAX_SIZE;
			if (get_prop(fd, &prop) < 0) {
				fprintf(stderr, "GET_PROP(0x%x) 失败: %s\n",
					fw_props[n], strerror(errno));
				ok = 0;
				continue;
			}
			printf("FW_PROP[0x%x]: params=%u", fw_props[n],
			       prop.num_of_params);
			for (unsigned int j = 0; j < prop.num_of_params &&
					     j < PROP_PARAM_MAX_SIZE; j++)
				printf(" 0x%08x", prop.prop_param[j]);
			printf("\n");
			ok++;
		}
		if (ok < (int)(sizeof(fw_props) / sizeof(fw_props[0]))) {
			fprintf(stderr, "固件属性查询失败\n");
			ok = 0;
		} else if (probe_map_buf(fd) == 0) {
			ok = 1;
		} else {
			ok = 0;
		}
	}

out:
	close(fd);
	return ok ? 0 : 1;
}
