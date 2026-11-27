# SPDX-License-Identifier: GPL-3.0-or-later
"""gloves 命令行入口：参数解析、子命令分发与异常到退出码的转换。"""

from __future__ import annotations

import argparse
import sys

from . import __version__
from .commands import bake, fetch, listing, prune, serve, taste, verify
from .errors import GlovesError
from .layout import Layout
from .recipe import HAL_PICKS
from .ui import Ui

OPERATIONS = {
    "fetch": "按配方同步 ingredient 并补齐 pantry",
    "bake": "驱动 oven 执行完加工段，产出 loaf",
    "list": "列出已产出的 loaf 与 loaf_id",
    "verify": "重算 payload 哈希，与 crumb 对照",
    "prune": "按构建序号清理旧的 loaf",
    "taste": "按配方的检查项在设备上执行冒烟验证",
    "serve": "把 loaf 写入介质或下发到设备",
}

HANDLERS = {
    "fetch": fetch.run,
    "bake": bake.run,
    "list": listing.run,
    "verify": verify.run,
    "prune": prune.run,
    "taste": taste.run,
    "serve": serve.run,
}

EPILOG = """示例:
  gloves list                          列出已产出的 loaf
  gloves verify 3f9a1c02               重算哈希并核对
  gloves bake dby-w09/archlinux --resume
                                       续作烘烤
  gloves bake dby-w09/archlinux --answer filesystem=f2fs --passwords ~/sl-passwords
                                       预置交互项并用哈希文件设置密码
  gloves bake dby-w09/aosp16 --hal prebuilt
                                       自编 HAL 导入预制产物，不在 AOSP 树里现编
  gloves fetch dby-w09/archlinux       盘点原料
  gloves serve 3f9a1c02 --channel edl  按 EDL 通道写 super 里的成员
  gloves serve 3f9a1c02 --dry-run      只打印下发计划
  gloves taste 3f9a1c02                按配方的检查项在设备上验证
  gloves prune --keep 2                每个配方只留最新两份 loaf

serve 一次只执行一个通道：写 super 走 EDL，启动 FIT 走 fastboot，两者要求设备停在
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


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="gloves",
        usage="gloves <operation> [...options]",
        description="StrayLoaf 的隔热手套：控制原料、烘烤与交付全流程",
        epilog=EPILOG,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    _global_options(parser)

    operations = parser.add_subparsers(dest="operation", metavar="<operation>", title="操作")
    operations.required = True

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
        help="允许同步未声明 sha256 或 hash 的 tarball 来源（滚动归档），内容不经校验",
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
        help="自编 HAL 的构建途径：source 在 AOSP 树里现编，prebuilt 导入预制产物（默认 source）",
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
        help="自编 HAL 的构建途径：source 在 AOSP 树里现编，prebuilt 导入预制产物（默认 source）",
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
    taste_parser.add_argument("-n", "--dry-run", action="store_true", help="只打印检查清单")

    serve_parser = add("serve")
    serve_parser.add_argument("loaf", metavar="<loaf>", help="loaf_id 前缀、目录名或目录位置")
    serve_parser.add_argument(
        "--channel",
        metavar="<名>",
        help="serve 段里的一节：fastboot 或 edl；配方只声明一节时缺省为它",
    )
    serve_parser.add_argument("-n", "--dry-run", action="store_true", help="只打印下发计划")

    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    ui = Ui(color=args.color, quiet=args.quiet, verbose=args.verbose)
    try:
        layout = Layout.discover(args.root)
        return HANDLERS[args.operation](layout, ui, args)
    except GlovesError as exc:
        ui.error(str(exc))
        return exc.exit_code
    except OSError as exc:
        # 外部工具缺失、磁盘满、权限不足一类系统错误；栈回溯对使用者无帮助
        ui.error(_os_message(exc))
        return 1
    except KeyboardInterrupt:
        ui.warn("已中止")
        return 130


def _os_message(exc: OSError) -> str:
    if isinstance(exc, FileNotFoundError):
        return f"缺少外部组件: {exc.filename or exc}"
    if isinstance(exc, PermissionError):
        return f"权限不足: {exc.filename or exc}"
    return str(exc) or exc.__class__.__name__


if __name__ == "__main__":
    sys.exit(main())
