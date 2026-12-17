/*
 * SSC 客户端：服务发现、传感器查询、启停与测量事件。
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef SSC_H
#define SSC_H

#include <stddef.h>
#include <stdint.h>

/* 测量值事件的消息号，与 libssc 的 SSC_MSG_REPORT_MEASUREMENT 一致。 */
#define SSC_MSG_REPORT_MEASUREMENT 1025

struct ssc_client;

struct ssc_uid {
	uint64_t low;
	uint64_t high;
};

struct ssc_sensor {
	char data_type[32];
	struct ssc_uid uid;
	char name[64];
	char vendor[64];
	int available;
	/* 0 表示连续采样，1 表示变化上报 */
	int stream_type;
	double sample_rate;
	int fifo_size;
	int has_mount_matrix;
	float mount_matrix[9];
};

struct ssc_event {
	struct ssc_uid uid;
	uint32_t msg_id;
	uint64_t timestamp;
	uint8_t *payload;
	size_t payload_len;
};

enum ssc_sensor_kind {
	SSC_SENSOR_ACCEL,
	SSC_SENSOR_GYRO,
	SSC_SENSOR_MAG,
	SSC_SENSOR_LIGHT,
};

struct ssc_sample {
	double value[3];
	int accuracy;
};

int ssc_open(struct ssc_client **out, char *err, size_t errlen);
void ssc_close(struct ssc_client *c);

/* 反复查找 registry 传感器，等到 SSC 固件完成注册。 */
int ssc_wait_ready(struct ssc_client *c, int timeout_ms);

int ssc_discover(struct ssc_client *c, const char *data_type,
		 struct ssc_uid *uid, char *err, size_t errlen);
int ssc_query(struct ssc_client *c, const char *data_type,
	      struct ssc_sensor *sensor, char *err, size_t errlen);

int ssc_enable(struct ssc_client *c, const struct ssc_uid *uid, int stream_type,
	       double sample_rate);
int ssc_disable(struct ssc_client *c, const struct ssc_uid *uid);
/* SSC 服务重启时返回 -ENOTCONN，调用方需要重建连接。 */
int ssc_wait_event(struct ssc_client *c, struct ssc_event *ev, int timeout_ms);
void ssc_event_free(struct ssc_event *ev);

int ssc_decode_sample(const struct ssc_event *ev, enum ssc_sensor_kind kind,
		      struct ssc_sample *sample);

#endif
