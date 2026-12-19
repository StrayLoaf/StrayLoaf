/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * /dev/qseecom 的最小客户端。
 *
 * 只封装 0014 与 0016 补丁定义的九个 ioctl，不含任何 TA 协议：请求与应答都
 * 是字节流，由调用者自己组织。ioctl 结构体来自内核 UAPI 头，避免在本仓库里
 * 复制一份定义之后与驱动脱节。
 *
 * 返回值统一为 0 或 -errno。SEND 返回 0 表示 TA 已经给出应答（TA 自己的错误码
 * 在应答首字里，仍应解析），只有 SCM 层失败才返回负数。
 */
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

/* SEND 的调试字段，取值来自 SCM 应答，正常成功时为 0 */
struct qseecom_result {
	uint32_t result;
	uint64_t resp_type;
	uint64_t data;
};

int qseecom_open(struct qseecom *q, const char *path);
void qseecom_close(struct qseecom *q);

/* 按名字取 app id。名字最长 63 字节（QSEECOM_APP_NAME_MAX 含结尾 NUL）。 */
int qseecom_lookup(struct qseecom *q, const char *name, uint32_t *app_id);

/* 把 req 交给 TA，把应答写进 rsp。rsp_len 是缓冲区容量。 */
int qseecom_send(struct qseecom *q, uint32_t app_id, const void *req,
		 uint32_t req_len, void *rsp, uint32_t rsp_len,
		 struct qseecom_result *result);

int qseecom_listener_register(struct qseecom *q, uint32_t id, uint32_t sb_size);
int qseecom_listener_deregister(struct qseecom *q, uint32_t id);

/*
 * 等 TZ 把请求写进该监听者的共享缓冲区，最多拷 buf_len 字节。
 * out_len 返回实际拷贝的字节数，也是响应方应处理的数据长度。
 */
int qseecom_listener_recv(struct qseecom *q, uint32_t id, void *buf,
			  uint32_t buf_len, uint32_t *out_len);

/* 交回应答，status 取 QSEECOM_LISTENER_STATUS_SUCCESS / FAILURE。 */
int qseecom_listener_respond(struct qseecom *q, uint32_t id, const void *buf,
			     uint32_t len, uint32_t status);

/*
 * 读取 TZ 侧 qsee_log 缓冲（原样字节，含 8 字节写指针头）。
 * copied 返回实际字节数，total 返回缓冲总容量。
 */
int qseecom_tzlog(struct qseecom *q, void *buf, uint32_t buf_len,
		  uint32_t *copied, uint32_t *total);

/* 读取 TZBSP 诊断区（地址由内核驱动决定，大小一般是 0x3000）。 */
int qseecom_tzdiag(struct qseecom *q, void *buf, uint32_t buf_len,
		   uint32_t *copied, uint32_t *total);

/*
 * 让 HLOS 持有 PRNG 的 AHB 时钟（op 取 QSEECOM_PRNG_CLK_*），并把驱动侧的
 * 时钟与寄存器状态写进 info。TZ 的 CE1 随机数在使能同一颗时钟时失败，
 * 这个调用用来判定失败是否与 HLOS 的持有状态有关。
 */
int qseecom_prng_clk(struct qseecom *q, uint32_t op,
		     struct qseecm_prng_clk *info);

#ifdef __cplusplus
}
#endif

#endif
