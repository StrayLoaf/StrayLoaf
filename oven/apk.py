# SPDX-License-Identifier: GPL-3.0-or-later
"""apk 构建单元：RRO 覆盖包由 aapt2 编资源、zipalign 对齐、apksigner 签名。

签名须用与 framework-res 相同的平台测试密钥。
"""

from __future__ import annotations

import json
import os
import shutil
from pathlib import Path

from gloves import command
from gloves.digest import sha256_bytes, tree_digest
from gloves.errors import GlovesError, RecipeError
from gloves.layout import Layout
from gloves.recipe import Recipe
from gloves.ui import Ui

from . import aosp, prebuilt
from . import crumb as crumb_mod

# AOSP 输入的缺省位置按 Android 16 的平台代次定，换平台时由配方覆盖
DEFAULT_ANDROID_JAR = "prebuilts/sdk/36/public/android.jar"
DEFAULT_KEY = "build/target/product/security/platform.pk8"
DEFAULT_CERT = "build/target/product/security/platform.x509.pem"
# 打包用到的宿主工具：先编资源再链接，签名在对齐之后
TOOLS = ("aapt2", "zipalign", "apksigner")


def declared(recipe: Recipe) -> dict[str, dict]:
    """校验并返回各原料的 apk 段，按角色索引。"""
    units: dict[str, dict] = {}
    for role, spec in (recipe.inputs.get("ingredient") or {}).items():
        if not isinstance(spec, dict):
            continue
        build = spec.get("build")
        if not isinstance(build, dict) or "apk" not in build:
            continue
        units[str(role)] = _check_block(str(role), build["apk"])
        # 现场编译与预制同时声明，--hal 才可从中选择
        prebuilt.require(recipe, str(role), "apk")
    return units


def _check_block(role: str, block: object) -> dict:
    """apk 段的静态字段：落点与树内输入都须写成相对路径。"""
    if not isinstance(block, dict):
        raise RecipeError(f"ingredient/{role} 的 build.apk 须为映射")
    to = block.get("to", f"overlay/{role}.apk")
    if not isinstance(to, str) or not to or to.startswith("/"):
        raise RecipeError(f"ingredient/{role} 的 build.apk.to 须写成相对产物根的路径: {to!r}")
    for field in ("android_jar", "key", "cert"):
        value = block.get(field)
        if value is None:
            continue
        if not isinstance(value, str) or not value or value.startswith("/"):
            raise RecipeError(
                f"ingredient/{role} 的 build.apk.{field} 须写成相对 AOSP 树的路径: {value!r}"
            )
    files = block.get("files") or []
    if not isinstance(files, list):
        raise RecipeError(f"ingredient/{role} 的 build.apk.files 须为列表")
    for entry in files:
        if not isinstance(entry, dict) or not entry.get("from") or not entry.get("to"):
            raise RecipeError(f"ingredient/{role} 的 build.apk.files 每项须有 from 与 to")
        if str(entry["to"]).startswith("/"):
            raise RecipeError(f"ingredient/{role} 的 build.apk.files.to 须为相对路径")
    return {**block, "to": to}


def inputs(layout: Layout, recipe: Recipe, ui: Ui | None = None) -> list[dict]:
    """apk 一侧的输入指纹：原料树内容、AOSP 的 android.jar 与平台密钥。

    与 soong 不同，覆盖包的产物只由这几份输入决定，所以原料树按整棵树算内容指纹：
    改一条资源要重打一次包，而 ``prepare`` 输出的结构指纹只看尺寸与权限位。
    """
    entries: list[dict] = []
    for role, spec in declared(recipe).items():
        if recipe.hal == "prebuilt":
            root = prebuilt.dir(layout, recipe, role)
            entries.append(
                {
                    "path": f"apk/{role}/pick",
                    "sha256": sha256_bytes(f"prebuilt:{root}".encode()),
                }
            )
            entries.append(crumb_mod.tree_input(root, label=f"apk/{role}/prebuilt", content=True))
            continue
        tree = aosp.tree_path(recipe, spec, ui, marker=aosp.SDK_MARKER)
        payload = {"tree": str(tree), "to": spec["to"], "pick": recipe.hal}
        entries.append(
            {
                "path": f"apk/{role}",
                "sha256": sha256_bytes(json.dumps(payload, sort_keys=True).encode()),
            }
        )
        entries.append(
            crumb_mod.tree_input(
                _source_dir(layout, recipe, role), label=f"apk/{role}/source", content=True
            )
        )
        for field, default in (
            ("android_jar", DEFAULT_ANDROID_JAR),
            ("key", DEFAULT_KEY),
            ("cert", DEFAULT_CERT),
        ):
            path = aosp.tree_file(tree, str(spec.get(field, default)), f"apk/{role}/{field}")
            entries.append(crumb_mod.file_input(path, label=f"apk/{role}/{field}"))
    return entries


def build(
    layout: Layout,
    recipe: Recipe,
    role: str,
    spec: dict,
    source: Path,
    stage_dir: Path,
    ui: Ui,
    jobs: int,
) -> list[dict]:
    """打一个覆盖包，产物落 ``mix/artifacts/<角色>/``。"""
    tree = aosp.tree_path(recipe, spec, ui, marker=aosp.SDK_MARKER)
    manifest = source / "AndroidManifest.xml"
    resources = source / "res"
    if not manifest.is_file():
        raise GlovesError(f"ingredient/{role} 缺 AndroidManifest.xml: {manifest}")
    if not resources.is_dir():
        raise GlovesError(f"ingredient/{role} 缺 res 目录: {resources}")
    android_jar = aosp.tree_file(
        tree, str(spec.get("android_jar", DEFAULT_ANDROID_JAR)), f"ingredient/{role} 的 android.jar"
    )
    key = aosp.tree_file(tree, str(spec.get("key", DEFAULT_KEY)), f"ingredient/{role} 的签名私钥")
    cert = aosp.tree_file(
        tree, str(spec.get("cert", DEFAULT_CERT)), f"ingredient/{role} 的签名证书"
    )

    work = stage_dir / "build" / role
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    log_path = stage_dir / "log" / f"{role}.log"
    log_path.parent.mkdir(parents=True, exist_ok=True)
    log_path.write_text("", encoding="utf-8")

    compiled = work / "compiled.zip"
    unsigned = work / "unsigned.apk"
    aligned = work / "aligned.apk"
    signed = work / "signed.apk"
    env = dict(os.environ)

    command.run(
        ["aapt2", "compile", "--dir", str(resources), "-o", str(compiled)],
        cwd=work,
        env=env,
        log_path=log_path,
        ui=ui,
        failure=f"覆盖包的资源编译失败: {role}",
        label=f"aapt2 compile {role}",
    )
    command.run(
        [
            "aapt2",
            "link",
            "-o",
            str(unsigned),
            "--manifest",
            str(manifest),
            "-I",
            str(android_jar),
            str(compiled),
        ],
        cwd=work,
        env=env,
        log_path=log_path,
        ui=ui,
        failure=f"覆盖包的资源链接失败: {role}",
        label=f"aapt2 link {role}",
    )
    # apksigner 的 v2 签名在 zipalign 之后进行
    command.run(
        ["zipalign", "-f", "4", str(unsigned), str(aligned)],
        cwd=work,
        env=env,
        log_path=log_path,
        ui=ui,
        failure=f"覆盖包对齐失败: {role}",
        label=f"zipalign {role}",
    )
    command.run(
        [
            "apksigner",
            "sign",
            "--key",
            str(key),
            "--cert",
            str(cert),
            "--out",
            str(signed),
            str(aligned),
        ],
        cwd=work,
        env=env,
        log_path=log_path,
        ui=ui,
        failure=f"覆盖包签名失败: {role}",
        label=f"apksigner sign {role}",
    )
    # 签名结果当场复核：装进镜像之后再验一次要解出 ext4
    command.run(
        ["apksigner", "verify", str(signed)],
        cwd=work,
        env=env,
        log_path=log_path,
        ui=ui,
        failure=f"覆盖包签名校验失败: {role}",
        label=f"apksigner verify {role}",
    )

    root = stage_dir / "artifacts" / role
    target = root / spec["to"]
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(signed, target)
    target.chmod(0o644)
    ui.info(f"artifacts/{role}/{spec['to']}  {target.stat().st_size} 字节")

    for entry in spec.get("files") or []:
        origin = source / str(entry["from"])
        if not origin.is_file():
            raise GlovesError(f"ingredient/{role} 的附加文件缺失: {origin}")
        destination = root / str(entry["to"])
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(origin, destination)
        destination.chmod(0o644)
        ui.debug(f"artifacts/{role}/{entry['to']}  {destination.stat().st_size} 字节")

    return [
        {
            "ingredient": role,
            "path": root.relative_to(stage_dir).as_posix(),
            "tree": tree_digest(root, content=True),
        }
    ]


def _source_dir(layout: Layout, recipe: Recipe, role: str) -> Path:
    """prepare 展开的原料树：apk 单元只读这一份。"""
    path = (
        crumb_mod.stage_dir(layout, recipe.name, "prepare")
        / "src"
        / role
        / recipe.ingredient_version(role)
    )
    if not path.is_dir():
        raise GlovesError(f"prepare 产物缺失: {path}")
    return path
