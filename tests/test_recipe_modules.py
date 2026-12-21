# SPDX-License-Identifier: GPL-3.0-or-later
"""配方模块：目录校验、原料与 vendor 伴随材料合并及依赖配方导入。"""

from __future__ import annotations

from pathlib import Path

import pytest
import yaml

from gloves.errors import RecipeError
from gloves.layout import Layout
from gloves.recipe import load_recipe


def write(root: Path, relative: str, content: str = "") -> Path:
    path = root / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    return path


def manifest(
    root: Path, recipe: str, module: str, root_dir: str = "modules", **fields: object
) -> Path:
    data = {
        "schema": 1,
        "name": module,
        "version": "1.0",
        "kind": "hal",
        "source": "local",
        "path": "src",
    }
    data.update(fields)
    base = f"recipe/{recipe}/{root_dir}/{module}"
    write(root, f"{base}/module.yaml", yaml.safe_dump(data))
    (root / f"{base}/src").mkdir(parents=True, exist_ok=True)
    return root / base


def base_recipe(root: Path, recipe: str, extra: str = "") -> None:
    write(
        root,
        f"recipe/{recipe}/recipe.yaml",
        "schema: 1\n"
        "device: demo\n"
        f"system: {recipe.split('/')[1]}\n"
        "hardware: {kernel_flavor: gki, libc: bionic}\n"
        "inputs:\n"
        "  ingredient:\n"
        "    kernel: {version: '1.0', source: prebuilt}\n"
        "vendor:\n"
        "  roots: {base: base}\n"
        "  files:\n"
        "    - {from: base.txt, to: base.txt, label: vendor_file}\n" + extra,
    )
    write(root, f"recipe/{recipe}/base.txt", "base\n")


def test_模块并入原料与_vendor_伴随材料(tmp_path: Path) -> None:
    base_recipe(tmp_path, "demo/gki")
    module = manifest(
        tmp_path,
        "demo/gki",
        "hal",
        version="2026.10",
        interfaces=[{"kind": "aidl", "name": "android.hardware.demo", "version": 2}],
        load_order=20,
        vendor={
            "lists": ["vendor.list"],
            "files": [
                {
                    "from": "files/demo-init.txt",
                    "to": "etc/init/demo.rc",
                    "label": "vendor_configs_file",
                }
            ],
            "selinux": {
                "sepolicy": "selinux/vendor_sepolicy.cil",
                "file_contexts": "selinux/vendor_file_contexts",
            },
        },
    )
    write(module, "vendor.list", "bin/hw/demo hal_demo_exec\n")
    write(module, "files/demo-init.txt", "service demo\n")
    write(module, "selinux/vendor_sepolicy.cil", "(type hal_demo)\n")
    write(module, "selinux/vendor_file_contexts", "/x u:object_r:hal_demo:s0\n")
    write(module, "src/build.sh", "#!/bin/sh\n")
    data = yaml.safe_load(
        (tmp_path / "recipe/demo/gki/modules/hal/module.yaml").read_text(encoding="utf-8")
    )
    data["build"] = {"script": "src/build.sh"}
    write(
        tmp_path,
        "recipe/demo/gki/modules/hal/module.yaml",
        yaml.safe_dump(data),
    )

    recipe = load_recipe(Layout.discover(str(tmp_path)), "demo/gki")

    assert [m.name for m in recipe.modules] == ["hal"]
    spec = recipe.data["inputs"]["ingredient"]["hal"]
    assert spec["version"] == "2026.10"
    assert spec["path"] == "recipe/demo/gki/modules/hal/src"
    assert spec["build"]["script"] == "modules/hal/src/build.sh"
    vendor = recipe.data["vendor"]
    assert vendor["roots"]["hal-root"] == "@artifacts/hal"
    assert vendor["roots"]["hal-files"] == "modules/hal/files"
    assert vendor["lists"] == [
        {
            "list": "modules/hal/vendor.list",
            "roots": ["hal-root", "hal-files"],
        }
    ]
    assert vendor["files"][1:] == [
        {
            "from": "modules/hal/files/demo-init.txt",
            "to": "etc/init/demo.rc",
            "label": "vendor_configs_file",
        },
        {
            "from": "modules/hal/selinux/vendor_file_contexts",
            "to": "etc/selinux/vendor_file_contexts",
            "label": "vendor_configs_file",
            "append": True,
        },
    ]


def test_模块顺序按依赖与_load_order(tmp_path: Path) -> None:
    base_recipe(tmp_path, "demo/gki")
    manifest(tmp_path, "demo/gki", "b", load_order=20, depends=["a"])
    manifest(tmp_path, "demo/gki", "a", load_order=10)
    manifest(tmp_path, "demo/gki", "c", load_order=30)
    recipe = load_recipe(Layout.discover(str(tmp_path)), "demo/gki")
    assert [m.name for m in recipe.modules] == ["a", "b", "c"]


def test_依赖配方导入模块并允许本配方覆盖(tmp_path: Path) -> None:
    base_recipe(tmp_path, "demo/base")
    base_manifest = manifest(tmp_path, "demo/base", "lights", vendor={"lists": ["vendor.list"]})
    write(
        base_manifest,
        "vendor.list",
        "bin/hw/lights hal_light_exec\n",
    )
    manifest(tmp_path, "demo/base", "vibrator", vendor={"lists": ["vendor.list"]})
    write(tmp_path, "recipe/demo/base/modules/vibrator/vendor.list", "bin/v\n")
    base_recipe(
        tmp_path,
        "demo/gki",
        "depends: [demo/base]\nmodules: [demo/base]\n",
    )
    override = manifest(
        tmp_path, "demo/gki", "lights", version="2.0", vendor={"lists": ["vendor.list"]}
    )
    write(tmp_path, "recipe/demo/gki/modules/lights/vendor.list", "bin/hw/new\n")

    layout = Layout.discover(str(tmp_path))
    recipe = load_recipe(layout, "demo/gki")

    assert [m.name for m in recipe.modules] == ["lights", "vibrator"]
    assert recipe.modules[0].origin is None
    assert recipe.modules[0].version == "2.0"
    assert recipe.modules[1].origin == "demo/base"
    vendor = recipe.data["vendor"]
    assert "lights" in recipe.data["inputs"]["ingredient"]
    assert "vibrator" not in recipe.data["inputs"]["ingredient"]
    assert vendor["roots"]["lights-root"] == "@artifacts/lights"
    assert vendor["roots"]["vibrator-root"] == "@artifacts:demo/base@/vibrator"
    assert {entry["list"] for entry in vendor["lists"]} == {
        "modules/lights/vendor.list",
        "../base/modules/vibrator/vendor.list",
    }
    assert override.is_dir()


def test_导入模块在_prebuilt_途径改从预制目录导入(tmp_path: Path) -> None:
    base_recipe(tmp_path, "demo/base")
    base_module = manifest(
        tmp_path,
        "demo/base",
        "lights",
        prebuilt="pantry:hal/lights",
        build={"apk": {"to": "overlay/lights.apk"}},
        vendor={"lists": ["vendor.list"]},
    )
    write(base_module, "vendor.list", "app/lights.apk vendor_app_file\n")
    base_recipe(tmp_path, "demo/gki", "depends: [demo/base]\nmodules: [demo/base]\n")

    layout = Layout.discover(str(tmp_path))
    source = load_recipe(layout, "demo/gki")
    assert source.data["vendor"]["roots"]["lights-root"] == "@artifacts:demo/base@/lights"
    reusable = load_recipe(layout, "demo/gki", hal="prebuilt")
    assert reusable.data["vendor"]["roots"]["lights-root"] == "pantry:hal/lights"


def test_模块路径越出模块目录时终止(tmp_path: Path) -> None:
    base_recipe(tmp_path, "demo/gki")
    module = manifest(tmp_path, "demo/gki", "bad")
    data = yaml.safe_load((module / "module.yaml").read_text(encoding="utf-8"))
    data["vendor"] = {"lists": ["../other/vendor.list"]}
    write(tmp_path, "recipe/demo/gki/modules/bad/module.yaml", yaml.safe_dump(data))
    with pytest.raises(RecipeError, match="越出模块目录"):
        load_recipe(Layout.discover(str(tmp_path)), "demo/gki")


def test_模块名与目录不一致时终止(tmp_path: Path) -> None:
    base_recipe(tmp_path, "demo/gki")
    module = manifest(tmp_path, "demo/gki", "real")
    data = yaml.safe_load((module / "module.yaml").read_text(encoding="utf-8"))
    data["name"] = "other"
    write(tmp_path, "recipe/demo/gki/modules/real/module.yaml", yaml.safe_dump(data))
    with pytest.raises(RecipeError, match="name 与目录名不一致"):
        load_recipe(Layout.discover(str(tmp_path)), "demo/gki")


def test_Android_配方从_hal_与_service_加载模块(tmp_path: Path) -> None:
    base_recipe(tmp_path, "demo/gki")
    lights = manifest(
        tmp_path,
        "demo/gki",
        "lights",
        root_dir="hal",
        load_order=20,
        vendor={"lists": ["vendor.list"]},
    )
    timezone = manifest(
        tmp_path,
        "demo/gki",
        "timezone",
        root_dir="service",
        kind="app",
        load_order=10,
        vendor={"lists": ["vendor.list"]},
    )
    write(lights, "vendor.list", "bin/hw/lights hal_light_exec\n")
    write(lights, "files/lights.rc", "service lights /vendor/bin/hw/lights\n")
    write(timezone, "vendor.list", "app/timezone vendor_app_file\n")

    recipe = load_recipe(Layout.discover(str(tmp_path)), "demo/gki")

    assert [m.name for m in recipe.modules] == ["timezone", "lights"]
    assert recipe.data["inputs"]["ingredient"]["lights"]["path"] == (
        "recipe/demo/gki/hal/lights/src"
    )
    assert recipe.data["vendor"]["roots"]["lights-files"] == "hal/lights/files"
    assert [entry["list"] for entry in recipe.data["vendor"]["lists"]] == [
        "service/timezone/vendor.list",
        "hal/lights/vendor.list",
    ]


def test_导入内核模块按独立模块根选择并成为原料角色(tmp_path: Path) -> None:
    base_recipe(tmp_path, "demo/base")
    ack = manifest(
        tmp_path,
        "demo/base",
        "driver",
        root_dir="ACK",
        kind="kernel",
        build={"kbuild": {"kernel": "kernel", "modules": ["demo"]}},
    )
    manifest(
        tmp_path,
        "demo/base",
        "mainline-driver",
        root_dir="Linux",
        kind="kernel",
        build={"kbuild": {"kernel": "kernel", "modules": ["mainline"]}},
    )
    write(ack, "src/Makefile", "obj-m += demo.o\n")
    base_recipe(
        tmp_path,
        "demo/gki",
        "depends: [demo/base]\nmodules: [demo/base/ACK]\n",
    )

    recipe = load_recipe(Layout.discover(str(tmp_path)), "demo/gki")

    assert [m.name for m in recipe.modules] == ["driver"]
    assert recipe.modules[0].origin == "demo/base"
    assert recipe.data["inputs"]["ingredient"]["driver"]["path"] == (
        "recipe/demo/base/ACK/driver/src"
    )
    assert "mainline-driver" not in recipe.data["inputs"]["ingredient"]


def test_导入内核模块选择缺失模块根时终止(tmp_path: Path) -> None:
    base_recipe(tmp_path, "demo/base")
    manifest(
        tmp_path,
        "demo/base",
        "driver",
        root_dir="ACK",
        kind="kernel",
        build={"kbuild": {"kernel": "kernel", "modules": ["demo"]}},
    )
    base_recipe(
        tmp_path,
        "demo/gki",
        "depends: [demo/base]\nmodules: [demo/base/Linux]\n",
    )
    with pytest.raises(RecipeError, match="模块根缺失"):
        load_recipe(Layout.discover(str(tmp_path)), "demo/gki")


def test_混用内核模块根与系统模块根时终止(tmp_path: Path) -> None:
    base_recipe(tmp_path, "demo/gki")
    manifest(
        tmp_path,
        "demo/gki",
        "driver",
        root_dir="ACK",
        kind="kernel",
        build={"kbuild": {"kernel": "kernel", "modules": ["demo"]}},
    )
    manifest(tmp_path, "demo/gki", "lights", root_dir="hal")
    with pytest.raises(RecipeError, match="混用内核模块根"):
        load_recipe(Layout.discover(str(tmp_path)), "demo/gki")


def test_Android_配方导入并覆盖同名模块(tmp_path: Path) -> None:
    base_recipe(tmp_path, "demo/base")
    manifest(tmp_path, "demo/base", "health", root_dir="hal")
    manifest(tmp_path, "demo/base", "timezone", root_dir="service", kind="app")
    base_recipe(tmp_path, "demo/gsi", "depends: [demo/base]\nmodules: [demo/base]\n")
    manifest(tmp_path, "demo/gsi", "health", root_dir="hal", version="2.0")

    recipe = load_recipe(Layout.discover(str(tmp_path)), "demo/gsi")

    assert {m.name for m in recipe.modules} == {"health", "timezone"}
    assert next(m for m in recipe.modules if m.name == "health").version == "2.0"
    assert next(m for m in recipe.modules if m.name == "timezone").origin == "demo/base"


def test_混用_modules_与_hal_service_时终止(tmp_path: Path) -> None:
    base_recipe(tmp_path, "demo/gki")
    manifest(tmp_path, "demo/gki", "lights", root_dir="hal")
    manifest(tmp_path, "demo/gki", "kernel-driver", root_dir="modules", kind="kernel")
    with pytest.raises(RecipeError, match="混用 modules/"):
        load_recipe(Layout.discover(str(tmp_path)), "demo/gki")


def test_模块声明来源根与配方冲突时终止(tmp_path: Path) -> None:
    write(
        tmp_path,
        "recipe/demo/gki/recipe.yaml",
        "schema: 1\n"
        "device: demo\n"
        "system: gki\n"
        "hardware: {kernel_flavor: gki, libc: bionic}\n"
        "inputs: {ingredient: {kernel: {version: '1.0', source: prebuilt}}}\n"
        "vendor:\n"
        "  roots: {lights-root: other}\n"
        "  files: []\n",
    )
    manifest(tmp_path, "demo/gki", "lights")
    with pytest.raises(RecipeError, match="冲突"):
        load_recipe(Layout.discover(str(tmp_path)), "demo/gki")
    assert not (tmp_path / "out").exists()


def _generation_unit(root: Path, recipe_name: str = "demo/base") -> Path:
    unit = manifest(
        root,
        recipe_name,
        "lights",
        root_dir="hal",
        generations=["36", "37"],
        prebuilt="pantry:hal/prebuilt/lights@{generation}",
        interfaces=[{"kind": "aidl", "name": "android.hardware.light", "version": 2}],
        vendor={
            "files": [
                {
                    "from": "files/lights.rc",
                    "to": "etc/init/lights.rc",
                    "label": "vendor_configs_file",
                }
            ]
        },
    )
    write(unit, "files/lights.rc", "base\n")
    write(
        unit,
        "gen/37/module.yaml",
        yaml.safe_dump(
            {"interfaces": [{"kind": "aidl", "name": "android.hardware.light", "version": 3}]}
        ),
    )
    write(unit, "gen/37/files/lights.rc", "gen37\n")
    return unit


def test_代际模块显式选择并合并变体差异(tmp_path: Path) -> None:
    _generation_unit(tmp_path)
    base_recipe(
        tmp_path,
        "demo/a",
        "depends: [demo/base]\nmodules:\n  - demo/base/hal: [lights@37]\n",
    )
    layout = Layout.discover(str(tmp_path))

    recipe = load_recipe(layout, "demo/a")
    assert [module.name for module in recipe.modules] == ["lights@37"]
    module = recipe.modules[0]
    assert module.unit == "lights"
    assert module.generation == "37"
    assert module.data["interfaces"][0]["version"] == 3
    assert recipe.data["vendor"]["files"][1]["from"] == (
        "../base/hal/lights/gen/37/files/lights.rc"
    )
    assert recipe.data["vendor"]["roots"]["lights@37-root"] == ("@artifacts:demo/base@/lights@37")

    reusable = load_recipe(layout, "demo/a", hal="prebuilt")
    assert reusable.data["vendor"]["roots"]["lights@37-root"] == ("pantry:hal/prebuilt/lights@37")


def test_代际模块裸名按平台代际回落(tmp_path: Path) -> None:
    _generation_unit(tmp_path)
    base_recipe(
        tmp_path,
        "demo/a",
        "depends: [demo/base]\nmodules:\n  demo/base/hal: [lights]\n",
    )
    path = tmp_path / "recipe/demo/a/recipe.yaml"
    path.write_text(
        path.read_text(encoding="utf-8").replace(
            "hardware: {kernel_flavor: gki, libc: bionic}",
            'hardware: {kernel_flavor: gki, libc: bionic, sdk: "37"}',
        ),
        encoding="utf-8",
    )

    recipe = load_recipe(Layout.discover(str(tmp_path)), "demo/a")
    assert [module.name for module in recipe.modules] == ["lights@37"]


def test_导入含代际模块的配方须显式选择(tmp_path: Path) -> None:
    _generation_unit(tmp_path)
    base_recipe(
        tmp_path,
        "demo/a",
        "depends: [demo/base]\nmodules: [demo/base/hal]\n",
    )
    with pytest.raises(RecipeError, match="须逐项列出代际模块"):
        load_recipe(Layout.discover(str(tmp_path)), "demo/a")
