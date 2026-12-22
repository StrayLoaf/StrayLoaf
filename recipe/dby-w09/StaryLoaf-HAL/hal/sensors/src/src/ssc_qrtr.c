/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "ssc_qrtr.h"

#include <endian.h>
#include <errno.h>
#include <linux/qrtr.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

struct ssc_qrtr {
	int fd;
	uint32_t watch_service;
	uint32_t watch_instance;
};

static int64_t monotonic_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		abort();

	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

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
	int64_t deadline;
	ssize_t n;
	int ret;

	ret = qrtr_local_node(q, &local);
	if (ret)
		return ret;

	memset(&pkt, 0, sizeof(pkt));
	pkt.cmd = htole32(QRTR_TYPE_NEW_LOOKUP);
	pkt.server.service = htole32(service);
	pkt.server.instance = htole32(instance);

	memset(&dst, 0, sizeof(dst));
	dst.sq_family = AF_QIPCRTR;
	dst.sq_node = local;
	dst.sq_port = QRTR_PORT_CTRL;

	ret = send_datagram(q, &dst, &pkt, sizeof(pkt));
	if (ret)
		return ret;

	*node = 0;
	*port = 0;
	deadline = monotonic_ms() + timeout_ms;
	for (;;) {
		int64_t left = deadline - monotonic_ms();

		if (left <= 0)
			return -ETIMEDOUT;

		memset(&pkt, 0, sizeof(pkt));
		memset(&src, 0, sizeof(src));

		n = recv_datagram(q, &src, &pkt, sizeof(pkt), (int)left);
		if (n < 0)
			return (int)n;
		if (src.sq_port != QRTR_PORT_CTRL || (size_t)n != sizeof(pkt))
			continue;
		if (le32toh(pkt.cmd) != QRTR_TYPE_NEW_SERVER)
			continue;

		uint32_t svc = le32toh(pkt.server.service);
		uint32_t inst = le32toh(pkt.server.instance);
		uint32_t nid = le32toh(pkt.server.node);
		uint32_t prt = le32toh(pkt.server.port);

		if (nid == 0 && prt == 0) {
			if (*node == 0 && *port == 0)
				return -ENOENT;
			q->watch_service = service;
			q->watch_instance = instance;
			return 0;
		}

		if ((service == 0 || svc == service) &&
		    (instance == 0 || inst == instance) &&
		    *node == 0 && *port == 0) {
			*node = nid;
			*port = prt;
		}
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
	struct qrtr_ctrl_pkt pkt;
	int64_t deadline = monotonic_ms() + timeout_ms;
	ssize_t n;

	for (;;) {
		int64_t left = deadline - monotonic_ms();
		uint32_t cmd;

		if (left <= 0)
			return -ETIMEDOUT;

		memset(&src, 0, sizeof(src));
		n = recv_datagram(q, &src, buf, len, (int)left);
		if (n < 0)
			return n;

		if (src.sq_port != QRTR_PORT_CTRL) {
			if (node != NULL)
				*node = src.sq_node;
			if (port != NULL)
				*port = src.sq_port;
			return n;
		}

		if ((size_t)n != sizeof(pkt))
			continue;
		memcpy(&pkt, buf, sizeof(pkt));
		cmd = le32toh(pkt.cmd);
		if (cmd != QRTR_TYPE_NEW_SERVER && cmd != QRTR_TYPE_DEL_SERVER)
			continue;
		if (q->watch_service == 0 ||
		    le32toh(pkt.server.service) != q->watch_service)
			continue;
		if (q->watch_instance != 0 &&
		    le32toh(pkt.server.instance) != q->watch_instance)
			continue;

		return -ENOTCONN;
	}
}

void ssc_qrtr_close(struct ssc_qrtr *q)
{
	if (q == NULL)
		return;

	close(q->fd);
	free(q);
}
