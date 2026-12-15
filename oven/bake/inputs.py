# SPDX-License-Identifier: GPL-3.0-or-later
"""打包输入的指纹：配方、印章、ramdisk 来源、mix 产物与逐片声明的来源文件。"""

from __future__ import annotations

import json

from gloves import stamp as stamp_mod
from gloves.digest import sha256_bytes
from gloves.errors import GlovesError
from gloves.layout import Layout
from gloves.recipe import Recipe
from gloves.ui import Ui
from oven import crumb as crumb_mod
from oven import ramdisk as ramdisk_mod
from oven import rootfs as rootfs_mod

from . import boot
from . import source as source_mod


def collect(layout: Layout, recipe: Recipe, mix_crumb: dict, answers: dict, ui: Ui) -> list[dict]:
    inputs = [
        crumb_mod.file_input(recipe.path, label="recipe/recipe.yaml"),
        crumb_mod.epoch_input(),
        {"path": "mix/output", "tree": str(mix_crumb.get("output", {}).get("tree", ""))},
    ]
    vendor = mix_crumb.get("vendor")
    if vendor:
        record = json.dumps(vendor, sort_keys=True, ensure_ascii=False).encode()
        inputs.append({"path": "mix/vendor", "sha256": sha256_bytes(record)})
    # 换一把印章密钥后 footer 与签名都会变
    stamp = stamp_mod.declared(layout, recipe)
    if stamp is not None:
        inputs.append(crumb_mod.file_input(stamp.key_path, label="stamp/key"))
        if stamp.pkmd_path is not None:
            inputs.append(crumb_mod.file_input(stamp.pkmd_path, label="stamp/pkmd"))
    # ramdisk 由 bake 合成，内容由它声明的文件与 mix 产物决定，那两项已在上面的条目里；
    # 预下载它的归档要求先执行一遍合成，--resume 就失去意义
    inputs += ramdisk_mod.inputs(layout, recipe)
    if answers:
        inputs.append({"path": "rootfs/answers", "sha256": rootfs_mod.answers_digest(answers)})
    for spec in recipe.slices:
        fmt = source_mod.format_of(spec, answers)
        name = str(spec.get("name"))
        its = spec.get("its")
        if its:
            path = source_mod.resolve(recipe, str(its), "its 模板")
            inputs.append(crumb_mod.file_input(path, label=f"its/{path.name}"))
        if fmt in {"ext4", "f2fs", "vfat"}:
            if spec.get("source"):
                inputs.append(content_input(layout, recipe, spec, mix_crumb))
            # vfat 的 files 逐条入指纹；引用本次构建已产出的切片时，它的输入已在上面的条目里
            for index, item in enumerate(spec.get("files") or []):
                if fmt != "vfat" or str(item.get("from", "")).startswith("@slice:"):
                    continue
                inputs.append(
                    file_input(
                        layout,
                        recipe,
                        {"name": name, "source": item.get("from")},
                        f"files/{name}/{index}",
                    )
                )
            if spec.get("file_contexts"):
                inputs.append(file_input(layout, recipe, spec, f"contexts/{name}", "file_contexts"))
            if spec.get("labels"):
                inputs.append(file_input(layout, recipe, spec, f"labels/{name}", "labels"))
        elif fmt == "image":
            inputs.append(file_input(layout, recipe, spec, f"source/{name}"))
        elif fmt == "fit":
            for item in spec.get("data", []) or []:
                if source_mod.is_ramdisk_ref(str(item.get("from", ""))):
                    continue
                inputs.append(
                    file_input(
                        layout,
                        recipe,
                        {"name": name, "source": item.get("from")},
                        f"data/{item.get('name')}",
                    )
                )
        elif fmt == "android-boot":
            for key, _flag in boot.BOOT_FILES:
                declared = spec.get(key)
                if isinstance(declared, dict):
                    # 部件写成 {from, gzip} 时来源在 from 里，压缩不影响输入指纹
                    declared = declared.get("from")
                if declared and source_mod.is_ramdisk_ref(str(declared)):
                    continue
                if declared:
                    inputs.append(
                        file_input(
                            layout,
                            recipe,
                            {"name": name, key: str(declared)},
                            f"{key}/{name}",
                            key,
                        )
                    )
        elif fmt == "vendor_boot":
            declared = str(spec.get("ramdisk", ""))
            if declared and not source_mod.is_ramdisk_ref(declared):
                inputs.append(file_input(layout, recipe, spec, f"ramdisk/{name}", "ramdisk"))
            for index, path in enumerate(source_mod.source_paths(layout, recipe, spec, "dtb")):
                inputs.append(crumb_mod.file_input(path, label=f"dtb/{name}/{index}"))
            config = spec.get("vendor_bootconfig")
            for index, item in enumerate(config if isinstance(config, list) else [config]):
                if item:
                    inputs.append(
                        crumb_mod.file_input(
                            source_mod.resolve(recipe, str(item), "vendor_bootconfig 文件"),
                            label=f"bootconfig/{name}/{index}",
                        )
                    )
        elif fmt == "dtbo":
            for index, path in enumerate(source_mod.source_paths(layout, recipe, spec, "dtb")):
                inputs.append(crumb_mod.file_input(path, label=f"dtb/{name}/{index}"))
        elif fmt == "super":
            for member in spec.get("members") or []:
                if str(member.get("source", "")).startswith("@slice:"):
                    # 引用本次构建已产出的切片，它的输入已在上面的条目里
                    continue
                # erase_footer 只去掉副本的尾部，来源镜像仍作为输入
                inputs.append(
                    file_input(
                        layout,
                        recipe,
                        {"name": name, "source": member.get("source")},
                        f"member/{member.get('partition')}",
                    )
                )
        # 槽位展开的片共用同一组输入，逐名字各算一遍只会重复同一条哈希
    ui.debug(f"输入指纹 {crumb_mod.inputs_digest(inputs)}")
    vendor = (mix_crumb or {}).get("vendor")
    if isinstance(vendor, dict):
        # vendor 树的标签与内容同源，都进指纹；bake 只读 mix crumb 里的值
        inputs.append({"path": "vendor/tree", "tree": vendor.get("tree", "")})
        for key in ("file_contexts", "labels"):
            inputs.append({"path": f"vendor/{key}", "sha256": vendor.get(key, "")})

    return inputs


def file_input(layout: Layout, recipe: Recipe, spec: dict, label: str, key: str = "source") -> dict:
    return crumb_mod.file_input(source_mod.source_path(layout, recipe, spec, key), label=label)


def content_input(layout: Layout, recipe: Recipe, spec: dict, mix_crumb: dict) -> dict:
    """打包源目录的指纹：``@rootfs`` 直接用 mix 记录，其余算内容指纹。"""
    label = f"source/{spec.get('name')}"
    if str(spec.get("source")) == "@rootfs":
        # mix 已对 rootfs 算过内容指纹，这里沿用该结果：@rootfs 为数 GB 的目录
        tree = str((mix_crumb.get("rootfs") or {}).get("tree", ""))
        if not tree:
            raise GlovesError("mix crumb 未记录 rootfs 指纹，重做 mix 阶段后再打包")
        return {"path": label, "tree": tree}
    directory = source_mod.source_dir(layout, recipe, spec)
    # 打包源目录可能被手工改动，内容指纹才能察觉同尺寸的修改
    return crumb_mod.tree_input(directory, label=label, content=True)
