#!/usr/bin/env python3
"""Merge GPS camera sources into country-specific HUD-Deck files."""
import argparse
import csv
import json
import math
from collections import defaultdict
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parent
TYPES = {"fixed": 1, "red_light": 2, "average": 3}

@dataclass(frozen=True)
class Camera:
    latitude: float
    longitude: float
    limit: int
    direction: int
    kind: int

def nearby(a, b):
    if a.kind != b.kind:
        return False
    dy = (a.latitude - b.latitude) * 111320
    dx = (a.longitude - b.longitude) * 111320 * math.cos(math.radians(a.latitude))
    return dx * dx + dy * dy <= 15 * 15

def merge(world, original, output, toronto=None):
    country_names = json.loads((ROOT / "country-names.json").read_text())
    country_names.update({"US": "United States", "GB": "United Kingdom", "KR": "South Korea", "TW": "Taiwan", "HK": "Hong Kong"})
    countries = defaultdict(list)
    # Prefer official source directions and limits, including opposite directions.
    country = None
    for line in original.read_text().splitlines():
        if line.startswith("# iso "):
            country = line.split()[2]
        elif line and not line.startswith("#"):
            lat, lon, limit, direction = line.split()[:4]
            countries[country].append(Camera(float(lat), float(lon), int(limit), int(direction), 1))
    original_counts = {k: len(v) for k, v in countries.items()}
    if toronto:
        for feature in json.loads(toronto.read_text())["features"]:
            lon, lat = feature["geometry"]["coordinates"]
            point = Camera(lat,lon,0,-1,2)
            if not any(nearby(point, other) for other in countries["CA"]):
                countries["CA"].append(point)
    # At the grid edges inspect neighbours, allowing small coordinate differences.
    grids = defaultdict(lambda: defaultdict(list))
    def cell(camera):
        return (math.floor(camera.latitude * 2000), math.floor(camera.longitude * 2000))
    for country, points in countries.items():
        for point in points:
            grids[country][cell(point)].append(point)
    with world.open(newline="") as handle:
        for row in csv.DictReader(handle):
            country = row["country_code"]
            kind = TYPES.get(row["type"])
            if country not in country_names or kind is None:
                continue
            try:
                lat, lon = float(row["latitude"]), float(row["longitude"])
                limit = int(float(row["maxspeed"])) if row["maxspeed"] else 0
            except ValueError:
                continue
            if not (-90 <= lat <= 90 and -180 <= lon <= 180 and 0 <= limit <= 250):
                continue
            point = Camera(lat, lon, limit, -1, kind)
            x, y = cell(point)
            candidates = (p for i in range(x - 1, x + 2) for j in range(y - 2, y + 3) for p in grids[country][i, j])
            if any(nearby(point, other) for other in candidates):
                continue
            countries[country].append(point)
            grids[country][x, y].append(point)
    output.mkdir(parents=True, exist_ok=True)
    manifest = {}
    entries = []
    for country, points in sorted(countries.items(), key=lambda pair: country_names[pair[0]]):
        name = country_names[country]
        if not points:
            continue
        # Use the published units in each country's camera records.
        text = [f"# country {name}", f"# iso {country}", "# date 2026-12-19", "# lat lon limit direction kind"]
        for point in sorted(points, key=lambda c: (c.latitude, c.longitude, c.kind, c.direction)):
            text.append(f"{point.latitude:.6f} {point.longitude:.6f} {point.limit} {point.direction} {point.kind}")
        (output / f"camera-{country}.txt").write_text("\n".join(text) + "\n")
        manifest[country] = {"name": name, "total": len(points), "speed": sum(p.kind == 1 for p in points), "red_light": sum(p.kind == 2 for p in points), "average": sum(p.kind == 3 for p in points)}
        code = ord(country[0]) * 256 + ord(country[1])
        entries.append(f'CAM_COUNTRY({code}, "{country}", "{name.replace(chr(34), chr(39))}", {len(points)})')
    (ROOT / "extended/src/hud/countries.inc").write_text("\n".join(entries) + "\n")
    (ROOT / "camera-counts.json").write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n")
    print(f"{sum(v['total'] for v in manifest.values()):,} unique camera records in {len(manifest)} countries; original source {sum(original_counts.values())} records.")

if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("world", type=Path)
    parser.add_argument("original", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--toronto-json", type=Path)
    args = parser.parse_args()
    merge(args.world, args.original, args.output, args.toronto_json)
