/*
 * SSC 客户端。
 *
 * 协议来自 libssc 与本机的实测：QMI 只承载 protobuf 信封，SUID 发现、
 * 属性查询、启停与测量各用一组固定的消息号。信封与传感器报文的结构
 * 在 proto/ 下，来自 libssc（GPL-3.0-or-later）。
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "ssc.h"

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ssc-common.pb-c.h"
#include "ssc-sensor-accelerometer.pb-c.h"
#include "ssc-sensor-gyroscope.pb-c.h"
#include "ssc-sensor-light.pb-c.h"
#include "ssc-sensor-magnetometer.pb-c.h"
#include "ssc-sensor-suid.pb-c.h"

#include "ssc_qmi.h"
#include "ssc_qrtr.h"

#define SSC_QMI_SERVICE		0x190u
#define SSC_QMI_INSTANCE	0u

#define SSC_PROCESSOR_APSS	1
#define SSC_SUSPEND_MODE_WAKEUP	0

#define SSC_UID_SUID_LOW	0xABABABABABABABABULL
#define SSC_UID_SUID_HIGH	0xABABABABABABABABULL

#define SSC_MSG_REQUEST_SUID			512
#define SSC_MSG_RESPONSE_SUID			768
#define SSC_MSG_REQUEST_GET_ATTRIBUTES		1
#define SSC_MSG_RESPONSE_GET_ATTRIBUTES		128
#define SSC_MSG_REQUEST_ENABLE_REPORT_CONTINUOUS	513
#define SSC_MSG_REQUEST_ENABLE_REPORT_ON_CHANGE	514
#define SSC_MSG_RESPONSE_ENABLE_REPORT		768
#define SSC_MSG_REQUEST_DISABLE_REPORT		10

#define SSC_ATTR_NAME		0
#define SSC_ATTR_VENDOR		1
#define SSC_ATTR_AVAILABLE	3
#define SSC_ATTR_SAMPLE_RATE	6
#define SSC_ATTR_FIFO_SIZE	8
#define SSC_ATTR_STREAM_TYPE	16
#define SSC_ATTR_MOUNT_MATRIX	20

#define SSC_STREAM_TYPE_CONTINUOUS	0
#define SSC_STREAM_TYPE_ON_CHANGE	1

#define SSC_MAX_PENDING	64
#define SSC_MAX_DATAGRAM	8192

struct ssc_pending {
	struct ssc_event ev;
};

struct ssc_client {
	struct ssc_qrtr *qrtr;
	uint32_t node;
	uint32_t port;
	uint16_t tx_id;
	pthread_mutex_t lock;

	struct ssc_pending pending[SSC_MAX_PENDING];
	size_t pending_head;
	size_t pending_count;
};

static int64_t monotonic_ms(void)
{
	struct timespec ts;

	/* CLOCK_MONOTONIC 对合法指针不会失败，执行到这里说明进程状态已经异常，
	 * 继续运行时 deadline 会一直是同一个值，等待循环变成死循环。 */
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		abort();

	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void set_error(char *err, size_t errlen, const char *fmt, ...)
	__attribute__((format(printf, 3, 4)));

static void set_error(char *err, size_t errlen, const char *fmt, ...)
{
	va_list ap;

	if (err == NULL || errlen == 0)
		return;

	va_start(ap, fmt);
	vsnprintf(err, errlen, fmt, ap);
	va_end(ap);
}

static int send_envelope(struct ssc_client *c, const struct ssc_uid *uid,
			 uint32_t msg_id, const uint8_t *payload,
			 size_t payload_len)
{
	SscUid pb_uid = SSC_UID__INIT;
	SscClientConfig config = SSC_CLIENT_CONFIG__INIT;
	SscClientRequestBody body = SSC_CLIENT_REQUEST_BODY__INIT;
	SscClientRequest request = SSC_CLIENT_REQUEST__INIT;
	uint8_t *packed = NULL;
	uint8_t qmi[SSC_MAX_DATAGRAM];
	size_t packed_len, qmi_len;

	pb_uid.low = uid->low;
	pb_uid.high = uid->high;

	config.processor = SSC_PROCESSOR_APSS;
	config.suspend_mode = SSC_SUSPEND_MODE_WAKEUP;

	if (payload != NULL) {
		body.has_msg = 1;
		body.msg.data = (uint8_t *)payload;
		body.msg.len = payload_len;
	}
	body.has_is_passive = 1;
	body.is_passive = 0;

	request.uid = &pb_uid;
	request.msg_id = msg_id;
	request.config = &config;
	request.request = &body;

	packed_len = ssc_client_request__get_packed_size(&request);
	/* 信封里的 uid 与 msg_id 是必填字段，长度 0 说明编码结果不可信 */
	if (packed_len == 0)
		return -EMSGSIZE;

	packed = malloc(packed_len);
	if (packed == NULL)
		return -ENOMEM;

	/* pack 返回写入字节数，与预计算长度不一致时报文不能用 */
	if (ssc_client_request__pack(&request, packed) != packed_len) {
		free(packed);
		return -EPROTO;
	}

	pthread_mutex_lock(&c->lock);
	qmi_len = ssc_qmi_build_control(qmi, sizeof(qmi), c->tx_id++, packed,
					packed_len);
	pthread_mutex_unlock(&c->lock);
	free(packed);

	if (qmi_len == 0)
		return -EMSGSIZE;

	return ssc_qrtr_send(c->qrtr, c->node, c->port, qmi, qmi_len);
}

static void pending_clear(struct ssc_client *c)
{
	size_t i;

	for (i = 0; i < c->pending_count; i++) {
		size_t idx = (c->pending_head + i) % SSC_MAX_PENDING;

		free(c->pending[idx].ev.payload);
	}
	c->pending_head = 0;
	c->pending_count = 0;
}

static int pending_push(struct ssc_client *c, const struct ssc_uid *uid,
			uint32_t msg_id, uint64_t timestamp,
			const uint8_t *payload, size_t payload_len)
{
	struct ssc_pending *p;
	size_t idx;

	if (c->pending_count == SSC_MAX_PENDING)
		return -ENOSPC;

	/* 报文体的指针来自 protobuf 解包结果，长度与指针不一致时不能 memcpy */
	if (payload_len > 0 && payload == NULL)
		return -EPROTO;

	idx = (c->pending_head + c->pending_count) % SSC_MAX_PENDING;
	p = &c->pending[idx];

	p->ev.uid = *uid;
	p->ev.msg_id = msg_id;
	p->ev.timestamp = timestamp;
	p->ev.payload_len = payload_len;
	p->ev.payload = malloc(payload_len ? payload_len : 1);
	if (p->ev.payload == NULL)
		return -ENOMEM;

	if (payload_len)
		memcpy(p->ev.payload, payload, payload_len);

	c->pending_count++;
	return 0;
}

static int pending_pop(struct ssc_client *c, struct ssc_event *ev)
{
	struct ssc_pending *p;

	if (c->pending_count == 0)
		return -EAGAIN;

	p = &c->pending[c->pending_head];
	*ev = p->ev;
	c->pending_head = (c->pending_head + 1) % SSC_MAX_PENDING;
	c->pending_count--;

	return 0;
}

/*
 * 读一条数据报，把其中的每个应答体排进队列。返回 0 表示收到 SSC 的
 * 指示，-EAGAIN 表示这条报文与本客户端无关。
 */
static int receive_one(struct ssc_client *c, int timeout_ms)
{
	uint8_t buf[SSC_MAX_DATAGRAM];
	struct ssc_qmi_view view;
	const uint8_t *tlv, *inner;
	size_t tlv_len, inner_len;
	SscClientResponse *response;
	uint32_t node, port;
	ssize_t n;
	size_t i;
	int ret;

	n = ssc_qrtr_recv(c->qrtr, &node, &port, buf, sizeof(buf), timeout_ms);
	if (n < 0)
		return (int)n;
	/* 超过缓冲的数据报已被传输层拦截，这里的 n 不超过 sizeof(buf) */
	if (node != c->node || port != c->port)
		return -EAGAIN;

	if (ssc_qmi_parse(buf, (size_t)n, &view))
		return -EAGAIN;
	if (view.flag != SSC_QMI_FLAG_INDICATION)
		return -EAGAIN;
	if (view.msg_id != SSC_QMI_MSG_REPORT_SMALL &&
	    view.msg_id != SSC_QMI_MSG_REPORT_LARGE)
		return -EAGAIN;

	tlv = ssc_qmi_tlv(&view, SSC_QMI_TLV_REPORT_DATA, &tlv_len);
	if (tlv == NULL)
		return -EAGAIN;
	if (ssc_qmi_array(tlv, tlv_len, &inner, &inner_len))
		return -EAGAIN;

	response = ssc_client_response__unpack(NULL, inner_len, inner);
	if (response == NULL)
		return -EAGAIN;
	/* uid 是必填字段，缺失时后面的报文无法归属到传感器 */
	if (response->uid == NULL) {
		ssc_client_response__free_unpacked(response, NULL);
		return -EPROTO;
	}

	for (i = 0; i < response->n_response; i++) {
		SscClientResponseBody *body = response->response[i];
		struct ssc_uid uid = {
			.low = response->uid->low,
			.high = response->uid->high,
		};

		if (body == NULL) {
			ssc_client_response__free_unpacked(response, NULL);
			return -EPROTO;
		}

		ret = pending_push(c, &uid, body->msg_id, body->timestamp,
				   body->msg.data, body->msg.len);
		if (ret) {
			ssc_client_response__free_unpacked(response, NULL);
			return ret;
		}
	}

	ssc_client_response__free_unpacked(response, NULL);
	return 0;
}

int ssc_wait_event(struct ssc_client *c, struct ssc_event *ev, int timeout_ms)
{
	int64_t deadline = monotonic_ms() + timeout_ms;
	int ret;

	ret = pending_pop(c, ev);
	if (ret == 0)
		return 0;

	for (;;) {
		int64_t left = deadline - monotonic_ms();

		if (left <= 0)
			return -ETIMEDOUT;

		ret = receive_one(c, (int)left);
		if (ret == -ENOSPC) {
			/* 队列已满：先交还已缓存的事件，让调用方及时排空 */
			return pending_pop(c, ev) == 0 ? 0 : -ENOSPC;
		}
		/* 传输层与解码错误（socket 已关闭、SSC 服务重启、报文超长、字段缺失）
		 * 不再空转，直接返回给调用方；-EAGAIN 表示这条报文与本客户端无关。 */
		if (ret != 0 && ret != -EAGAIN && ret != -ETIMEDOUT)
			return ret;

		ret = pending_pop(c, ev);
		if (ret == 0)
			return 0;
	}
}

void ssc_event_free(struct ssc_event *ev)
{
	free(ev->payload);
	ev->payload = NULL;
	ev->payload_len = 0;
}

int ssc_decode_sample(const struct ssc_event *ev, enum ssc_sensor_kind kind,
		      struct ssc_sample *sample)
{
	memset(sample, 0, sizeof(*sample));

	/* payload 与长度由 pending_push 保证一致，这里只拦截空载荷 */
	if (ev->payload_len > 0 && ev->payload == NULL)
		return -EINVAL;

	switch (kind) {
	case SSC_SENSOR_ACCEL: {
		SscAccelerometerResponse *r =
			ssc_accelerometer_response__unpack(NULL, ev->payload_len,
							   ev->payload);

		if (r == NULL)
			return -EPROTO;
		if (r->n_acceleration > 0)
			sample->value[0] = r->acceleration[0];
		if (r->n_acceleration > 1)
			sample->value[1] = r->acceleration[1];
		if (r->n_acceleration > 2)
			sample->value[2] = r->acceleration[2];
		sample->accuracy = r->accuracy;
		ssc_accelerometer_response__free_unpacked(r, NULL);
		break;
	}
	case SSC_SENSOR_GYRO: {
		SscGyroscopeResponse *r =
			ssc_gyroscope_response__unpack(NULL, ev->payload_len,
						       ev->payload);

		if (r == NULL)
			return -EPROTO;
		if (r->n_velocity > 0)
			sample->value[0] = r->velocity[0];
		if (r->n_velocity > 1)
			sample->value[1] = r->velocity[1];
		if (r->n_velocity > 2)
			sample->value[2] = r->velocity[2];
		sample->accuracy = r->accuracy;
		ssc_gyroscope_response__free_unpacked(r, NULL);
		break;
	}
	case SSC_SENSOR_MAG: {
		SscMagnetometerResponse *r =
			ssc_magnetometer_response__unpack(NULL, ev->payload_len,
							  ev->payload);

		if (r == NULL)
			return -EPROTO;
		if (r->n_magnetic_field > 0)
			sample->value[0] = r->magnetic_field[0];
		if (r->n_magnetic_field > 1)
			sample->value[1] = r->magnetic_field[1];
		if (r->n_magnetic_field > 2)
			sample->value[2] = r->magnetic_field[2];
		sample->accuracy = r->accuracy;
		ssc_magnetometer_response__free_unpacked(r, NULL);
		break;
	}
	case SSC_SENSOR_LIGHT: {
		SscLightResponse *r =
			ssc_light_response__unpack(NULL, ev->payload_len,
						   ev->payload);

		if (r == NULL)
			return -EPROTO;
		if (r->n_intensity > 0)
			sample->value[0] = r->intensity[0];
		if (r->n_intensity > 1)
			sample->value[1] = r->intensity[1];
		sample->accuracy = r->accuracy;
		ssc_light_response__free_unpacked(r, NULL);
		break;
	}
	default:
		return -EINVAL;
	}

	return 0;
}

int ssc_open(struct ssc_client **out, char *err, size_t errlen)
{
	struct ssc_client *c;
	int ret;

	c = calloc(1, sizeof(*c));
	if (c == NULL) {
		set_error(err, errlen, "内存不足");
		return -ENOMEM;
	}

	/* pthread 函数直接返回错误号（不写 errno），失败时无锁可销毁，直接释放 */
	ret = pthread_mutex_init(&c->lock, NULL);
	if (ret != 0) {
		set_error(err, errlen, "初始化互斥锁失败：%s", strerror(ret));
		free(c);
		return -ret;
	}

	c->tx_id = 1;

	ret = ssc_qrtr_open(&c->qrtr);
	if (ret) {
		set_error(err, errlen, "打开 AF_QIPCRTR 失败：%s", strerror(-ret));
		goto err_free;
	}

	ret = ssc_qrtr_lookup(c->qrtr, SSC_QMI_SERVICE, SSC_QMI_INSTANCE,
			      &c->node, &c->port, 2000);
	if (ret) {
		set_error(err, errlen, "QRTR 上找不到 SSC 服务：%s",
			  ret == -ETIMEDOUT ? "超时" : strerror(-ret));
		goto err_close;
	}

	*out = c;
	return 0;

err_close:
	ssc_qrtr_close(c->qrtr);
err_free:
	pthread_mutex_destroy(&c->lock);
	free(c);
	return ret;
}

void ssc_close(struct ssc_client *c)
{
	if (c == NULL)
		return;

	pending_clear(c);
	ssc_qrtr_close(c->qrtr);
	pthread_mutex_destroy(&c->lock);
	free(c);
}

int ssc_discover(struct ssc_client *c, const char *data_type,
		 struct ssc_uid *uid, char *err, size_t errlen)
{
	SscSuidRequest request = SSC_SUID_REQUEST__INIT;
	struct ssc_uid sentinel = {
		.low = SSC_UID_SUID_LOW,
		.high = SSC_UID_SUID_HIGH,
	};
	uint8_t payload[128];
	struct ssc_event ev;
	size_t payload_len;
	int64_t deadline;
	int ret;

	request.data_type = (char *)data_type;
	request.has_enable_updates = 1;
	request.enable_updates = 0;
	request.has_only_default_values = 1;
	request.only_default_values = 1;

	payload_len = ssc_suid_request__get_packed_size(&request);
	/* 请求带有 data_type，长度 0 或超出栈上缓冲都说明编码结果不可用 */
	if (payload_len == 0 || payload_len > sizeof(payload)) {
		set_error(err, errlen, "SUID 请求长度异常：%zu", payload_len);
		return -EMSGSIZE;
	}
	if (ssc_suid_request__pack(&request, payload) != payload_len) {
		set_error(err, errlen, "SUID 请求编码失败");
		return -EPROTO;
	}

	pending_clear(c);
	ret = send_envelope(c, &sentinel, SSC_MSG_REQUEST_SUID, payload,
			    payload_len);
	if (ret) {
		set_error(err, errlen, "发送 SUID 请求失败：%s", strerror(-ret));
		return ret;
	}

	deadline = monotonic_ms() + 2000;
	for (;;) {
		int64_t left = deadline - monotonic_ms();

		if (left <= 0) {
			set_error(err, errlen, "等待 SUID 应答超时");
			return -ETIMEDOUT;
		}

		ret = ssc_wait_event(c, &ev, (int)left);
		if (ret) {
			set_error(err, errlen, "等待 SUID 应答失败：%s",
				  ret == -ETIMEDOUT ? "超时" : strerror(-ret));
			return ret;
		}

		if (ev.uid.low == sentinel.low && ev.uid.high == sentinel.high &&
		    ev.msg_id == SSC_MSG_RESPONSE_SUID) {
			SscSuidResponse *response =
				ssc_suid_response__unpack(NULL, ev.payload_len,
							  ev.payload);
			int found = 0;

			ssc_event_free(&ev);
			if (response == NULL) {
				set_error(err, errlen, "SUID 应答解码失败");
				return -EPROTO;
			}

			if (response->data_type != NULL &&
			    strcmp(response->data_type, data_type) == 0 &&
			    response->n_uid > 0 && response->uid[0] != NULL) {
				uid->low = response->uid[0]->low;
				uid->high = response->uid[0]->high;
				found = 1;
			}
			ssc_suid_response__free_unpacked(response, NULL);

			if (found)
				return 0;

			set_error(err, errlen, "没有传感器上报数据类型 %s",
				  data_type);
			return -ENOENT;
		}

		ssc_event_free(&ev);
	}
}

int ssc_wait_ready(struct ssc_client *c, int timeout_ms)
{
	int64_t deadline = monotonic_ms() + timeout_ms;
	char err[128];
	struct ssc_uid uid;
	int ret;

	for (;;) {
		int64_t left = deadline - monotonic_ms();

		if (left <= 0)
			return -ETIMEDOUT;

		ret = ssc_discover(c, "registry", &uid, err, sizeof(err));
		if (ret == 0)
			return 0;

		usleep(200 * 1000);
	}
}

/* value_array 是 optional 字段，固件未提供的属性解包后就是 NULL，不能直接解引用。 */
static double attr_float(const SscAttr *attr)
{
	size_t i;
	double value = 0.0;

	if (attr->value_array == NULL)
		return value;

	for (i = 0; i < attr->value_array->n_v; i++) {
		const SscAttrValue *v = attr->value_array->v[i];

		if (v == NULL)
			continue;
		if (v->has_f && v->f > 0.0f)
			value = v->f;
	}

	return value;
}

static long long attr_int(const SscAttr *attr)
{
	size_t i;

	if (attr->value_array == NULL)
		return 0;

	for (i = 0; i < attr->value_array->n_v; i++) {
		const SscAttrValue *v = attr->value_array->v[i];

		if (v == NULL)
			continue;
		if (v->has_i)
			return (long long)v->i;
	}

	return 0;
}

static int attr_bool(const SscAttr *attr)
{
	size_t i;

	if (attr->value_array == NULL)
		return 0;

	for (i = 0; i < attr->value_array->n_v; i++) {
		const SscAttrValue *v = attr->value_array->v[i];

		if (v == NULL)
			continue;
		if (v->has_b)
			return v->b;
	}

	return 0;
}

static const char *attr_string(const SscAttr *attr)
{
	size_t i;

	if (attr->value_array == NULL)
		return "";

	for (i = 0; i < attr->value_array->n_v; i++) {
		const SscAttrValue *v = attr->value_array->v[i];

		if (v == NULL)
			continue;
		if (v->s != NULL)
			return v->s;
	}

	return "";
}

/* 安装矩阵的三种编码（九个数、一组数、嵌套数组）都要经过空指针检查，
 * 缺项的位置保持调用方清零后的 0。 */
static void attr_mount_matrix(const SscAttr *attr, float *matrix)
{
	size_t i, j, idx = 0;

	if (attr->value_array == NULL)
		return;

	for (i = 0; i < attr->value_array->n_v && idx < 9; i++) {
		const SscAttrValue *v = attr->value_array->v[i];

		if (v == NULL)
			continue;
		if (v->has_f) {
			matrix[idx++] = v->f;
			continue;
		}
		if (v->a == NULL)
			continue;

		for (j = 0; j < v->a->n_element && idx < 9; j++) {
			const SscAttrValue *element = v->a->element[j];

			if (element != NULL && element->has_f)
				matrix[idx++] = element->f;
		}
	}
}

int ssc_query(struct ssc_client *c, const char *data_type,
	      struct ssc_sensor *sensor, char *err, size_t errlen)
{
	SscAttrRequest request = SSC_ATTR_REQUEST__INIT;
	uint8_t payload[16];
	struct ssc_event ev;
	size_t payload_len;
	int64_t deadline;
	size_t i;
	int ret;

	memset(sensor, 0, sizeof(*sensor));
	snprintf(sensor->data_type, sizeof(sensor->data_type), "%s", data_type);

	ret = ssc_discover(c, data_type, &sensor->uid, err, errlen);
	if (ret)
		return ret;

	request.has_enable_updates = 1;
	request.enable_updates = 0;

	payload_len = ssc_attr_request__get_packed_size(&request);
	/* 与 SUID 请求同理：长度 0 或超出栈上缓冲都不能发送 */
	if (payload_len == 0 || payload_len > sizeof(payload)) {
		set_error(err, errlen, "属性请求长度异常：%zu", payload_len);
		return -EMSGSIZE;
	}
	if (ssc_attr_request__pack(&request, payload) != payload_len) {
		set_error(err, errlen, "属性请求编码失败");
		return -EPROTO;
	}

	pending_clear(c);
	ret = send_envelope(c, &sensor->uid, SSC_MSG_REQUEST_GET_ATTRIBUTES,
			    payload, payload_len);
	if (ret) {
		set_error(err, errlen, "发送属性请求失败：%s", strerror(-ret));
		return ret;
	}

	deadline = monotonic_ms() + 2000;
	for (;;) {
		int64_t left = deadline - monotonic_ms();
		SscAttrResponse *response;

		if (left <= 0) {
			set_error(err, errlen, "等待属性应答超时");
			return -ETIMEDOUT;
		}

		ret = ssc_wait_event(c, &ev, (int)left);
		if (ret) {
			set_error(err, errlen, "等待属性应答失败：%s",
				  ret == -ETIMEDOUT ? "超时" : strerror(-ret));
			return ret;
		}

		if (ev.uid.low != sensor->uid.low ||
		    ev.uid.high != sensor->uid.high ||
		    ev.msg_id != SSC_MSG_RESPONSE_GET_ATTRIBUTES) {
			ssc_event_free(&ev);
			continue;
		}

		response = ssc_attr_response__unpack(NULL, ev.payload_len,
						     ev.payload);
		ssc_event_free(&ev);
		if (response == NULL) {
			set_error(err, errlen, "属性应答解码失败");
			return -EPROTO;
		}

		for (i = 0; i < response->n_attr; i++) {
			const SscAttr *attr = response->attr[i];

			/* 属性数组里出现空项时跳过，其余属性照旧解析 */
			if (attr == NULL)
				continue;

			switch (attr->id) {
			case SSC_ATTR_NAME:
				snprintf(sensor->name, sizeof(sensor->name), "%s",
					 attr_string(attr));
				break;
			case SSC_ATTR_VENDOR:
				snprintf(sensor->vendor, sizeof(sensor->vendor),
					 "%s", attr_string(attr));
				break;
			case SSC_ATTR_AVAILABLE:
				sensor->available = attr_bool(attr);
				break;
			case SSC_ATTR_SAMPLE_RATE:
				sensor->sample_rate = attr_float(attr);
				break;
			case SSC_ATTR_FIFO_SIZE:
				sensor->fifo_size = (int)attr_int(attr);
				break;
			case SSC_ATTR_STREAM_TYPE:
				sensor->stream_type = (int)attr_int(attr);
				break;
			case SSC_ATTR_MOUNT_MATRIX:
				attr_mount_matrix(attr, sensor->mount_matrix);
				sensor->has_mount_matrix = 1;
				break;
			default:
				break;
			}
		}

		ssc_attr_response__free_unpacked(response, NULL);
		return 0;
	}
}

int ssc_enable(struct ssc_client *c, const struct ssc_uid *uid, int stream_type,
	       double sample_rate)
{
	SscEnableConfigRequest request = SSC_ENABLE_CONFIG_REQUEST__INIT;
	uint8_t payload[16];
	size_t payload_len = 0;
	uint32_t msg_id;

	if (stream_type == SSC_STREAM_TYPE_CONTINUOUS) {
		request.sample_rate = (float)sample_rate;
		payload_len = ssc_enable_config_request__get_packed_size(&request);
		/* 采样率是必填字段，长度 0 时请求里没有可用内容 */
		if (payload_len == 0 || payload_len > sizeof(payload))
			return -EMSGSIZE;
		if (ssc_enable_config_request__pack(&request, payload) != payload_len)
			return -EPROTO;
		msg_id = SSC_MSG_REQUEST_ENABLE_REPORT_CONTINUOUS;
	} else {
		msg_id = SSC_MSG_REQUEST_ENABLE_REPORT_ON_CHANGE;
	}

	return send_envelope(c, uid, msg_id, payload_len ? payload : NULL,
			     payload_len);
}

int ssc_disable(struct ssc_client *c, const struct ssc_uid *uid)
{
	return send_envelope(c, uid, SSC_MSG_REQUEST_DISABLE_REPORT, NULL, 0);
}
