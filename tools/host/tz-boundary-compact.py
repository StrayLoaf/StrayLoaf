#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""把 timezone-boundary-builder 的 GeoJSON 压成设备侧读取的紧凑二进制。

数据源取 ``timezones-1970.geojson.zip`` 解出的 ``combined-1970.json``，
版本与系统 tzdata 对齐（本机为 2025b）。输出格式：

    magic "SLTZ" + version u32 + zone 数 u32
    每个 zone：名字长度 u16、UTF-8 名字、polygon 数 u32
    每个 polygon：bbox 四个 i32、外环点数 u32、点坐标 i32 对、holes 数 u32、
    每个 hole 的点数 u32 与点坐标 i32 对

坐标以百万分之一度存储。几何简化依赖 shapely；生成命令：

    uv run --with shapely tools/host/tz-boundary-compact.py \
        .tmp/tz1970-2025b/combined-1970.json \
        recipe/dby-w09/aosp16/service/timezone/src/assets/tzdata.bin 0.02

数据源许可证为 ODbL 1.0（Open Database License），见数据源根目录的 LICENSE 与
应用目录的 NOTICE。
"""

from __future__ import annotations

import argparse
import json
import struct
from pathlib import Path

from shapely.geometry import shape


def rings_of(geom, min_area: float):
    if geom.geom_type == "Polygon":
        polys = [geom]
    elif geom.geom_type == "MultiPolygon":
        polys = list(geom.geoms)
    else:
        return []
    out = []
    for poly in polys:
        if poly.area < min_area:
            continue
        exterior = list(poly.exterior.coords)
        holes = [list(ring.coords) for ring in poly.interiors]
        out.append((exterior, holes))
    return out


def pack_ring(coords):
    pts = coords[:-1] if coords[0] == coords[-1] else coords
    return [(round(lon * 1_000_000), round(lat * 1_000_000)) for lon, lat in pts]


def convert(source: Path, dest: Path, tolerance: float, min_area: float) -> None:
    data = json.loads(source.read_text(encoding="utf-8"))
    zones = []
    total_points = 0
    total_polys = 0
    for feature in data["features"]:
        tzid = feature["properties"]["tzid"]
        geom = shape(feature["geometry"]).simplify(tolerance, preserve_topology=True)
        polys = []
        for exterior, holes in rings_of(geom, min_area):
            ext = pack_ring(exterior)
            xs = [p[0] for p in ext]
            ys = [p[1] for p in ext]
            bbox = (min(xs), min(ys), max(xs), max(ys))
            packed_holes = [pack_ring(h) for h in holes if len(h) >= 4]
            total_points += len(ext) + sum(len(h) for h in packed_holes)
            polys.append((bbox, ext, packed_holes))
            total_polys += 1
        if polys:
            zones.append((tzid, polys))

    dest.parent.mkdir(parents=True, exist_ok=True)
    with dest.open("wb") as f:
        f.write(b"SLTZ")
        f.write(struct.pack("<II", 1, len(zones)))
        for tzid, polys in zones:
            name = tzid.encode("utf-8")
            f.write(struct.pack("<H", len(name)))
            f.write(name)
            f.write(struct.pack("<I", len(polys)))
            for bbox, ext, holes in polys:
                f.write(struct.pack("<4i", *bbox))
                f.write(struct.pack("<I", len(ext)))
                for lon, lat in ext:
                    f.write(struct.pack("<2i", lon, lat))
                f.write(struct.pack("<I", len(holes)))
                for hole in holes:
                    f.write(struct.pack("<I", len(hole)))
                    for lon, lat in hole:
                        f.write(struct.pack("<2i", lon, lat))
    print(
        f"zones={len(zones)} polygons={total_polys} points={total_points} "
        f"size={dest.stat().st_size} bytes"
    )


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("source", type=Path)
    parser.add_argument("dest", type=Path)
    parser.add_argument("tolerance", type=float)
    parser.add_argument("min_area", type=float, nargs="?", default=0.00001)
    args = parser.parse_args()
    convert(args.source, args.dest, args.tolerance, args.min_area)


if __name__ == "__main__":
    main()
