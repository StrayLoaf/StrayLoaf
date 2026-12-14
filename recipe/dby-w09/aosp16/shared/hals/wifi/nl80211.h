// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * nl80211 的最小封装：管制域与通道表。
 *
 * vendor WiFi HAL 只从这里获取管制域与通道表，其余 nl80211 操作（扫描、关联、
 * 建虚接口）分别由 wificond 与 wpa_supplicant 完成，不经过 HAL。
 *
 * 经 libnl 的 generic netlink 实现：镜像里本来就有 libnl（libwifi-hal 的依赖），
 * 手写 netlink 报文对这个体积没有收益。
 */

#ifndef DBY_WIFI_HAL_NL80211_H
#define DBY_WIFI_HAL_NL80211_H

#include <stdbool.h>
#include <stdint.h>

struct nl_sock;

struct nl80211 {
	struct nl_sock *sock;
	/* genl_ctrl_resolve("nl80211") 的结果，-1 表示未连接 */
	int family;
};

/* 连接 generic netlink 并解析 nl80211 family；失败时不修改 out。 */
bool nl80211_open(struct nl80211 *out);

void nl80211_close(struct nl80211 *nl);

/* generic netlink socket 的 fd，事件循环用 poll 监听。未连接时返回 -1。 */
int nl80211_fd(const struct nl80211 *nl);

/* NL80211_CMD_REQ_SET_REG。alpha2 是两位大写国家码。 */
bool nl80211_set_reg_alpha2(struct nl80211 *nl, const char *alpha2);

/*
 * 从 NL80211_CMD_GET_WIPHY 的通道表里提取频率，按 gscan.h 的 WIFI_BAND_* 位掩码
 * 过滤。band 为 WIFI_BAND_UNSPECIFIED 时提取全部。写出的数量不超过 max。
 */
bool nl80211_list_channels(struct nl80211 *nl, int band, int max, int *freqs, int *count);

#endif
