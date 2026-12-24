"""Aggregate read-only layout statistics for this specific Windows installation."""
import argparse
from collections import Counter, defaultdict
from hashlib import sha1
import json
from pathlib import Path
import struct
from inventory import DEFAULT, GAME, toc


def ensure(ok, what):
    if not ok:
        raise ValueError(what)


def number(data, pos, size=4, order="little"):
    ensure(0 <= pos <= len(data)-size, "short field")
    return int.from_bytes(data[pos:pos+size], order)


def string(data, pos):
    n, = struct.unpack_from("<i", data, pos)
    pos += 4
    end = pos + (n if n >= 0 else -2*n)
    ensure(end <= len(data), "short string")
    return data[pos:end].decode("utf-16le" if n < 0 else "utf-8").rstrip("\0"), end


def directory(data, entries):
    _, pos = string(data, 0)
    dirs = number(data, pos)
    pos += 4+dirs*16
    files = number(data, pos)
    pos += 4
    ids = [number(data, pos+12*i) for i in range(files)]
    refs = [number(data, pos+12*i+8) for i in range(files)]
    pos += 12*files
    count = number(data, pos)
    pos += 4
    names = []
    for _ in range(count):
        name, pos = string(data, pos)
        names.append(name)
    ensure(all(i < count for i in ids), "name index")
    ensure(all(i < len(entries) for i in refs), "directory reference")
    groups = defaultdict(list)
    for name_id, entry in zip(ids, refs):
        ext = Path(names[name_id]).suffix.lower()
        kind, length = entries[entry]
        ensure({".uasset":1, ".umap":1, ".ubulk":2, ".ushaderbytecode":8}.get(ext) == kind,
               "unrecognized directory mapping")
        groups[ext].append(length)
    return {ext:stats(items) for ext,items in groups.items()}


def stats(lst):
    values = sorted(lst)
    return dict(count=len(values), total=sum(values), p50=values[(len(values)-1)//2],
                p95=values[(95*len(values)-1)//100], peak=values[-1])


TYPES = {1:"exports", 2:"bulk", 3:"optional_bulk", 4:"mapped_bulk",
         5:"script_objects", 6:"container_header", 7:"external",
         8:"shader_library", 9:"shader_code"}


def profile_toc(data, file_bytes):
    h = toc(data)
    ensure(h.get("layout") is None and h["partitions"] == 1 and h["flags"] in (0, 9)
           and h["block_entry_bytes"] == 12, "unsupported UTOC variant")
    n, blocks = h["entries"], h["blocks"]
    start = 144+22*n+4*(number(data, 84)+number(data, 96))
    codecs = start+blocks*12
    directory_start = codecs+h["methods"]*h["method_name_bytes"]
    end = directory_start+h["index_bytes"]
    ensure(n and blocks and end <= len(data), "short toc")
    names = ["none"]
    for i in range(h["methods"]):
        pos = codecs+i*h["method_name_bytes"]
        names.append(data[pos:pos+h["method_name_bytes"]].rstrip(b"\0").decode("ascii"))
    counts, stored, logical = Counter(), Counter(), Counter()
    physical_end = 0
    sizes = []
    for pos in range(start, codecs, 12):
        at, packed, raw, codec = (number(data, pos+delta, width) for delta,width in
                                   ((0,5),(5,3),(8,3),(11,1)))
        ensure(physical_end <= at and at+packed <= file_bytes, "physical block range")
        ensure(codec < len(names) and packed and 0 < raw <= h["block_bytes"], "block metadata")
        ensure(codec or packed == raw, "uncompressed length")
        physical_end = at+packed
        counts[names[codec]] += 1
        stored[names[codec]] += packed
        logical[names[codec]] += raw
        sizes.append(packed)
    chunks = defaultdict(list)
    entries = []
    for i in range(n):
        kind = data[144+i*12+11]
        pos = 144+n*12+i*10
        start_byte = number(data, pos, 5, "big")
        length = number(data, pos+5, 5, "big")
        ensure(start_byte+length <= blocks*h["block_bytes"], "logical chunk range")
        entries.append((kind,length))
        chunks[TYPES.get(kind, f"type_{kind}")].append(length)
    return dict(by_method_blocks=counts, stored_bytes=stored, raw_bytes=logical,
                file_bytes=file_bytes, padding_bytes=file_bytes-sum(stored.values()),
                packed_block_bytes=stats(sizes), chunk_bytes={k:stats(v) for k,v in chunks.items()},
                directory_bytes=directory(data[directory_start:end],entries) if h["index_bytes"] else {})


def profile_pak(path):
    size = path.stat().st_size
    with path.open("rb") as stream:
        stream.seek(-205, 2)
        footer = stream.read()
        magic, version, offset, length = struct.unpack_from("<IIQQ", footer, 1)
        ensure(footer[0] == 0 and magic == 0x5a6f12e1 and version == 12, "unsupported PAK")
        def index(at, n, digest):
            ensure(0 < n <= 16*1024*1024 and at+n <= size-205, "index range")
            stream.seek(at)
            data = stream.read(n)
            ensure(sha1(data).digest() == digest, "index checksum")
            return data
        root = index(offset, length, footer[25:45])
        _, pos = string(root, 0)
        files = number(root, pos)
        pos += 12
        for section in ("path_hash", "directory"):
            ensure(number(root, pos) == 1, "missing "+section)
            at, n = struct.unpack_from("<QQ", root, pos+4)
            buf = index(at, n, root[pos+20:pos+40])
            pos += 40
        dirs = number(buf, 0)
        pos = 4
        ext = Counter()
        for _ in range(dirs):
            _, pos = string(buf, pos)
            count = number(buf, pos)
            pos += 4
            for _ in range(count):
                name, pos = string(buf, pos)
                pos += 4
                ext[Path(name).suffix.lower() or "<none>"] += 1
        ensure(pos == len(buf) and sum(ext.values()) == files, "directory count")
        return dict(version=version, entries=files, file_bytes=size,
                    primary_index_bytes=length, directory_extensions=ext,
                    declared_codecs=[footer[p:p+32].rstrip(b"\0").decode("ascii")
                                     for p in range(45,205,32) if footer[p]])


def profile(root):
    paks = root / GAME / "Content" / "Paks"
    report = {}
    for path in sorted(paks.glob("*.utoc")):
        ensure(path.stat().st_size < 32*1024*1024, "oversize toc")
        report[path.name] = profile_toc(path.read_bytes(), path.with_suffix(".ucas").stat().st_size)
    for path in sorted(paks.glob("*.pak")):
        report[path.name] = profile_pak(path)
    ensure(report, "missing containers")
    return report


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=DEFAULT)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    result = profile(args.root)
    if args.check:
        ref = Path(__file__).resolve().parents[1] / "reference" / "layout.json"
        ensure(json.loads(ref.read_text(encoding="utf-8")) == result, "profile differs")
        print("Layout matches", len(result), "containers")
    else:
        print(json.dumps(result, indent=2, sort_keys=True))
