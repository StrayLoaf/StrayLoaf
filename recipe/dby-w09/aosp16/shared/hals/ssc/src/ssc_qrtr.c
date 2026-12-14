/*
 * QRTR 传输层。
 *
 * 服务发现经 QRTR 控制端口：向本节点的 QRTR_PORT_CTRL 发 NEW_LOOKUP，
 * 名字服务用 NEW_SERVER 回答服务所在的节点与端口。查找结果只对本次
 * 连接有效，SSC 重启后端口会变，调用方需要重做查找。
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "ssc_qrtr.h"

#include <errno.h>
#include <linux/qrtr.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

struct ssc_qrtr {
	int fd;
};

int ssc_qrtr_open(struct ssc_qrtr **out)
{
	struct ssc_qrtr *q;

	q = calloc(1, sizeof(*q));
	if (q == NULL)
		return -ENOMEM;

	q->fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (q->fd < 0) {
		int ret = -errno;

		free(q);
		return ret;
	}

	*out = q;
	return 0;
}

static int qrtr_local_node(struct ssc_qrtr *q, uint32_t *node)
{
	struct sockaddr_qrtr addr;
	socklen_t len = sizeof(addr);

	if (getsockname(q->fd, (struct sockaddr *)&addr, &len) < 0)
		return -errno;

	*node = addr.sq_node;
	return 0;
}

/*
 * 发一条数据报。SOCK_DGRAM 不会部分投递，返回短计数说明内核一侧的发送
 * 缓冲已满或报文超出上限，此时后续字节已经丢失，按 -EMSGSIZE 处理。
 * EINTR 由这里重试，其余错误取 errno 的负值交给调用方。
 */
static int send_datagram(struct ssc_qrtr *q, const struct sockaddr_qrtr *dst,
			 const void *buf, size_t len)
{
	ssize_t n;

	do {
		n = sendto(q->fd, buf, len, 0, (const struct sockaddr *)dst,
			   sizeof(*dst));
	} while (n < 0 && errno == EINTR);

	if (n < 0)
		return -errno;
	if ((size_t)n != len)
		return -EMSGSIZE;

	return 0;
}

/*
 * 收一条数据报。内核的 qrtr_recvmsg() 在数据报超出缓冲时只拷贝 len 字节并把
 * 真实长度丢弃，短读只能从 msg_flags 的 MSG_TRUNC 看出；报文尾部已被截断，
 * 解码只会得到错误的字段，因此按 -EMSGSIZE 返回。
 * poll 与 recvmsg 的 EINTR 在这里重试，总体期限由调用方的 deadline 控制。
 */
static ssize_t recv_datagram(struct ssc_qrtr *q, struct sockaddr_qrtr *src,
			     void *buf, size_t len, int timeout_ms)
{
	struct pollfd pfd = { .fd = q->fd, .events = POLLIN };
	struct iovec iov = { .iov_base = buf, .iov_len = len };
	struct msghdr msg;
	ssize_t n;
	int ret;

	for (;;) {
		ret = poll(&pfd, 1, timeout_ms);
		if (ret >= 0)
			break;
		if (errno != EINTR)
			return -errno;
	}

	if (ret == 0)
		return -ETIMEDOUT;

	for (;;) {
		memset(&msg, 0, sizeof(msg));
		msg.msg_name = src;
		msg.msg_namelen = sizeof(*src);
		msg.msg_iov = &iov;
		msg.msg_iovlen = 1;

		n = recvmsg(q->fd, &msg, 0);
		if (n >= 0)
			break;
		if (errno != EINTR)
			return -errno;
	}

	if (msg.msg_flags & MSG_TRUNC)
		return -EMSGSIZE;
	/* 空数据报在 QRTR 上没有含义，按协议错误处理 */
	if (n == 0)
		return -EPROTO;

	return n;
}

int ssc_qrtr_lookup(struct ssc_qrtr *q, uint32_t service, uint32_t instance,
		    uint32_t *node, uint32_t *port, int timeout_ms)
{
	struct qrtr_ctrl_pkt pkt;
	struct sockaddr_qrtr src, dst;
	uint32_t local;
	ssize_t n;
	int ret;

	ret = qrtr_local_node(q, &local);
	if (ret)
		return ret;

	memset(&pkt, 0, sizeof(pkt));
	pkt.cmd = QRTR_TYPE_NEW_LOOKUP;
	pkt.server.service = service;
	pkt.server.instance = instance;

	memset(&dst, 0, sizeof(dst));
	dst.sq_family = AF_QIPCRTR;
	dst.sq_node = local;
	dst.sq_port = QRTR_PORT_CTRL;

	ret = send_datagram(q, &dst, &pkt, sizeof(pkt));
	if (ret)
		return ret;

	for (;;) {
		/*
		 * 名字服务可能返回一条比 qrtr_ctrl_pkt 短的报文，结构体先清零，
		 * 避免上一轮的字段残留到本次应答。
		 */
		memset(&pkt, 0, sizeof(pkt));
		memset(&src, 0, sizeof(src));

		n = recv_datagram(q, &src, &pkt, sizeof(pkt), timeout_ms);
		if (n < 0)
			return (int)n;
		if ((size_t)n < sizeof(pkt.cmd))
			continue;
		if (pkt.cmd != QRTR_TYPE_NEW_SERVER)
			continue;
		if (pkt.server.service != service)
			continue;
		if (pkt.server.node == 0 && pkt.server.port == 0) {
			/* 名字服务用零地址表示服务缺席 */
			return -ENOENT;
		}

		*node = pkt.server.node;
		*port = pkt.server.port;
		return 0;
	}
}

int ssc_qrtr_send(struct ssc_qrtr *q, uint32_t node, uint32_t port,
		  const void *buf, size_t len)
{
	struct sockaddr_qrtr dst;

	memset(&dst, 0, sizeof(dst));
	dst.sq_family = AF_QIPCRTR;
	dst.sq_node = node;
	dst.sq_port = port;

	return send_datagram(q, &dst, buf, len);
}

ssize_t ssc_qrtr_recv(struct ssc_qrtr *q, uint32_t *node, uint32_t *port,
		      void *buf, size_t len, int timeout_ms)
{
	struct sockaddr_qrtr src;
	ssize_t n;

	n = recv_datagram(q, &src, buf, len, timeout_ms);
	if (n < 0)
		return n;

	if (node != NULL)
		*node = src.sq_node;
	if (port != NULL)
		*port = src.sq_port;

	return n;
}

void ssc_qrtr_close(struct ssc_qrtr *q)
{
	if (q == NULL)
		return;

	close(q->fd);
	free(q);
}
