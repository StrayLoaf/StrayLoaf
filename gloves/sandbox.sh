#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# 用户命名空间内的假 root 环境：把 rootfs 需要的伪文件系统就位，再执行命令。
#
# 用法: sandbox.sh [--no-mounts] [--keyrings <dir>] [--rootfs <dir>] <command> [args...]
#
# --no-mounts  只建立命名空间与 binfmt 沙箱，跳过 proc/dev/run/tmp（打包与清理用）
# --keyrings   把 <dir> 只读挂到 /usr/share/pacman/keyrings，供 pacman-key --populate 使用
# --rootfs     目标根目录；给出时在其下挂载伪文件系统，并在退出时全部卸载
#
# 挂载清单参照 arch-chroot 的 unshare 模式（arch-install-scripts，GPL-2.0），
# 本项目按同一思路独立实现：逐项卸载，失败时延迟卸载。
set -euo pipefail

with_mounts=1
keyrings=""
rootfs=""

while [[ $# -gt 0 ]]; do
  case $1 in
    --no-mounts) with_mounts=0; shift ;;
    --keyrings) keyrings=$2; shift 2 ;;
    --rootfs) rootfs=$2; shift 2 ;;
    --) shift; break ;;
    *) break ;;
  esac
done

[[ $# -gt 0 ]] || { echo "sandbox.sh: 缺少命令" >&2; exit 2; }

mounts=()
bm=""

teardown() {
  local i
  for ((i=${#mounts[@]}-1; i>=0; i--)); do
    umount -R "${mounts[i]}" 2>/dev/null || umount -l "${mounts[i]}" 2>/dev/null || true
  done
  if [[ -n $bm ]]; then
    umount -l "$bm" 2>/dev/null || true
    rm -rf "$bm"
  fi
}

trap teardown EXIT

# 沙箱化的 binfmt_misc：只影响本挂载命名空间，注册静态 qemu 后 chroot 内可直接执行 aarch64 程序
bm=$(mktemp -d)
if ! mount -t binfmt_misc binfmt_misc "$bm" 2>/dev/null; then
  echo "sandbox.sh: 内核不允许在用户命名空间挂载 binfmt_misc（需 6.7 以上）" >&2
  exit 3
fi
printf '%s\n' ':qemu-aarch64:M::\x7fELF\x02\x01\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x02\x00\xb7\x00:\xff\xff\xff\xff\xff\xff\xff\x00\xff\xff\xff\xff\xff\xff\xff\xff\xfe\xff\xff\xff:/usr/bin/qemu-aarch64-static:F' > "$bm/register"

if [[ -n $keyrings ]]; then
  [[ -d /usr/share/pacman/keyrings ]] || {
    echo "sandbox.sh: 宿主机缺少 /usr/share/pacman/keyrings，无法挂载 keyring" >&2
    exit 4
  }
  mount --bind "$keyrings" /usr/share/pacman/keyrings
  mounts+=("/usr/share/pacman/keyrings")
  mount -o remount,ro,bind /usr/share/pacman/keyrings
fi

if (( with_mounts )); then
  [[ -n $rootfs ]] || { echo "sandbox.sh: 挂载模式需要 --rootfs" >&2; exit 5; }
  [[ -d $rootfs ]] || { echo "sandbox.sh: rootfs 目录缺失: $rootfs" >&2; exit 6; }
  mkdir -p "$rootfs"/{proc,sys,dev,run,tmp}
  mount -t proc proc "$rootfs/proc" -o nosuid,noexec,nodev
  mounts+=("$rootfs/proc")
  mount --rbind /sys "$rootfs/sys"
  mounts+=("$rootfs/sys")
  for node in full null random tty urandom zero; do
    touch "$rootfs/dev/$node"
    mount --bind "/dev/$node" "$rootfs/dev/$node"
    mounts+=("$rootfs/dev/$node")
  done
  ln -sfn /proc/self/fd "$rootfs/dev/fd"
  ln -sfn /proc/self/fd/0 "$rootfs/dev/stdin"
  ln -sfn /proc/self/fd/1 "$rootfs/dev/stdout"
  ln -sfn /proc/self/fd/2 "$rootfs/dev/stderr"
  mount -t tmpfs run "$rootfs/run" -o nosuid,nodev,mode=0755
  mounts+=("$rootfs/run")
  mount -t tmpfs tmp "$rootfs/tmp" -o mode=1777,nodev,nosuid
  mounts+=("$rootfs/tmp")
fi

"$@"
