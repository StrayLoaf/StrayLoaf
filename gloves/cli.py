# SPDX-License-Identifier: GPL-3.0-or-later
"""gloves 命令行入口：参数解析、子命令分发与异常到退出码的转换。"""

from __future__ import annotations

import argparse
import difflib
import sys

from . import __version__, digest
from .commands import bake, console, fetch, listing, prune, serve, taste, verify
from .errors import GlovesError, UsageError
from .layout import Layout
from .loaf import CRUMB_NAME
from .recipe import HAL_PICKS
from .ui import Ui

OPERATIONS = {
    "fetch": "按配方同步 ingredient 并补齐 pantry",
    "bake": "驱动 oven 执行加工段，产出 loaf",
    "list": "列出已产出的 loaf 与 loaf_id",
    "verify": "重算 payload 哈希，与 crumb 对照",
    "prune": "按构建序号清理旧的 loaf，可一并清空编译缓存",
    "taste": "按配方的检查项在设备上执行验收",
    "serve": "把 loaf 写入介质或下发到设备",
    "console": "发送命令到设备的串口控制台并收集输出",
}

HANDLERS = {
    "fetch": fetch.run,
    "bake": bake.run,
    "list": listing.run,
    "verify": verify.run,
    "prune": prune.run,
    "taste": taste.run,
    "serve": serve.run,
    "console": console.run,
}

EPILOG = """示例:
  gloves list                          列出已产出的 loaf
  gloves verify 3f9a1c02               重算哈希并核对
  gloves bake dby-w09/archlinux --resume
                                       续作烘烤
  gloves bake dby-w09/archlinux --answer filesystem=f2fs --passwords ~/sl-passwords
                                       预置交互项并用哈希文件设置密码
  gloves bake dby-w09/aosp16 --hal prebuilt
                                       自编 HAL 导入预制产物，不在 AOSP 树里现场编译
  gloves fetch dby-w09/archlinux       盘点原料
  gloves serve 3f9a1c02 --channel edl  按 EDL 通道写 super 里的成员
  gloves serve 3f9a1c02 --channel edl --override 'edl.0={flash: super, partition: super}'
                                       首次装机时整片写入 super
  gloves serve 3f9a1c02 --dry-run      只打印下发计划
  gloves taste 3f9a1c02                按配方的检查项在设备上验证
  gloves prune --keep 2                每个配方只留最新两份 loaf
  gloves console                       把本机终端接到设备侧的 UEFI Shell
  gloves console --wait 30 --shell   等串口出现，复位或刚烧写之后接着用
  gloves console --exec "dh -p UsbAcmSerialDxe"
                                       执行一条命令，输出与退出码一并取回
  gloves console --read 3 --json       只采集三秒输出，结果按 JSON 交回

serve 一次只执行一个通道：写 super 经 EDL，启动 FIT 经 fastboot，两者要求设备停在
不同模式。配方字段见 docs/recipe.md。
"""


def _global_options(parser: argparse.ArgumentParser) -> None:
    group = parser.add_argument_group("全局选项")
    group.add_argument(
        "-r", "--root", metavar="<dir>", help="仓库根目录，默认为 STRAYLOAF_ROOT 或当前目录"
    )
    group.add_argument(
        "--color",
        metavar="<mode>",
        choices=("auto", "always", "never"),
        default="auto",
        help="输出配色",
    )
    group.add_argument("-q", "--quiet", action="store_true", help="只输出错误")
    group.add_argument("-v", "--verbose", action="store_true", help="输出调试细节")
    parser.add_argument("-V", "--version", action="version", version=f"gloves {__version__}")


class Parser(argparse.ArgumentParser):
    """操作名打错时给出最接近的一个，省去回看帮助。"""

    def _check_value(self, action: argparse.Action, value: object) -> None:
        if isinstance(action, argparse._SubParsersAction) and value not in action.choices:
            names = list(action.choices)
            close = difflib.get_close_matches(str(value), names, n=1)
            if close:
                self.error(
                    f"未知操作 {value!r}，是否想用 {close[0]}？（gloves --help 查看全部操作）"
                )
        super()._check_value(action, value)


def build_parser() -> argparse.ArgumentParser:
    parser = Parser(
        prog="gloves",
        usage="gloves <operation> [...options]",
        description="StrayLoaf 的隔热手套：控制原料、烘烤与交付全流程",
        epilog=EPILOG,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    _global_options(parser)

    operations = parser.add_subparsers(dest="operation", metavar="<operation>", title="操作")
    operations.required = False

    def add(name: str) -> argparse.ArgumentParser:
        return operations.add_parser(
            name,
            help=OPERATIONS[name],
            description=OPERATIONS[name],
            formatter_class=argparse.RawDescriptionHelpFormatter,
        )

    fetch_parser = add("fetch")
    fetch_parser.add_argument("recipe", metavar="<recipe>", help="配方全名，例如 dby-w09/archlinux")
    fetch_parser.add_argument("-f", "--force", action="store_true", help="忽略已有材料，重新同步")
    fetch_parser.add_argument(
        "--allow-unpinned",
        action="store_true",
        help="允许同步未声明 sha256 或 hash 的 tarball 来源（滚动归档），内容跳过校验",
    )
    fetch_parser.add_argument(
        "--material",
        action="append",
        metavar="<key=path>",
        help="材料文件或目录，可重复给出；缺省时配方声明的目录先行，缺失时在终端询问",
    )
    fetch_parser.add_argument(
        "--hal",
        choices=HAL_PICKS,
        default="source",
        help="自编 HAL 的构建途径：source 现场编译，prebuilt 用预制产物（默认 source）",
    )

    bake_parser = add("bake")
    bake_parser.add_argument("recipe", metavar="<recipe>", help="配方全名，例如 dby-w09/archlinux")
    bake_parser.add_argument("--resume", action="store_true", help="按阶段 crumb 复用已完成的工作")
    bake_parser.add_argument(
        "-j", "--jobs", type=int, metavar="<n>", help="并行任务数，默认为 CPU 核心数"
    )
    bake_parser.add_argument(
        "--stage",
        metavar="<stage>",
        help="只执行到指定阶段: prepare、mix、bake、pack",
    )
    bake_parser.add_argument("--dry-run", action="store_true", help="只打印阶段计划")
    bake_parser.add_argument(
        "--answer",
        action="append",
        metavar="<key=value>",
        help="预置 rootfs 交互项与每机占位值，可重复给出",
    )
    bake_parser.add_argument(
        "--passwords",
        metavar="<file>",
        help="提供 账号:crypt哈希 的文件，密码不接受明文",
    )
    bake_parser.add_argument(
        "--hal",
        choices=HAL_PICKS,
        default="source",
        help="自编 HAL 的构建途径：source 现场编译，prebuilt 用预制产物（默认 source）",
    )
    bake_parser.add_argument(
        "--no-cache",
        action="store_true",
        help="不启用配方声明的编译缓存，用于核对编译差异",
    )
    bake_parser.add_argument(
        "--profile",
        metavar="<name>",
        help="构建 profile 名称，缺省为 dev；配方 profiles 段声明可选值",
    )

    add("list")

    prune_parser = add("prune")
    prune_parser.add_argument(
        "-k",
        "--keep",
        type=int,
        default=2,
        metavar="<n>",
        help="每个配方保留的 loaf 份数，默认 2",
    )
    prune_parser.add_argument("-n", "--dry-run", action="store_true", help="只列出将删除的 loaf")
    prune_parser.add_argument("--cache", action="store_true", help="同时清空编译缓存 cache/")

    verify_parser = add("verify")
    verify_parser.add_argument("loaf", metavar="<loaf>", help="loaf_id 前缀、目录名或目录位置")

    taste_parser = add("taste")
    taste_parser.add_argument("loaf", metavar="<loaf>", help="loaf_id 前缀、目录名或目录位置")
    taste_parser.add_argument(
        "--check",
        action="append",
        metavar="<名>",
        help="只执行指定检查项，可重复给出",
    )
    taste_parser.add_argument(
        "--serial",
        metavar="<序列号>",
        help="adb 目标设备；接多台设备时必填，也可用 ANDROID_SERIAL",
    )
    taste_parser.add_argument("-n", "--dry-run", action="store_true", help="只打印检查清单")

    serve_parser = add("serve")
    serve_parser.add_argument("loaf", metavar="<loaf>", help="loaf_id 前缀、目录名或目录位置")
    serve_parser.add_argument(
        "--channel",
        metavar="<名>",
        help="serve 段里的一节：fastboot 或 edl；配方只声明一节时缺省为它",
    )
    serve_parser.add_argument("-n", "--dry-run", action="store_true", help="只打印下发计划")
    serve_parser.add_argument(
        "--serial",
        metavar="<序列号>",
        help="fastboot 目标设备；接多台设备时必填，也可用 ANDROID_SERIAL（EDL 通道不用此项）",
    )
    serve_parser.add_argument(
        "--override",
        action="append",
        metavar="<路径>=<值>",
        help="覆写 serve 段的字段：路径相对 serve 段，值按 YAML 解析，可重复给出",
    )
    serve_parser.add_argument(
        "--init-esp",
        action="store_true",
        help="抹掉 ESP 重建成 FAT32 再写本系统的文件，只在分区还未初始化时使用",
    )
    serve_parser.add_argument(
        "--replace",
        action="store_true",
        help="让 esp 条目里的 keep 与 merge 项直接以来源覆盖设备上已有文件",
    )

    console_parser = add("console")
    console_parser.add_argument(
        "--port", metavar="<路径>", help="串口设备；缺省时在候选唯一的情况下自动选用"
    )
    console_parser.add_argument(
        "--wait",
        type=float,
        metavar="<秒>",
        help="等待串口出现，最多指定秒数；复位或刚烧写之后用",
    )
    console_parser.add_argument(
        "--shell", action="store_true", help="把本机终端接到设备侧的 Shell（缺省操作）"
    )
    console_parser.add_argument(
        "--exec", dest="command", metavar="<命令>", help="执行一条命令，输出并返回退出码"
    )
    console_parser.add_argument("--read", type=float, metavar="<秒>", help="只读取指定秒数")
    console_parser.add_argument(
        "--expect",
        metavar="<正则>",
        help="输出匹配该正则时立即返回；未命中时退出码为 1",
    )
    console_parser.add_argument(
        "--timeout",
        type=float,
        default=10.0,
        metavar="<秒>",
        help="会话与命令的等待上限，默认 10 秒",
    )
    console_parser.add_argument(
        "-l", "--list", dest="list_ports", action="store_true", help="列出候选串口"
    )
    console_parser.add_argument(
        "--json", action="store_true", help="以 JSON 输出端口、命令、输出与退出码"
    )

    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    ui = Ui(color=args.color, quiet=args.quiet, verbose=args.verbose)
    if args.operation is None:
        introduce(ui, args.root)
        return 0
    try:
        layout = Layout.discover(args.root)
        digest.use_cache(layout.cache / digest.CACHE_NAME)
        return HANDLERS[args.operation](layout, ui, args)
    except GlovesError as exc:
        ui.error(str(exc))
        return exc.exit_code
    except OSError as exc:
        ui.error(_os_message(exc))
        return 1
    except KeyboardInterrupt:
        ui.warn("已中止")
        return 130


def introduce(ui: Ui, root: str | None) -> None:
    """未提供操作时运行的一次自我介绍：说明用途、当前仓库状态与上手顺序。"""
    depot = _depot_summary(root)
    ui.plain(f"gloves {__version__}")
    ui.plain()
    ui.plain("  StrayLoaf 的隔热手套：按配方同步原料、驱动烘烤、校验并下发镜像。")
    ui.plain()
    if depot is None:
        ui.plain("  未能识别仓库根目录，用 -r <dir> 指向含 recipe/ 的目录。")
    else:
        location, recipes, loaves = depot
        ui.plain(f"  仓库  {location}")
        ui.plain(f"  配方  {'、'.join(recipes) if recipes else '无，recipe/ 下尚无 recipe.yaml'}")
        ui.plain(f"  产物  {_loaf_phrase(loaves)}")
    ui.plain()
    ui.plain("操作:")
    width = max(len(name) for name in OPERATIONS)
    for name, summary in OPERATIONS.items():
        ui.plain(f"  {name.ljust(width)}  {summary}")
    ui.plain()
    ui.plain("常用:")
    recipe = _first_recipe(depot)
    steps = [
        (f"gloves fetch {recipe}", "同步源码，补齐设备材料"),
        (f"gloves bake {recipe} --dry-run", "先看阶段计划、占位值与宿主依赖"),
        ("gloves list", "列出已产出的 loaf"),
        ("gloves <operation> --help", "查看该操作的选项与示例"),
    ]
    width = max(len(command) for command, _ in steps)
    for command, summary in steps:
        ui.plain(f"  {command.ljust(width)}  {summary}")
    ui.plain()
    ui.plain("更多说明见 README.md 与 docs/cli.md。")


def _depot_summary(root: str | None) -> tuple[str, list[str], int] | None:
    """仓库位置、配方名与 loaf 份数；不在仓库内时返回 None。"""
    try:
        layout = Layout.discover(root)
    except UsageError:
        return None
    recipes = sorted(
        p.parent.relative_to(layout.recipes).as_posix() for p in layout.recipes.rglob("recipe.yaml")
    )
    loaves = sum(1 for _ in layout.loaves.glob(f"*/{CRUMB_NAME}"))
    return str(layout.root), recipes, loaves


def _first_recipe(depot: tuple[str, list[str], int] | None) -> str:
    if depot and depot[1]:
        return depot[1][0]
    return "<recipe>"


def _loaf_phrase(loaves: int) -> str:
    if not loaves:
        return "暂无 loaf"
    return f"{loaves} 份 loaf，用 gloves list 查看"


def _os_message(exc: OSError) -> str:
    if isinstance(exc, FileNotFoundError):
        return f"缺少外部组件: {exc.filename or exc}"
    if isinstance(exc, PermissionError):
        return f"权限不足: {exc.filename or exc}"
    return str(exc) or exc.__class__.__name__


if __name__ == "__main__":
    sys.exit(main())
