/*
 * SSC 的 QMI 封装。
 *
 * SSC 把 QMI 只当作传输：一个控制消息承载 protobuf 请求，两条指示
 * 承载 protobuf 应答与测量值。控制消息的 TLV 布局与 libqmi 的
 * qmi-service-ssc.json 一致，data 是带内层长度的数组 TLV。
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef SSC_QMI_H
#define SSC_QMI_H

#include <stddef.h>
#include <stdint.h>

#define SSC_QMI_FLAG_REQUEST	0x00
#define SSC_QMI_FLAG_RESPONSE	0x02
#define SSC_QMI_FLAG_INDICATION	0x04

#define SSC_QMI_MSG_CONTROL	0x0020
#define SSC_QMI_MSG_REPORT_SMALL	0x0021
#define SSC_QMI_MSG_REPORT_LARGE	0x0022

#define SSC_QMI_TLV_REQUEST_DATA	0x01
#define SSC_QMI_TLV_REQUEST_REPORT_TYPE	0x10
#define SSC_QMI_TLV_REPORT_DATA		0x02
#define SSC_QMI_TLV_REPORT_CLIENT_ID	0x01

#define SSC_QMI_REPORT_TYPE_LARGE	0x01

struct ssc_qmi_view {
	uint8_t flag;
	uint16_t tx_id;
	uint16_t msg_id;
	const uint8_t *tlvs;
	size_t tlvs_len;
};

size_t ssc_qmi_build_control(uint8_t *out, size_t cap, uint16_t tx_id,
			     const void *data, size_t len);
int ssc_qmi_parse(const uint8_t *buf, size_t len, struct ssc_qmi_view *view);
const uint8_t *ssc_qmi_tlv(const struct ssc_qmi_view *view, uint8_t type,
			   size_t *value_len);
int ssc_qmi_array(const uint8_t *value, size_t value_len,
		  const uint8_t **out, size_t *out_len);

#endif
