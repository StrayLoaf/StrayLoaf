# SPDX-License-Identifier: GPL-3.0-or-later
"""ramdisk 段：把首阶段 init、挂载点、板级模块与覆盖层合成 Android 的 ramdisk 根。

产物分两类：``bake/ramdisk/`` 供核对，``bake/ramdisk.cpio<后缀>`` 供切片引用。
"""

from __future__ import annotations

import gzip
import os
import shutil
from pathlib import Path

from gloves import command, place
from gloves.digest import sha256_file, tree_digest
from gloves.errors import GlovesError, NotAvailable, RecipeError
from gloves.layout import Layout
from gloves.recipe import Recipe, resolve_file
from gloves.ui import Ui

from . import crumb as crumb_mod
from . import modules as modules_mod

COMPRESS_SUFFIX = {"gzip": ".gz", "lz4": ".lz4", "none": ""}
DEFAULT_COMPRESS = "gzip"
# 切片引用非缺省形态时写 ``@ramdisk:lz4``，形态名与 COMPRESS_SUFFIX 的键一致
REFERENCE = "@ramdisk:"
DEFAULT_MODE = 0o644
# 首阶段 init 以 root 身份执行，只需要 root 可读可执行
INIT_MODE = 0o750
# 底座归档的压缩形态按魔数判定：厂商首段 ramdisk 是 gzip，本仓库的切片可写 lz4
BASE_MAGIC = ((b"\x1f\x8b", "gzip"), (b"\x04\x22\x4d\x18", "lz4"))
# libmodprobe 在恢复模式读 modules.load.recovery，缺它时退回 modules.load；两份都写
LOAD_FILES = ("modules.load", "modules.load.recovery")


def declared(recipe: Recipe) -> dict | None:
    """配方是否声明了 ramdisk 段；未声明时 mix 跳过合成。"""
    spec = recipe.data.get("ramdisk")
    if spec is None:
        return None
    if not isinstance(spec, dict):
        raise RecipeError("ramdisk 段须为映射")
    base = spec.get("base")
    if base is None:
        for key in ("init", "dirs"):
            if not spec.get(key):
                raise RecipeError(f"ramdisk 段缺少 {key}（或给出 base 作为底座）")
    elif not isinstance(base, str) or not base:
        raise RecipeError(f"ramdisk.base 须为非空路径: {base!r}")
    compress = str(spec.get("compress", "gzip"))
    if compress not in COMPRESS_SUFFIX:
        raise RecipeError(f"ramdisk.compress 只支持 gzip、lz4、none: {compress!r}")
    modules = spec.get("modules")
    if isinstance(modules, dict):
        for key in ("from", "list"):
            if not modules.get(key):
                raise RecipeError(f"ramdisk.modules 缺少 {key}")
    elif modules is not None and str(modules) not in (recipe.inputs.get("ingredient") or {}):
        raise RecipeError(f"ramdisk.modules 引用的原料未声明: {modules}")
    return spec


def overlays(recipe: Recipe) -> list[str]:
    """ramdisk 段声明的覆盖层目录，按声明顺序合入：同一路径后写入的覆盖先写入的。"""
    spec = declared(recipe)
    if spec is None or spec.get("overlay") is None:
        return []
    raw = spec["overlay"]
    values = [raw] if isinstance(raw, str) else raw
    if not isinstance(values, list) or not all(isinstance(item, str) and item for item in values):
        raise RecipeError("ramdisk.overlay 须为目录或目录列表")
    return values


def modes(recipe: Recipe) -> list[str]:
    """本配方要产出的压缩形态：ramdisk 段的缺省值，加上切片显式引用的那些。

    形态写在各条切片上：同一棵树被 ``boot`` 与 ``vendor_boot`` 各引一次，两片对压缩格式的
    惯例不同，段里只留一个缺省值。
    """
    spec = declared(recipe)
    if spec is None:
        return []
    wanted = {str(spec.get("compress", DEFAULT_COMPRESS))}
    for text in _references(recipe):
        if not text.startswith(REFERENCE):
            continue
        mode = text[len(REFERENCE) :]
        if mode not in COMPRESS_SUFFIX:
            raise RecipeError(
                f"切片引用的 ramdisk 压缩形态未知: {mode!r}，可选 {', '.join(COMPRESS_SUFFIX)}"
            )
        wanted.add(mode)
    return sorted(wanted)


def _references(recipe: Recipe):
    """slices 段里出现的全部字符串，供 ``modes`` 找出对归档的显式引用。"""

    def walk(value):
        if isinstance(value, str):
            yield value
        elif isinstance(value, dict):
            for item in value.values():
                yield from walk(item)
        elif isinstance(value, list):
            for item in value:
                yield from walk(item)

    yield from walk(recipe.data.get("slices") or [])


def inputs(layout: Layout, recipe: Recipe) -> list[dict]:
    """ramdisk 段引入的输入：底座、init、挂载点清单、逐项文件、模块、覆盖层与调试属性。"""
    spec = declared(recipe)
    if spec is None:
        return []
    entries: list[dict] = []
    if spec.get("base") is not None:
        entries.append(
            crumb_mod.file_input(
                _input_file(layout, recipe, str(spec["base"]), "ramdisk.base"),
                label="ramdisk/base",
            )
        )
    if spec.get("init"):
        entries.append(
            crumb_mod.file_input(
                resolve_file(layout, recipe, str(spec["init"])), label="ramdisk/init"
            )
        )
    if spec.get("dirs"):
        entries.append(
            crumb_mod.file_input(
                resolve_file(layout, recipe, str(spec["dirs"])), label="ramdisk/dirs"
            )
        )
    modules = spec.get("modules")
    if isinstance(modules, dict):
        # 模块树与清单都是从另一套配方的产物里取的，内容指纹不能省：同一个 release 下
        # 换一版内核时名字不变，只有内容指纹能察觉
        entries.append(
            crumb_mod.tree_input(
                _input_dir(layout, recipe, str(modules["from"]), "ramdisk.modules"),
                label="ramdisk/modules",
                content=True,
            )
        )
        entries.append(
            crumb_mod.file_input(
                _input_file(layout, recipe, str(modules["list"]), "ramdisk.modules 清单"),
                label="ramdisk/modules/list",
            )
        )
    for item in spec.get("files", []) or []:
        source = resolve_file(layout, recipe, str(item.get("from", "")))
        entries.append(crumb_mod.file_input(source, label=f"ramdisk/file/{item.get('to')}"))
    overlay = spec.get("overlay")
    if overlay:
        for name in overlays(recipe):
            directory = _resolve_dir(layout, recipe, name)
            entries.append(
                crumb_mod.tree_input(directory, label=f"ramdisk/overlay/{name}", content=True)
            )
    debug = spec.get("debug")
    if isinstance(debug, dict) and debug.get("prop"):
        source = resolve_file(layout, recipe, str(debug["prop"]))
        entries.append(crumb_mod.file_input(source, label="ramdisk/debug/prop"))
    return entries


def assemble(
    layout: Layout, recipe: Recipe, artifacts: dict[str, Path], stage_dir: Path, ui: Ui
) -> dict:
    """合成 ramdisk 根并打包，返回产物记录。"""
    spec = declared(recipe)
    if spec is None:
        raise RecipeError("配方未声明 ramdisk 段")

    root = stage_dir / "ramdisk"
    if root.exists():
        shutil.rmtree(root)
    root.mkdir(parents=True)

    # 底座先铺开：厂商首段 ramdisk 里的 fstab 与 e2fsck 不属于本仓库的源码，但必须留着
    base = spec.get("base")
    if base is not None:
        _unpack(_input_file(layout, recipe, str(base), "ramdisk.base"), root, stage_dir, ui)

    # 首阶段 init 先落位，随后的模块与覆盖层不会覆盖它
    if spec.get("init"):
        init = resolve_file(layout, recipe, str(spec["init"]))
        shutil.copyfile(init, root / "init")
        os.chmod(root / "init", INIT_MODE)

    if spec.get("dirs"):
        for directory in _dirs(layout, recipe, str(spec["dirs"])):
            (root / directory).mkdir(parents=True, exist_ok=True)

    modules = spec.get("modules")
    if isinstance(modules, dict):
        count = _pick_modules(layout, recipe, modules, root)
        ui.info(f"ramdisk: 模块 {count} 个（含依赖），按本配方的清单取闭包")
    elif modules is not None:
        tree = artifacts.get(f"{modules}/modules")
        if tree is None:
            raise GlovesError(
                f"ramdisk.modules 引用的模块产物缺失: {modules}（先完成 mix 的模块收集）"
            )
        place.place_tree(tree, root)

    for item in spec.get("files", []) or []:
        source = resolve_file(layout, recipe, str(item.get("from", "")))
        target = root / str(item.get("to", ""))
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)
        os.chmod(target, int(str(item.get("mode", oct(DEFAULT_MODE))), 8))

    for name in overlays(recipe):
        place.place_tree(_resolve_dir(layout, recipe, name), root)

    debug = spec.get("debug")
    if debug:
        _debug_items(layout, recipe, root, debug if isinstance(debug, dict) else {}, ui)

    _normalize_mtime(root)
    packed = _pack(root, stage_dir, modes(recipe), ui)
    count = len(list(root.rglob("*")))
    detail = "、".join(f"{item['compress']} {item['bytes']} 字节" for item in packed)
    ui.info(f"ramdisk: {count} 个条目，{detail}")
    return {
        "path": "ramdisk",
        "tree": tree_digest(root, content=True),
        "packed": packed,
    }


def _input_file(layout: Layout, recipe: Recipe, text: str, what: str) -> Path:
    """ramdisk 段引用的单个文件：先展开跨配方产物标记，再按绝对路径或材料规则定位。"""
    expanded = crumb_mod.external_artifacts(layout, recipe, text)
    candidate = Path(expanded)
    if candidate.is_absolute():
        if not candidate.is_file():
            raise RecipeError(f"{what}缺失: {candidate}")
        return candidate.resolve()
    return resolve_file(layout, recipe, expanded)


def _input_dir(layout: Layout, recipe: Recipe, text: str, what: str) -> Path:
    """ramdisk 段引用的目录：与单个文件同一套定位规则，只多一条目录判定。"""
    expanded = crumb_mod.external_artifacts(layout, recipe, text)
    candidate = Path(expanded)
    if candidate.is_absolute():
        if not candidate.is_dir():
            raise RecipeError(f"{what}缺失: {candidate}")
        return candidate.resolve()
    return _resolve_dir(layout, recipe, expanded)


def _unpack(archive: Path, root: Path, stage_dir: Path, ui: Ui) -> None:
    """把既有的 ramdisk 归档解开铺进根，作为本段继续叠加的底座。

    压缩形态按字节判定：内核接受 gzip 与 lz4 的 legacy 帧，两种都在这里认下。解包交给
    cpio，权限位按归档记录恢复（厂商首段 ramdisk 里的 e2fsck 要可执行）。
    """
    with archive.open("rb") as handle:
        head = handle.read(4)
    form = next((name for magic, name in BASE_MAGIC if head.startswith(magic)), "none")
    cpio = stage_dir / "ramdisk.base.cpio"
    if form == "gzip":
        with gzip.open(archive, "rb") as source, cpio.open("wb") as target:
            shutil.copyfileobj(source, target)
    elif form == "lz4":
        result = command.run_to_file(
            ["lz4", "-dc", str(archive)], target=cpio, label=f"lz4 {archive.name}"
        )
        if not result.ok:
            raise GlovesError(f"lz4 解压失败: {archive.name}: {result.stderr.strip()}")
    else:
        shutil.copyfile(archive, cpio)
    result = command.execute(
        ["cpio", "-idm", "--quiet", "--no-absolute-filenames", "-F", str(cpio)],
        cwd=root,
        label=f"cpio {archive.name}",
    )
    cpio.unlink()
    if not result.ok:
        raise GlovesError(f"cpio 解包失败: {archive.name}: {result.stderr.strip()}")
    ui.debug(f"ramdisk: 底座 {archive.name} 已解开（{form}）")


def _modules_dir(tree: Path) -> tuple[str, Path]:
    """模块树与它的 release：来源写 ``lib/modules`` 的上一层时自动取唯一的版本目录。"""
    nested = tree / "lib" / "modules"
    if nested.is_dir():
        releases = sorted(item for item in nested.iterdir() if item.is_dir())
        if len(releases) != 1:
            raise RecipeError(
                f"ramdisk.modules 的来源里有 {len(releases)} 个内核版本目录，只允许一个: {nested}"
            )
        return releases[0].name, releases[0]
    if (tree / "modules.dep").is_file():
        return tree.name, tree
    raise RecipeError(
        f"ramdisk.modules 的来源既不是 lib/modules 的上一层，也没有 modules.dep: {tree}"
    )


def _pick_modules(layout: Layout, recipe: Recipe, spec: dict, root: Path) -> int:
    """按本配方的清单从另一份配方的模块树里取闭包，平铺进 ``lib/modules/<release>``。

    只收闭包里的 ``.ko``，索引文件全部照搬，``modules.load`` 与 ``modules.load.recovery``
    按闭包顺序重写：首阶段 init 的 libmodprobe 按这两份名单加载，名单之外的模块不进镜像。
    """
    tree = _input_dir(layout, recipe, str(spec["from"]), "ramdisk.modules")
    listing = _input_file(layout, recipe, str(spec["list"]), "ramdisk.modules 清单")
    release, directory = _modules_dir(tree)
    entries = modules_mod.closure(directory / "modules.dep", modules_mod.read_names(listing))
    target = root / "lib" / "modules" / release
    target.mkdir(parents=True, exist_ok=True)
    for entry in entries:
        place.place_file(directory / entry, target / entry)
    # 索引文件（modules.dep、modules.alias、modules.softdep 等）随模块一起走，不以 .ko 结尾
    for item in sorted(directory.iterdir()):
        if item.is_file() and item.suffix != ".ko":
            place.place_file(item, target / item.name)
    load = "".join(f"{Path(entry).name}\n" for entry in entries)
    for name in LOAD_FILES:
        (target / name).write_text(load, encoding="utf-8")
    return len(entries)


def _debug_items(layout: Layout, recipe: Recipe, root: Path, debug: dict, ui: Ui) -> None:
    """调试载荷的两件套：空标记文件与属性文件需成对出现。

    首阶段 init 见到 ``/force_debuggable`` 就把 ``/adb_debug.prop`` 拷进 ``/debug_ramdisk``，
    属性服务以最高优先级加载它，adbd 因此免认证且允许 ``adb root``。缺少其一即无作用。
    """
    prop = debug.get("prop")
    if not prop:
        raise RecipeError("ramdisk.debug 缺少 prop（adb_debug.prop 的来源）")
    marker = str(debug.get("marker", "force_debuggable"))
    (root / marker).write_bytes(b"")
    shutil.copyfile(resolve_file(layout, recipe, str(prop)), root / "adb_debug.prop")
    os.chmod(root / "adb_debug.prop", DEFAULT_MODE)
    ui.info(f"ramdisk: 调试项 {marker} 与 adb_debug.prop 已写入")


def _dirs(layout: Layout, recipe: Recipe, relative: str) -> list[str]:
    """挂载点清单：每行一个相对路径，``#`` 之后是注释。"""
    text = resolve_file(layout, recipe, relative).read_text(encoding="utf-8")
    dirs = [line.split("#", 1)[0].strip() for line in text.splitlines()]
    names = [name for name in dirs if name]
    if not names:
        raise RecipeError(f"ramdisk.dirs 清单为空: {relative}")
    for name in names:
        if name.startswith("/") or ".." in Path(name).parts:
            raise RecipeError(f"ramdisk.dirs 的路径须为相对路径且不得越界: {name}")
    return names


def _resolve_dir(layout: Layout, recipe: Recipe, relative: str) -> Path:
    path = recipe.path.parent / relative
    if not path.is_dir():
        path = layout.pantry_dir(recipe.device) / relative
    if not path.is_dir():
        raise RecipeError(
            f"目录缺失: {relative}（先按配方目录、再按 pantry/{recipe.device}/ 解析）"
        )
    return path


def _normalize_mtime(root: Path) -> None:
    """整棵树的 mtime 归一到可复现时间戳，cpio 头里的时间因此固定。"""
    epoch = crumb_mod.source_date_epoch()
    for path in [root, *root.rglob("*")]:
        os.utime(path, (epoch, epoch), follow_symlinks=False)


def _pack(root: Path, stage_dir: Path, modes_wanted: list[str], ui: Ui) -> list[dict]:
    """按名字排序打进 cpio newc，再按每种形态各压一份，返回产物记录。

    cpio 只收集一次，各形态都从这份中间产物出发。``none`` 形态的产物就是 cpio 归档本身。
    """
    archive = stage_dir / "ramdisk.cpio"
    entries = sorted(path.relative_to(root).as_posix() for path in root.rglob("*"))
    # --reproducible 把 dev/ino 置零并固定序号：inode 每次创建都不同，不置零时归档字节
    # 随文件系统状态漂移，payload 哈希与 loaf_id 就不再可比
    argv = ["cpio", "-o", "-H", "newc", "--owner", "root:root", "--quiet", "--reproducible"]
    result = command.run_to_file(
        argv,
        target=archive,
        cwd=root,
        stdin_text="".join(f"{name}\n" for name in entries),
        label=f"cpio {archive.name}",
    )
    if not result.ok:
        raise GlovesError(f"cpio 打包失败: {result.stderr.strip()}")

    packed: list[dict] = []
    for compress in modes_wanted:
        target = _compress(archive, stage_dir, compress, ui)
        packed.append(
            {
                "compress": compress,
                "path": target.relative_to(stage_dir).as_posix(),
                "sha256": sha256_file(target),
                "bytes": target.stat().st_size,
            }
        )
    if "none" not in modes_wanted:
        archive.unlink()
    return packed


def _compress(archive: Path, stage_dir: Path, compress: str, ui: Ui) -> Path:
    """把 cpio 归档压成指定形态；``none`` 原样返回中间产物。"""
    if compress == "none":
        return archive
    target = stage_dir / f"ramdisk.cpio{COMPRESS_SUFFIX[compress]}"
    if compress == "gzip":
        # -n 不写文件名与时间戳，级别 1 换速度
        argv = ["gzip", "-n", "-1", "-c", str(archive)]
    else:
        # 内核的 ramdisk 解压只认 legacy 帧，标准帧会报格式不符
        argv = ["lz4", "-l", "-c", str(archive)]
    tool = argv[0]
    if shutil.which(tool) is None:
        raise NotAvailable(f"ramdisk 压缩需要 {tool}")
    ui.debug(f"压缩 ramdisk: {' '.join(argv)}")
    result = command.run_to_file(argv, target=target, label=f"{tool} {archive.name}")
    if not result.ok:
        raise GlovesError(f"{tool} 压缩失败: {result.stderr.strip()}")
    return target
