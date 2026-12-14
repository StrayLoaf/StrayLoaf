/*
 * ssccli：SSC 客户端的命令行探针。
 *
 * 打印四个传感器的属性，或按指定速率订阅一个传感器并输出读数。
 * 用于在写 HAL 之前确认 SUID 发现、属性查询与测量通路。
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ssc.h"
#include "ssc-sensor-accelerometer.pb-c.h"
#include "ssc-sensor-gyroscope.pb-c.h"
#include "ssc-sensor-light.pb-c.h"
#include "ssc-sensor-magnetometer.pb-c.h"

#define SSC_MSG_REPORT_MEASUREMENT	1025

static const char *const data_types[] = {
	"accel",
	"gyro",
	"mag",
	"ambient_light",
};

static void print_info(const struct ssc_sensor *s)
{
	printf("%-14s uid=%016" PRIx64 "%016" PRIx64 " name=\"%s\" vendor=\"%s\"\n",
	       s->data_type, s->uid.high, s->uid.low, s->name, s->vendor);
	printf("               available=%d stream=%s rate=%.2f Hz fifo=%d\n",
	       s->available,
	       s->stream_type == 0 ? "continuous" : "on-change",
	       s->sample_rate, s->fifo_size);
	if (s->has_mount_matrix) {
		printf("               mount=[%.2f %.2f %.2f; %.2f %.2f %.2f; %.2f %.2f %.2f]\n",
		       s->mount_matrix[0], s->mount_matrix[1], s->mount_matrix[2],
		       s->mount_matrix[3], s->mount_matrix[4], s->mount_matrix[5],
		       s->mount_matrix[6], s->mount_matrix[7], s->mount_matrix[8]);
	}
}

static int print_measurement(const char *data_type, const uint8_t *payload,
			     size_t payload_len)
{
	if (strcmp(data_type, "accel") == 0) {
		SscAccelerometerResponse *r =
			ssc_accelerometer_response__unpack(NULL, payload_len, payload);

		if (r == NULL)
			return -1;
		printf("accel  x=%.4f y=%.4f z=%.4f accuracy=%d\n",
		       r->n_acceleration > 0 ? r->acceleration[0] : 0.0f,
		       r->n_acceleration > 1 ? r->acceleration[1] : 0.0f,
		       r->n_acceleration > 2 ? r->acceleration[2] : 0.0f,
		       r->accuracy);
		ssc_accelerometer_response__free_unpacked(r, NULL);
	} else if (strcmp(data_type, "gyro") == 0) {
		SscGyroscopeResponse *r =
			ssc_gyroscope_response__unpack(NULL, payload_len, payload);

		if (r == NULL)
			return -1;
		printf("gyro   x=%.4f y=%.4f z=%.4f accuracy=%d\n",
		       r->n_velocity > 0 ? r->velocity[0] : 0.0f,
		       r->n_velocity > 1 ? r->velocity[1] : 0.0f,
		       r->n_velocity > 2 ? r->velocity[2] : 0.0f, r->accuracy);
		ssc_gyroscope_response__free_unpacked(r, NULL);
	} else if (strcmp(data_type, "mag") == 0) {
		SscMagnetometerResponse *r =
			ssc_magnetometer_response__unpack(NULL, payload_len, payload);

		if (r == NULL)
			return -1;
		printf("mag    x=%.4f y=%.4f z=%.4f accuracy=%d\n",
		       r->n_magnetic_field > 0 ? r->magnetic_field[0] : 0.0f,
		       r->n_magnetic_field > 1 ? r->magnetic_field[1] : 0.0f,
		       r->n_magnetic_field > 2 ? r->magnetic_field[2] : 0.0f,
		       r->accuracy);
		ssc_magnetometer_response__free_unpacked(r, NULL);
	} else if (strcmp(data_type, "ambient_light") == 0) {
		SscLightResponse *r =
			ssc_light_response__unpack(NULL, payload_len, payload);

		if (r == NULL)
			return -1;
		printf("light  lux=%.2f cct=%.2f accuracy=%d\n",
		       r->n_intensity > 0 ? r->intensity[0] : 0.0f,
		       r->n_intensity > 1 ? r->intensity[1] : 0.0f, r->accuracy);
		ssc_light_response__free_unpacked(r, NULL);
	} else {
		printf("unknown data type %s\n", data_type);
		return -1;
	}

	return 0;
}

static int run_stream(struct ssc_client *client, const char *data_type,
		      double rate, int count, int timeout_ms)
{
	struct ssc_sensor sensor;
	struct ssc_event ev;
	char err[256];
	int received = 0;
	int ret;

	ret = ssc_query(client, data_type, &sensor, err, sizeof(err));
	if (ret) {
		fprintf(stderr, "查询 %s 失败：%s\n", data_type, err);
		return 1;
	}
	print_info(&sensor);

	if (!sensor.available) {
		fprintf(stderr, "%s 不可用\n", data_type);
		return 1;
	}

	ret = ssc_enable(client, &sensor.uid, sensor.stream_type, rate);
	if (ret) {
		fprintf(stderr, "启用 %s 失败：%s\n", data_type, strerror(-ret));
		return 1;
	}

	while (received < count) {
		ret = ssc_wait_event(client, &ev, timeout_ms);
		if (ret) {
			fprintf(stderr, "等待事件失败：%s\n",
				ret == -ETIMEDOUT ? "超时" : strerror(-ret));
			break;
		}

		if (ev.uid.low == sensor.uid.low &&
		    ev.uid.high == sensor.uid.high &&
		    ev.msg_id == SSC_MSG_REPORT_MEASUREMENT) {
			if (print_measurement(data_type, ev.payload,
					      ev.payload_len) == 0)
				received++;
		}

		ssc_event_free(&ev);
	}

	ssc_disable(client, &sensor.uid);
	printf("收到 %d 条读数\n", received);

	return received > 0 ? 0 : 1;
}

static void usage(const char *argv0)
{
	fprintf(stderr,
		"用法: %s [-i] [-s 数据类型] [-r 频率] [-c 条数] [-t 超时毫秒]\n"
		"  -i  只打印四个传感器的属性\n"
		"  -s  数据类型，默认 accel（accel/gyro/mag/ambient_light）\n"
		"  -r  采样频率，默认 50 Hz\n"
		"  -c  读数条数，默认 20\n"
		"  -t  单条事件的等待时间，默认 3000 ms\n",
		argv0);
}

int main(int argc, char **argv)
{
	const char *data_type = "accel";
	double rate = 50.0;
	int count = 20;
	int timeout_ms = 3000;
	int info_only = 0;
	struct ssc_client *client;
	char err[256];
	int opt;
	int ret;
	size_t i;

	while ((opt = getopt(argc, argv, "is:r:c:t:h")) != -1) {
		switch (opt) {
		case 'i':
			info_only = 1;
			break;
		case 's':
			data_type = optarg;
			break;
		case 'r':
			rate = atof(optarg);
			break;
		case 'c':
			count = atoi(optarg);
			break;
		case 't':
			timeout_ms = atoi(optarg);
			break;
		case 'h':
		default:
			usage(argv[0]);
			return opt == 'h' ? 0 : 1;
		}
	}

	ret = ssc_open(&client, err, sizeof(err));
	if (ret) {
		fprintf(stderr, "连接 SSC 失败：%s\n", err);
		return 1;
	}

	ret = ssc_wait_ready(client, 10000);
	if (ret) {
		fprintf(stderr, "SSC 服务未就绪：%s\n",
			ret == -ETIMEDOUT ? "超时" : strerror(-ret));
		ssc_close(client);
		return 1;
	}

	if (info_only) {
		for (i = 0; i < sizeof(data_types) / sizeof(data_types[0]); i++) {
			struct ssc_sensor sensor;

			ret = ssc_query(client, data_types[i], &sensor, err,
					sizeof(err));
			if (ret) {
				fprintf(stderr, "%s：%s\n", data_types[i], err);
				continue;
			}
			print_info(&sensor);
		}
		ssc_close(client);
		return 0;
	}

	ret = run_stream(client, data_type, rate, count, timeout_ms);
	ssc_close(client);

	return ret;
}
