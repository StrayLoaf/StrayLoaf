// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * npu-probe：验证 /dev/msm_npu（独立 NPU，PAS id 23）的基础通路。
 *
 * 打开设备会让驱动上电、加载 npu.mdt 并等待固件主线程就绪。程序随后通过
 * 原厂 ioctl ABI 读取驱动属性（硬件版本、FW 状态、功耗档位、驱动能力与
 * IPC 队列大小），再向固件查询 FW_VERSION 与 FW_GETCAPS，确认 TCM HFI
 * 队列与中断应答链路都已工作。
 *
 * 结构体与命令字对应驱动补丁里的 include/uapi/linux/msm_npu.h；工具独立
 * 定义一份，免得编译时依赖内核源码树。
 *
 * 退出码 0 表示设备打开、驱动属性与固件属性查询全部成功；1 表示其中一步
 * 失败；2 表示命令行参数有误。
 *
 * 构建：
 *   aarch64-linux-gnu-gcc -O2 -Wall -Wextra -static tools/device/npu-probe.c \
 *     -o npu-probe
 *
 * 用法：
 *   npu-probe
 *   npu-probe --device /dev/msm_npu
 */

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

#define MSM_NPU_GET_INFO \
	_IOWR(MSM_NPU_IOCTL_MAGIC, 1, struct msm_npu_get_info_ioctl)
#define MSM_NPU_GET_PROP \
	_IOW(MSM_NPU_IOCTL_MAGIC, 11, struct msm_npu_property)

#define MSM_NPU_PROP_ID_FW_STATE 0x100
#define MSM_NPU_PROP_ID_PERF_MODE 0x101
#define MSM_NPU_PROP_ID_PERF_MODE_MAX 0x102
#define MSM_NPU_PROP_ID_DRV_VERSION 0x103
#define MSM_NPU_PROP_ID_HARDWARE_VERSION 0x104
#define MSM_NPU_PROP_ID_IPC_QUEUE_INFO 0x105
#define MSM_NPU_PROP_ID_DRV_FEATURE 0x106
#define MSM_NPU_PROP_ID_FW_VERSION 0x1004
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

	/* GET_INFO 确认驱动版本与功耗档位表 */
	info.firmware_version = 0;
	info.flags = 0;
	if (ioctl(fd, MSM_NPU_GET_INFO, &info) < 0) {
		fprintf(stderr, "GET_INFO 失败: %s\n", strerror(errno));
		goto out;
	}
	printf("GET_INFO: firmware_version=0x%08x flags=%u\n",
	       info.firmware_version, info.flags);

	/* 驱动本地属性 */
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

	/* 固件属性经过 TCM HFI 队列与 IPC 中断往返 */
	for (i = 0x1000; i <= MSM_NPU_PROP_ID_FW_GETCAPS; i++) {
		memset(&prop, 0, sizeof(prop));
		prop.prop_id = i;
		prop.num_of_params = PROP_PARAM_MAX_SIZE;
		if (get_prop(fd, &prop) < 0) {
			fprintf(stderr, "GET_PROP(0x%x) 失败: %s\n",
				i, strerror(errno));
			continue;
		}
		printf("FW_PROP[0x%x]: params=%u", i, prop.num_of_params);
		for (unsigned int j = 0; j < prop.num_of_params &&
			 	     j < PROP_PARAM_MAX_SIZE; j++)
			printf(" 0x%08x", prop.prop_param[j]);
		printf("\n");
		if (i == MSM_NPU_PROP_ID_FW_VERSION ||
		    i == MSM_NPU_PROP_ID_FW_GETCAPS)
			ok++;
	}
	if (ok < 2) {
		fprintf(stderr, "固件属性查询失败\n");
		ok = 0;
	} else {
		ok = 1;
	}

out:
	close(fd);
	return ok ? 0 : 1;
}
