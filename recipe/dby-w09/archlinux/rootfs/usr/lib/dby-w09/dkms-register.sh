#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# 把 /usr/src/dby-w09-* 下的树外源码登记进 DKMS。
#
# 烘焙时已经交叉编译出本内核的模块并装进 /usr/lib/modules/<版本>/updates/dkms/，
# 这里不重编，只把源码树登记进 DKMS 的库：内核包升版之后，Arch 的 dkms 钩子会按
# 登记记录为每个新内核重编一遍树外模块，模块因此与发行版内核保持同步。
set -euo pipefail

for dir in /usr/src/dby-w09-*/; do
	conf="$dir/dkms.conf"
	[[ -f $conf ]] || continue
	# dkms.conf 是 shell 赋值文件，交给 sh 求值比自写解析器更贴近 DKMS 的行为
	read -r package version < <(
		sh -c '. "$1"; printf "%s %s\n" "$PACKAGE_NAME" "$PACKAGE_VERSION"' _ "$conf"
	)
	if [[ -z ${package} || -z ${version} ]]; then
		echo "dby-w09-dkms: ${conf} 缺 PACKAGE_NAME 或 PACKAGE_VERSION" >&2
		exit 1
	fi
	# dkms status 在未登记时可能以非零退出，输出为空与非零退出都当作尚未登记
	registered=$(dkms status -m "${package}" -v "${version}" || :)
	if [[ -n ${registered} ]]; then
		continue
	fi
	echo "dby-w09-dkms: 登记 ${package}/${version}"
	dkms add -m "${package}" -v "${version}"
done
