"""Build and verify the release ZIP from an xmake release build (Python 3.11+)."""
import hashlib
import json
from pathlib import Path
from zipfile import ZIP_DEFLATED, ZipFile, ZipInfo

ROOT = Path(__file__).resolve().parents[1]
BIN = ROOT / "bin/PackPriorityOverride"
OUT = ROOT / "build"
ASSET = "PackPriorityOverride-client-windows-x64.zip"
PREFIX = "PackPriorityOverride/"


def require(ok, message):
    if not ok:
        raise SystemExit(message)


def main():
    manifest = json.loads((ROOT / "manifest.json").read_text(encoding="utf-8-sig"))
    require(manifest == json.loads((BIN / "manifest.json").read_text(encoding="utf-8-sig")),
            "Rebuild the mod manifest")
    dll = BIN / manifest["entry"]
    binary = dll.read_bytes()
    offset = int.from_bytes(binary[60:64], "little")
    require(binary[:2] == b"MZ" and binary[offset:offset + 6] == b"PE\0\0\x64\x86", "Expected x64 PE")
    files = {
        manifest["entry"]: dll,
        "manifest.json": ROOT / "manifest.json",
        "config.sample.json": ROOT / "config.sample.json",
        "packs/README.txt": ROOT / "packs/README.txt",
        "THIRD_PARTY_NOTICES.txt": ROOT / "THIRD_PARTY_NOTICES.txt",
        "LICENSE": ROOT / "LICENSE",
    }
    for path in files.values():
        require(path.is_file(), f"Missing {path}")

    OUT.mkdir(exist_ok=True)
    target = OUT / ASSET
    tmp = target.with_suffix(".zip.tmp")
    with ZipFile(tmp, "w") as z:
        for relative, path in sorted(files.items()):
            entry = ZipInfo(PREFIX + relative)
            entry.external_attr = 0o100644 << 16
            z.writestr(entry, path.read_bytes(), compress_type=ZIP_DEFLATED)
    with ZipFile(tmp) as z:
        require(z.testzip() is None and len(z.infolist()) == len(files), "ZIP integrity error")
        for relative, path in files.items():
            require(z.read(PREFIX + relative) == path.read_bytes(), relative)
    tmp.replace(target)
    digest = hashlib.sha256(target.read_bytes()).hexdigest()
    print(f"{len(files)} files: {digest}  {target}")


if __name__ == "__main__":
    main()
