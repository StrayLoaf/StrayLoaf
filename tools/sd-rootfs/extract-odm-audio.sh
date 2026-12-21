#!/bin/bash
set -euo pipefail

SRC=${1:-/dev/disk/by-partlabel/super}
DEST=/etc/loaf-smartpa
TMP=$(mktemp -d /var/tmp/odm-audio.XXXXXX)
trap 'rm -rf "$TMP"' EXIT

lpunpack -p odm "$SRC" "$TMP"
IMG=$(ls "$TMP"/odm*.img | head -n 1)
fsck.erofs --extract="$TMP/root" "$IMG"
install -d -m 0755 "$DEST"
install -m 0644 "$TMP"/root/etc/audio/nxp/tfa9874_0_configs.xml \
	"$TMP"/root/etc/audio/nxp/tfa9874_1_configs.xml \
	"$TMP"/root/etc/audio/nxp/tfa9874_2_configs.xml \
	"$TMP"/root/etc/audio/nxp/tfa9874_3_configs.xml "$DEST/"
echo "已提取到 $DEST"
