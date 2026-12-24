#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail

for dir in /usr/src/dby-w09-*/; do
	conf="$dir/dkms.conf"
	[[ -f $conf ]] || continue
	read -r package version < <(
		sh -c '. "$1"; printf "%s %s\n" "$PACKAGE_NAME" "$PACKAGE_VERSION"' _ "$conf"
	)
	if [[ -z ${package} || -z ${version} ]]; then
		echo "dby-w09-dkms: ${conf} 缺 PACKAGE_NAME 或 PACKAGE_VERSION" >&2
		exit 1
	fi
	registered=$(dkms status -m "${package}" -v "${version}" || :)
	if [[ -n ${registered} ]]; then
		continue
	fi
	echo "dby-w09-dkms: 登记 ${package}/${version}"
	dkms add -m "${package}" -v "${version}"
done
