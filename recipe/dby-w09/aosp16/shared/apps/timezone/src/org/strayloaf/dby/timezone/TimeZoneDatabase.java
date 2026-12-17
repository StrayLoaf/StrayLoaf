// SPDX-License-Identifier: GPL-3.0-or-later
// 离线时区边界数据库：按经纬度在紧凑的多边形表里查找 TZDB 时区 ID。

package org.strayloaf.dby.timezone;

import android.content.Context;

import java.io.IOException;
import java.io.InputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

final class TimeZoneDatabase {
    private static final int MAGIC = 0x5a544c53;  // "SLTZ" 小端
    private static final int VERSION = 1;
    private static final int SCALE = 1_000_000;

    private final List<Zone> zones;

    private TimeZoneDatabase(List<Zone> zones) {
        this.zones = zones;
    }

    static TimeZoneDatabase load(Context context) throws IOException {
        try (InputStream input = context.getAssets().open("tzdata.bin")) {
            byte[] bytes = input.readAllBytes();
            return parse(ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN));
        }
    }

    private static TimeZoneDatabase parse(ByteBuffer buffer) throws IOException {
        if (buffer.remaining() < 12 || buffer.getInt() != MAGIC) {
            throw new IOException("时区边界文件头无效");
        }
        int version = buffer.getInt();
        if (version != VERSION) {
            throw new IOException("时区边界文件版本不支持: " + version);
        }
        int zoneCount = buffer.getInt();
        List<Zone> zones = new ArrayList<>(zoneCount);
        for (int i = 0; i < zoneCount; i++) {
            int nameLength = Short.toUnsignedInt(buffer.getShort());
            byte[] nameBytes = new byte[nameLength];
            buffer.get(nameBytes);
            String name = new String(nameBytes, StandardCharsets.UTF_8);
            int polygonCount = buffer.getInt();
            List<Polygon> polygons = new ArrayList<>(polygonCount);
            for (int j = 0; j < polygonCount; j++) {
                int minLon = buffer.getInt();
                int minLat = buffer.getInt();
                int maxLon = buffer.getInt();
                int maxLat = buffer.getInt();
                int[] exterior = readRing(buffer);
                int holeCount = buffer.getInt();
                int[][] holes = new int[holeCount][];
                for (int k = 0; k < holeCount; k++) holes[k] = readRing(buffer);
                polygons.add(new Polygon(minLon, minLat, maxLon, maxLat, exterior, holes));
            }
            zones.add(new Zone(name, polygons));
        }
        return new TimeZoneDatabase(zones);
    }

    private static int[] readRing(ByteBuffer buffer) throws IOException {
        int pointCount = buffer.getInt();
        if (pointCount < 3) throw new IOException("时区多边形点数不足: " + pointCount);
        int[] ring = new int[pointCount * 2];
        for (int i = 0; i < ring.length; i++) ring[i] = buffer.getInt();
        return ring;
    }

    String lookup(double latitude, double longitude) {
        int lat = (int) Math.round(clamp(latitude, -90.0, 90.0) * SCALE);
        int lon = (int) Math.round(clamp(longitude, -180.0, 180.0) * SCALE);
        for (Zone zone : zones) {
            for (Polygon polygon : zone.polygons) {
                if (polygon.contains(lon, lat)) return zone.name;
            }
        }
        return null;
    }

    private static double clamp(double value, double low, double high) {
        return Math.max(low, Math.min(high, value));
    }

    private static final class Zone {
        final String name;
        final List<Polygon> polygons;

        Zone(String name, List<Polygon> polygons) {
            this.name = name;
            this.polygons = polygons;
        }
    }

    private static final class Polygon {
        final int minLon;
        final int minLat;
        final int maxLon;
        final int maxLat;
        final int[] exterior;
        final int[][] holes;

        Polygon(int minLon, int minLat, int maxLon, int maxLat, int[] exterior, int[][] holes) {
            this.minLon = minLon;
            this.minLat = minLat;
            this.maxLon = maxLon;
            this.maxLat = maxLat;
            this.exterior = exterior;
            this.holes = holes;
        }

        boolean contains(int lon, int lat) {
            if (lon < minLon || lon > maxLon || lat < minLat || lat > maxLat) return false;
            if (!pointInRing(exterior, lon, lat)) return false;
            for (int[] hole : holes) {
                if (pointInRing(hole, lon, lat)) return false;
            }
            return true;
        }

        private static boolean pointInRing(int[] ring, int lon, int lat) {
            boolean inside = false;
            int previous = ring.length - 2;
            for (int current = 0; current < ring.length; current += 2) {
                long xi = ring[current];
                long yi = ring[current + 1];
                long xj = ring[previous];
                long yj = ring[previous + 1];
                if (((yi > lat) != (yj > lat))
                        && (lon < (xj - xi) * (double) (lat - yi) / (yj - yi) + xi)) {
                    inside = !inside;
                }
                previous = current;
            }
            return inside;
        }
    }
}
