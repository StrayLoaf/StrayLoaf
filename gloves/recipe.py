# SPDX-License-Identifier: GPL-3.0-or-later
"""配方卡读取与字段校验。

配方全名为 ``<设备>/<系统>``，对应 ``recipe/<设备>/<系统>/recipe.yaml``。格式与尺寸写法的
错误在开烤之前报出，目录存在性与答案数值留在各阶段核对。
"""

from __future__ import annotations

import re
from dataclasses import dataclass, replace
from pathlib import Path, PurePosixPath

import yaml

from . import modules as modules_mod
from . import signing as signing_mod
from .errors import RecipeError
from .layout import Layout
from .modules import Module

SCHEMA = 1
RECIPE_STAGES = ("prepare", "mix", "bake", "pack")
TOKEN = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._+-]*$")
ROLE_TOKEN = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._+@-]*$")
SELECTOR_TOKEN = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._+-]*(?:@[A-Za-z0-9][A-Za-z0-9._+-]*)?$")
SLICE_EXTENSIONS = {
    "fit": "itb",
    "ext4": "img",
    "f2fs": "img",
    "vfat": "img",
    "image": "img",
    "android-boot": "img",
    "vendor_boot": "img",
    "dtbo": "img",
    "vbmeta": "img",
    "super": "img",
    "edk2": "img",
}
EDK2_HEADER_VERSIONS = (1, 2)
EDK2_HEADER_VERSION = 1
SLICE_FORMATS = tuple(SLICE_EXTENSIONS)
DEFAULT_IMAGE_SIZE = "512M"
AVB_FORMATS = ("image", "android-boot", "vendor_boot", "dtbo", "ext4", "f2fs")
AVB_ALGORITHMS = (
    "NONE",
    "SHA256_RSA2048",
    "SHA256_RSA4096",
    "SHA256_RSA8192",
    "SHA512_RSA2048",
    "SHA512_RSA4096",
    "SHA512_RSA8192",
)
SLOT_VALUES = ("ab",)
MARGIN_PERCENT = re.compile(r"^\d+(?:\.\d+)?%$")
MAX_LABEL = 16
SIZE_UNITS = {"k": 1 << 10, "m": 1 << 20, "g": 1 << 30}
HAL_PICKS = ("source", "prebuilt")
DEFAULT_PROFILE = "dev"
PROFILE_KEYS = ("env", "fragments")
BUILD_BACKENDS = ("soong", "apk", "script", "dkms", "kbuild")
MAKE_KEYS = ("defconfig", "fragments", "targets", "make")


@dataclass(frozen=True)
class Recipe:
    device: str
    system: str
    path: Path
    data: dict
    hal: str = "source"
    modules: tuple[Module, ...] = ()

    @property
    def name(self) -> str:
        """配方全名，形如 ``dby-w09/archlinux``。"""
        return f"{self.device}/{self.system}"

    def with_hal(self, hal: str) -> Recipe:
        """换一条构建途径；配方文本不变，只换这一轮消费哪一份声明。"""
        if hal not in HAL_PICKS:
            raise RecipeError(f"构建途径须为 {' 或 '.join(HAL_PICKS)}，收到 {hal!r}")
        return replace(self, hal=hal)

    def prebuilt_units(self) -> dict[str, str]:
        """声明了预制产物的单元，按角色索引到 ``prebuilt`` 的来源串。"""
        units: dict[str, str] = {}
        for role, spec in (self.inputs.get("ingredient") or {}).items():
            if isinstance(spec, dict) and spec.get("prebuilt"):
                units[role] = str(spec["prebuilt"])
        return units

    def active_ingredients(self) -> dict[str, dict]:
        """这一轮实际消费的原料声明。

        选 ``prebuilt`` 时跳过只在 AOSP 树里现场编译的单元：源码树不同步，prepare 不展开，mix
        不编译，vendor 根改从预制目录导入。
        """
        active: dict[str, dict] = {}
        for role, spec in (self.inputs.get("ingredient") or {}).items():
            if self.hal == "prebuilt" and isinstance(spec, dict) and spec.get("prebuilt"):
                continue
            active[role] = spec
        return active

    @property
    def hardware(self) -> dict:
        return self.data["hardware"]

    @property
    def inputs(self) -> dict:
        return self.data["inputs"]

    @property
    def slices(self) -> list[dict]:
        return self.data.get("slices", [])

    @property
    def stages(self) -> tuple[str, ...]:
        """配方声明的阶段范围；缺省为四阶段，基座配方写 ``[prepare, mix]``。"""
        declared = self.data.get("stages")
        if declared is None:
            return RECIPE_STAGES
        return tuple(str(item) for item in declared)

    def clip_stages(self, requested: tuple[str, ...]) -> tuple[tuple[str, ...], tuple[str, ...]]:
        """按配方阶段范围保留请求阶段，返回 ``(执行阶段, 跳过阶段)``。"""
        allowed = self.stages
        selected = tuple(stage for stage in requested if stage in allowed)
        skipped = tuple(stage for stage in requested if stage not in allowed)
        return selected, skipped

    @property
    def depends(self) -> tuple[str, ...]:
        """本配方依赖的其它配方全名，按声明顺序。"""
        return tuple(str(item) for item in self.data.get("depends") or ())

    @property
    def taste(self) -> dict:
        return self.data.get("taste", {})

    @property
    def kernel_flavor(self) -> str:
        return str(self.hardware.get("kernel_flavor", "mainline"))

    @property
    def libc(self) -> str:
        return str(self.hardware.get("libc", "glibc"))

    def profile(self, name: str) -> dict:
        """按名称取出构建 profile；配方未声明 profiles 时只接受缺省 dev。"""
        profiles = self.data.get("profiles")
        if profiles is None:
            if name != DEFAULT_PROFILE:
                raise RecipeError(f"配方未声明 profiles，无法选择 {name}")
            return {}
        if name not in profiles:
            available = "、".join(sorted(profiles))
            raise RecipeError(f"未知 profile {name}，可选：{available}")
        return dict(profiles[name])

    def profile_fragments(self, name: str) -> list[str]:
        return [str(item) for item in self.profile(name).get("fragments", [])]

    def ingredient(self, role: str) -> dict:
        spec = self.inputs.get("ingredient", {}).get(role)
        if not isinstance(spec, dict):
            raise RecipeError(f"配方未声明原料 {role}")
        return spec

    def ingredient_version(self, role: str) -> str:
        """原料版本，参与 ``ingredient/<种类>/<版本>`` 与阶段目录定位。"""
        return str(self.ingredient(role)["version"])


def resolve_file(layout: Layout, recipe: Recipe, relative: str) -> Path:
    """配方目录内的文件，找不到时按 ``pantry/<设备>/`` 解析。

    厂商固件与预下载的二进制件留在 pantry，配方目录只放声明式文本，因此解析顺序固定为配方
    目录在前。
    """
    if not relative:
        raise RecipeError("路径为空")
    candidates = (
        recipe.path.parent / relative,
        layout.pantry_dir(recipe.device) / relative,
    )
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    raise RecipeError(f"文件缺失: {relative}（先按配方目录、再按 pantry/{recipe.device}/ 解析）")


def resolve_repo_file(layout: Layout, recipe: Recipe, relative: str) -> Path:
    """仓库内共用文件：先按配方目录、再按仓库根解析。

    ``build.script`` 引用的是仓库里的构建脚本（例如 ``tools/host/qcom/edk2-build.sh``），
    与 ``files`` 的材料不同，这类脚本按仓库根定位；配方自带脚本时就近放在配方目录下，
    同名时以配方目录那份为准。
    """
    if not relative:
        raise RecipeError("路径为空")
    candidates = (recipe.path.parent / relative, layout.root / relative)
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    raise RecipeError(f"文件缺失: {relative}（先按配方目录、再按仓库根解析）")


def load_recipe(layout: Layout, name: str, hal: str = "source") -> Recipe:
    device, sep, system = name.partition("/")
    if not sep:
        raise RecipeError(f"配方名须为 <设备>/<系统> 形式: {name!r}，例如 dby-w09/archlinux")
    _check_token("设备代号", device)
    _check_token("系统名", system)

    path = layout.recipe_file(device, system)
    if not path.is_file():
        raise RecipeError(f"配方卡缺失: {path}")
    try:
        data = yaml.safe_load(path.read_text(encoding="utf-8"))
    except yaml.YAMLError as exc:
        raise RecipeError(f"配方卡解析失败: {path}: {exc}") from exc
    if not isinstance(data, dict):
        raise RecipeError(f"配方卡顶层须为映射: {path}")
    if data.get("schema") != SCHEMA:
        raise RecipeError(f"配方卡 schema 版本未知: {data.get('schema')!r}")
    if str(data.get("device", "")) != device:
        raise RecipeError(f"配方卡声明的 device 与目录名不一致: {data.get('device')} != {device}")
    if str(data.get("system", "")) != system:
        raise RecipeError(f"配方卡声明的 system 与目录名不一致: {data.get('system')} != {system}")
    for key in ("hardware", "inputs"):
        if not isinstance(data.get(key), dict):
            raise RecipeError(f"配方卡缺少映射段 {key}: {path}")
    _check_depends(data, path, f"{device}/{system}")
    imports = _check_module_imports(data, path, layout)
    sdk = _hardware_sdk(data, path)
    loaded_modules = modules_mod.load(layout.root, path.parent, imports, sdk=sdk)
    modules_mod.merge(path.parent, data, loaded_modules, hal=hal)
    _check_stages(data, path)
    _check_ingredients(data, path)
    _check_profiles(data, path)
    return Recipe(
        device=device,
        system=system,
        path=path,
        data=data,
        modules=tuple(loaded_modules),
    ).with_hal(hal)


def parse_size(text: str) -> int:
    """把 ``512M``、``8G`` 这类尺寸换成字节数，供镜像尺寸与校验共用。"""
    label = text.strip().lower()
    factor = SIZE_UNITS.get(label[-1:], 1)
    number = label[:-1] if label[-1:] in SIZE_UNITS else label
    try:
        return int(float(number) * factor)
    except ValueError as exc:
        raise RecipeError(f"无法解析尺寸: {text}") from exc


def expand_vars(recipe: Recipe, value: str, jobs: int = 1) -> str:
    """展开配方文本里的模板变量：``{cross}`` 为交叉编译器前缀，``{jobs}`` 为并行数。

    编译环境的 env 与 rootfs 里的 modules_install 展开同一套变量，实现只留一份。
    """
    cross = str(recipe.inputs.get("toolchain", {}).get("cross", ""))
    return value.replace("{cross}", cross).replace("{jobs}", str(jobs))


def slice_names(spec: dict) -> list[str]:
    """切片展开后的名字：声明 ``slots: ab`` 时按槽位成对，其余单片。"""
    name = str(spec.get("name", ""))
    if spec.get("slots") == "ab":
        return [f"{name}_a", f"{name}_b"]
    return [name]


def parse_margin(text: str) -> tuple[str, float]:
    """余量写法，返回 ``(percent|size, 数值)``；``10%`` 与 ``128M`` 两种都可用。"""
    label = str(text).strip()
    if MARGIN_PERCENT.match(label):
        return "percent", float(label[:-1])
    return "size", float(parse_size(label))


def validate_stamp(recipe: Recipe) -> None:
    """stamp 段的静态字段：算法与密钥名。

    密钥本体与权限由 ``stamp.declared`` 在运行时核对，这需要仓库根目录。
    """
    spec = recipe.data.get("stamp")
    if spec is None:
        return
    if not isinstance(spec, dict):
        raise RecipeError("stamp 段须为映射")
    algorithm = str(spec.get("algorithm", ""))
    signing = [name for name in AVB_ALGORITHMS if name != "NONE"]
    if algorithm not in signing:
        raise RecipeError(
            f"stamp.algorithm 须为签名算法（{', '.join(signing)}），收到 {algorithm!r}"
        )
    key_id = spec.get("key_id")
    if key_id is not None:
        _check_token("stamp.key_id", str(key_id))


def validate_slices(recipe: Recipe) -> None:
    """核对 slices 段的静态字段，缺省段留给 bake 阶段报告。

    这些错误原本要等编译完成、进入 bake 才暴露，开烤前一次查清能省掉整轮编译。
    """
    slices = recipe.slices
    if not slices:
        return
    if not isinstance(slices, list):
        raise RecipeError("slices 须为列表")

    seen: set[str] = set()
    for index, spec in enumerate(slices):
        if not isinstance(spec, dict):
            raise RecipeError(f"slices[{index}] 须为映射")
        name = spec.get("name")
        if not isinstance(name, str) or not name:
            raise RecipeError(f"slices[{index}] 缺少 name")
        _check_token(f"slices[{index}] 的 name", name)
        if name in seen:
            raise RecipeError(f"slice 名重复: {name}")
        seen.add(name)
        declared = spec.get("format")
        if not isinstance(declared, str) or not declared:
            raise RecipeError(f"slice {name} 缺少 format")
        possible = slice_formats(recipe, declared, name)
        if "fit" in possible and not spec.get("its"):
            raise RecipeError(f"slice {name} 的 fit 格式需要 its 模板")
        if possible & {"ext4", "f2fs"} and not spec.get("source"):
            raise RecipeError(f"slice {name} 的文件系统格式需要 source 目录")
        if "vfat" in possible and not (spec.get("source") or spec.get("files")):
            raise RecipeError(f"slice {name} 的 vfat 格式需要 source 目录或 files 列表")
        if "vfat" in possible:
            _validate_vfat_files(name, spec)
        size = spec.get("size")
        if size is not None and str(size) != "auto":
            parse_size(str(size))
        margin = spec.get("margin")
        if margin is not None:
            if size is not None:
                raise RecipeError(f"slice {name} 的 size 与 margin 不能同时声明")
            parse_margin(str(margin))
        slots = spec.get("slots")
        if slots is not None and slots not in SLOT_VALUES:
            raise RecipeError(f"slice {name} 的 slots 只支持 ab: {slots!r}")
        if "image" in possible and not spec.get("source"):
            raise RecipeError(f"slice {name} 的 image 格式需要 source")
        if possible & {"android-boot", "vendor_boot"} and spec.get("header_version") is None:
            raise RecipeError(f"slice {name} 的引导镜像格式需要 header_version")
        if "android-boot" in possible and not spec.get("kernel"):
            raise RecipeError(f"slice {name} 的 android-boot 格式需要 kernel")
        if "android-boot" in possible:
            _validate_android_boot(name, spec)
        if "edk2" in possible:
            _validate_edk2(name, spec)
        if possible & {"dtbo", "vendor_boot"}:
            _validate_dtb(name, spec)
        if "super" in possible:
            _validate_members(name, spec)
        if "vbmeta" in possible:
            _validate_chain(name, spec)
        if "avb" in spec:
            if not possible & set(AVB_FORMATS):
                raise RecipeError(
                    f"slice {name} 的 avb 只适用于 {', '.join(AVB_FORMATS)}，"
                    f"当前格式为 {'/'.join(sorted(possible))}"
                )
            _validate_avb(name, spec)
        _validate_labels(name, spec, possible)
        label = spec.get("label")
        if label is not None and len(str(label).encode("utf-8")) > MAX_LABEL:
            raise RecipeError(
                f"slice {name} 的 label 超过 {MAX_LABEL} 字节（文件系统卷标上限）: {label}"
            )


def _validate_android_boot(name: str, spec: dict) -> None:
    """android-boot 的部件与地址字段。

    kernel 可写 ``{from, gzip, level}``：ABL 解压内核，原厂 recovery 链的内核就是 gzip 流。
    地址字段交给 mkbootimg 的同名选项，写法须为整数，十六进制前缀照写。
    """
    kernel = spec.get("kernel")
    if isinstance(kernel, dict):
        if not kernel.get("from"):
            raise RecipeError(f"slice {name} 的 kernel 映射缺少 from")
        level = kernel.get("level")
        if level is not None:
            try:
                value = int(str(level))
            except ValueError as exc:
                raise RecipeError(f"slice {name} 的 kernel.level 须为整数: {level!r}") from exc
            if not 0 <= value <= 9:
                raise RecipeError(f"slice {name} 的 kernel.level 须在 0 到 9 之间: {level!r}")
    header = str(spec.get("header_version"))
    for key in (
        "base",
        "kernel_offset",
        "ramdisk_offset",
        "second_offset",
        "tags_offset",
        "dtb_offset",
    ):
        value = spec.get(key)
        if value is None:
            continue
        try:
            int(str(value), 0)
        except ValueError as exc:
            raise RecipeError(f"slice {name} 的 {key} 须为整数: {value!r}") from exc
    if spec.get("dtb_offset") is not None and header in {"0", "1"}:
        raise RecipeError(f"slice {name} 的 dtb_offset 只适用于头版本 2 及以上: {header}")


def _validate_labels(name: str, spec: dict, possible: set[str]) -> None:
    """带 SELinux 标签的 ext4：上下文文件、可选的标签表与挂载点。

    标签由 e2fsdroid 按 file_contexts 写入，缺任意一项都产不出带标签的镜像。
    """
    contexts = spec.get("file_contexts")
    labels = spec.get("labels")
    mount = spec.get("mount")
    if contexts is None and labels is None and mount is None:
        return
    if "ext4" not in possible:
        raise RecipeError(f"slice {name} 的 file_contexts 只适用于 ext4 格式")
    if not isinstance(contexts, str) or not contexts:
        raise RecipeError(f"slice {name} 的 labels 与 mount 需要配合 file_contexts")
    if labels is not None and (not isinstance(labels, str) or not labels):
        raise RecipeError(f"slice {name} 的 labels 须为非空路径")
    if not isinstance(mount, str) or not mount.startswith("/"):
        raise RecipeError(
            f"slice {name} 的 file_contexts 需要绝对路径的 mount（e2fsdroid 的挂载点）"
        )


def _validate_vfat_files(name: str, spec: dict) -> None:
    """vfat 的 files 段：每项给出 from 与镜像内的相对 to 路径。

    from 的写法与 source 的逐条引用相同（``@slice:``、材料前缀或配方目录内的相对位置），
    静态校验只检查形状，解析与存在性交给 bake。
    """
    items = spec.get("files")
    if items is None:
        return
    if not isinstance(items, list):
        raise RecipeError(f"slice {name} 的 files 须为列表")
    for index, item in enumerate(items):
        if not isinstance(item, dict):
            raise RecipeError(f"slice {name} 的 files[{index}] 须为映射")
        origin = item.get("from")
        if not isinstance(origin, str) or not origin:
            raise RecipeError(f"slice {name} 的 files[{index}] 缺少 from")
        target = item.get("to")
        if not isinstance(target, str) or not target:
            raise RecipeError(f"slice {name} 的 files[{index}] 缺少 to")
        path = PurePosixPath(target)
        if path.is_absolute() or ".." in path.parts or not path.parts:
            raise RecipeError(f"slice {name} 的 files[{index}] 的 to 须为镜像内的相对路径")


def _validate_edk2(name: str, spec: dict) -> None:
    """edk2 切片：BootShim 与 FD 拼成内核段，设备树追加在其后，头版本固定。"""
    for key, what in (("fd", "固件"), ("bootshim", "BootShim"), ("dtb", "设备树")):
        value = spec.get(key)
        if not isinstance(value, str) or not value:
            raise RecipeError(f"slice {name} 的 edk2 格式需要 {key}（{what}）")
    header = spec.get("header_version")
    if header is not None and str(header) not in {str(item) for item in EDK2_HEADER_VERSIONS}:
        versions = "、".join(str(item) for item in EDK2_HEADER_VERSIONS)
        raise RecipeError(f"slice {name} 的 edk2 格式头版本只支持 {versions}: {header!r}")
    pagesize = spec.get("pagesize")
    if pagesize is not None:
        try:
            int(str(pagesize))
        except ValueError as exc:
            raise RecipeError(f"slice {name} 的 pagesize 须为整数: {pagesize!r}") from exc


def _validate_dtb(name: str, spec: dict) -> None:
    """dtbo 与 vendor_boot 的 dtb 列表：mkdtboimg 与 mkbootimg 都按声明顺序写入。"""
    dtbs = spec.get("dtb")
    if not isinstance(dtbs, list) or not dtbs:
        raise RecipeError(f"slice {name} 的 dtbo 与 vendor_boot 格式需要 dtb 列表")
    if not all(isinstance(item, str) and item for item in dtbs):
        raise RecipeError(f"slice {name} 的 dtb 列表每项须为非空字符串")
    page_size = spec.get("page_size")
    if page_size is not None:
        try:
            int(str(page_size))
        except ValueError as exc:
            raise RecipeError(f"slice {name} 的 page_size 须为整数: {page_size!r}") from exc


def _validate_chain(name: str, spec: dict) -> None:
    """vbmeta 的链条与头部字段：链条里写的是已产出切片的引用。"""
    chain = spec.get("chain")
    if chain is not None:
        if not isinstance(chain, list):
            raise RecipeError(f"slice {name} 的 chain 须为列表")
        for item in chain:
            if not isinstance(item, str) or not item.startswith("@slice:"):
                raise RecipeError(f"slice {name} 的 chain 每项须为 @slice:<名>: {item!r}")
    flags = spec.get("flags")
    if flags is not None:
        try:
            int(str(flags))
        except ValueError as exc:
            raise RecipeError(f"slice {name} 的 flags 须为整数: {flags!r}") from exc
    props = spec.get("props")
    if props is not None and not isinstance(props, dict):
        raise RecipeError(f"slice {name} 的 props 须为映射")
    algorithm = spec.get("algorithm")
    if algorithm is not None and str(algorithm) not in AVB_ALGORITHMS:
        raise RecipeError(
            f"slice {name} 的 algorithm 未知: {algorithm!r}，可选 {', '.join(AVB_ALGORITHMS)}"
        )


def _validate_avb(name: str, spec: dict) -> None:
    """切片的 AVB footer：分区名、尺寸、算法与密钥都在开烤前核对类型。"""
    avb = spec["avb"]
    if not isinstance(avb, dict):
        raise RecipeError(f"slice {name} 的 avb 须为映射")
    partition = avb.get("partition")
    if partition is not None and (not isinstance(partition, str) or not TOKEN.match(partition)):
        raise RecipeError(f"slice {name} 的 avb.partition 须为单一路径分量: {partition!r}")
    size = avb.get("size")
    if size is not None:
        parse_size(str(size))
    key = avb.get("key")
    if key is not None and (not isinstance(key, str) or not key):
        raise RecipeError(f"slice {name} 的 avb.key 须为非空路径")
    algorithm = avb.get("algorithm")
    if algorithm is not None and str(algorithm) not in AVB_ALGORITHMS:
        raise RecipeError(
            f"slice {name} 的 avb.algorithm 未知: {algorithm!r}，可选 {', '.join(AVB_ALGORITHMS)}"
        )
    rollback = avb.get("rollback_index")
    if rollback is not None:
        try:
            int(str(rollback))
        except ValueError as exc:
            raise RecipeError(f"slice {name} 的 avb.rollback_index 须为整数: {rollback!r}") from exc


def _validate_members(name: str, spec: dict) -> None:
    """super 的成员表：每项给出分区名与来源，分区名互不相同。"""
    members = spec.get("members")
    if not isinstance(members, list) or not members:
        raise RecipeError(f"slice {name} 的 super 格式需要 members 列表")
    seen: set[str] = set()
    for index, member in enumerate(members):
        if not isinstance(member, dict):
            raise RecipeError(f"slice {name} 的 members[{index}] 须为映射")
        partition = member.get("partition")
        if not isinstance(partition, str) or not partition:
            raise RecipeError(f"slice {name} 的 members[{index}] 缺少 partition")
        if partition in seen:
            raise RecipeError(f"slice {name} 的成员分区重复: {partition}")
        seen.add(partition)
        if not member.get("source"):
            raise RecipeError(f"slice {name} 的成员 {partition} 缺少 source")
        if "readonly" in member and not isinstance(member["readonly"], bool):
            raise RecipeError(
                f"slice {name} 的成员 {partition} 的 readonly 须为布尔值: {member['readonly']!r}"
            )


def slice_formats(recipe: Recipe, declared: str, name: str) -> set[str]:
    """把 format 声明展开成可能数值：``@键`` 从 rootfs.options 的同名 choice 读。"""
    if not declared.startswith("@"):
        if declared not in SLICE_FORMATS:
            raise RecipeError(
                f"slice {name} 的 format 未知: {declared!r}，可选 {', '.join(SLICE_FORMATS)}"
            )
        return {declared}

    key = declared[1:]
    options = (recipe.data.get("rootfs") or {}).get("options") or []
    for option in options:
        if isinstance(option, dict) and option.get("key") == key:
            if option.get("type") != "choice":
                raise RecipeError(
                    f"slice {name} 的 format 引用的 {key} 是 {option.get('type')} 类型"
                )
            choices = {str(choice) for choice in option.get("choices") or []}
            unknown = choices - set(SLICE_FORMATS)
            if unknown or not choices:
                raise RecipeError(
                    f"slice {name} 的 format 引用的 {key} 含未接入的格式: "
                    f"{', '.join(sorted(unknown))}"
                )
            return choices
    raise RecipeError(f"slice {name} 的 format 引用未声明的交互项: {key}")


def possible_formats(recipe: Recipe, pinned: dict | None = None) -> set[str]:
    """slices 段可能产出的格式集合，供宿主依赖核对与运行时判断共用。

    ``format: "@键"`` 的数值要到运行时才定。``pinned`` 给出已确定的答案时按它选；没有
    确定值时用该交互项声明的全部候选，让依赖核对提前覆盖每一种选择。
    """
    pinned = pinned or {}
    formats: set[str] = set()
    for spec in recipe.slices:
        declared = str(spec.get("format", ""))
        if declared.startswith("@"):
            chosen = pinned.get(declared[1:])
            if isinstance(chosen, str) and chosen in SLICE_FORMATS:
                formats.add(chosen)
                continue
        formats |= slice_formats(recipe, declared, str(spec.get("name", "?")))
    return formats


def _check_token(what: str, value: str) -> None:
    if not TOKEN.match(value):
        raise RecipeError(f"{what} 只能由字母、数字与 ._+- 组成: {value!r}")


def _check_ingredients(data: dict, path: Path) -> None:
    ingredient = data["inputs"].get("ingredient") or {}
    if not isinstance(ingredient, dict):
        raise RecipeError(f"inputs.ingredient 须为映射: {path}")
    for role, spec in ingredient.items():
        if not ROLE_TOKEN.match(str(role)):
            raise RecipeError(f"原料种类只能由字母、数字与 ._+@- 组成: {role!r}: {path}")
        if not isinstance(spec, dict):
            raise RecipeError(f"ingredient/{role} 的声明须为映射: {path}")
        version = spec.get("version")
        if not isinstance(version, str) or not version:
            raise RecipeError(
                f"ingredient/{role} 的 version 须写成字符串（YAML 会把 2026.10 解析成数字）: {path}"
            )
        _check_token(f"ingredient/{role} 的 version", version)
        _check_submodules(role, spec, path)
        _check_prebuilt(role, spec, path)
        _check_build(role, spec, path)
    for role, spec in ingredient.items():
        build = spec.get("build") if isinstance(spec, dict) else None
        requires = build.get("requires", []) if isinstance(build, dict) else []
        for item in requires:
            if item == role:
                raise RecipeError(f"ingredient/{role} 的 build.requires 不能指向自身: {path}")
            if item not in ingredient:
                raise RecipeError(
                    f"ingredient/{role} 的 build.requires 指向未声明的原料: {item}: {path}"
                )


def _check_prebuilt(role: str, spec: dict, path: Path) -> None:
    """prebuilt 来源的下载声明：带 url 时逐项固定 artifact 的 SHA256。"""
    if str(spec.get("source", "")) != "prebuilt":
        return
    url = spec.get("url")
    artifacts = spec.get("artifacts")
    if url is None and artifacts is None:
        return
    if not isinstance(url, str) or not url:
        raise RecipeError(f"ingredient/{role} 的 prebuilt 下载缺少 url: {path}")
    if not isinstance(artifacts, dict) or not artifacts:
        raise RecipeError(f"ingredient/{role} 的 prebuilt 下载缺少 artifacts 映射: {path}")
    for name, digest in artifacts.items():
        if (
            not isinstance(name, str)
            or not name
            or name in (".", "..")
            or "/" in name
            or "\\" in name
        ):
            raise RecipeError(f"ingredient/{role} 的 artifact 名不合法: {name!r}: {path}")
        if not isinstance(digest, str) or not re.fullmatch(r"[0-9a-f]{64}", digest):
            raise RecipeError(f"ingredient/{role} 的 artifact {name} 缺少 64 位 SHA256: {path}")
    for key in ("release", "commit"):
        value = spec.get(key)
        if value is not None and (not isinstance(value, str) or not value):
            raise RecipeError(f"ingredient/{role} 的 {key} 须为非空字符串: {path}")


def _check_submodules(role: str, spec: dict, path: Path) -> None:
    """子模组开关：只有 git 来源才有子模组，声明到别的来源上是拼写错误。"""
    submodules = spec.get("submodules")
    if submodules is None:
        return
    if not isinstance(submodules, bool):
        raise RecipeError(f"ingredient/{role} 的 submodules 须为布尔值: {path}")
    if submodules and str(spec.get("source", "")) != "git":
        raise RecipeError(f"ingredient/{role} 的 submodules 只适用于 git 来源: {path}")


def _check_build(role: str, spec: dict, path: Path) -> None:
    """build 段里能静态判定的字段：片段、模块清单与 KMI 符号表，拼写错误在开烤之前报出。"""
    build = spec.get("build")
    if build is None:
        return
    if not isinstance(build, dict):
        raise RecipeError(f"ingredient/{role} 的 build 须为映射: {path}")
    backends = [name for name in BUILD_BACKENDS if name in build]
    if len(backends) > 1:
        raise RecipeError(
            f"ingredient/{role} 的 build 只能选一种后端，收到 {'、'.join(backends)}: {path}"
        )
    script = build.get("script")
    if script is not None and not (isinstance(script, str) and script):
        raise RecipeError(f"ingredient/{role} 的 build.script 须为路径: {path}")
    if script is not None:
        clash = [key for key in MAKE_KEYS if key in build]
        if clash:
            raise RecipeError(
                f"ingredient/{role} 的 build.script 与 {'、'.join(clash)} 不能同时声明: {path}"
            )
    args = build.get("args")
    if args is not None and not (
        isinstance(args, list) and all(isinstance(item, str) for item in args)
    ):
        raise RecipeError(f"ingredient/{role} 的 build.args 须为字符串列表: {path}")
    if args is not None and script is None:
        raise RecipeError(f"ingredient/{role} 的 build.args 只用于 build.script: {path}")
    dkms = build.get("dkms")
    if dkms is not None:
        if not isinstance(dkms, dict):
            raise RecipeError(f"ingredient/{role} 的 build.dkms 须为映射: {path}")
        kernel = dkms.get("kernel")
        if not isinstance(kernel, str) or not kernel:
            raise RecipeError(f"ingredient/{role} 的 build.dkms.kernel 须写成原料角色名: {path}")
        patches = dkms.get("patches", [])
        if isinstance(patches, str):
            patches = [patches]
        if not isinstance(patches, list) or not all(
            isinstance(item, str) and item for item in patches
        ):
            raise RecipeError(f"ingredient/{role} 的 build.dkms.patches 须为路径列表: {path}")
    kbuild = build.get("kbuild")
    if kbuild is not None:
        if not isinstance(kbuild, dict):
            raise RecipeError(f"ingredient/{role} 的 build.kbuild 须为映射: {path}")
        kernel = kbuild.get("kernel")
        if not isinstance(kernel, str) or not kernel:
            raise RecipeError(f"ingredient/{role} 的 build.kbuild.kernel 须写成原料角色名: {path}")
        for key in ("modules", "extra"):
            value = kbuild.get(key, [])
            if not isinstance(value, list) or not all(
                isinstance(item, str) and item for item in value
            ):
                raise RecipeError(f"ingredient/{role} 的 build.kbuild.{key} 须为字符串列表: {path}")
    fragments = build.get("fragments")
    if fragments is not None and not (
        isinstance(fragments, list) and all(isinstance(item, str) and item for item in fragments)
    ):
        raise RecipeError(f"ingredient/{role} 的 build.fragments 须为路径列表: {path}")
    modules = build.get("modules")
    if modules is not None:
        if not isinstance(modules, dict) or not isinstance(modules.get("list"), str):
            raise RecipeError(f"ingredient/{role} 的 build.modules 须为映射且含 list: {path}")
        if not modules.get("list"):
            raise RecipeError(f"ingredient/{role} 的 build.modules.list 不得为空: {path}")
    kmi = build.get("kmi")
    if kmi is not None and not (
        isinstance(kmi, list) and all(isinstance(item, str) and item for item in kmi)
    ):
        raise RecipeError(f"ingredient/{role} 的 build.kmi 须为路径列表: {path}")
    signing_key = build.get("signing_key")
    if signing_key is not None:
        signing_mod.check_declaration(signing_key, f"ingredient/{role} 的 build.signing_key")
    cache = build.get("cache")
    if cache is not None and not isinstance(cache, bool):
        raise RecipeError(f"ingredient/{role} 的 build.cache 须为布尔值: {path}")
    requires = build.get("requires")
    if requires is not None and not (
        isinstance(requires, list) and all(isinstance(item, str) and item for item in requires)
    ):
        raise RecipeError(f"ingredient/{role} 的 build.requires 须为字符串列表: {path}")


def _check_stages(data: dict, path: Path) -> None:
    """stages 段：四阶段的非空前缀，与 slices 声明保持一致。

    基座配方显式写 ``[prepare, mix]``，bake 与 pack 阶段据此跳过并正常结束。
    """
    declared = data.get("stages")
    if declared is None:
        return
    if not isinstance(declared, list) or not declared:
        raise RecipeError(f"stages 须为非空阶段列表: {path}")
    if not all(isinstance(item, str) for item in declared):
        raise RecipeError(f"stages 每项须为阶段名: {path}")
    expected = RECIPE_STAGES[: len(declared)]
    if tuple(declared) != expected:
        prefix = "、".join(RECIPE_STAGES)
        raise RecipeError(f"stages 须为 {prefix} 的非空前缀: {path}")
    has_slices = bool(data.get("slices"))
    if has_slices and "bake" not in declared:
        raise RecipeError(f"配方声明 slices 时 stages 须包含 bake 与 pack: {path}")
    if not has_slices and "bake" in declared:
        raise RecipeError(f"stages 包含 bake 与 pack 时配方须声明 slices: {path}")


def _check_profiles(data: dict, path: Path) -> None:
    """profiles 段的静态字段：名称、环境变量与附加片段列表。"""
    profiles = data.get("profiles")
    if profiles is None:
        return
    if not isinstance(profiles, dict) or not profiles:
        raise RecipeError(f"profiles 须为非空映射: {path}")
    for name, block in profiles.items():
        _check_token("profile 名称", str(name))
        if not isinstance(block, dict):
            raise RecipeError(f"profiles.{name} 须为映射: {path}")
        unknown = set(block) - set(PROFILE_KEYS)
        if unknown:
            raise RecipeError(f"profiles.{name} 含未知字段 {', '.join(sorted(unknown))}: {path}")
        env = block.get("env", {})
        if not isinstance(env, dict) or not all(
            isinstance(key, str) and key and isinstance(value, str) for key, value in env.items()
        ):
            raise RecipeError(f"profiles.{name}.env 须为字符串到字符串的映射: {path}")
        fragments = block.get("fragments", [])
        if not isinstance(fragments, list) or not all(
            isinstance(item, str) and item for item in fragments
        ):
            raise RecipeError(f"profiles.{name}.fragments 须为路径列表: {path}")
    if DEFAULT_PROFILE not in profiles:
        raise RecipeError(f"profiles 须声明缺省 {DEFAULT_PROFILE}: {path}")


def _check_depends(data: dict, path: Path, own: str) -> None:
    """depends 段：每项是另一个配方的全名。

    esp 表按 depends 查找共享表文本；``@artifacts:<配方>@`` 引用的配方由 oven 在进入 mix 前
    自动烘烤。名字形状与指向自身的项在开烤之前就报出来。
    """
    depends = data.get("depends")
    if depends is None:
        return
    if not isinstance(depends, list) or not depends:
        raise RecipeError(f"depends 须为非空列表: {path}")
    seen: set[str] = set()
    for item in depends:
        name = str(item)
        device, sep, system = name.partition("/")
        if not sep:
            raise RecipeError(f"depends 的每项须为 <设备>/<系统>: {name!r}")
        _check_token("depends 的设备代号", device)
        _check_token("depends 的系统名", system)
        if name == own:
            raise RecipeError(f"depends 不能指向自身: {name}")
        if name in seen:
            raise RecipeError(f"depends 重复: {name}")
        seen.add(name)


def _hardware_sdk(data: dict, path: Path) -> str | None:
    """平台代际：配方 hardware.sdk 声明的系统 SDK 版本，供代际模块裸名回落。"""
    hardware = data.get("hardware")
    if not isinstance(hardware, dict) or "sdk" not in hardware:
        return None
    value = hardware.get("sdk")
    if isinstance(value, bool) or not isinstance(value, str | int):
        raise RecipeError(f"hardware.sdk 须为字符串或整数: {value!r}: {path}")
    sdk = str(value)
    if not modules_mod.GENERATION_TOKEN.match(sdk):
        raise RecipeError(f"hardware.sdk 只能由字母、数字与 ._+- 组成: {sdk!r}: {path}")
    return sdk


def _module_entry(item: object, path: Path) -> tuple[str, list[str] | None]:
    """展开 modules 的一项：字符串导入全部模块，单键映射导入列出的模块。"""
    if not isinstance(item, dict):
        return str(item), None
    if len(item) != 1:
        raise RecipeError(f"modules 的映射项须只有一个配方键: {path}")
    raw, selectors = next(iter(item.items()))
    if selectors is None:
        return str(raw), None
    if not isinstance(selectors, list) or not selectors:
        raise RecipeError(f"modules 的 {raw} 选择列表须为非空列表: {path}")
    chosen: list[str] = []
    for selector in selectors:
        if not isinstance(selector, str) or not SELECTOR_TOKEN.match(selector):
            raise RecipeError(f"modules 的 {raw} 模块选择不合法: {selector!r}: {path}")
        chosen.append(selector)
    if len(set(chosen)) != len(chosen):
        raise RecipeError(f"modules 的 {raw} 模块选择重复: {path}")
    return str(raw), chosen


def _check_module_imports(
    data: dict, path: Path, layout: Layout
) -> list[tuple[str, Path, str | None, list[str] | None]]:
    """顶层 modules：从依赖配方导入的模块，每项须在 depends 中。

    配方自己的模块目录自动发现，不写在这里；这里只列共享基座配方。导入项可写成
    ``<设备>/<系统>[/<模块根>]`` 导入全部模块，或写成 ``{<配方或配方/模块根>: [模块@代际...]}``
    只导入列出的模块，代际模块名形如 ``<id>@<sdk>``。
    """
    declared = data.get("modules")
    if declared is None:
        return []
    if isinstance(declared, dict):
        entries: list[object] = [{key: value} for key, value in declared.items()]
    elif isinstance(declared, list) and declared:
        entries = list(declared)
    else:
        raise RecipeError(f"modules 须为非空列表或映射: {path}")
    depends = [str(item) for item in data.get("depends") or ()]
    imports: list[tuple[str, Path, str | None, list[str] | None]] = []
    seen: set[str] = set()
    for item in entries:
        raw, selectors = _module_entry(item, path)
        parts = raw.split("/")
        if len(parts) not in (2, 3):
            raise RecipeError(f"modules 的每项须为 <设备>/<系统>[/<模块根>]: {raw!r}")
        device, system = parts[0], parts[1]
        root = parts[2] if len(parts) == 3 else None
        _check_token("modules 的设备代号", device)
        _check_token("modules 的系统名", system)
        if root is not None and root not in modules_mod.ALL_ROOTS:
            raise RecipeError(f"modules 的模块根未知: {root!r}: {path}")
        name = f"{device}/{system}"
        if name not in depends:
            raise RecipeError(f"modules 的 {raw} 须同时写进 depends（配方名 {name}）")
        if raw in seen:
            raise RecipeError(f"modules 重复: {raw}")
        seen.add(raw)
        imports.append((name, layout.recipe_dir(device, system), root, selectors))
    return imports


def available_recipes(layout: Layout) -> list[str]:
    if not layout.recipes.is_dir():
        return []
    found: list[str] = []
    for device in sorted(layout.recipes.iterdir()):
        if not device.is_dir():
            continue
        for system in sorted(device.iterdir()):
            if (system / "recipe.yaml").is_file():
                found.append(f"{device.name}/{system.name}")
    return sorted(found)
