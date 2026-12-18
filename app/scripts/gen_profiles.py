#!/usr/bin/env python3
"""Generate src-tauri/profiles.json from source/docs/installer-profiles.json."""

import json
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "source/docs/installer-profiles.json"
OUT = ROOT / "app/src-tauri/profiles.json"
LAYOUTS = [[800, 480], [960, 480], [1280, 480], [1440, 540], [1920, 720]]


def main():
    raw = json.loads(SRC.read_text(encoding="utf-8"))
    profiles = []
    for firmware, entry in raw.items():
        if entry.get("capture_only"):
            continue
        profiles.append({
            "firmware": firmware,
            "app_framework_sha256": entry["app"],
            "core_framework_sha256": entry["core"],
            "evidence": "Approved framework pair in source/docs/installer-profiles.json",
        })
    OUT.write_text(json.dumps({"layouts": LAYOUTS, "profiles": profiles}, indent=2) + "\n", encoding="utf-8")
    print(f"wrote {len(profiles)} profiles to {OUT}")


if __name__ == "__main__":
    main()
