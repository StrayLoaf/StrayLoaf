#!/system/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu
root=/vendor/lib/modules
release=
for candidate in "$root"/*; do
    if [ -r "$candidate/modules.load" ]; then
        release=$candidate
        break
    fi
done
[ -n "$release" ] || exit 0
if ! /vendor/bin/modprobe --all="$release/modules.load" > /dev/kmsg 2>&1; then
    echo "strayloaf-dlkm: modprobe failed for $release" > /dev/kmsg || true
    exit 1
fi
