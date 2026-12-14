/*
 * SSC 的 QMI 封装。
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "ssc_qmi.h"

#include <endian.h>
#include <string.h>

#define QMI_HEADER_LEN	7

static size_t put_tlv_header(uint8_t *out, uint8_t type, size_t value_len)
{
	out[0] = type;
	/* TLV 长度是 16 位小端，调用方已经按上限校验 */
	out[1] = value_len & 0xff;
	out[2] = (value_len >> 8) & 0xff;
	return 3;
}

size_t ssc_qmi_build_control(uint8_t *out, size_t cap, uint16_t tx_id,
			     const void *data, size_t len)
{
	/* report type TLV: 类型 0x10，长度 1 */
	const size_t report_len = 3 + 1;
	/* data TLV: 类型 0x01，值前面还有 16 位的数组内层长度 */
	const size_t data_len = 3 + 2 + len;
	const size_t body_len = report_len + data_len;
	size_t off = 0;

	/* 返回 0 表示报文没有生成，调用方按 -EMSGSIZE 返回给上层 */
	if (out == NULL)
		return 0;
	if (data == NULL && len > 0)
		return 0;
	if (len > 0xffff || body_len > 0xffff)
		return 0;
	if (cap < QMI_HEADER_LEN + body_len)
		return 0;

	out[off++] = SSC_QMI_FLAG_REQUEST;
	out[off++] = tx_id & 0xff;
	out[off++] = (tx_id >> 8) & 0xff;
	out[off++] = SSC_QMI_MSG_CONTROL & 0xff;
	out[off++] = (SSC_QMI_MSG_CONTROL >> 8) & 0xff;
	out[off++] = body_len & 0xff;
	out[off++] = (body_len >> 8) & 0xff;

	off += put_tlv_header(&out[off], SSC_QMI_TLV_REQUEST_REPORT_TYPE, 1);
	out[off++] = SSC_QMI_REPORT_TYPE_LARGE;

	off += put_tlv_header(&out[off], SSC_QMI_TLV_REQUEST_DATA, 2 + len);
	out[off++] = len & 0xff;
	out[off++] = (len >> 8) & 0xff;
	if (len > 0) {
		memcpy(&out[off], data, len);
		off += len;
	}

	return off;
}

int ssc_qmi_parse(const uint8_t *buf, size_t len, struct ssc_qmi_view *view)
{
	size_t body_len;

	/* 返回 -1 表示报文头不完整，调用方按无关报文跳过 */
	if (buf == NULL || view == NULL)
		return -1;
	if (len < QMI_HEADER_LEN)
		return -1;

	body_len = (size_t)buf[5] | ((size_t)buf[6] << 8);
	if (QMI_HEADER_LEN + body_len > len)
		return -1;

	view->flag = buf[0];
	view->tx_id = (uint16_t)(buf[1] | (buf[2] << 8));
	view->msg_id = (uint16_t)(buf[3] | (buf[4] << 8));
	view->tlvs = &buf[QMI_HEADER_LEN];
	view->tlvs_len = body_len;

	return 0;
}

const uint8_t *ssc_qmi_tlv(const struct ssc_qmi_view *view, uint8_t type,
			   size_t *value_len)
{
	const uint8_t *p;
	size_t left;

	if (view == NULL || value_len == NULL)
		return NULL;

	p = view->tlvs;
	left = view->tlvs_len;

	while (left >= 3) {
		size_t len = (size_t)p[1] | ((size_t)p[2] << 8);

		/* TLV 声明的长度超出报文剩余部分，整条报文不可信 */
		if (len + 3 > left)
			return NULL;
		if (p[0] == type) {
			*value_len = len;
			return &p[3];
		}
		p += 3 + len;
		left -= 3 + len;
	}

	return NULL;
}

int ssc_qmi_array(const uint8_t *value, size_t value_len,
		  const uint8_t **out, size_t *out_len)
{
	size_t inner;

	if (value == NULL || out == NULL || out_len == NULL)
		return -1;
	if (value_len < 2)
		return -1;

	inner = (size_t)value[0] | ((size_t)value[1] << 8);
	/* 内层长度与 TLV 的实际长度不符时按报错处理，不截取 */
	if (2 + inner > value_len)
		return -1;

	*out = &value[2];
	*out_len = inner;

	return 0;
}
