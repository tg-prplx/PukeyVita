"""Read-only local build fingerprint. No extraction or game launch."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import sys

GAME = "PUKEY_GODDESS_SHOT_TRICK"
DEFAULT = Path(r"C:\Program Files (x86)\Steam\steamapps\common") / GAME
BASELINE = Path(__file__).resolve().parents[1] / "reference" / "installation.json"


def toc(header):
    if len(header) < 144 or header[:16] != b"-==-" * 4:
        raise ValueError("Missing or short IoStore header")
    version = header[16]
    size, entries, blocks, stride, methods, width, block_bytes, index_bytes, parts = \
        struct.unpack_from("<9I", header, 20)
    if version != 8 or size != 144:
        return {"version": version, "header_bytes": size, "layout": "unverified"}
    return dict(version=version, header_bytes=size, entries=entries, blocks=blocks,
                block_entry_bytes=stride, methods=methods, method_name_bytes=width,
                block_bytes=block_bytes, index_bytes=index_bytes, partitions=parts,
                flags=header[80])


def scan(root):
    if not (root / GAME / "Content" / "Paks").is_dir():
        raise ValueError("Expected Steam game installation")
    files = {}
    marker = "++UE5+Release-5.8".encode("utf-16le")
    for path in sorted(root.rglob("*"), key=lambda p: p.as_posix().lower()):
        if not path.is_file() or not path.resolve().is_relative_to(root):
            continue
        before = path.stat()
        sha = hashlib.sha256()
        item = {"bytes": before.st_size}
        shipping = path.name.endswith("-Shipping.exe")
        tail = b""
        with path.open("rb") as stream:
            while chunk := stream.read(1024 * 1024):
                sha.update(chunk)
                if shipping:
                    if marker in tail + chunk:
                        item["observed_marker"] = marker.decode("utf-16le")
                    tail = chunk[-len(marker):]
            if path.suffix.lower() == ".utoc":
                stream.seek(0)
                item["toc"] = toc(stream.read(144))
            if path.name.startswith("game_actions_") and path.suffix == ".vdf":
                stream.seek(0)
                text = stream.read(256 * 1024).decode("utf-8-sig")
                item["sets"] = re.findall(r'^\s*"(\w+Controls)"\s*\{', text, re.M)
                item["buttons"] = re.findall(r'^\s*"(?!title")(\w+)"\s+"#Action_\w+"', text, re.M)
                item["axes"] = re.findall(
                    r'"(\w+)"\s*\{\s*"title"\s+"#Action_\w+"\s*"input_mode"\s+"joystick_move"', text)
        after = path.stat()
        if (before.st_size, before.st_mtime_ns) != (after.st_size, after.st_mtime_ns):
            raise RuntimeError(f"Changed while reading {path}")
        item["sha256"] = sha.hexdigest()
        files[path.relative_to(root).as_posix()] = item
    return {"count": len(files), "bytes": sum(f["bytes"] for f in files.values()), "files": files}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=DEFAULT)
    parser.add_argument("--check", action="store_true", help="compare against tracked snapshot")
    args = parser.parse_args()
    facts = scan(args.root.resolve(strict=True))
    if args.check:
        expected = json.loads(BASELINE.read_text(encoding="utf-8"))
        if expected != facts:
            for name in sorted(expected["files"].keys() | facts["files"].keys()):
                if expected["files"].get(name) != facts["files"].get(name):
                    print("DIFF", name)
            return 1
        print("MATCH", facts["count"], "files,", facts["bytes"], "bytes")
    else:
        print(json.dumps(facts, indent=2, sort_keys=True))
    return 0


if __name__ == "__main__":
    sys.exit(main())
