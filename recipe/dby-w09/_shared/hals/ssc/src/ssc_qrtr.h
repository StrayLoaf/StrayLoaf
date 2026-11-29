/*
 * QRTR 传输层：查找 SSC 服务并与它收发数据报。
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef SSC_QRTR_H
#define SSC_QRTR_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

struct ssc_qrtr;

int ssc_qrtr_open(struct ssc_qrtr **out);
int ssc_qrtr_lookup(struct ssc_qrtr *q, uint32_t service, uint32_t instance,
		    uint32_t *node, uint32_t *port, int timeout_ms);
int ssc_qrtr_send(struct ssc_qrtr *q, uint32_t node, uint32_t port,
		  const void *buf, size_t len);
ssize_t ssc_qrtr_recv(struct ssc_qrtr *q, uint32_t *node, uint32_t *port,
		      void *buf, size_t len, int timeout_ms);
void ssc_qrtr_close(struct ssc_qrtr *q);

#endif
