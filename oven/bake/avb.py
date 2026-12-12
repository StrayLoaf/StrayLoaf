# SPDX-License-Identifier: GPL-3.0-or-later
"""AVB：每片自己的 footer 与收进描述符表的 vbmeta。

算法与密钥缺省为配方 ``stamp`` 段，未声明时只算哈希。
"""

from __future__ import annotations

from pathlib import Path

from gloves import stamp as stamp_mod
from gloves.errors import GlovesError, RecipeError
from gloves.layout import Layout
from gloves.recipe import Recipe, parse_size
from gloves.ui import Ui
from oven import crumb as crumb_mod
from oven import lp

from . import source as source_mod
from . import tools


def partition_name(spec: dict, name: str) -> str:
    """footer 所属分区名：声明优先，否则用切片名去掉槽位后缀。"""
    declared = (spec.get("avb") or {}).get("partition")
    if declared:
        return str(declared)
    for suffix in ("_a", "_b"):
        if name.endswith(suffix):
            return name[: -len(suffix)]
    return name


def partition_size(recipe: Recipe, partition: str, avb: dict) -> int:
    """分区容量：``avb.size`` 优先，否则用 ``hardware.partitions`` 里的同名项。

    footer 占的是分区尾部，尺寸写错会让头尾都对不上，因此在这里终止，而不让 avbtool 按
    自身推断的尺寸补齐。
    """
    if avb.get("size"):
        return parse_size(str(avb["size"]))
    declared = (recipe.hardware.get("partitions") or {}).get(partition)
    if declared is None:
        raise RecipeError(
            f"分区 {partition} 的容量未声明：在 hardware.partitions 写尺寸，或在 avb.size 里写"
        )
    try:
        return parse_size(str(declared))
    except RecipeError as exc:
        raise RecipeError(
            f"分区 {partition} 的容量无法确定：hardware.partitions 写的是 {declared!r}，"
            "需要尺寸时在 avb.size 里写明"
        ) from exc


def footer(
    layout: Layout,
    recipe: Recipe,
    spec: dict,
    fmt: str,
    name: str,
    payload: Path,
    stamp: stamp_mod.Stamp | None,
    ui: Ui,
) -> dict:
    """给 payload 附加 AVB footer：镜像类用 hash footer，文件系统类用 hashtree footer。

    算法与密钥来自 ``avb`` 段，未声明时来自 ``stamp`` 段；两者都没有时算法为 ``NONE``，只算
    哈希、不签名。salt 按切片派生，随机数值会让同一份输入每次得到不同字节。hashtree 追加
    在镜像尾部，超出一字节就写不下，因此先按 ``lp`` 的估算核对留白。
    """
    avb = spec["avb"]
    partition = partition_name(spec, name)
    size = partition_size(recipe, partition, avb)
    declared = avb.get("algorithm")
    algorithm = str(declared) if declared else (stamp.algorithm if stamp else "NONE")
    key = signing_key(recipe, avb, stamp)
    if algorithm != "NONE" and key is None:
        raise RecipeError(
            f"slice {name} 的签名算法 {algorithm} 需要密钥：在 avb.key 写路径，或声明 stamp 段"
        )
    hashtree = fmt in ("ext4", "f2fs")
    if hashtree:
        image_bytes = payload.stat().st_size
        needed = image_bytes + lp.hashtree_bytes(image_bytes)
        if needed > size:
            raise GlovesError(
                f"slice {name} 的 {fmt} 镜像 {image_bytes} 字节，加 hashtree 后需 {needed} 字节，"
                f"超过分区 {partition} 的 {size} 字节：换大 avb.size，或把切片的 size 改小"
            )

    argv = [
        "avbtool",
        "add_hashtree_footer" if hashtree else "add_hash_footer",
        "--image",
        str(payload),
        "--partition_name",
        partition,
        "--partition_size",
        str(size),
        "--algorithm",
        algorithm,
        "--salt",
        crumb_mod.stable_salt(f"{recipe.name}/{name}/avb"),
    ]
    if hashtree:
        # ext4 与 f2fs 的块大小都是 4096，与 hashtree 一致。不生成 FEC 时尾部只剩 hashtree
        # 与 vbmeta blob，``lp.hashtree_bytes`` 的估算因此是上界
        argv += [
            "--hash_algorithm",
            "sha256",
            "--block_size",
            "4096",
            "--do_not_generate_fec",
        ]
    if key is not None:
        argv += ["--key", str(key)]
    if key is not None and stamp is not None and stamp.pkmd_path is not None:
        # public key metadata 只在签名时才有意义，内容进 footer 的 vbmeta blob
        argv += ["--public_key_metadata", str(stamp.pkmd_path)]
    if avb.get("rollback_index") is not None:
        argv += ["--rollback_index", str(int(str(avb["rollback_index"])))]
    tools.run(
        argv,
        crumb_mod.repro_env(),
        label=f"avbtool {'add_hashtree_footer' if hashtree else 'add_hash_footer'} {name}",
    )
    ui.info(
        f"{name}: AVB {'hashtree' if hashtree else 'hash'} footer 已附加，"
        f"分区 {partition} {size} 字节（{algorithm}）"
    )
    return {
        "kind": "hashtree" if hashtree else "hash",
        "partition": partition,
        "size": size,
        "algorithm": algorithm,
        "bytes": payload.stat().st_size,
    }


def signing_key(recipe: Recipe, avb: dict, stamp: stamp_mod.Stamp | None) -> Path | None:
    """AVB 签名密钥：``avb.key`` 优先，否则用 stamp 段那一把。"""
    if avb.get("key"):
        return source_mod.resolve(recipe, str(avb["key"]), "AVB 密钥")
    return stamp.key_path if stamp is not None else None


def vbmeta(
    layout: Layout,
    recipe: Recipe,
    spec: dict,
    name: str,
    payload: Path,
    built: dict[str, Path],
    ui: Ui,
    stamp: stamp_mod.Stamp | None = None,
) -> None:
    """vbmeta：把各片的哈希描述收成一张表，再按声明写 flags 与属性。

    链接的做法为直接包含描述符。``--chain_partition`` 要求链路每个分区自带一份 vbmeta 镜像与
    公钥，适合多层校验的设备；这里的 loaf 只有一层，一份 vbmeta 覆盖全部成员。
    """
    argv = ["avbtool", "make_vbmeta_image", "--output", str(payload)]
    # avbtool 不自动填充，产出的字节数是头与辅助块的和；serve 的整分区写入按扇区成段，
    # 因此在这里补到 4096 的整数倍。填充字节在头部记的长度之外，libavb 读时略过。
    argv += ["--padding_size", "4096"]
    algorithm = spec.get("algorithm") or (stamp.algorithm if stamp else None)
    key = signing_key(recipe, spec, stamp)
    if algorithm:
        argv += ["--algorithm", str(algorithm)]
    if key is not None:
        argv += ["--key", str(key)]
    if key is not None and stamp is not None and stamp.pkmd_path is not None:
        argv += ["--public_key_metadata", str(stamp.pkmd_path)]
    if spec.get("rollback_index") is not None:
        argv += ["--rollback_index", str(int(str(spec["rollback_index"])))]
    if spec.get("flags") is not None:
        argv += ["--flags", str(int(str(spec["flags"])))]
    for item in spec.get("chain") or []:
        argv += [
            "--include_descriptors_from_image",
            str(source_mod.chain_payload(str(item), name, built)),
        ]
    for key, value in (spec.get("props") or {}).items():
        argv += ["--prop", f"{key}:{value}"]
    if payload.exists():
        payload.unlink()
    tools.run(argv, crumb_mod.repro_env(), label=f"avbtool make_vbmeta_image {name}")
    ui.debug(f"slice {name} 收录 {len(spec.get('chain') or [])} 条描述符")
