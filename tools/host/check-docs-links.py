#!/usr/bin/env python3
"""检查 Markdown 相对链接指向的目标是否存在。

扫描仓库内所有 Markdown 文件，跳过代码围栏与行内代码中的内容，只检查
普通链接与图片的相对目标。网络地址、锚点与以 / 开头的站内绝对路径不检查。

用法：
  tools/host/check-docs-links.py
  tools/host/check-docs-links.py --root DevDocs
"""

import argparse
import re
import sys
import urllib.parse
from pathlib import Path

DEFAULT_ROOT = Path(__file__).resolve().parent.parent.parent

# 第三方源码树、构建产物与历史归档不参与检查
IGNORED_DIRS = {
    ".git",
    ".tmp",
    ".venv",
    "src",
    "toolbox",
    "artifacts",
    "Archived",
    "out",
    "dumps",
    "run",
    "node_modules",
}

LINK = re.compile(r"!?\[[^\]]*\]\(([^)]*)\)")
INLINE_CODE = re.compile(r"`[^`]*`")
SCHEME = re.compile(r"^[a-zA-Z][a-zA-Z0-9+.\-]*:")
FENCE = re.compile(r"^\s*(```|~~~)")


def link_target(raw: str) -> str:
    """从链接括号内的内容取出目标，去掉包裹的尖括号与可选的标题。"""
    text = raw.strip()
    if text.startswith("<"):
        end = text.find(">")
        if end > 0:
            return text[1:end]
    return text.split(None, 1)[0] if text else ""


def iter_docs(root: Path, ignored: set[str]):
    for doc in sorted(root.rglob("*.md")):
        relative = doc.relative_to(root)
        if any(part in ignored for part in relative.parts):
            continue
        yield doc


def check_doc(doc: Path, root: Path) -> list[str]:
    missing = []
    in_fence = False

    for lineno, line in enumerate(doc.read_text(encoding="utf-8").splitlines(), 1):
        if FENCE.match(line):
            in_fence = not in_fence
            continue
        if in_fence:
            continue

        line = INLINE_CODE.sub("", line)
        for raw in LINK.findall(line):
            target = link_target(raw)
            if not target or target.startswith(("#", "/")):
                continue
            if SCHEME.match(target):
                continue

            path_part = urllib.parse.unquote(target.split("#", 1)[0])
            if not path_part:
                continue

            resolved = (doc.parent / path_part).resolve()
            if not resolved.exists():
                missing.append(f"{doc.relative_to(root)}:{lineno} -> {target}")
    return missing


def main() -> int:
    parser = argparse.ArgumentParser(description="检查 Markdown 相对链接")
    parser.add_argument(
        "--root", type=Path, default=DEFAULT_ROOT, help="扫描根目录，默认为仓库根目录"
    )
    parser.add_argument(
        "--ignore", action="append", default=[], help="额外跳过的目录名，可重复指定"
    )
    args = parser.parse_args()

    root = args.root.resolve()
    if not root.is_dir():
        raise SystemExit(f"目录不存在：{root}")

    ignored = IGNORED_DIRS | set(args.ignore)
    missing = []
    for doc in iter_docs(root, ignored):
        missing.extend(check_doc(doc, root))

    for item in missing:
        print(item)
    print(f"missing={len(missing)}")
    return 1 if missing else 0


if __name__ == "__main__":
    sys.exit(main())
