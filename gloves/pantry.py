# SPDX-License-Identifier: GPL-3.0-or-later
"""pantry 二进制材料：按配方声明的位置与步骤解出材料。

pantry 存放设备分区、EDL 备份、官方 OTA、主机固件与普通文件。采用哪块材料、封装里的哪个
文件、切出哪一段，皆由配方声明；材料目录里没有目标文件时在终端询问，脚本化运行用
``--material <key>=<路径>`` 预置。
"""

from __future__ import annotations

import bz2
import gzip
import json
import lzma
import os
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import zipfile
from dataclasses import dataclass
from pathlib import Path

from elftools.elf.elffile import ELFFile
from elftools.elf.sections import SymbolTableSection

from . import download
from .digest import BLOCK, hash_file, sha256_bytes, sha256_file, tree_digest
from .errors import GlovesError, NotAvailable, RecipeError
from .layout import Layout
from .recipe import Recipe
from .ui import Ui

SPARSE_MAGIC = bytes.fromhex("3aff26ed")
BOOT_MAGIC = b"ANDROID!"
EXTERNAL_PAYLOAD_TOOL = "payload_dumper"
# 压缩格式按魔数判定，后缀不可靠
INFLATE_MAGIC = (
    (b"\x28\xb5\x2f\xfd", "zstd"),
    (b"\xfd7zXZ\x00", "xz"),
    (b"\x1f\x8b", "gzip"),
    (b"BZh", "bzip2"),
    # lz4 的标准帧与旧式 legacy 帧
    (b"\x04\x22\x4d\x18", "lz4"),
    (b"\x02\x21\x4c\x18", "lz4"),
)
# cpio 的 newc/odc 归档以 ASCII 魔数开头
CPIO_MAGIC = (b"070701", b"070702", b"070707")
AUX = re.compile(r"\{aux:([^}]+)\}")
HOST_ROOT = Path("/usr/lib/firmware")
# linux-firmware 的缺省基地址，配方可用 material.upstream 覆盖
UPSTREAM_BASE = "https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain"
# carve 的块大小；块之间留出标记长度的重叠
CARVE_CHUNK = 1 << 20


@dataclass(frozen=True)
class Blob:
    path: Path
    kind: str  # file | tree | archive | image | ota | ramdisk


@dataclass(frozen=True)
class Destination:
    """条目的输出位置，相对 ``pantry/<设备>/``；``target`` 末尾的斜杠表明这是目录。"""

    path: Path
    directory: bool


def destination(layout: Layout, recipe: Recipe, item: dict) -> Destination:
    """解析条目的输出位置，越界写法在写入之前即被拒绝。"""
    raw = str(item.get("target") or item.get("id") or "").strip()
    if not raw:
        raise RecipeError("pantry 条目缺少 id 与 target，无从确定输出位置")
    base = layout.pantry_dir(recipe.device)
    path = base / raw
    resolved = path.resolve()
    root = base.resolve()
    if resolved != root and root not in resolved.parents:
        raise RecipeError(f"pantry 条目的 target 越出 {base}: {raw}")
    return Destination(path, raw.endswith("/"))


def entry_destinations(layout: Layout, recipe: Recipe) -> dict[str, Path]:
    """显式写了 ``target`` 的条目的 id 到输出位置索引。

    后续条目用 ``file:<id>`` 引用前一条时，pantry 根下的旧产物会先于真正的输出被选中。
    """
    index: dict[str, Path] = {}
    for item in recipe.inputs.get("pantry", []) or []:
        object_id = str(item.get("id") or "")
        if object_id and item.get("target"):
            index[object_id] = destination(layout, recipe, item).path
    return index


def extract(
    layout: Layout,
    recipe: Recipe,
    item: dict,
    workdir: Path,
    ui: Ui,
    materials: dict[str, Path] | None = None,
    entries: dict[str, Path] | None = None,
) -> Path:
    """按步骤从材料解出普通文件或一棵树，返回 workdir 内的结果或目标目录。"""
    workdir.mkdir(parents=True, exist_ok=True)
    current = _locate(layout, recipe, item, ui, materials or {}, entries or {})
    steps = item.get("steps", []) or []
    if current.kind == "tree" and steps:
        raise RecipeError(f"pantry/{item.get('id')} 的目录来源不支持步骤，去掉 steps 段")
    for index, step in enumerate(steps):
        operation = str(step.get("op", ""))
        ui.debug(f"{item.get('id')}: 步骤 {index + 1} {operation}")
        if operation == "extract":
            current = _extract(layout, recipe, current, step, workdir, item, ui)
        elif operation == "carve":
            current = _carve(current, step, workdir, item)
        elif operation == "elf":
            current = _elf(current, step, workdir, item)
        elif operation == "raw":
            current = _raw(current, step, workdir, item)
        elif operation == "inflate":
            current = _inflate(current, step, workdir, item)
        elif operation == "bootimg":
            current = _bootimg(current, step, workdir, item)
        elif operation == "command":
            current = _command(current, step, workdir, item, layout, recipe)
        else:
            raise RecipeError(f"pantry/{item.get('id')} 的步骤操作未知: {operation!r}")

    # ramdisk 是 bootimg 步骤拆出的 cpio 归档：字节已经在盘上，直接当普通文件产出；
    # 要取其中的成员时在这一步之后补一条带 member 的 bootimg 或 extract 步骤
    if current.kind not in {"file", "ramdisk", "tree"}:
        raise RecipeError(
            f"pantry/{item.get('id')} 的步骤未能解出普通文件（当前为 {current.kind}），"
            "补一条 extract、raw 或 command 步骤"
        )
    return current.path


# ----------------------------------------------------------------- 材料核对


def verify_hash(path: Path, item: dict, ui: Ui | None = None) -> None:
    """核对材料是否就位，以及 ``hash: <算法>:<值>`` 声明的内容校验。

    fetch 复用已有材料与 prepare 开烤前核对都经这里，两种场景给出同一份结论。
    """
    object_id = item.get("id", "?")
    if path.is_dir():
        _verify_tree(path, item, object_id, ui)
        return
    if not path.is_file():
        raise RecipeError(f"pantry 条目 {object_id} 缺失: {path}")

    if item.get("tree"):
        raise RecipeError(f"pantry 条目 {object_id} 的 tree 字段只用于目录来源")
    declared = item.get("hash")
    if not declared:
        return
    algorithm, _, expected = str(declared).partition(":")
    if not expected:
        raise RecipeError(f"pantry 条目 {object_id} 的 hash 字段格式错误: {declared}")
    actual = hash_file(path, algorithm)
    if actual != expected:
        raise RecipeError(f"pantry 条目 {object_id} 哈希不符: {actual} != {expected}")
    if ui is not None:
        ui.debug(f"pantry {object_id}: {algorithm} 校验通过")


# ----------------------------------------------------------------- 步骤指纹

# 记录格式的版本：条目结构与字段含义变化时加一，旧记录随之失效并触发一次重建
STATE_SCHEMA = 1
STATE_DIR = ".state"


def state_file(layout: Layout, recipe: Recipe, object_id: str) -> Path:
    return layout.pantry_dir(recipe.device) / STATE_DIR / f"{object_id}.json"


def read_state(layout: Layout, recipe: Recipe, object_id: str) -> dict | None:
    path = state_file(layout, recipe, object_id)
    if not path.is_file():
        return None
    try:
        payload = json.loads(path.read_text(encoding="utf-8"))
    except OSError, ValueError:
        return None
    if not isinstance(payload, dict) or payload.get("schema") != STATE_SCHEMA:
        return None
    return payload


def write_state(layout: Layout, recipe: Recipe, object_id: str, payload: dict) -> None:
    path = state_file(layout, recipe, object_id)
    path.parent.mkdir(parents=True, exist_ok=True)
    text = json.dumps(payload, ensure_ascii=False, indent=2, sort_keys=True, default=str)
    path.write_text(f"{text}\n", encoding="utf-8")


def step_fingerprint(layout: Layout, recipe: Recipe, item: dict, entries: dict[str, Path]) -> dict:
    payload = _payload(layout, recipe, item, entries, set())
    payload["schema"] = STATE_SCHEMA
    payload["fingerprint"] = _payload_digest(payload)
    return payload


def _payload(
    layout: Layout, recipe: Recipe, item: dict, entries: dict[str, Path], visiting: set[str]
) -> dict:
    return {"item": item, "refs": _references(layout, recipe, item, entries, visiting)}


def _payload_digest(payload: dict) -> str:
    text = json.dumps(
        {"item": payload["item"], "refs": payload["refs"]},
        sort_keys=True,
        ensure_ascii=False,
        default=str,
    )
    return sha256_bytes(text.encode())


def _references(
    layout: Layout, recipe: Recipe, item: dict, entries: dict[str, Path], visiting: set[str]
) -> list[dict]:
    visiting = visiting | {str(item.get("id", ""))}
    produced = _produced_index(layout, recipe)
    records: dict[str, dict] = {}

    def record(path: Path) -> None:
        shown = _shown(layout, path)
        if shown in records:
            return
        owner = produced.get(path)
        if owner is not None:
            owner_id = str(owner.get("id", ""))
            if owner_id in visiting:
                return
            nested = _payload(layout, recipe, owner, entries, visiting)
            records[shown] = {"path": shown, "item": owner_id, "sha256": _payload_digest(nested)}
        elif path.is_relative_to(layout.root.resolve()):
            if path.is_dir():
                records[shown] = {"path": shown, "tree": tree_digest(path, content=True)}
            else:
                records[shown] = {"path": shown, "sha256": sha256_file(path)}

    for path in _origin_paths(layout, recipe, item, entries):
        record(path)
    for text in _reference_texts(item):
        for path in _candidate_paths(layout, recipe, item, entries, text):
            record(path)
    return [records[key] for key in sorted(records)]


def _produced_index(layout: Layout, recipe: Recipe) -> dict[Path, dict]:
    index: dict[Path, dict] = {}
    for entry in recipe.inputs.get("pantry", []) or []:
        if not entry.get("id"):
            continue
        index[destination(layout, recipe, entry).path.resolve()] = entry
    return index


def _origin_paths(
    layout: Layout, recipe: Recipe, item: dict, entries: dict[str, Path]
) -> list[Path]:
    kind, _, argument = str(item.get("from", "")).partition(":")
    if kind not in {"file", "dir"} or not argument:
        return []
    if argument in entries:
        return [entries[argument].resolve()]
    path = (layout.pantry_dir(recipe.device) / argument).resolve()
    return [path] if path.exists() else []


def _reference_texts(item: dict) -> list[str]:
    texts: list[str] = []
    _, _, argument = str(item.get("from", "")).partition(":")
    if argument:
        texts.append(argument)
    for step in item.get("steps", []) or []:
        for key, value in step.items():
            if key == "op":
                continue
            if isinstance(value, list):
                texts.extend(str(part) for part in value)
            else:
                texts.append(str(value))
    return texts


def _candidate_paths(
    layout: Layout, recipe: Recipe, item: dict, entries: dict[str, Path], text: str
) -> list[Path]:
    def resolve(object_id: str) -> str:
        known = entries.get(object_id)
        return str(known or layout.pantry_dir(recipe.device) / object_id)

    expanded = AUX.sub(lambda match: resolve(match.group(1)), text)
    if "{in}" in expanded:
        kind, _, argument = str(item.get("from", "")).partition(":")
        if kind in {"file", "dir"} and argument:
            expanded = expanded.replace("{in}", resolve(argument))
    if "{" in expanded:
        return []
    candidate = Path(expanded).expanduser()
    if not candidate.is_absolute():
        candidate = layout.root / candidate
    return [candidate.resolve()] if candidate.exists() else []


def _shown(layout: Layout, path: Path) -> str:
    root = layout.root.resolve()
    return str(path.relative_to(root)) if path.is_relative_to(root) else str(path)


def _verify_tree(path: Path, item: dict, object_id: str, ui: Ui | None) -> None:
    if item.get("hash"):
        raise RecipeError(f"pantry 条目 {object_id} 的 hash 字段只用于单个文件，目录写 tree")
    declared = item.get("tree")
    if not declared:
        return
    algorithm, _, expected = str(declared).partition(":")
    if algorithm != "sha256" or not expected:
        raise RecipeError(f"pantry 条目 {object_id} 的 tree 字段须为 sha256:<值>: {declared}")
    # 与配方声明的值对照，不走逐文件摘要缓存：缓存命中靠 mtime 与字节数，而这一处要核的
    # 正是盘上的字节
    actual = tree_digest(path, content=True, cache=False)
    if actual != expected:
        raise RecipeError(f"pantry 条目 {object_id} 的目录指纹不符: {actual} != {expected}")
    if ui is not None:
        ui.debug(f"pantry {object_id}: 目录指纹校验通过")


# ----------------------------------------------------------------- 定位材料


def _locate(
    layout: Layout,
    recipe: Recipe,
    item: dict,
    ui: Ui,
    materials: dict[str, Path],
    entries: dict[str, Path],
) -> Blob:
    origin = str(item.get("from", ""))
    kind, _, argument = origin.partition(":")
    if not argument:
        raise RecipeError(f"pantry/{item.get('id')} 的 from 缺少冒号前缀或参数: {origin!r}")

    if kind in {"file", "dir"} and argument in entries:
        produced = entries[argument]
        if kind == "dir" and produced.is_dir():
            return Blob(produced, "tree")
        if kind == "file" and produced.is_file():
            return Blob(produced, _sniff(produced))
        raise RecipeError(f"pantry/{item.get('id')} 引用的 {argument} 尚未产出，把它声明在本条之前")

    if kind == "file":
        path = _find_file(layout, recipe, argument, "files", ui, materials)
        return Blob(path, _sniff(path))
    if kind == "dir":
        return Blob(_find_dir(layout, recipe, argument, materials), "tree")
    if kind == "upstream":
        return Blob(_upstream(layout, recipe, argument, ui), "file")
    if kind == "archive":
        return Blob(_find_file(layout, recipe, argument, "files", ui, materials), "archive")
    if kind in {"partition", "edl"}:
        key = "images" if kind == "partition" else "edl"
        return Blob(_find_file(layout, recipe, argument, key, ui, materials), "image")
    if kind == "ota":
        return Blob(_find_file(layout, recipe, argument, "ota", ui, materials), "ota")
    if kind == "host":
        path = _find_file(layout, recipe, argument, "host", ui, materials)
        return Blob(path, _sniff(path))
    raise RecipeError(f"pantry/{item.get('id')} 的 from 前缀未知: {kind!r}")


def _roots(
    layout: Layout, recipe: Recipe, key: str, materials: dict[str, Path] | None = None
) -> list[Path]:
    """材料目录：``--material`` 优先，其次配方声明，缺省落在 pantry/<设备>/ 下。

    ``host:`` 的缺省目录是主机的 ``/usr/lib/firmware``，不随仓库存放。
    """
    defaults = {"images": "images", "edl": "edl", "ota": "ota", "files": ""}
    roots: list[Path] = []
    if materials and key in materials:
        roots.append(Path(materials[key]).expanduser())
    # file: 与 archive: 先检索已抓取的 blob，再检索配方声明的目录与仓库根
    if key == "files":
        roots.append(layout.pantry_dir(recipe.device))
    declared = (recipe.inputs.get("material") or {}).get(key)
    if declared:
        candidate = Path(str(declared)).expanduser()
        roots.extend([layout.root / candidate, layout.pantry_dir(recipe.device) / candidate])
    elif key == "host":
        roots.append(HOST_ROOT)
    else:
        roots.append(layout.pantry_dir(recipe.device) / defaults[key])
    return roots


def material_roots(layout: Layout, recipe: Recipe, key: str) -> list[Path]:
    """材料目录的候选列表，供只读材料、跳过解包的调用方（如 vendor 段的来源根）使用。"""
    return _roots(layout, recipe, key)


def _find_file(
    layout: Layout,
    recipe: Recipe,
    name: str,
    key: str = "files",
    ui: Ui | None = None,
    materials: dict[str, Path] | None = None,
) -> Path:
    candidate = Path(name).expanduser()
    if candidate.is_absolute() and candidate.is_file():
        return candidate
    roots = _roots(layout, recipe, key, materials)
    for root in roots:
        found = _search(root, name)
        if found is not None:
            return found
    return _request_path(name, key, roots, ui)


def _search(root: Path, name: str) -> Path | None:
    """按名称在目录里找文件，容忍常见归档、镜像与压缩后缀。"""
    for suffix in ("", ".img", ".zip", ".tar", ".tar.gz", ".zst", ".xz", ".gz"):
        path = (root / f"{name}{suffix}").resolve()
        if path.is_file():
            return path
    return None


def _find_dir(layout: Layout, recipe: Recipe, name: str, materials: dict[str, Path] | None) -> Path:
    """按 ``file:`` 的同一组目录定位一棵树；目录缺失时直接终止，不再询问路径。"""
    candidate = Path(name).expanduser()
    if candidate.is_absolute() and candidate.is_dir():
        return candidate.resolve()
    roots = _roots(layout, recipe, "files", materials)
    for root in roots:
        path = root / name
        if path.is_dir():
            return path.resolve()
    searched = "、".join(str(root) for root in roots)
    raise RecipeError(f"目录缺失: {name}（已查 {searched}）")


def _upstream(layout: Layout, recipe: Recipe, name: str, ui: Ui) -> Path:
    """按 material.upstream 的基地址下载上游文件，命中缓存时不重复同步。"""
    declared = (recipe.inputs.get("material") or {}).get("upstream")
    base = str(declared or UPSTREAM_BASE).rstrip("/")
    if not base:
        raise RecipeError("material.upstream 为空，无从拼接上游文件的地址")
    cache = layout.pantry_dir(recipe.device) / ".cache" / "upstream" / name
    if cache.is_file():
        ui.debug(f"upstream/{name}: 命中缓存 {cache}")
        return cache
    url = f"{base}/{name.lstrip('/')}"
    ui.task(f"upstream/{name}: 下载 {url}")
    download.fetch(url, cache, ui, f"upstream/{name}")
    return cache


def _request_path(name: str, key: str, roots: list[Path], ui: Ui | None) -> Path:
    """配方声明的目录里没有材料时询问路径；非终端下终止并给出 --material 写法。"""
    searched = "、".join(str(root) for root in roots)
    hint = f"用 --material {key}=<路径> 指定"
    if ui is None or not sys.stdin.isatty():
        raise RecipeError(f"材料缺失: {name}（已查 {searched}）；{hint}")
    ui.warn(f"材料缺失: {name}（已查 {searched}）")
    while True:
        raw = input(f"输入 {name} 的文件路径或所在目录（回车放弃）: ").strip()
        if not raw:
            raise RecipeError(f"材料缺失: {name}，已放弃指定路径")
        path = Path(raw).expanduser()
        if path.is_file():
            return path
        if path.is_dir():
            found = _search(path, name)
            if found is not None:
                return found
            ui.warn(f"{path} 下没有 {name} 或 {name}.img")
            continue
        ui.warn(f"路径不存在: {path}")


def _sniff(path: Path) -> str:
    """按内容识别材料类型，让配方只需写 file:，包装形式由识别结果决定。"""
    with path.open("rb") as handle:
        head = handle.read(8)
    if head[:2] == b"PK":
        return "archive"
    if head == b"CrAU":
        return "ota"
    if head[:6] in CPIO_MAGIC:
        # 未压缩的 cpio 交给 bsdtar 解出成员，与压缩 ramdisk 同一流程
        return "ramdisk"
    # 分区镜像常以普通文件出现（从归档里解出的 system.img），按文件系统魔数判定。
    # 这一条要先于 tar 判定：ext4 的 uuid 字段偶尔在 257 字节处与 ustar 特征重合，
    # tarfile.is_tarfile() 会把它当成归档
    if _fs_kind(path) is not None:
        return "image"
    if tarfile.is_tarfile(path):
        return "archive"
    return "file"


# ------------------------------------------------------------------- 步骤实现


def _extract(
    layout: Layout,
    recipe: Recipe,
    material: Blob,
    step: dict,
    workdir: Path,
    item: dict,
    ui: Ui,
) -> Blob:
    if material.kind == "archive":
        member = str(step.get("member", ""))
        if not member:
            raise RecipeError(f"pantry/{item.get('id')} 的 extract 缺少 member")
        return Blob(_archive_member(material.path, member, workdir, item), "file")

    if material.kind == "ramdisk":
        member = str(step.get("member", ""))
        if not member:
            raise RecipeError(f"pantry/{item.get('id')} 的 extract 缺少 member")
        return Blob(_ramdisk_member(material.path, member, workdir, item), "file")

    if material.kind == "ota":
        partition = str(step.get("partition", ""))
        if not partition:
            raise RecipeError(f"pantry/{item.get('id')} 的 extract 缺少 partition")
        return Blob(_ota_partition(material.path, partition, workdir, item, ui), "image")

    if material.kind == "image":
        inner = str(step.get("path", ""))
        if not inner:
            raise RecipeError(f"pantry/{item.get('id')} 的 extract 缺少 path")
        return Blob(_image_path(material.path, inner, workdir, item), "file")

    raise RecipeError(f"pantry/{item.get('id')}: {material.kind} 类型材料无法 extract")


def _archive_member(archive: Path, member: str, workdir: Path, item: dict) -> Path:
    """解出归档内的单个成员。

    成员可能大到数 GB（OTA 里的分区镜像），按块写入目标文件，不整份读入内存。
    """
    target = workdir / f"{item.get('id')}.member"
    if zipfile.is_zipfile(archive):
        with zipfile.ZipFile(archive) as bundle:
            try:
                source = bundle.open(member)
            except KeyError as exc:
                raise RecipeError(f"归档中缺少成员 {member}: {archive}") from exc
            with source, target.open("wb") as out:
                shutil.copyfileobj(source, out, BLOCK)
        return target
    with tarfile.open(archive, "r:*") as bundle:
        try:
            handle = bundle.extractfile(member)
        except KeyError as exc:
            raise RecipeError(f"归档中缺少成员 {member}: {archive}") from exc
        if handle is None:
            raise RecipeError(f"归档成员不存在或不是普通文件: {member}: {archive}")
        with handle, target.open("wb") as out:
            shutil.copyfileobj(handle, out, BLOCK)
    return target


def _ramdisk_member(ramdisk: Path, member: str, workdir: Path, item: dict) -> Path:
    """Android ramdisk 是 gzip 压缩的 cpio，交给 bsdtar 读取。"""
    tool = shutil.which("bsdtar")
    if tool is None:
        raise NotAvailable("解包 Android ramdisk 需要 bsdtar（libarchive）")
    target = workdir / f"{item.get('id')}.member"
    result = subprocess.run(
        [tool, "-xOf", str(ramdisk), member.lstrip("/")],
        capture_output=True,
        check=False,
    )
    if result.returncode != 0 or not result.stdout:
        detail = result.stderr.decode().strip()
        raise GlovesError(f"ramdisk 中解出文件失败: /{member}: {detail}")
    target.write_bytes(result.stdout)
    return target


def _ota_partition(ota: Path, partition: str, workdir: Path, item: dict, ui: Ui) -> Path:
    """OTA 材料解出分区镜像：zip 包先查找 payload.bin，其次查找现成分区镜像。

    非 zip 的输入按 payload 处理。
    """
    if not zipfile.is_zipfile(ota):
        return _payload_partition(ota, partition, workdir, item, ui)

    names = zipfile.ZipFile(ota).namelist()
    if "payload.bin" in names:
        payload = _archive_member(ota, "payload.bin", workdir, item)
        return _payload_partition(payload, partition, workdir, item, ui)
    for candidate in (f"{partition}.img", f"images/{partition}.img"):
        if candidate in names:
            ui.debug(f"从 OTA 包解出成员 {candidate}")
            return _archive_member(ota, candidate, workdir, item)
    raise RecipeError(f"OTA 包内没有 payload.bin 也没有 {partition}.img: {ota}")


def _payload_partition(payload: Path, partition: str, workdir: Path, item: dict, ui: Ui) -> Path:
    tool = shutil.which(EXTERNAL_PAYLOAD_TOOL)
    if tool is None:
        raise NotAvailable(
            f"OTA payload 解包需要 {EXTERNAL_PAYLOAD_TOOL}（uv tool install payload_dumper）"
        )
    out = workdir / "payload"
    out.mkdir(parents=True, exist_ok=True)
    result = subprocess.run(
        [tool, "--out", str(out), "--partitions", partition, str(payload)],
        capture_output=True,
        text=True,
        check=False,
    )
    image = out / f"{partition}.img"
    if result.returncode != 0 or not image.is_file():
        detail = (result.stderr or result.stdout).strip().splitlines()[-5:]
        raise GlovesError(f"payload 解包失败: {partition}: {' '.join(detail)}")
    ui.debug(f"payload 解出 {partition}.img {image.stat().st_size} 字节")
    return image


def _image_path(image: Path, inner: str, workdir: Path, item: dict) -> Path:
    """按文件系统类型从镜像里解出文件。类型由魔数判定，配方省略类型字段。"""
    real = _desparse(image, workdir)
    target = workdir / f"{item.get('id')}.extract"
    kind = _fs_kind(real)
    inner = inner.lstrip("/")

    if kind == "ext4":
        result = subprocess.run(
            ["debugfs", "-R", f"dump {inner} {target}", str(real)],
            capture_output=True,
            text=True,
            check=False,
        )
        if not target.is_file():
            detail = (result.stderr or result.stdout).strip().splitlines()[-3:]
            raise GlovesError(f"ext4 镜像内解出文件失败: /{inner}: {' '.join(detail)}")
        return target
    if kind == "erofs":
        result = subprocess.run(
            ["dump.erofs", "--cat", f"--path={inner}", str(real)],
            capture_output=True,
            check=False,
        )
        if result.returncode != 0:
            raise GlovesError(f"erofs 镜像解出文件失败: /{inner}: {result.stderr.decode().strip()}")
        target.write_bytes(result.stdout)
        return target
    if kind == "fat":
        tool = shutil.which("mcopy")
        if tool is None:
            raise NotAvailable("FAT 镜像按文件位置解出内容需要 mtools（pacman -S mtools）")
        # -n 避免覆盖，-i 指定镜像文件，源端用 ::/ 前缀表示镜像内路径
        result = subprocess.run(
            [tool, "-n", "-i", str(real), f"::/{inner}", str(target)],
            capture_output=True,
            text=True,
            check=False,
        )
        if result.returncode != 0 or not target.is_file():
            detail = (result.stderr or result.stdout).strip().splitlines()[-3:]
            raise GlovesError(f"FAT 镜像内解出文件失败: /{inner}: {' '.join(detail)}")
        return target
    if kind == "f2fs":
        raise GlovesError(
            f"f2fs 镜像按位置解出内容缺少成熟命令行工具，先挂载 {real} 或用其他方式解出 /{inner}"
        )
    raise RecipeError(
        f"镜像类型未知（非 ext4、erofs、f2fs、FAT、sparse）: {image}，按文件位置解出内容无从下手"
    )


def _desparse(image: Path, workdir: Path) -> Path:
    with image.open("rb") as handle:
        if handle.read(4) != SPARSE_MAGIC:
            return image
    target = workdir / f"{image.stem}.raw.img"
    result = subprocess.run(
        ["simg2img", str(image), str(target)], capture_output=True, text=True, check=False
    )
    if result.returncode != 0:
        raise GlovesError(f"sparse 镜像展开失败: {image}: {result.stderr.strip()}")
    return target


def _fs_kind(image: Path) -> str | None:
    with image.open("rb") as handle:
        handle.seek(1080)
        if handle.read(2) == b"\x53\xef":
            return "ext4"
        handle.seek(1024)
        magic = handle.read(4)
    if magic == bytes.fromhex("e2e1f5e0"):
        return "erofs"
    if magic == bytes.fromhex("1020f5f2"):
        return "f2fs"
    with image.open("rb") as handle:
        boot = handle.read(512)
    # FAT 的引导扇区以 0x55AA 收尾，文件系统类型标签在 BPB 的 FAT12/16 或 FAT32 位置
    if (
        len(boot) == 512
        and boot[510:512] == b"\x55\xaa"
        and (boot[54:62].startswith(b"FAT") or boot[82:90].startswith(b"FAT"))
    ):
        return "fat"
    return None


def _carve(material: Blob, step: dict, workdir: Path, item: dict) -> Blob:
    """按标记或绝对偏移切出一段：``offset`` 相对标记起点，未给标记时相对文件开头。

    分区镜像常达数 GB，搜索标记与切出区间都经文件句柄，内存占用只跟 ``length`` 相关。
    """
    length = step.get("length")
    if not isinstance(length, int) or length <= 0:
        raise RecipeError(f"pantry/{item.get('id')} 的 carve 需要正整数 length")
    offset = int(step.get("offset", 0))
    magic = step.get("magic")
    target = workdir / f"{item.get('id')}.carved"

    with material.path.open("rb") as handle:
        base = _find_marker(handle, str(magic).encode(), material.path) if magic else 0
        start = base + offset
        if start < 0:
            raise GlovesError(f"carve 起点为负: {start}: {material.path}")
        size = handle.seek(0, os.SEEK_END)
        if start + length > size:
            raise GlovesError(f"carve 区间越界: {start}+{length} > {size}: {material.path}")
        handle.seek(start)
        data = handle.read(length)

    if len(data) != length:
        raise GlovesError(f"carve 读到的字节数不足: {len(data)} != {length}: {material.path}")
    target.write_bytes(data)
    return Blob(target, "file")


def _find_marker(handle, marker: bytes, path: Path) -> int:
    """分块搜索标记，返回它的绝对偏移。

    块之间留出 ``len(marker) - 1`` 字节的重叠，标记跨块时仍能命中。
    """
    overlap = len(marker) - 1
    position = 0  # 当前窗口首字节的绝对偏移
    window = b""
    while True:
        block = handle.read(CARVE_CHUNK)
        if not block:
            raise GlovesError(f"carve 未找到标记 {marker!r}: {path}")
        window += block
        found = window.find(marker)
        if found >= 0:
            return position + found
        keep = window[-overlap:] if overlap else b""
        position += len(window) - len(keep)
        window = keep


def _elf(material: Blob, step: dict, workdir: Path, item: dict) -> Blob:
    """按符号名从 ELF 里读一段：st_value 经 PT_LOAD 映射到文件偏移，长度用 st_size。"""
    symbol_name = str(step.get("symbol", ""))
    if not symbol_name:
        raise RecipeError(f"pantry/{item.get('id')} 的 elf 步骤缺少 symbol")
    with material.path.open("rb") as handle:
        elf = ELFFile(handle)
        found = None
        for section in elf.iter_sections():
            if not isinstance(section, SymbolTableSection):
                continue
            for symbol in section.iter_symbols():
                if symbol.name == symbol_name and symbol["st_size"]:
                    found = symbol
                    break
            if found is not None:
                break
        if found is None:
            raise GlovesError(f"ELF 中找不到符号 {symbol_name}: {material.path}")

        address = found["st_value"]
        size = found["st_size"]
        for segment in elf.iter_segments():
            if segment["p_type"] != "PT_LOAD":
                continue
            start = segment["p_vaddr"]
            end = start + segment["p_filesz"]
            if not start <= address < end:
                continue
            # 符号跨过段尾时数据会落入下一段，越界即终止
            if address + size > end:
                raise GlovesError(
                    f"符号 {symbol_name} 的数据越过段边界: {address}+{size} > {end}: "
                    f"{material.path}"
                )
            file_offset = address - start + segment["p_offset"]
            handle.seek(file_offset)
            data = handle.read(size)
            break
        else:
            raise GlovesError(f"符号 {symbol_name} 不在任何 PT_LOAD 段内: {material.path}")
        if len(data) != size:
            raise GlovesError(
                f"符号 {symbol_name} 读到的字节数不足: {len(data)} != {size}: {material.path}"
            )

    target = workdir / f"{item.get('id')}.elf"
    target.write_bytes(data)
    return Blob(target, "file")


def _raw(material: Blob, step: dict, workdir: Path, item: dict) -> Blob:
    """按绝对偏移从当前材料切一段。"""
    offset = int(step.get("offset", 0))
    length = step.get("length")
    if not isinstance(length, int) or length <= 0:
        raise RecipeError(f"pantry/{item.get('id')} 的 raw 需要正整数 length")
    if offset < 0:
        raise RecipeError(f"pantry/{item.get('id')} 的 raw 需要非负 offset")
    target = workdir / f"{item.get('id')}.raw"
    with material.path.open("rb") as source:
        size = source.seek(0, os.SEEK_END)
        if offset + length > size:
            raise GlovesError(f"raw 区间越界: {offset}+{length} > {size}: {material.path}")
        source.seek(offset)
        data = source.read(length)
    if len(data) != length:
        raise GlovesError(f"raw 读到的字节数不足: {len(data)} != {length}: {material.path}")
    target.write_bytes(data)
    return Blob(target, "file")


def _inflate(material: Blob, step: dict, workdir: Path, item: dict) -> Blob:
    """按魔数解压；已是未压缩普通文件时原样传递，方便配方兼容两种来源。

    解压后重新识别材料类型：Android ramdisk 解出来是 cpio，后续步骤要按 ramdisk
    解出成员，仍当普通文件会让 extract 直接拒绝。
    """
    with material.path.open("rb") as handle:
        head = handle.read(6)
    format = next((name for magic, name in INFLATE_MAGIC if head.startswith(magic)), None)
    if format is None:
        return material

    target = workdir / f"{item.get('id')}.inflated"
    if format in {"zstd", "lz4"}:
        tool = shutil.which(format)
        if tool is None:
            raise NotAvailable(f"解压 {format} 压缩包需要 {format}（pacman -S {format}）")
        result = subprocess.run([tool, "-dc", str(material.path)], capture_output=True, check=False)
        if result.returncode != 0:
            detail = result.stderr.decode().strip()
            raise GlovesError(f"{format} 解压失败: {material.path}: {detail}")
        target.write_bytes(result.stdout)
        # 解压后重新识别：Android ramdisk 解出来是 cpio，后续步骤要按 ramdisk 处理
        return Blob(target, _sniff(target))

    opener = {"xz": lzma.open, "gzip": gzip.open, "bzip2": bz2.open}[format]
    with opener(material.path, "rb") as source, target.open("wb") as out:
        shutil.copyfileobj(source, out)
    return Blob(target, _sniff(target))


def _align(value: int, page: int) -> int:
    return (value + page - 1) // page * page


def _bootimg(material: Blob, step: dict, workdir: Path, item: dict) -> Blob:
    """拆 Android boot 镜像的 ramdisk。

    头部 v0、v1、v2 的布局一致：内核在第 1 页，ramdisk 紧随对齐后的内核。
    v3 起改用固定 4096 页与独立启动签名，布局不同，遇到时终止并说明。
    """
    with material.path.open("rb") as handle:
        header = handle.read(44)
        if header[:8] != BOOT_MAGIC:
            raise RecipeError(f"boot 镜像魔数不符: {material.path}")
        kernel_size = struct.unpack_from("<I", header, 8)[0]
        ramdisk_size = struct.unpack_from("<I", header, 16)[0]
        page_size = struct.unpack_from("<I", header, 36)[0]
        version = struct.unpack_from("<I", header, 40)[0]
        if version > 2:
            raise NotAvailable(
                f"boot 镜像 v{version} 的布局尚未支持（当前支持 v0 至 v2）: {material.path}"
            )
        if page_size < 512 or page_size & (page_size - 1):
            raise RecipeError(f"boot 镜像页大小异常: {page_size}: {material.path}")
        handle.seek(page_size + _align(kernel_size, page_size))
        ramdisk = handle.read(ramdisk_size)
    if len(ramdisk) != ramdisk_size:
        raise GlovesError(f"boot 镜像的 ramdisk 区间越界: {material.path}")

    target = workdir / f"{item.get('id')}.ramdisk"
    target.write_bytes(ramdisk)
    member = str(step.get("member", ""))
    if member:
        return Blob(_ramdisk_member(target, member, workdir, item), "file")
    return Blob(target, "ramdisk")


def _command(
    material: Blob,
    step: dict,
    workdir: Path,
    item: dict,
    layout: Layout,
    recipe: Recipe,
) -> Blob:
    """执行主机脚本，设备特例留在 ``tools/host/``。

    占位符：``{in}`` 当前材料、``{out}`` 输出路径、``{aux:<材料 id>}`` 已抓取的条目。
    """
    run = step.get("run")
    if not isinstance(run, list) or not run:
        raise RecipeError(f"pantry/{item.get('id')} 的 command 步骤需要 run 列表")
    extra = step.get("args", []) or []
    if not isinstance(extra, list):
        raise RecipeError(f"pantry/{item.get('id')} 的 command 步骤 args 须为列表")

    target = workdir / f"{item.get('id')}.command"

    def expand(raw: object) -> str:
        text = str(raw).replace("{in}", str(material.path)).replace("{out}", str(target))
        return AUX.sub(lambda match: str(_aux_path(match.group(1), layout, recipe)), text)

    argv = [expand(part) for part in [*run, *extra]]
    argv[0] = _resolve_tool(argv[0], layout)
    result = subprocess.run(argv, cwd=layout.root, capture_output=True, text=True, check=False)
    if result.returncode != 0:
        detail = (result.stderr or result.stdout).strip().splitlines()[-5:]
        raise GlovesError(f"外部命令失败 ({' '.join(argv)}): {' '.join(detail)}")
    if not target.is_file():
        raise GlovesError(f"外部命令未产出 {target}: {' '.join(argv)}")
    return Blob(target, "file")


def _aux_path(object_id: str, layout: Layout, recipe: Recipe) -> Path:
    path = layout.pantry_dir(recipe.device) / object_id
    if not path.is_file():
        raise RecipeError(f"command 步骤引用的材料尚未抓到: {object_id}（{path}）")
    return path


def _resolve_tool(name: str, layout: Layout) -> str:
    """带目录的相对路径按仓库根解析，裸命令名交给 PATH。"""
    if "/" in name and not Path(name).is_absolute():
        return str(layout.root / name)
    return name
