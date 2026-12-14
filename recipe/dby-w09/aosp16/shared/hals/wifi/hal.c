// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * DBY-W09 的 vendor WiFi HAL：legacy wifi_hal 的函数表。
 *
 * 自写这份实现的动机：AOSP 的 libwifi-hal 只自带 fallback 表（init_wifi_vendor_hal_func_table
 * 返回 NOT_SUPPORTED），qcacld 的实现需要 qcacld 的头文件与 vendor 命令，而本机无线
 * 使用 mainline 的 ath11k。AIDL 的 android.hardware.wifi-service 在发现链接进来的表
 * 不可用时，会在 /vendor/etc/wifi/vendor_hals/*.xml 列出的动态加载库里查找
 * init_wifi_vendor_hal_func_table，本库就是那个入口。
 *
 * 实现范围只到 STA 所需：接口枚举、特性位、管制域、通道表。扫描、关联、密钥、
 * 建虚接口都由 wificond 与 wpa_supplicant 直接对 nl80211 完成，HAL 不参与；
 * 其余函数留给 HAL 侧的 stub 表返回 NOT_SUPPORTED，AIDL 层对这种情况有分支
 * （例如建虚接口时按 if_nametoindex 判定接口已存在即视为成功）。
 */

#include <hardware_legacy/gscan.h>
#include <hardware_legacy/wifi_hal.h>

#include <android/log.h>
#include <dirent.h>
#include <errno.h>
#include <net/if.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "nl80211.h"

#define LOG_TAG "wifi_hal_dby"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

/* 等待驱动就绪的上限。ath11k 的 probe 在首阶段模块装载时完成，正常情况下
 * 调用到这里 wlan0 已存在。 */
#define DRIVER_READY_TIMEOUT_MS 10000
#define DRIVER_READY_POLL_MS 100

struct iface {
	char name[IFNAMSIZ];
	unsigned index;
	struct hal *hal;
};

struct hal {
	struct nl80211 nl;
	/* 停止事件循环用：poll 同时监听这两个 fd，写一个字节即退出。 */
	int stop_fd[2];
	pthread_mutex_t lock;
	pthread_cond_t loop_done_cv;
	bool loop_running;
	bool loop_done;

	size_t num_ifaces;
	struct iface *ifaces;
	wifi_interface_handle *handles;
};

static struct hal *as_hal(wifi_handle handle)
{
	return (struct hal *) handle;
}

static struct iface *as_iface(wifi_interface_handle handle)
{
	return (struct iface *) handle;
}

/* cfg80211 的接口在 sysfs 里有 phy80211 链接；p2p-dev-wlan0 这类不是 netdev，
 * 不会出现在 /sys/class/net 下。 */
static bool is_wireless(const char *name)
{
	char path[128];
	struct stat st;

	snprintf(path, sizeof(path), "/sys/class/net/%s/phy80211", name);
	return stat(path, &st) == 0;
}

static void clear_ifaces(struct hal *hal)
{
	free(hal->ifaces);
	free(hal->handles);
	hal->ifaces = NULL;
	hal->handles = NULL;
	hal->num_ifaces = 0;
}

static void refresh_ifaces(struct hal *hal)
{
	struct if_nameindex *list = if_nameindex();
	size_t count = 0;

	clear_ifaces(hal);
	if (list == NULL) {
		LOGE("if_nameindex 失败：%s", strerror(errno));
		return;
	}
	for (struct if_nameindex *it = list; it->if_index != 0; it++) {
		if (is_wireless(it->if_name)) {
			count++;
		}
	}
	if (count > 0) {
		hal->ifaces = calloc(count, sizeof(*hal->ifaces));
		hal->handles = calloc(count, sizeof(*hal->handles));
		if (hal->ifaces == NULL || hal->handles == NULL) {
			clear_ifaces(hal);
			if_freenameindex(list);
			return;
		}
	}
	size_t idx = 0;
	for (struct if_nameindex *it = list; it->if_index != 0; it++) {
		if (!is_wireless(it->if_name)) {
			continue;
		}
		snprintf(hal->ifaces[idx].name, sizeof(hal->ifaces[idx].name), "%s",
			 it->if_name);
		hal->ifaces[idx].index = it->if_index;
		hal->ifaces[idx].hal = hal;
		hal->handles[idx] = (wifi_interface_handle) &hal->ifaces[idx];
		idx++;
	}
	hal->num_ifaces = idx;
	if_freenameindex(list);
}

static bool any_wireless_iface(void)
{
	struct if_nameindex *list = if_nameindex();
	bool found = false;

	if (list == NULL) {
		return false;
	}
	for (struct if_nameindex *it = list; it->if_index != 0 && !found; it++) {
		found = is_wireless(it->if_name);
	}
	if_freenameindex(list);
	return found;
}

static void sleep_ms(long ms)
{
	struct timespec ts = {
		.tv_sec = ms / 1000,
		.tv_nsec = (ms % 1000) * 1000000L,
	};
	nanosleep(&ts, NULL);
}

static wifi_error do_initialize(wifi_handle *handle)
{
	if (handle == NULL) {
		return WIFI_ERROR_INVALID_ARGS;
	}
	struct hal *hal = calloc(1, sizeof(*hal));
	if (hal == NULL) {
		return WIFI_ERROR_OUT_OF_MEMORY;
	}
	hal->stop_fd[0] = -1;
	hal->stop_fd[1] = -1;
	pthread_mutex_init(&hal->lock, NULL);
	pthread_cond_init(&hal->loop_done_cv, NULL);

	if (!nl80211_open(&hal->nl)) {
		free(hal);
		return WIFI_ERROR_UNKNOWN;
	}
	/* 事件循环只靠这条管道被唤醒；不订阅任何 netlink 多播，因此没有事件可丢。 */
	if (pipe(hal->stop_fd) != 0) {
		LOGE("pipe 失败：%s", strerror(errno));
		nl80211_close(&hal->nl);
		free(hal);
		return WIFI_ERROR_UNKNOWN;
	}
	refresh_ifaces(hal);
	LOGI("初始化完成，无线接口 %zu 个，nl80211 family %d", hal->num_ifaces,
	     hal->nl.family);
	*handle = (wifi_handle) hal;
	return WIFI_SUCCESS;
}

static void do_cleanup(wifi_handle handle, wifi_cleaned_up_handler handler)
{
	struct hal *hal = as_hal(handle);
	if (hal == NULL) {
		return;
	}
	/* 先让 wifi_event_loop() 退出再关闭 socket：AIDL 层的 stop 在事件循环返回之后
	 * 才把等待条件置位，顺序颠倒会让两侧状态不一致。 */
	bool running;
	pthread_mutex_lock(&hal->lock);
	running = hal->loop_running && !hal->loop_done;
	pthread_mutex_unlock(&hal->lock);
	if (running) {
		char byte = 1;
		if (write(hal->stop_fd[1], &byte, 1) != 1) {
			LOGE("停止事件循环失败：%s", strerror(errno));
		}
		pthread_mutex_lock(&hal->lock);
		while (!hal->loop_done) {
			pthread_cond_wait(&hal->loop_done_cv, &hal->lock);
		}
		pthread_mutex_unlock(&hal->lock);
	}

	nl80211_close(&hal->nl);
	close(hal->stop_fd[0]);
	close(hal->stop_fd[1]);
	clear_ifaces(hal);
	pthread_cond_destroy(&hal->loop_done_cv);
	pthread_mutex_destroy(&hal->lock);
	free(hal);

	if (handler != NULL) {
		handler(handle);
	}
}

static void do_event_loop(wifi_handle handle)
{
	struct hal *hal = as_hal(handle);
	struct pollfd fds[2];

	if (hal == NULL) {
		return;
	}
	pthread_mutex_lock(&hal->lock);
	hal->loop_running = true;
	hal->loop_done = false;
	pthread_mutex_unlock(&hal->lock);

	fds[0].fd = nl80211_fd(&hal->nl);
	fds[0].events = POLLIN;
	fds[1].fd = hal->stop_fd[0];
	fds[1].events = POLLIN;

	for (;;) {
		int rc = poll(fds, 2, -1);
		if (rc < 0) {
			if (errno == EINTR) {
				continue;
			}
			LOGE("poll 失败：%s", strerror(errno));
			break;
		}
		if ((fds[1].revents & POLLIN) != 0) {
			break;
		}
		if ((fds[0].revents & (POLLIN | POLLERR)) != 0) {
			/* 本 HAL 不订阅事件，收到报文时读取并丢弃即可。 */
			rc = nl_recvmsgs_default(hal->nl.sock);
	}

	pthread_mutex_lock(&hal->lock);
	hal->loop_done = true;
	hal->loop_running = false;
	pthread_cond_broadcast(&hal->loop_done_cv);
	pthread_mutex_unlock(&hal->lock);
	LOGI("事件循环退出");
}

static wifi_error do_wait_for_driver_ready(void)
{
	for (long waited = 0; waited < DRIVER_READY_TIMEOUT_MS;
	     waited += DRIVER_READY_POLL_MS) {
		if (any_wireless_iface()) {
			return WIFI_SUCCESS;
		}
		sleep_ms(DRIVER_READY_POLL_MS);
	}
	LOGE("等了 %d ms 仍没有无线接口", DRIVER_READY_TIMEOUT_MS);
	return WIFI_ERROR_TIMED_OUT;
}

static wifi_error do_get_feature_set(wifi_interface_handle handle, feature_set *set)
{
	if (handle == NULL || set == NULL) {
		return WIFI_ERROR_INVALID_ARGS;
	}
	/* 只有 STA 的物理接口：基础模式与 5G。P2P、NAN、RTT、APF 一类都不声明，
	 * 框架侧按特性位关闭对应功能。 */
	*set = WIFI_FEATURE_INFRA | WIFI_FEATURE_INFRA_5G;
	return WIFI_SUCCESS;
}

static wifi_error do_get_ifaces(wifi_handle handle, int *num,
				wifi_interface_handle **ifaces)
{
	struct hal *hal = as_hal(handle);

	if (hal == NULL || num == NULL || ifaces == NULL) {
		return WIFI_ERROR_INVALID_ARGS;
	}
	refresh_ifaces(hal);
	*num = (int) hal->num_ifaces;
	*ifaces = hal->handles;
	return WIFI_SUCCESS;
}

static wifi_error do_get_iface_name(wifi_interface_handle iface, char *name,
				    size_t size)
{
	struct iface *entry = as_iface(iface);

	if (entry == NULL || name == NULL || size == 0) {
		return WIFI_ERROR_INVALID_ARGS;
	}
	if (strlen(entry->name) + 1 > size) {
		return WIFI_ERROR_INVALID_ARGS;
	}
	strcpy(name, entry->name);
	return WIFI_SUCCESS;
}

static wifi_error do_set_country_code(wifi_interface_handle iface,
				      const char *country_code)
{
	struct iface *entry = as_iface(iface);

	if (entry == NULL || country_code == NULL || strlen(country_code) != 2) {
		return WIFI_ERROR_INVALID_ARGS;
	}
	/* 接口本身不参与管制域设置，从接口的 back pointer 取得 HAL 的 nl80211
	 * socket。 */
	struct hal *hal = entry->hal;
	if (hal == NULL) {
		return WIFI_ERROR_UNKNOWN;
	}
	if (!nl80211_set_reg_alpha2(&hal->nl, country_code)) {
		return WIFI_ERROR_UNKNOWN;
	}
	return WIFI_SUCCESS;
}

static wifi_error do_get_valid_channels(wifi_interface_handle iface, int band,
					int max_channels, wifi_channel *channels,
					int *num_channels)
{
	struct iface *entry = as_iface(iface);

	if (entry == NULL || channels == NULL || num_channels == NULL ||
	    max_channels < 0) {
		return WIFI_ERROR_INVALID_ARGS;
	}
	struct hal *hal = entry->hal;
	if (hal == NULL) {
		return WIFI_ERROR_UNKNOWN;
	}
	int count = 0;
	if (!nl80211_list_channels(&hal->nl, band, max_channels, channels, &count)) {
		return WIFI_ERROR_UNKNOWN;
	}
	*num_channels = count < max_channels ? count : max_channels;
	return WIFI_SUCCESS;
}

static wifi_error do_get_driver_version(wifi_interface_handle iface, char *buffer,
					int buffer_size)
{
	if (iface == NULL || buffer == NULL || buffer_size <= 0) {
		return WIFI_ERROR_INVALID_ARGS;
	}
	FILE *file = fopen("/proc/version", "re");
	if (file == NULL) {
		return WIFI_ERROR_UNKNOWN;
	}
	size_t got = fread(buffer, 1, (size_t) buffer_size - 1, file);
	fclose(file);
	buffer[got] = '\0';
	char *newline = strchr(buffer, '\n');
	if (newline != NULL) {
		*newline = '\0';
	}
	return WIFI_SUCCESS;
}

/* init_wifi_vendor_hal_func_table 由 AIDL 层动态加载本库后调用。stub 表已经为
 * 全部函数指针写入 NOT_SUPPORTED 的实现，这里只覆盖本机支持的部分。 */
wifi_error init_wifi_vendor_hal_func_table(wifi_hal_fn *fn)
{
	if (fn == NULL) {
		return WIFI_ERROR_UNKNOWN;
	}
	fn->wifi_initialize = do_initialize;
	fn->wifi_cleanup = do_cleanup;
	fn->wifi_event_loop = do_event_loop;
	fn->wifi_wait_for_driver_ready = do_wait_for_driver_ready;
	fn->wifi_get_supported_feature_set = do_get_feature_set;
	fn->wifi_get_ifaces = do_get_ifaces;
	fn->wifi_get_iface_name = do_get_iface_name;
	fn->wifi_set_country_code = do_set_country_code;
	fn->wifi_get_valid_channels = do_get_valid_channels;
	fn->wifi_get_driver_version = do_get_driver_version;
	return WIFI_SUCCESS;
}
