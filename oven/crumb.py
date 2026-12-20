# SPDX-License-Identifier: GPL-3.0-or-later
"""加工段的通用件：阶段目录、阶段 crumb 与度量明细的读写、输入指纹与工具版本快照。"""

from __future__ import annotations

import hashlib
import json
import os
import re
import shutil
import subprocess
import time
from collections.abc import Iterator, Sequence
from contextlib import contextmanager
from dataclasses import dataclass, field
from pathlib import Path

from gloves import __version__
from gloves import meter as meter_mod
from gloves.digest import sha256_bytes, sha256_file, tree_digest
from gloves.errors import GlovesError, RecipeError
from gloves.layout import Layout
from gloves.recipe import RECIPE_STAGES, Recipe

from . import material as material_mod

CRUMB_NAME = "crumb.json"
EXTERNAL_ARTIFACTS = re.compile(r"@artifacts:([^@\s]+)@")
STAGES = RECIPE_STAGES
SCHEMA = 1
SOURCE_ROOT = Path(__file__).resolve().parent.parent
SOURCE_PACKAGES = ("gloves", "oven")
SOURCE_SUFFIXES = frozenset({".py", ".sh"})
SOURCE_EXCLUDES = frozenset({"gloves/meter.py"})
REPRO_EPOCH = 0


def stage_dir(layout: Layout, recipe: str, stage: str) -> Path:
    """阶段目录：``out/oven/<配方全名>/<阶段>``。"""
    return layout.oven / recipe / stage


def external_artifacts(layout: Layout, recipe: Recipe, text: str) -> str:
    """展开 ``@artifacts:<设备>/<系统>@``：另一份配方 mix 阶段的产物目录。

    复用跨配方的对象为产物：产物由那份配方自己的阶段 crumb 判定复用，这里只
    按名字取路径。被引用的配方须写进本配方的 ``depends``，归属只在一处声明。
    """

    def replace(match: re.Match[str]) -> str:
        name = match.group(1)
        if name not in recipe.depends:
            raise RecipeError(
                f"跨配方产物 {name} 未写进 depends（当前为 {'、'.join(recipe.depends) or '空'}）"
            )
        directory = stage_dir(layout, name, "mix") / "artifacts"
        if not directory.is_dir():
            raise GlovesError(f"跨配方产物缺失: {directory}，先执行 gloves bake {name} --stage mix")
        return str(directory)

    return EXTERNAL_ARTIFACTS.sub(replace, text)


def read_crumb(path: Path) -> dict | None:
    if not path.is_file():
        return None
    try:
        with path.open(encoding="utf-8") as handle:
            crumb = json.load(handle)
    except json.JSONDecodeError as exc:
        raise GlovesError(f"阶段 crumb 解析失败（内容不完整）: {path}: {exc}") from exc
    if not isinstance(crumb, dict):
        raise GlovesError(f"阶段 crumb 顶层须为对象: {path}")
    if crumb.get("schema") != SCHEMA:
        raise GlovesError(f"阶段 crumb schema 版本未知: {path}: {crumb.get('schema')!r}")
    return crumb


def write_crumb(path: Path, crumb: dict) -> None:
    """原子写入：先写同目录的临时文件再替换，中途终止不会留下半截 JSON。"""
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(f".{path.name}.tmp")
    temporary.write_text(json.dumps(crumb, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    os.replace(temporary, path)


def source_date_epoch() -> int:
    raw = os.environ.get("SOURCE_DATE_EPOCH", "").strip()
    if not raw:
        return REPRO_EPOCH
    try:
        return int(raw)
    except ValueError as exc:
        raise GlovesError(f"SOURCE_DATE_EPOCH 须为整数: {raw!r}") from exc


def repro_env(env: dict[str, str] | None = None) -> dict[str, str]:
    """给子进程的环境：固定 SOURCE_DATE_EPOCH。

    mkimage 把 timestamp 写进 FIT，mkfs 把 superblock 时间写成当前时刻。缺少固定时，
    同一份输入每次产出的 payload 哈希都不同，``loaf_id`` 也就失去比对意义。
    """
    return {**os.environ, "SOURCE_DATE_EPOCH": str(source_date_epoch()), **(env or {})}


KERNEL_BUILD_VERSION = "1"
KERNEL_BUILD_USER = "strayloaf"


def source_date(epoch: int) -> str:
    """把 epoch 写成内核与 tar 都能识别的 UTC 文本。"""
    return time.strftime("%Y-%m-%d %H:%M:%S UTC", time.gmtime(epoch))


def kernel_env(device: str, env: dict[str, str] | None = None) -> dict[str, str]:
    """make 构建的环境：固定 SOURCE_DATE_EPOCH 与内核的四个 KBUILD_BUILD_* 变量。

    ``build-version-auto`` 每次读取 ``scripts/build-version`` 都会把 ``.version`` 加一，
    而构建树是增量复用的，序号会跟着重编次数往前走；``build-timestamp-auto`` 读取当前
    时刻；``KBUILD_BUILD_USER``/``HOST`` 缺省读取 whoami 与 hostname。四者都进
    ``UTS_VERSION``，同一份源码在同一台机器上重编也会产出不同结果。
    """
    epoch = source_date_epoch()
    return repro_env(
        {
            "KBUILD_BUILD_TIMESTAMP": source_date(epoch),
            "KBUILD_BUILD_VERSION": KERNEL_BUILD_VERSION,
            "KBUILD_BUILD_USER": KERNEL_BUILD_USER,
            "KBUILD_BUILD_HOST": device,
            **(env or {}),
        }
    )


def stable_uuid(seed: str) -> str:
    """按种子派生固定 UUID，供文件的 ``-U`` 与 ``hash_seed=`` 使用。

    同一片 slice 每次得到同一个值，不同 slice 之间互不相同；版本位与 variant 位按
    RFC 4122 置好，blkid 一类工具照常识别。
    """
    raw = bytearray(hashlib.sha256(f"strayloaf/{seed}".encode()).digest()[:16])
    raw[6] = (raw[6] & 0x0F) | 0x50
    raw[8] = (raw[8] & 0x3F) | 0x80
    text = raw.hex()
    return f"{text[0:8]}-{text[8:12]}-{text[12:16]}-{text[16:20]}-{text[20:32]}"


def stable_salt(seed: str) -> str:
    """按种子派生固定 salt：AVB 的哈希描述里带 salt，随机值时同一份输入得到不同签名。"""
    return hashlib.sha256(f"strayloaf/{seed}/salt".encode()).hexdigest()


def epoch_input() -> dict:
    """时间戳也是输入：改了它，同一份源码会产出不同字节。"""
    return {
        "path": "source-date-epoch",
        "sha256": sha256_bytes(str(source_date_epoch()).encode()),
    }


@dataclass
class Stage:
    """一个阶段的运行状态：目录、工具版本、已收集的输入与指纹。

    阶段函数只负责算出输入与产物；失败留痕、指纹比较与耗时记录都在这里，四个阶段的
    crumb 字段集因此保持一致。
    """

    name: str
    dir: Path
    tools: dict
    started: float
    measure: meter_mod.Meter | None = None
    inputs: list[dict] = field(default_factory=list)
    digest: str = ""
    failure_extra: dict = field(default_factory=dict)

    @property
    def crumb_path(self) -> Path:
        return self.dir / CRUMB_NAME

    def metrics(self) -> dict:
        """本阶段的度量；幂等，多次调用返回同一份结果。"""
        if self.measure is None:
            return {}
        return self.measure.stop()

    def profile(self) -> dict:
        """把度量明细写进 ``<阶段目录>/profile/``，返回 crumb 里的引用。

        只在真的执行过的路径上调用：复用路径留着上一轮的明细，与 crumb 的做法一致。
        """
        if self.measure is None:
            return {}
        return self.measure.write_profile(self.dir, stage=self.name)

    def plan(self, inputs: list[dict]) -> bool:
        """记下输入并算指纹，返回上次成功的产物可否复用。"""
        self.inputs = inputs
        self.digest = inputs_digest(inputs, self.tools)
        existing = read_crumb(self.crumb_path)
        return bool(
            existing
            and existing.get("status") == "ok"
            and existing.get("inputs_digest") == self.digest
        )

    def finish(self, **extra: object) -> dict:
        """写成功 crumb 并返回内容，调用方从中读取耗时与统计。"""
        metrics = self.metrics()
        payload = {
            "schema": SCHEMA,
            "stage": self.name,
            "status": "ok",
            "inputs": self.inputs,
            "inputs_digest": self.digest,
            "tools": self.tools,
            **extra,
            "metrics": metrics,
            "elapsed_s": round(time.monotonic() - self.started, 1),
        }
        profile = self.profile()
        if profile:
            payload["profile"] = profile
        write_crumb(self.crumb_path, payload)
        return payload


@contextmanager
def stage_run(
    layout: Layout,
    recipe: str,
    stage: str,
    tools: dict,
    watch: Sequence[Path] | None = None,
) -> Iterator[Stage]:
    """阶段执行的外壳：失败时留痕并原样抛出，成功路径由阶段自己调 ``finish``。

    ``watch`` 是额外统计实占增量的目录，缺省只看阶段目录。``pack`` 的产物写在
    ``out/loaf/`` 下，只盯着阶段目录会得出零写入。
    """
    directory = stage_dir(layout, recipe, stage)
    measure = meter_mod.Meter([directory, *(watch or [])])
    state = Stage(
        name=stage,
        dir=directory,
        tools=tools,
        started=time.monotonic(),
        measure=measure,
    )
    try:
        with meter_mod.watching(measure):
            yield state
    except Exception as exc:
        write_failure(
            state.crumb_path,
            stage=stage,
            inputs=state.inputs,
            digest=state.digest,
            tools=tools,
            started=state.started,
            error=exc,
            extra=state.failure_extra or None,
            metrics=state.metrics(),
            profile=state.profile(),
        )
        raise
    finally:
        state.metrics()


def describe_error(exc: BaseException) -> str:
    """异常转成一行提示；系统异常往往只有类型、没有消息。"""
    text = str(exc).strip()
    return text or exc.__class__.__name__


def write_failure(
    path: Path,
    *,
    stage: str,
    inputs: list[dict],
    digest: str,
    tools: dict,
    started: float,
    error: BaseException,
    extra: dict | None = None,
    metrics: dict | None = None,
    profile: dict | None = None,
) -> None:
    """写一份失败 crumb，供下次 ``--resume`` 看出终止在哪个阶段、原因为何。

    终止的现场也要度量：反复失败在同一处、又一个字节都没写进去，说明构建停滞在等待
    外部命令，尚未进入编译；排查时首先查看这条信息。
    """
    payload = {
        "schema": SCHEMA,
        "stage": stage,
        "status": "failed",
        "inputs": inputs,
        "inputs_digest": digest,
        "tools": tools,
        "error": describe_error(error),
        "metrics": metrics or {},
        "elapsed_s": round(time.monotonic() - started, 1),
    }
    if profile:
        payload["profile"] = profile
    payload.update(extra or {})
    write_crumb(path, payload)


def inputs_digest(inputs: list[dict], tools: dict | None = None) -> str:
    """把输入清单与工具版本压成一个指纹，供复用判定比较一次。"""
    digest = hashlib.sha256()
    for item in inputs:
        value = item.get("sha256") or item.get("tree") or ""
        digest.update(f"{item.get('path')}:{value}\n".encode())
    for name, version in sorted((tools or {}).items()):
        digest.update(f"tool/{name}:{version}\n".encode())
    return digest.hexdigest()[:16]


def file_input(path: Path, label: str | None = None) -> dict:
    return {"path": label or str(path), "sha256": sha256_file(path)}


def material_input(path: Path, label: str | None = None, *, kind: str | None = None) -> dict:
    return {"path": label or str(path), "sha256": material_mod.digest(path, kind=kind)}


def tree_input(path: Path, label: str | None = None, *, content: bool = False) -> dict:
    return {"path": label or str(path), "tree": tree_digest(path, content=content)}


def git_head(path: Path) -> str | None:
    """ingredient 为 git 工作树时用 HEAD 提交号作为版本标记。"""
    if not (path / ".git").exists():
        return None
    result = subprocess.run(
        ["git", "-C", str(path), "rev-parse", "HEAD"],
        capture_output=True,
        text=True,
        check=False,
    )
    if result.returncode != 0:
        return None
    return result.stdout.strip()


def source_digest() -> str:
    """gloves 与 oven 源码的内容指纹。

    ``__version__`` 只在发布时变化，日常修改实现时由源码内容反映出来。只看 ``.py`` 与
    ``.sh``，``__pycache__`` 里的字节码随解释器与路径变化，不纳入指纹；只做度量的模块
    按 ``SOURCE_EXCLUDES`` 排除。
    """
    digest = hashlib.sha256()
    for package in SOURCE_PACKAGES:
        for path in sorted((SOURCE_ROOT / package).rglob("*")):
            if path.suffix not in SOURCE_SUFFIXES or not path.is_file():
                continue
            relative = path.relative_to(SOURCE_ROOT).as_posix()
            if relative in SOURCE_EXCLUDES:
                continue
            digest.update(f"{relative}:{sha256_file(path)}\n".encode())
    return digest.hexdigest()[:16]


def tools_snapshot() -> dict:
    """记录参与该阶段的工具版本与 gloves 源码指纹，版本或实现变化同样触发重做。"""
    snapshot = {"gloves": __version__, "source": source_digest()}
    snapshot |= tool_versions(("git", "cp", "make"), flag="--version")
    return snapshot


def tool_versions(names: tuple[str, ...], flag: str = "-V") -> dict[str, str]:
    """按名字读版本行，缺件的记为「缺失」。读版本的参数由调用方给出，各工具并不统一。"""
    versions: dict[str, str] = {}
    for name in names:
        binary = shutil.which(name)
        versions[name] = tool_version([binary, flag]) if binary else "缺失"
    return versions


def tool_version(argv: list[str]) -> str:
    """读工具版本行；返回非零时记为「未知」。"""
    result = subprocess.run(argv, capture_output=True, text=True, check=False)
    if result.returncode != 0:
        return "未知"
    return (result.stdout or result.stderr).strip().splitlines()[0]
