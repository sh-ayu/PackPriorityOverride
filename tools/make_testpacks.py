"""Generate testpacks: folders + .mcpack files for Pack A (red), B (blue), C (green).

Usage: python -I tools/make_testpacks.py   (run from the project root)
"""
import json
import os
import shutil
import sys
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
from make_png import write_png  # noqa: E402

PACKS = [
    ("PackA_red", "PPO Test Red", "a1b2c3d4-e5f6-4a7b-8c9d-e0f1a2b3c4d5", 255, 0, 0),
    ("PackB_blue", "PPO Test Blue", "b1b2c3d4-e5f6-4a7b-8c9d-e0f1a2b3c4d5", 0, 0, 255),
    ("PackC_green", "PPO Test Green", "c1b2c3d4-e5f6-4a7b-8c9d-e0f1a2b3c4d5", 0, 255, 0),
]


def manifest(name, uuid):
    return {
        "format_version": 2,
        "header": {
            "name": name,
            "description": "PackPriorityOverride test pack",
            "uuid": uuid,
            "version": [1, 0, 0],
            "min_engine_version": [1, 21, 0],
        },
        "modules": [
            {
                "type": "resources",
                "uuid": "00000000-0000-0000-0000-000000000001",
                "version": [1, 0, 0],
            }
        ],
    }


def main():
    out = os.path.join(ROOT, "testpacks")
    os.makedirs(out, exist_ok=True)
    for folder, name, uuid, r, g, b in PACKS:
        d = os.path.join(out, folder)
        if os.path.isdir(d):
            shutil.rmtree(d)
        os.makedirs(os.path.join(d, "textures", "blocks"))
        with open(os.path.join(d, "manifest.json"), "w", encoding="utf-8") as f:
            json.dump(manifest(name, uuid), f, indent=2)
        write_png(os.path.join(d, "pack_icon.png"), r, g, b)
        write_png(os.path.join(d, "textures", "blocks", "stone.png"), r, g, b)
        zpath = os.path.join(out, folder + ".mcpack")
        if os.path.exists(zpath):
            os.remove(zpath)
        with zipfile.ZipFile(zpath, "w", zipfile.ZIP_DEFLATED) as z:
            for base, _, files in os.walk(d):
                for fn in sorted(files):
                    full = os.path.join(base, fn)
                    z.write(full, os.path.relpath(full, d))
        print("wrote", folder, "and", folder + ".mcpack")


if __name__ == "__main__":
    main()
