// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef STRAYLOAF_WIFI_HAL_NL80211_H
#define STRAYLOAF_WIFI_HAL_NL80211_H

#include <stdbool.h>
#include <stdint.h>

struct nl_sock;

struct nl80211 {
	struct nl_sock *sock;
	int family;
};

bool nl80211_open(struct nl80211 *out);

void nl80211_close(struct nl80211 *nl);

int nl80211_fd(const struct nl80211 *nl);

bool nl80211_set_reg_alpha2(struct nl80211 *nl, const char *alpha2);

bool nl80211_list_channels(struct nl80211 *nl, int band, int max, int *freqs, int *count);

#endif
