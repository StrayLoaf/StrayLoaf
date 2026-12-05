// SPDX-License-Identifier: GPL-3.0-or-later
#include "nl80211.h"

#include <android/log.h>
#include <errno.h>
#include <linux/nl80211.h>
#include <netlink/attr.h>
#include <netlink/genl/ctrl.h>
#include <netlink/genl/genl.h>
#include <netlink/netlink.h>
#include <string.h>

#include <hardware_legacy/gscan.h>

#define LOG_TAG "wifi_hal_dby"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

bool nl80211_open(struct nl80211 *out)
{
	struct nl_sock *sock = nl_socket_alloc();
	if (sock == NULL) {
		LOGE("nl_socket_alloc 失败");
		return false;
	}
	/* 同一个 socket 后续要反复收发；回调由调用方按需挂，这里先清掉默认的
	 * 报文打印。 */
	nl_socket_set_buffer_size(sock, 8192, 0);

	if (genl_connect(sock) < 0) {
		LOGE("genl_connect 失败：%s", strerror(errno));
		nl_socket_free(sock);
		return false;
	}
	int family = genl_ctrl_resolve(sock, "nl80211");
	if (family < 0) {
		LOGE("内核没有 nl80211 family：%s", strerror(-family));
		nl_socket_free(sock);
		return false;
	}
	out->sock = sock;
	out->family = family;
	return true;
}

void nl80211_close(struct nl80211 *nl)
{
	if (nl->sock != NULL) {
		nl_socket_free(nl->sock);
	}
	nl->sock = NULL;
	nl->family = -1;
}

int nl80211_fd(const struct nl80211 *nl)
{
	return nl->sock != NULL ? nl_socket_get_fd(nl->sock) : -1;
}

bool nl80211_set_reg_alpha2(struct nl80211 *nl, const char *alpha2)
{
	struct nl_msg *msg = nlmsg_alloc();
	if (msg == NULL) {
		return false;
	}
	if (genlmsg_put(msg, NL_AUTO_PORT, NL_AUTO_SEQ, nl->family, 0, 0,
			NL80211_CMD_REQ_SET_REG, 0) == NULL) {
		nlmsg_free(msg);
		return false;
	}
	/* 内核要求两位 ASCII；cfg80211 在世界域下会拒绝单方面的设置，那种情况
	 * 返回 -EPERM，由调用方决定是否继续。 */
	if (nla_put_string(msg, NL80211_ATTR_REG_ALPHA2, alpha2) < 0) {
		nlmsg_free(msg);
		return false;
	}
	int rc = nl_send_sync(nl->sock, msg);
	if (rc < 0) {
		LOGE("设置管制域 %s 失败：%s", alpha2, strerror(-rc));
		return false;
	}
	return true;
}

struct channel_dump {
	int band;
	int max;
	int count;
	bool seen;
	int *freqs;
};

/* gscan.h 的 band 是位掩码：BG 是 2.4G，A 与 A_DFS 分别是 5G 的非 DFS 与 DFS。 */
static bool keep_freq(int freq, bool no_ir, int band)
{
	if (band == WIFI_BAND_UNSPECIFIED) {
		return true;
	}
	if (freq >= 2400 && freq < 2500) {
		return (band & WIFI_BAND_BG) != 0;
	}
	if (no_ir) {
		return (band & WIFI_BAND_A_DFS) != 0;
	}
	return (band & WIFI_BAND_A) != 0;
}

static int on_wiphy(struct nl_msg *msg, void *arg)
{
	struct channel_dump *dump = arg;
	struct nlmsghdr *nlh = nlmsg_hdr(msg);
	struct nlattr *attrs[NL80211_ATTR_MAX + 1];

	/* 本机只有一个 wiphy，取第一个就够了。 */
	if (dump->seen ||
	    genlmsg_parse(nlh, 0, attrs, NL80211_ATTR_MAX, NULL) < 0) {
		return NL_SKIP;
	}
	if (attrs[NL80211_ATTR_WIPHY_BANDS] == NULL) {
		return NL_SKIP;
	}
	dump->seen = true;

	struct nlattr *band;
	int rem_band;
	nla_for_each_nested(band, attrs[NL80211_ATTR_WIPHY_BANDS], rem_band) {
		struct nlattr *freqs = nla_find(nla_data(band), nla_len(band),
						NL80211_BAND_ATTR_FREQS);
		if (freqs == NULL) {
			continue;
		}
		struct nlattr *entry;
		int rem_entry;
		nla_for_each_nested(entry, freqs, rem_entry) {
			int freq = 0;
			bool no_ir = false;
			struct nlattr *field;
			int rem_field;

			nla_for_each_nested(field, entry, rem_field) {
				switch (nla_type(field)) {
				case NL80211_FREQUENCY_ATTR_FREQ:
					freq = (int) *((uint32_t *) nla_data(field));
					break;
				case NL80211_FREQUENCY_ATTR_NO_IR:
					no_ir = true;
					break;
				default:
					break;
				}
			}
			if (freq == 0 || !keep_freq(freq, no_ir, dump->band)) {
				continue;
			}
			if (dump->count < dump->max) {
				dump->freqs[dump->count] = freq;
			}
			dump->count++;
		}
	}
	return NL_SKIP;
}

static int on_finish(struct nl_msg *msg, void *arg)
{
	(void) msg;
	bool *done = arg;
	*done = true;
	return NL_SKIP;
}

bool nl80211_list_channels(struct nl80211 *nl, int band, int max, int *freqs, int *count)
{
	struct nl_msg *msg = nlmsg_alloc();
	if (msg == NULL) {
		return false;
	}
	if (genlmsg_put(msg, NL_AUTO_PORT, NL_AUTO_SEQ, nl->family, 0, NLM_F_DUMP,
			NL80211_CMD_GET_WIPHY, 0) == NULL) {
		nlmsg_free(msg);
		return false;
	}

	struct channel_dump dump = {
		.band = band,
		.max = max,
		.freqs = freqs,
	};
	bool done = false;
	nl_socket_modify_cb(nl->sock, NL_CB_VALID, NL_CB_CUSTOM, on_wiphy, &dump);
	nl_socket_modify_cb(nl->sock, NL_CB_FINISH, NL_CB_CUSTOM, on_finish, &done);

	int rc = nl_send_auto(nl->sock, msg);
	nlmsg_free(msg);
	if (rc < 0) {
		LOGE("请求 WIPHY 失败：%s", strerror(-rc));
		return false;
	}
	while (!done) {
		rc = nl_recvmsgs_default(nl->sock);
		if (rc < 0) {
			LOGE("读取 WIPHY 失败：%s", strerror(-rc));
			return false;
		}
	}
	if (!dump.seen) {
		LOGE("内核没有返回 WIPHY");
		return false;
	}
	*count = dump.count;
	return true;
}
