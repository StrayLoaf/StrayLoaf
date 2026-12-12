# SPDX-License-Identifier: GPL-3.0-or-later
"""mix 的根文件系统组装：基础展开、装包、配置铺设、账户与密码。

组装在无特权用户命名空间沙箱内完成，属主按包元数据落位；密码明文不写入文件与 crumb。
"""

from __future__ import annotations

import json
import shutil
import tarfile
import tempfile
from pathlib import Path

from gloves import command, download, place, prompt, sandbox
from gloves.digest import sha256_bytes, tree_digest
from gloves.errors import GlovesError, RecipeError
from gloves.layout import Layout
from gloves.recipe import Recipe, expand_vars
from gloves.ui import Ui

from . import crumb as crumb_mod

DEFAULT_MIRROR = "https://mirrors.tuna.tsinghua.edu.cn/archlinuxarm/aarch64"
DEFAULT_REPOS = ("core", "extra")
KEYRING_PACKAGE = "archlinuxarm-keyring"
ANSWERS_NAME = "answers.json"


def declared(recipe: Recipe) -> dict | None:
    """读取并校验 ``rootfs`` 段；未声明时返回 None。"""
    spec = recipe.data.get("rootfs")
    if spec is None:
        return None
    if not isinstance(spec, dict):
        raise RecipeError("rootfs 段须为映射")
    base = spec.get("base")
    if not isinstance(base, str) or not base:
        raise RecipeError("rootfs.base 须为 ingredient 种类名")
    if base not in (recipe.inputs.get("ingredient") or {}):
        raise RecipeError(f"rootfs.base 指向未声明的原料: {base}")
    prompt.validate(spec.get("options"), "rootfs.options")
    for key in ("packages", "enable", "mask"):
        value = spec.get(key)
        if value is not None and not isinstance(value, list):
            raise RecipeError(f"rootfs.{key} 须为列表")
    return spec


def answers_path(layout: Layout, recipe: Recipe) -> Path:
    return crumb_mod.stage_dir(layout, recipe.name, "mix") / ANSWERS_NAME


def saved_answers(layout: Layout, recipe: Recipe) -> dict:
    """读取上次的交互结果；密码项不在其中。"""
    path = answers_path(layout, recipe)
    if not path.is_file():
        return {}
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except json.JSONDecodeError as exc:
        raise GlovesError(f"交互结果解析失败: {path}: {exc}") from exc
    if not isinstance(data, dict):
        raise GlovesError(f"交互结果须为映射: {path}")
    return data


def answers_digest(answers: dict) -> str:
    """答案指纹，参与 mix 的输入指纹。"""
    text = json.dumps(answers, ensure_ascii=False, sort_keys=True)
    return sha256_bytes(text.encode())


def resolve_answers(
    recipe: Recipe,
    ui: Ui,
    *,
    overrides: dict[str, str],
    saved: dict,
) -> dict:
    """解出 rootfs 交互项的结果。

    命令行上的答案里还有每机占位值那一类别的键，它们不属于这一段的范围：先按声明的
    选项名筛选，拼错的项仍由 ``prompt.resolve`` 报出。
    """
    spec = declared(recipe)
    if spec is None:
        return {}
    options = spec.get("options") or []
    known = {str(option.get("key")) for option in options if isinstance(option, dict)}
    scoped = {key: value for key, value in overrides.items() if key in known}
    return prompt.resolve(options, overrides=scoped, saved=saved, ui=ui)


def inputs(
    layout: Layout, recipe: Recipe, answers: dict, ui: Ui, *, refresh: bool = False
) -> list[dict]:
    """rootfs 组装引入的额外输入：答案、覆盖目录与仓库数据库。

    装包结果由仓库数据库的内容决定：同一个包名在不同数据库下会得到不同版本。数据库缓存在
    ``mix/pacman/db/sync/``，``refresh`` 为真时重新下载，为假时沿用缓存。
    """
    spec = declared(recipe)
    if spec is None:
        return []
    entries: list[dict] = [
        {"path": "rootfs/answers", "sha256": answers_digest(answers)},
    ]
    if selected_packages(spec, answers):
        for repo in _repos(spec):
            path = _sync_database(layout, recipe, spec, repo, ui, refresh=refresh)
            entries.append(crumb_mod.file_input(path, label=f"rootfs/repo/{repo}.db"))
    files = spec.get("files")
    if files:
        directory = recipe.path.parent / str(files)
        if not directory.is_dir():
            raise RecipeError(f"rootfs.files 目录缺失: {directory}")
        entries.append(crumb_mod.tree_input(directory, label="rootfs/files", content=True))
        ui.debug(f"rootfs 覆盖目录 {directory}")
    return entries


def selected_packages(spec: dict, answers: dict) -> list[str]:
    """基础包加上交互选项带出的包，按声明顺序去重。"""
    ordered: list[str] = [str(item) for item in (spec.get("packages") or [])]
    for option in spec.get("options") or []:
        if option["type"] != "choice":
            continue
        chosen = answers.get(option["key"])
        if not chosen:
            continue
        for package in (option.get("packages") or {}).get(str(chosen), []):
            ordered.append(str(package))
    seen: set[str] = set()
    unique: list[str] = []
    for package in ordered:
        if package not in seen:
            seen.add(package)
            unique.append(package)
    return unique


def assemble(
    layout: Layout,
    recipe: Recipe,
    ui: Ui,
    *,
    answers: dict,
    passwords: Path | None,
    jobs: int,
) -> dict:
    """组装根文件系统目录，返回写入 mix crumb 的段落。"""
    spec = declared(recipe)
    if spec is None:
        raise RecipeError("配方未声明 rootfs 段")

    stage = crumb_mod.stage_dir(layout, recipe.name, "mix")
    root = stage / "rootfs"
    base_name = str(spec["base"])
    base_version = recipe.ingredient_version(base_name)
    base = crumb_mod.stage_dir(layout, recipe.name, "prepare") / "src" / base_name / base_version
    if not base.is_dir():
        raise GlovesError(f"rootfs 的基础 ingredient 缺失: {base}，先执行 prepare 阶段")

    sandbox.preflight(ui)

    if root.exists():
        ui.task("rootfs: 清理上次产物")
        sandbox.run(["rm", "-rf", str(root)], mounts=False, ui=ui, label="清理 rootfs")
    sandbox.clone_tree(base, root, ui, label=f"展开 ingredient/{base_name}/{base_version}")
    ui.task(f"rootfs: ingredient/{base_name}/{base_version} 展开完成")

    pacman_dir = stage / "pacman"
    package_list = selected_packages(spec, answers)
    versions: dict[str, str] = {}
    if package_list:
        keyrings = _keyrings(layout, recipe, spec, ui)
        config = _pacman_conf(stage, spec)
        versions = _install_packages(root, pacman_dir, config, keyrings, package_list, ui)

    _install_build_outputs(layout, recipe, root, ui, jobs)
    _overlay(recipe, spec, root, ui)
    _units(spec, root, ui)
    _accounts(root, spec, answers, passwords, ui)

    answers_path(layout, recipe).write_text(
        json.dumps(answers, ensure_ascii=False, indent=2, sort_keys=True) + "\n",
        encoding="utf-8",
    )
    section = {
        "path": "rootfs",
        "tree": tree_digest(root, content=True),
        "base": base_name,
        "base_version": base_version,
        "packages": package_list,
        "package_versions": versions,
        "answers_sha256": answers_digest(answers),
    }
    ui.task(f"rootfs: 组装完成，{len(package_list)} 个包")
    return section


def _keyrings(layout: Layout, recipe: Recipe, spec: dict, ui: Ui) -> Path:
    """下载初始系统仓库的 keyring 并解出 ``/usr/share/pacman/keyrings``。

    签名链从这里起头：先从仓库数据库读取 keyring 包的文件名，再下载并解包。keyring 包本身
    是唯一不验签的输入，此后全部包都按 Required 校验。
    """
    pacman_dir = crumb_mod.stage_dir(layout, recipe.name, "mix") / "pacman"
    pacman_dir.mkdir(parents=True, exist_ok=True)
    db_path = _sync_database(layout, recipe, spec, "core", ui)
    filename = _keyring_filename(db_path)
    mirror = _mirrors(spec)[0]
    package_path = pacman_dir / filename
    if not package_path.is_file():
        download.fetch(f"{mirror}/core/{filename}", package_path, ui, "rootfs/keyring")
    extracted = pacman_dir / "keyrings"
    keyrings = extracted / "usr/share/pacman/keyrings"
    if not keyrings.is_dir():
        extracted.mkdir(parents=True, exist_ok=True)
        result = command.execute(
            ["bsdtar", "-xf", str(package_path), "-C", str(extracted), "usr/share/pacman/keyrings"],
            label=f"bsdtar 解包 {package_path.name}",
        )
        if not result.ok:
            raise GlovesError(f"keyring 解包失败: {(result.stderr or result.stdout).strip()}")
    return keyrings


def _keyring_filename(db_path: Path) -> str:
    """从仓库数据库里找出 keyring 包的文件名。"""
    try:
        with tarfile.open(db_path) as archive:
            for member in archive.getmembers():
                if not member.name.endswith("/desc"):
                    continue
                handle = archive.extractfile(member)
                if handle is None:
                    continue
                fields = _desc_fields(handle.read().decode("utf-8", "replace"))
                if fields.get("NAME") == KEYRING_PACKAGE:
                    filename = fields.get("FILENAME")
                    if not filename:
                        break
                    return filename
    except tarfile.TarError as exc:
        raise GlovesError(f"仓库数据库解析失败: {db_path}: {exc}") from exc
    raise GlovesError(f"仓库数据库里没有 {KEYRING_PACKAGE}: {db_path}")


def _desc_fields(text: str) -> dict[str, str]:
    fields: dict[str, str] = {}
    key: str | None = None
    for line in text.splitlines():
        if line.startswith("%") and line.endswith("%"):
            key = line.strip("%")
        elif key and line:
            fields[key] = line
            key = None
    return fields


def _mirrors(spec: dict) -> list[str]:
    declared = spec.get("mirrors") or [DEFAULT_MIRROR]
    if not isinstance(declared, list):
        raise RecipeError("rootfs.mirrors 须为列表")
    return [str(url).rstrip("/") for url in declared]


def _repos(spec: dict) -> list[str]:
    declared = spec.get("repos") or list(DEFAULT_REPOS)
    if not isinstance(declared, list):
        raise RecipeError("rootfs.repos 须为列表")
    return [str(repo) for repo in declared]


def _sync_database(
    layout: Layout, recipe: Recipe, spec: dict, repo: str, ui: Ui, *, refresh: bool = False
) -> Path:
    """把仓库数据库放到 pacman 的 dbpath 下，返回位置。

    放在 ``db/sync/`` 是因为 pacman 从这里读取数据库，``-Su`` 因此省去 ``-y``。
    """
    path = crumb_mod.stage_dir(layout, recipe.name, "mix") / "pacman" / "db" / "sync"
    target = path / f"{repo}.db"
    if target.is_file() and not refresh:
        return target
    target.parent.mkdir(parents=True, exist_ok=True)
    mirror = _mirrors(spec)[0]
    download.fetch(f"{mirror}/{repo}/{repo}.db", target, ui, f"rootfs/repo/{repo}.db")
    return target


def _pacman_conf(stage: Path, spec: dict) -> Path:
    repos = _repos(spec)
    lines = [
        "[options]",
        "Architecture = aarch64",
        "SigLevel = Required DatabaseOptional",
        "LocalFileSigLevel = Optional",
        # 内核随仓库升版：树外包对着发行版头文件包编译，两者的版本串需要一致，
        # 把 linux-aarch64 放进 IgnorePkg 会让基础包里的旧内核与新头文件并存
        "",
    ]
    for repo in repos:
        lines.append(f"[{repo}]")
        for mirror in _mirrors(spec):
            lines.append(f"Server = {mirror}/$repo")
        lines.append("")
    path = stage / "pacman" / "pacman.conf"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(lines), encoding="utf-8")
    return path


def _pacman(root: Path, pacman_dir: Path, gpgdir: Path, config: Path) -> list[str]:
    return [
        "pacman",
        "--root",
        str(root),
        "--dbpath",
        str(pacman_dir / "db"),
        "--cachedir",
        str(pacman_dir / "cache"),
        "--gpgdir",
        str(gpgdir),
        "--config",
        str(config),
        "--noconfirm",
    ]


def _install_packages(
    root: Path,
    pacman_dir: Path,
    config: Path,
    keyrings: Path,
    packages: list[str],
    ui: Ui,
) -> dict[str, str]:
    """装包并返回实际版本映射：``-Su`` 直接读取 ``db/sync/`` 的数据库，再由 ``pacman -Q``
    读取实际版本写进 mix crumb。"""
    (pacman_dir / "db").mkdir(parents=True, exist_ok=True)
    (pacman_dir / "cache").mkdir(parents=True, exist_ok=True)
    _seed_local_db(root, pacman_dir / "db")
    # GnuPG 的 unix socket 路径上限约 107 字节，密钥环家目录放到短路径下；它只在本次装包
    # 过程中充当本地信任库
    gpg = Path(tempfile.mkdtemp(prefix="strayloaf-gpg-"))
    try:
        pacman = _pacman(root, pacman_dir, gpg, config)
        sandbox.run(
            ["pacman-key", "--gpgdir", str(gpg), "--init"],
            rootfs=root,
            mounts=True,
            keyrings=keyrings,
            ui=ui,
            label="pacman-key --init",
        )
        sandbox.run(
            ["pacman-key", "--gpgdir", str(gpg), "--populate", "archlinuxarm"],
            rootfs=root,
            mounts=True,
            keyrings=keyrings,
            ui=ui,
            label="pacman-key --populate",
        )
        ui.task(f"rootfs: 安装 {len(packages)} 个包")
        sandbox.run(
            [*pacman, "-Su", "--needed", *packages],
            rootfs=root,
            mounts=True,
            keyrings=keyrings,
            ui=ui,
            label="pacman -Su",
        )
        # 用 pacman 自己核对：任何一个期望的包缺席都说明安装没有完成
        output = sandbox.run(
            [*pacman, "-Q", *packages],
            rootfs=root,
            mounts=True,
            keyrings=keyrings,
            ui=ui,
            label="pacman -Q",
        )
    finally:
        shutil.rmtree(gpg, ignore_errors=True)
    versions = _versions(output, packages)
    absent = [package for package in packages if package not in versions]
    if absent:
        raise GlovesError("以下包未安装成功: " + "、".join(absent))
    return versions


def _seed_local_db(root: Path, db: Path) -> None:
    """本地数据库来自初始系统。

    pacman 用它判断哪些文件归已安装的包所有；缺少它时，初始系统里已有的文件会被误当作
    文件系统中已存在而拒绝覆盖。
    """
    source = root / "var/lib/pacman/local"
    if not source.is_dir():
        return
    target = db / "local"
    if target.is_dir():
        shutil.rmtree(target)
    place.place_tree(source, target)


def _versions(output: str, packages: list[str]) -> dict[str, str]:
    """解析 ``pacman -Q`` 的输出，解出期望包的版本。"""
    wanted = set(packages)
    versions: dict[str, str] = {}
    for line in output.splitlines():
        name, _, version = line.partition(" ")
        if name in wanted:
            versions[name] = version
    return versions


def _install_build_outputs(layout: Layout, recipe: Recipe, root: Path, ui: Ui, jobs: int) -> None:
    """把 build.install 声明的内核模块与目录安装进 rootfs。"""
    stage = crumb_mod.stage_dir(layout, recipe.name, "mix")
    for name, spec in (recipe.inputs.get("ingredient") or {}).items():
        if not isinstance(spec, dict):
            continue
        install = (spec.get("build") or {}).get("install")
        if not install:
            continue
        tree = stage / "build" / name
        if not tree.is_dir():
            raise GlovesError(f"编译树缺失: {tree}")
        if install.get("modules"):
            ui.task(f"rootfs: 安装 {name} 的内核模块")
            env = {
                str(key): expand_vars(recipe, str(value), jobs)
                for key, value in ((spec.get("build") or {}).get("env") or {}).items()
            }
            sandbox.run(
                ["make", "modules_install", f"INSTALL_MOD_PATH={root}", f"-j{jobs}"],
                cwd=tree,
                env=env,
                mounts=False,
                ui=ui,
                label=f"modules_install {name}",
            )
        for entry in install.get("tree") or []:
            source = tree / str(entry.get("from", ""))
            target = root / str(entry.get("to", ""))
            if source.is_dir():
                sandbox.run(
                    ["mkdir", "-p", str(target)],
                    mounts=False,
                    ui=ui,
                    label="mkdir",
                )
                sandbox.run(
                    place.tree_argv(source, target),
                    mounts=False,
                    ui=ui,
                    label=f"安装 {source.name}",
                )
                continue
            if not source.is_file():
                raise GlovesError(f"build.install.tree 来源缺失: {source}")
            # 单个文件：to 以斜线结尾时当作目录，否则整条当作落点路径
            declared = str(entry.get("to", ""))
            destination = target / source.name if declared.endswith("/") else target
            sandbox.run(
                ["mkdir", "-p", str(destination.parent)],
                mounts=False,
                ui=ui,
                label="mkdir",
            )
            sandbox.run(
                place.file_argv(source, destination),
                mounts=False,
                ui=ui,
                label=f"安装 {source.name}",
            )
    _install_dkms(layout, recipe, root, ui)


def _install_dkms(layout: Layout, recipe: Recipe, root: Path, ui: Ui) -> None:
    """把树外包安装进 rootfs：预编译模块与源码分两处，并按新布局重算索引。

    模块只匹配一个内核版本：rootfs 里安装的发行版内核与树外包的模块头不一致时，
    模块加载会失败，因此在安装之前先核对两边的版本串。
    """
    stage = crumb_mod.stage_dir(layout, recipe.name, "mix")
    releases: dict[str, str] = {}
    for role, spec in (recipe.inputs.get("ingredient") or {}).items():
        if not isinstance(spec, dict):
            continue
        block = (spec.get("build") or {}).get("dkms")
        if not isinstance(block, dict):
            continue
        kernel = str(block.get("kernel", ""))
        release = _kernel_release(stage / "build" / kernel)
        modules_root = root / "usr" / "lib" / "modules"
        if not modules_root.is_dir():
            raise GlovesError(f"rootfs 里没有 {modules_root}，发行版内核包未安装")
        installed = sorted(path.name for path in modules_root.iterdir())
        if release not in installed:
            found = "、".join(installed) or "空"
            raise GlovesError(
                f"树外包按 {release} 构建，rootfs 里的发行版内核却是 {found}。\n"
                "发行版内核已升版：同步 inputs.ingredient 的 kernel 版本与 pantry 的 headers"
                "材料，再执行 gloves fetch 与 gloves bake"
            )
        artifacts = stage / "artifacts" / role
        sources = sorted((artifacts / "source").iterdir())
        if len(sources) != 1:
            raise GlovesError(f"树外包 {role} 的源码产物应当只有一份: {artifacts / 'source'}")
        target = root / "usr" / "src" / sources[0].name
        ui.task(f"rootfs: 安装树外包 {sources[0].name}")
        sandbox.run(
            ["mkdir", "-p", str(target.parent)],
            mounts=False,
            ui=ui,
            label="mkdir usr/src",
        )
        sandbox.run(
            place.tree_argv(sources[0], target),
            mounts=False,
            ui=ui,
            label=f"安装 {sources[0].name}",
        )
        modules = artifacts / "modules" / "lib" / "modules" / release
        if not modules.is_dir():
            raise GlovesError(f"树外包 {role} 的模块产物缺失: {modules}")
        destination = root / "usr" / "lib" / "modules" / release
        sandbox.run(
            ["mkdir", "-p", str(destination)],
            mounts=False,
            ui=ui,
            label="mkdir modules",
        )
        sandbox.run(
            place.tree_argv(modules, destination),
            mounts=False,
            ui=ui,
            label=f"安装模块 {role}",
        )
        releases[release] = role
    for release in releases:
        sandbox.run(
            ["depmod", "-b", str(root), release],
            mounts=False,
            ui=ui,
            label=f"depmod {release}",
        )


def _kernel_release(tree: Path) -> str:
    """内核原料构建树里的版本串，由 ``make modules_prepare`` 写出。"""
    marker = tree / "include" / "config" / "kernel.release"
    if not marker.is_file():
        raise GlovesError(f"内核原料的构建树未准备完成: {marker}")
    return marker.read_text(encoding="utf-8").strip()


def _overlay(recipe: Recipe, spec: dict, root: Path, ui: Ui) -> None:
    files = spec.get("files")
    if not files:
        return
    source = recipe.path.parent / str(files)
    if not source.is_dir():
        raise RecipeError(f"rootfs.files 目录缺失: {source}")
    ui.task(f"rootfs: 铺设 {files}")
    sandbox.run(
        place.tree_argv(source, root),
        mounts=False,
        ui=ui,
        label="铺设配置",
    )


def _units(spec: dict, root: Path, ui: Ui) -> None:
    enable = [str(unit) for unit in (spec.get("enable") or [])]
    mask = [str(unit) for unit in (spec.get("mask") or [])]
    if enable:
        ui.task(f"rootfs: 启用 {len(enable)} 个单元")
        sandbox.run(
            ["systemctl", "--root", str(root), "enable", *enable],
            mounts=False,
            ui=ui,
            label="systemctl enable",
        )
    if mask:
        ui.task(f"rootfs: 屏蔽 {len(mask)} 个单元")
        sandbox.run(
            ["systemctl", "--root", str(root), "mask", *mask],
            mounts=False,
            ui=ui,
            label="systemctl mask",
        )


def _accounts(root: Path, spec: dict, answers: dict, passwords: Path | None, ui: Ui) -> None:
    options = spec.get("options") or []
    hashes = prompt.load_hashes(passwords, ui) if passwords else {}
    created: str | None = None

    if answers.get("create_user"):
        created = str(answers.get("user_name") or "")
        if not created:
            raise RecipeError("create_user 为真但缺少 user_name")
        groups = ["wheel"] if answers.get("sudo") else []
        ui.task(f"rootfs: 新建用户 {created}" + ("（wheel）" if groups else ""))
        argv = ["useradd", "--root", str(root), "-m"]
        if groups:
            argv += ["-G", ",".join(groups)]
        argv += ["--", created]
        sandbox.run(argv, mounts=False, ui=ui, label="useradd")

    for option in options:
        if option["type"] != "password":
            continue
        if not _when(option, answers):
            continue
        account = str(option.get("account", option["key"]))
        if account == "user":
            account = created or ""
        if not account:
            continue
        digest = hashes.get(account)
        if digest:
            _chpasswd(root, account, digest, encrypted=True, ui=ui)
            continue
        plain = prompt.resolve_password(option, ui)
        if plain:
            _chpasswd(root, account, plain, encrypted=False, ui=ui)
        else:
            ui.warn(f"账号 {account} 保持锁定")

    if created and answers.get("sudo"):
        _sudoers(root, created, ui)


def _when(option: dict, answers: dict) -> bool:
    when = option.get("when")
    if when is None:
        return True
    keys = [when] if isinstance(when, str) else list(when)
    return all(bool(answers.get(key)) for key in keys)


def _chpasswd(root: Path, account: str, secret: str, *, encrypted: bool, ui: Ui) -> None:
    argv = ["chpasswd", "--root", str(root)]
    if encrypted:
        argv.append("--encrypted")
    else:
        argv += ["--crypt-method", "YESCRYPT"]
    sandbox.run(
        argv,
        stdin_text=f"{account}:{secret}\n",
        mounts=False,
        ui=ui,
        label=f"chpasswd {account}",
    )
    ui.info(f"{account}: 密码已设置")


def _sudoers(root: Path, username: str, ui: Ui) -> None:
    included = root / "etc/sudoers"
    if included.is_file():
        text = included.read_text(encoding="utf-8", errors="replace")
        if "@includedir /etc/sudoers.d" not in text and "#includedir /etc/sudoers.d" not in text:
            raise GlovesError(f"{included} 未包含 /etc/sudoers.d，无法启用 sudo 规则")
    directory = root / "etc/sudoers.d"
    directory.mkdir(parents=True, exist_ok=True)
    rule = directory / f"00_{username}"
    rule.write_text(f"{username} ALL=(ALL:ALL) ALL\n", encoding="utf-8")
    rule.chmod(0o440)
    result = command.execute(["visudo", "-cf", str(rule)], label=f"visudo {rule.name}")
    if not result.ok:
        detail = (result.stderr or result.stdout).strip()
        raise GlovesError(f"sudoers 规则校验失败: {rule}: {detail}")
    ui.info(f"sudo: {rule.relative_to(root)} 已写入")
