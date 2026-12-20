# SPDX-License-Identifier: GPL-3.0-or-later
"""KMI 符号核对：导出面需覆盖 GKI 符号表要求的全部符号。

导出面读 ``Module.symvers``；预编译内核的 ``kmi.exports`` 补充镜像外官方模块导出。
核对在 mix 阶段完成。
"""

from __future__ import annotations

from pathlib import Path

from gloves.errors import GlovesError, RecipeError

SYMVERS_FIELD = 1


def read_list(path: Path) -> set[str]:
    """读取一份符号表：段名与注释行跳过。"""
    symbols: set[str] = set()
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.split("#", 1)[0].strip()
        if not line or line.startswith("["):
            continue
        symbols.add(line)
    return symbols


def read_exported(symvers: Path) -> set[str]:
    """读取 Module.symvers 里的导出符号名。"""
    exported: set[str] = set()
    for line in symvers.read_text(encoding="utf-8").splitlines():
        fields = line.split("\t")
        if len(fields) > SYMVERS_FIELD:
            exported.add(fields[SYMVERS_FIELD])
    return exported


def check(tree: Path, lists: list[str], limit: int = 20) -> dict:
    """按符号表核对导出面，缺失时终止并列出前若干个符号名。"""
    required: set[str] = set()
    for item in lists:
        path = (tree / item).expanduser()
        if not path.is_file():
            raise RecipeError(f"KMI 符号表缺失: {item}（相对内核源码树）")
        required |= read_list(path)

    symvers = tree / "Module.symvers"
    if not symvers.is_file():
        raise GlovesError(f"缺少 {symvers}，先完成一次内核构建")
    exported = read_exported(symvers)
    extra = tree / "kmi.exports"
    if extra.is_file():
        exported |= read_list(extra)

    missing = sorted(required - exported)
    if missing:
        shown = "\n".join(f"  缺失 {name}" for name in missing[:limit])
        rest = f"\n  其余 {len(missing) - limit} 个未列出" if len(missing) > limit else ""
        raise GlovesError(
            f"KMI 核对未通过：符号表 {len(required)} 个，导出 {len(exported)} 个，"
            f"缺失 {len(missing)} 个\n{shown}{rest}"
        )
    return {"lists": lists, "required": len(required), "exported": len(exported), "missing": 0}
