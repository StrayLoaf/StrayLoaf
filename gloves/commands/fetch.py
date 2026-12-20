# SPDX-License-Identifier: GPL-3.0-or-later
"""gloves fetch：同步 ingredient 源码，补齐 pantry 二进制材料。

来源有 `git`、`tarball`、`prebuilt` 与 `local`。tarball 缺少校验值时一次列全后终止，
滚动归档用 ``--allow-unpinned`` 放行。
"""

from __future__ import annotations

import os
import re
import shutil
import stat
import subprocess
import tarfile
import time
import zipfile
from collections.abc import Callable
from dataclasses import dataclass
from pathlib import Path, PurePosixPath
from urllib.parse import urlparse

import oven
from gloves import download, pantry, place

from ..digest import hash_file
from ..errors import GlovesError, RecipeError, UsageError
from ..layout import Layout
from ..lock import build_lock
from ..progress import Progress, human_duration, human_size
from ..recipe import Recipe, load_recipe
from ..ui import Ui

GIT_PROGRESS = re.compile(r"Receiving objects:\s+(\d+)%")
GIT_RATE = re.compile(r"Receiving objects:.*?([\d.]+)\s+([KMG]iB)/s")
GIT_LOW_SPEED_LIMIT = 1024
ARCHIVE_SUFFIXES = (
    ".tar.zst",
    ".tar.xz",
    ".tar.bz2",
    ".tar.gz",
    ".tar",
    ".tgz",
    ".zip",
    ".xz",
    ".gz",
)


@dataclass
class Stats:
    changed: int = 0
    downloaded: int = 0
    total: int = 0
    index: int = 0

    def step(self) -> str:
        self.index += 1
        return f"[{self.index}/{self.total}]"


@dataclass(frozen=True)
class Options:
    """影响同步行为的开关，随调用往下传。"""

    force: bool = False
    allow_unpinned: bool = False
    timeout: int = download.DEFAULT_TIMEOUT


def run(layout: Layout, ui: Ui, args) -> int:
    started = time.monotonic()
    recipe = load_recipe(layout, args.recipe, hal=args.hal)
    oven.validate(layout, recipe)
    ui.step(f"配方 {recipe.name}: 内核 {recipe.kernel_flavor}，libc {recipe.libc}")
    if recipe.prebuilt_units():
        ui.info(f"构建途径 {recipe.hal}，涉及 {len(recipe.prebuilt_units())} 个自编单元")
    stats = Stats()
    ingredient_count = len(recipe.active_ingredients())
    pantry_count = len(recipe.inputs.get("pantry", []) or [])
    stats.total = ingredient_count + pantry_count
    materials = _materials(recipe, args.material)
    options = Options(
        force=args.force,
        allow_unpinned=args.allow_unpinned,
        timeout=download.timeout(),
    )
    _check_pins(recipe, ui, options.allow_unpinned)
    with build_lock(layout, ui):
        _ingredients(layout, recipe, ui, options, stats)
        _pantry(layout, recipe, ui, options.force, stats, materials)
    elapsed = human_duration(time.monotonic() - started)
    summary = f"fetch: 完成，{stats.changed} 项有更新"
    if stats.downloaded:
        summary += f"，下载 {human_size(stats.downloaded)}"
    ui.task(f"{summary}，用时 {elapsed}")
    return 0


def _ingredients(layout: Layout, recipe: Recipe, ui: Ui, options: Options, stats: Stats) -> None:
    for role, spec in recipe.active_ingredients().items():
        if not isinstance(spec, dict):
            raise RecipeError(f"ingredient/{role} 的声明须为映射")
        source = str(spec.get("source", ""))
        version = recipe.ingredient_version(role)
        label = f"ingredient/{role}/{version}"
        target = layout.ingredient_tree(role, version)
        ui.task(f"{stats.step()} {label}（{source or '?'}）")
        if source == "git":
            changed = _git(label, spec, target, ui, options, stats)
        elif source == "tarball":
            changed = _tarball(layout, label, spec, target, ui, options, stats)
        elif source == "local":
            changed = _local(layout, label, spec, target, ui)
        elif source == "prebuilt":
            if spec.get("artifacts"):
                changed = _prebuilt(layout, label, spec, target, ui, options, stats)
            else:
                if not target.is_dir():
                    raise RecipeError(f"{label} 标记为 prebuilt，请先放置到 {target}")
                ui.task(f"{label}: prebuilt 就绪（{human_size(_dir_bytes(target))}）")
                changed = False
        else:
            raise RecipeError(f"{label} 的 source 未知: {source!r}")
        stats.changed += int(changed)


def _git(label: str, spec: dict, target: Path, ui: Ui, options: Options, stats: Stats) -> bool:
    url = str(spec.get("url", ""))
    ref = str(spec.get("ref", ""))
    if not url or not ref:
        raise RecipeError(f"{label} 的 git 来源缺少 url 或 ref")
    ui.info(f"git {url} @ {ref}")

    if not (target / ".git").is_dir():
        if target.exists():
            raise RecipeError(f"{label} 目录已存在且不是 git 工作树: {target}")
        target.parent.mkdir(parents=True, exist_ok=True)
        code = _git_stream(
            ["clone", "--progress", "--depth", "1", "--branch", ref, url, str(target)],
            ui,
            label,
            options.timeout,
        )
        if code != 0:
            ui.debug("浅克隆未成功，改用完整克隆")
            if target.exists():
                shutil.rmtree(target)
            _git_stream_or_fail(
                ["clone", "--progress", url, str(target)], ui, label, options.timeout
            )
            _git_or_fail(["-C", str(target), "checkout", "--quiet", ref])
        _ensure_submodules(target, spec, ui, label, options.timeout)
        size = _dir_bytes(target)
        ui.task(f"{label}: 克隆完成（{human_size(size)}）")
        stats.downloaded += size
        return True

    head = _git_or_fail(["-C", str(target), "rev-parse", "HEAD"]).strip()
    wanted = _resolve_ref(target, ref)
    if options.force or head != wanted:
        checkout = _fetch_ref(target, ref, ui, label, options.timeout)
        _git_or_fail(["-C", str(target), *checkout])
        head = _git_or_fail(["-C", str(target), "rev-parse", "HEAD"]).strip()
        _ensure_submodules(target, spec, ui, label, options.timeout)
        ui.task(f"{label}: checkout {ref} → {head[:12]}")
        return True
    if _ensure_submodules(target, spec, ui, label, options.timeout):
        ui.task(f"{label}: 子模组已补齐（{head[:12]}）")
        return True
    ui.task(f"{label}: 就绪（{head[:12]}，{human_size(_dir_bytes(target))}）")
    return False


def _ensure_submodules(target: Path, spec: dict, ui: Ui, label: str, limit: int) -> bool:
    """检出之后补齐子模组，返回本轮是否真的拉取。

    edk2-msm 一类树把整套构建依赖放在子模组里，缺少一份即编译失败。判定先在本地做：
    ``git submodule status`` 里以 ``-`` 开头的行是尚未检出的项，全部就位时不访问远端。
    拉取沿用父仓库的 ``--depth 1`` 与慢速中止参数，进度同样走 ``_git_stream``。
    """
    if not spec.get("submodules"):
        return False
    status = _git_or_fail(["-C", str(target), "submodule", "status", "--recursive"])
    if not any(line.startswith("-") for line in status.splitlines()):
        return False
    _git_stream_or_fail(
        ["-C", str(target), "submodule", "update", "--init", "--recursive", "--depth", "1"],
        ui,
        label,
        limit,
    )
    ui.debug(f"{label} 的子模组已检出")
    return True


def _fetch_ref(target: Path, ref: str, ui: Ui, label: str, limit: int) -> list[str]:
    """只挑声明的那一个 ref，返回随后的 checkout 参数。

    浅克隆里新 ref 不继承已有的浅边界，``--tags`` 会把远端全部 tag 背后的完整历史一并请求
    （ACK 一类仓库即数百万个对象）。这里用一次 ``ls-remote`` 判定 ref 的种类，仅同步它本身。
    """
    remote = _remote_ref(target, ref)
    if remote.startswith("refs/tags/"):
        refspec = f"+{remote}:{remote}"
        checkout = ["checkout", "--quiet", "--detach", remote]
    elif remote.startswith("refs/heads/"):
        tracking = f"refs/remotes/origin/{ref}"
        refspec = f"+{remote}:{tracking}"
        checkout = ["checkout", "--quiet", "-B", ref, tracking]
    else:
        tracking = f"refs/remotes/origin/{ref}"
        refspec = f"+{remote}:{tracking}"
        checkout = ["checkout", "--quiet", "--detach", tracking]
    _git_stream_or_fail(
        [
            "-C",
            str(target),
            "fetch",
            "--progress",
            "--depth",
            "1",
            "--no-tags",
            "origin",
            refspec,
        ],
        ui,
        label,
        limit,
    )
    return checkout


def _remote_ref(target: Path, ref: str) -> str:
    """查询一次远端，返回 ref 的全名；同名分支与 tag 并存时优先分支。"""
    result = _git_command(["-C", str(target), "ls-remote", "--exit-code", "--refs", "origin", ref])
    if result.returncode != 0:
        detail = (result.stderr or result.stdout).strip()
        raise GlovesError(f"远端没有 {ref}: {detail}")
    names = []
    for line in result.stdout.splitlines():
        _sha, _, name = line.partition("\t")
        if name:
            names.append(name)
    for candidate in (f"refs/heads/{ref}", f"refs/tags/{ref}"):
        if candidate in names:
            return candidate
    if names:
        return names[0]
    raise GlovesError(f"远端没有 {ref}")


def _git_network_argv(limit: int) -> list[str]:
    """git 的慢速中止参数：速率持续低于 ``GIT_LOW_SPEED_LIMIT`` 达 ``limit`` 秒即退出。"""
    return [
        "-c",
        f"http.lowSpeedLimit={GIT_LOW_SPEED_LIMIT}",
        "-c",
        f"http.lowSpeedTime={limit}",
    ]


def _git_stream(argv: list[str], ui: Ui, label: str, limit: int) -> int:
    """执行 git 命令并把它 stderr 上的进度转成单行进度条。"""
    process = subprocess.Popen(
        ["git", *_git_network_argv(limit), *argv],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        text=True,
        bufsize=1,
    )
    progress = Progress(ui, label, total=100)
    assert process.stderr is not None
    tail: list[str] = []
    for raw in process.stderr:
        for line in raw.replace("\r", "\n").splitlines():
            if line.strip():
                tail.append(line.strip())
                del tail[:-5]
            percent = GIT_PROGRESS.search(line)
            if percent:
                rate_match = GIT_RATE.search(line)
                rate = (
                    float(rate_match.group(1))
                    * {"KiB": 1024, "MiB": 1 << 20, "GiB": 1 << 30}[rate_match.group(2)]
                    if rate_match
                    else None
                )
                progress.update(int(percent.group(1)), 100, rate)
    code = process.wait()
    if code == 0:
        progress.finish(note="完成", done=100)
    return code


def _git_stream_or_fail(argv: list[str], ui: Ui, label: str, limit: int) -> None:
    code = _git_stream(argv, ui, label, limit)
    if code != 0:
        raise GlovesError(f"git {' '.join(argv)} 失败（退出码 {code}）")


def _resolve_ref(target: Path, ref: str) -> str:
    result = _git_command(["-C", str(target), "rev-parse", f"{ref}^{{commit}}"])
    return result.stdout.strip() if result.returncode == 0 else ""


def _git_command(argv: list[str]) -> subprocess.CompletedProcess:
    return subprocess.run(["git", *argv], capture_output=True, text=True, check=False)


def _git_or_fail(argv: list[str]) -> str:
    result = _git_command(argv)
    if result.returncode != 0:
        raise GlovesError(f"git {' '.join(argv)} 失败: {(result.stderr or result.stdout).strip()}")
    return result.stdout


def _tarball(
    layout: Layout, label: str, spec: dict, target: Path, ui: Ui, options: Options, stats: Stats
) -> bool:
    url = str(spec.get("url", ""))
    algorithm, expected = _declared_hash(label, spec)
    if not url:
        raise RecipeError(f"{label} 的 tarball 来源缺少 url")
    if not expected and not options.allow_unpinned:
        raise RecipeError(f"{label} 的 tarball 来源未声明 sha256 或 hash")
    staging = layout.ingredient / f".unpack-{label.replace('/', '-')}"
    if staging.exists():
        ui.warn(f"{label}: 上一次解包未完成（{staging.name}），重新解包")
    elif target.is_dir() and not options.force:
        ui.task(f"{label}: 就绪（{human_size(_dir_bytes(target))}）")
        return False

    cache = layout.ingredient / ".cache"
    cache.mkdir(parents=True, exist_ok=True)
    suffixes = _archive_suffix(url)
    stem = Path(urlparse(url).path).name
    if suffixes and stem.endswith(suffixes):
        stem = stem[: -len(suffixes)]
    archive = cache / f"{expected or stem or 'download'}{suffixes}"
    if not archive.is_file():
        stats.downloaded += download.fetch(url, archive, ui, label)
    if expected:
        actual = hash_file(archive, algorithm)
        if actual != expected:
            raise GlovesError(f"下载的归档哈希不符: {archive}: {actual} != {expected}")

    if staging.exists():
        _remove_tree(staging)
    staging.mkdir(parents=True)
    try:
        _unpack(archive, staging)
    except GlovesError:
        _remove_tree(staging)
        raise
    except (OSError, tarfile.TarError, ValueError) as exc:
        _remove_tree(staging)
        raise GlovesError(f"归档解包失败: {archive}: {exc}") from exc

    entries = list(staging.iterdir())
    strip_top = bool(spec.get("strip_top", True))
    if target.exists():
        _remove_tree(target)
    target.parent.mkdir(parents=True, exist_ok=True)
    if strip_top and len(entries) == 1 and entries[0].is_dir():
        entries[0].rename(target)
        _remove_tree(staging)
    else:
        staging.rename(target)
    ui.task(f"{label}: 解包完成 → {target}（{human_size(_dir_bytes(target))}）")
    return True


EXTRACTED_ARTIFACTS = {
    "kernel-headers.tar.gz": "headers",
    "system_dlkm_staging_archive.tar.gz": "system_dlkm",
}
EXTRACTED_MARKERS = {
    "headers": "include/generated/autoconf.h",
    "system_dlkm": "flatten/lib/modules",
}


def _prebuilt(
    layout: Layout,
    label: str,
    spec: dict,
    target: Path,
    ui: Ui,
    options: Options,
    stats: Stats,
) -> bool:
    """按配方逐项下载 GKI 产物，校验 SHA256 后解包到 ingredient 树。"""
    url = str(spec.get("url") or "")
    artifacts = spec.get("artifacts")
    if not isinstance(artifacts, dict) or not artifacts:
        raise RecipeError(f"{label} 的 prebuilt 来源缺少 artifacts")
    if not url:
        raise RecipeError(f"{label} 的 prebuilt 来源缺少 url")
    if not options.force and _prebuilt_ready(target, artifacts):
        ui.task(f"{label}: prebuilt 就绪（{human_size(_dir_bytes(target))}）")
        return False

    cache = layout.ingredient / ".cache" / "prebuilt"
    cache.mkdir(parents=True, exist_ok=True)
    downloaded = 0
    for name, expected in artifacts.items():
        archive = cache / f"{expected}-{name}"
        if not archive.is_file() or hash_file(archive, "sha256") != expected:
            archive.unlink(missing_ok=True)
            source = f"{url.rstrip('/')}/{name}"
            size = download.fetch(source, archive, ui, f"{label}/{name}")
            downloaded += size
        actual = hash_file(archive, "sha256")
        if actual != expected:
            archive.unlink(missing_ok=True)
            raise GlovesError(
                f"下载的 prebuilt 产物哈希不符: {label}/{name}: {actual} != {expected}"
            )
    stats.downloaded += downloaded

    staging = layout.ingredient / f".unpack-{label.replace('/', '-')}"
    if staging.exists():
        _remove_tree(staging)
    staging.mkdir(parents=True)
    try:
        for name in artifacts:
            archive = cache / f"{artifacts[name]}-{name}"
            directory = EXTRACTED_ARTIFACTS.get(name)
            if directory is None:
                shutil.copyfile(archive, staging / name)
                continue
            _unpack_prebuilt(archive, staging, directory)
        if target.exists():
            _remove_tree(target)
        target.parent.mkdir(parents=True, exist_ok=True)
        staging.rename(target)
    except GlovesError:
        _remove_tree(staging)
        raise
    except (OSError, tarfile.TarError, ValueError) as exc:
        _remove_tree(staging)
        raise GlovesError(f"prebuilt 产物解包失败: {label}: {exc}") from exc
    ui.task(f"{label}: prebuilt 完成，{len(artifacts)} 项（{human_size(_dir_bytes(target))}）")
    return True


def _unpack_prebuilt(archive: Path, staging: Path, directory: str) -> None:
    work = staging / f".{directory}-unpack"
    if work.exists():
        _remove_tree(work)
    work.mkdir(parents=True)
    _unpack(archive, work)
    entries = list(work.iterdir())
    destination = staging / directory
    destination.parent.mkdir(parents=True, exist_ok=True)
    if directory == "headers" and len(entries) == 1 and entries[0].is_dir():
        entries[0].rename(destination)
        _remove_tree(work)
    else:
        work.rename(destination)


def _prebuilt_ready(target: Path, artifacts: dict) -> bool:
    if not target.is_dir():
        return False
    for name, expected in artifacts.items():
        directory = EXTRACTED_ARTIFACTS.get(name)
        if directory is not None:
            marker = EXTRACTED_MARKERS.get(directory)
            if not (target / directory).is_dir():
                return False
            if marker and not (target / directory / marker).exists():
                return False
            continue
        path = target / name
        if not path.is_file() or hash_file(path, "sha256") != expected:
            return False
    return True


def _remove_tree(path: Path) -> None:
    """删除目录树，遇到只读目录先补写权限。

    归档里的目录可能缺少写权限（``etc/ca-certificates/extracted/cadir`` 一类的 0555），
    而删除子项需要父目录可写。失败项与其父目录都补上属主写权限再重试；属主不是当前
    用户时重试会再次失败，错误照常上抛。
    """

    def retry(function, target: str, error: BaseException) -> None:
        if not isinstance(error, PermissionError):
            raise error
        for candidate in (Path(target).parent, Path(target)):
            try:
                os.chmod(candidate, stat.S_IRWXU)
            except OSError:
                continue
        function(target)

    shutil.rmtree(path, onexc=retry)


def _archive_suffix(url: str) -> str:
    """读归档的已知后缀，供缓存文件名与解包器识别格式。"""
    name = Path(urlparse(url).path).name
    for suffix in ARCHIVE_SUFFIXES:
        if name.endswith(suffix):
            return suffix
    return ".tar"


def _declared_hash(label: str, spec: dict) -> tuple[str, str]:
    """解析 tarball 的校验声明，返回 ``(算法, 期望值)``；未声明时期望值为空串。"""
    declared = spec.get("hash")
    if declared:
        algorithm, _, expected = str(declared).partition(":")
        if not expected:
            raise RecipeError(f"{label} 的 hash 字段格式错误: {declared}")
        return algorithm, expected
    return "sha256", str(spec.get("sha256", ""))


def _check_pins(recipe: Recipe, ui: Ui, allow_unpinned: bool) -> None:
    """tarball 来源须声明 sha256 或 hash，未固定的条目一次列全。

    哈希是这份源码可复现的唯一依据：没有它，同一份配方在不同时间获取的内容可以不同，
    crumb 里的版本也就无从比对。滚动归档（例如 ALARM 的 latest）确实无法固定哈希，
    这类来源由 ``--allow-unpinned`` 显式放行，绕过校验这件事因此留在命令历史里。
    """
    unpinned = []
    for role, spec in (recipe.inputs.get("ingredient") or {}).items():
        if not isinstance(spec, dict) or spec.get("source") != "tarball":
            continue
        label = f"ingredient/{role}/{spec.get('version', '?')}"
        if _declared_hash(label, spec)[1]:
            continue
        unpinned.append(f"  {label:32} {spec.get('url', '?')}")
    if not unpinned:
        return
    if allow_unpinned:
        ui.warn(f"{len(unpinned)} 项 tarball 来源未声明哈希，内容未经校验")
        return
    raise GlovesError(
        "以下 tarball 来源未声明哈希，无法保证可复现:\n"
        + "\n".join(unpinned)
        + "\n给出 sha256 或 hash，或用 --allow-unpinned 放行滚动归档"
    )


def _unpack(archive: Path, target: Path) -> None:
    """解包归档到 target。

    发行版 rootfs 里有指向绝对位置的符号链接（``/etc/mtab`` → ``/proc/mounts``），链接
    目标因此不检查。要约束的是写入位置：成员名与硬链接目标都限制在 target 内，且后续
    成员不得穿过包内符号链接写到外面（绝对链接在 target 之外时，``link/子项`` 这类成员
    会把内容写到链接指向的真实目录）。
    """
    if tarfile.is_tarfile(archive):
        with tarfile.open(archive, "r:*") as bundle:
            bundle.extractall(target, filter=_member_filter(target, archive))
        return
    _unpack_zip(archive, target)


def _member_filter(
    target: Path, archive: Path
) -> Callable[[tarfile.TarInfo, str], tarfile.TarInfo]:
    root = target.resolve()

    def guard(member: tarfile.TarInfo, dest: str) -> tarfile.TarInfo:
        name = member.name.lstrip("/")
        if not PurePosixPath(name).parts:
            return member
        _reject_escape(name, member, archive)
        if member.islnk():
            _reject_escape(member.linkname.lstrip("/"), member, archive)
        if member.ischr() or member.isblk():
            raise GlovesError(f"归档含设备节点，拒绝解包: {member.name}（{archive}）")
        landing = Path(dest, name)
        parent = landing.parent.resolve()
        if parent != root and root not in parent.parents:
            raise GlovesError(f"归档成员穿过符号链接写到解包目录外: {member.name}（{archive}）")
        return member

    return guard


def _reject_escape(name: str, member: tarfile.TarInfo, archive: Path) -> None:
    if any(part == ".." for part in PurePosixPath(name).parts):
        raise GlovesError(f"归档成员名越界: {member.name}（{archive}）")


def _unpack_zip(archive: Path, target: Path) -> None:
    """zip 逐成员解包，成员名同样不得越界。"""
    try:
        with zipfile.ZipFile(archive) as bundle:
            for info in bundle.infolist():
                if any(part == ".." for part in PurePosixPath(info.filename.lstrip("/")).parts):
                    raise GlovesError(f"归档成员名越界: {info.filename}（{archive}）")
                bundle.extract(info, target)
    except zipfile.BadZipFile as exc:
        raise GlovesError(
            f"归档格式无法识别: {archive}，改用 tar.gz、tar.xz、tar.zst 或 zip"
        ) from exc


def _local(layout: Layout, label: str, spec: dict, target: Path, ui: Ui) -> bool:
    """核对 local 来源就位，不向 ingredient 复制。

    local 源码留在配方目录，prepare 直接读取。早先的写法把它复制成
    ``ingredient/<角色>/<版本>``，只在缺件时复制；配方一侧改动之后 ingredient 仍是旧副本，
    prepare 展开旧副本并按旧指纹判定复用，改动因此被静默丢弃。
    """
    declared = spec.get("path")
    if not isinstance(declared, str) or not declared:
        raise RecipeError(f"{label} 的 local 来源缺少 path")
    source = layout.local_source(declared)
    if not source.is_dir():
        raise RecipeError(f"{label} 的 local 来源缺失: {source}")
    shown = source.relative_to(layout.root) if source.is_relative_to(layout.root) else source
    ui.task(f"{label}: 就地读取 {shown}")
    if target.is_dir():
        stale = target.relative_to(layout.root)
        ui.info(f"{label}: {stale} 是旧副本，已不再使用，可自行删除")
    return False


def _dir_bytes(path: Path) -> int:
    total = 0
    for root, _directories, files in os.walk(path):
        for entry in files:
            try:
                total += (Path(root) / entry).stat().st_size
            except OSError:
                continue
    return total


def _materials(recipe: Recipe, pairs: list[str] | None) -> dict[str, Path]:
    """把 ``--material key=path`` 展开成材料目录，拼写与配方声明的键一致。"""
    known = {"images", "edl", "ota", "files", "host"} | set(recipe.inputs.get("material") or {})
    materials: dict[str, Path] = {}
    for pair in pairs or []:
        key, sep, value = pair.partition("=")
        if not sep or not key or not value:
            raise UsageError(f"--material 需要 key=path 形式，收到 {pair!r}")
        if key not in known:
            raise UsageError(f"--material 的键未知: {key}，可选 {', '.join(sorted(known))}")
        materials[key] = Path(value).expanduser()
    return materials


def _pantry(
    layout: Layout,
    recipe: Recipe,
    ui: Ui,
    force: bool,
    stats: Stats,
    materials: dict[str, Path],
) -> None:
    items = recipe.inputs.get("pantry", []) or []
    _reset_overlay(layout, recipe, ui)
    entries = pantry.entry_destinations(layout, recipe)
    for item in items:
        object_id = str(item.get("id", ""))
        if not object_id:
            raise RecipeError("pantry 条目缺少 id")
        dest = pantry.destination(layout, recipe, item)
        others = {key: value for key, value in entries.items() if key != object_id}
        state = pantry.step_fingerprint(layout, recipe, item, others)
        recorded = pantry.read_state(layout, recipe, object_id)
        if dest.path.exists() and not force:
            pantry.verify_hash(dest.path, item, ui)
            if recorded is not None and recorded.get("fingerprint") == state["fingerprint"]:
                ui.task(f"pantry/{object_id}: 就绪（{_placed_size(dest.path)}）")
                continue
            reason = "尚无指纹记录" if recorded is None else "引用的输入已变"
            ui.info(f"pantry/{object_id}: {reason}，重新生成")

        ui.task(f"{stats.step()} pantry/{object_id}（{item.get('from', '?')}）")
        workdir = layout.pantry_dir(recipe.device) / ".work" / object_id
        if workdir.exists():
            shutil.rmtree(workdir)
        try:
            produced = pantry.extract(
                layout,
                recipe,
                item,
                workdir,
                ui,
                materials,
                others,
            )
            if produced.is_dir():
                if dest.path.exists():
                    shutil.rmtree(dest.path)
                place.place_tree(produced, dest.path)
            else:
                if dest.directory:
                    raise RecipeError(
                        f"pantry/{object_id} 的 target 以斜杠结尾，但来源解出了单个文件: "
                        f"{dest.path}"
                    )
                if produced.resolve() != dest.path.resolve():
                    place.place_file(produced, dest.path)
        finally:
            shutil.rmtree(workdir, ignore_errors=True)
        pantry.verify_hash(dest.path, item, ui)
        pantry.write_state(layout, recipe, object_id, state)
        stats.changed += 1
        ui.info(f"pantry/{object_id}  {_placed_size(dest.path)}")


def _reset_overlay(layout: Layout, recipe: Recipe, ui: Ui) -> None:
    """pantry 一侧的 ramdisk 覆盖层整目录重建。

    那些树会原样合进 ramdisk。条目改名或删除后残留的旧文件既占体积，来源也无从追溯，
    因此每轮按声明的条目重新写入一遍。配方目录一侧的覆盖层由配方自己维护，不清理。
    """
    for name in oven.ramdisk.overlays(recipe):
        if (recipe.path.parent / name).is_dir():
            continue
        root = layout.pantry_dir(recipe.device) / name
        if not root.is_dir():
            continue
        ui.debug(f"重建覆盖层 {root}")
        shutil.rmtree(root)


def _placed_size(path: Path) -> str:
    return human_size(_dir_bytes(path) if path.is_dir() else path.stat().st_size)
