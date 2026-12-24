"""Count valid, contiguous MP4 metadata boxes without reading samples into a decoder."""
import argparse
from collections import Counter
import json
from pathlib import Path
import struct
from inventory import DEFAULT, GAME


def be(data, offset):
    return struct.unpack_from(">I", data, offset)[0]


def children(data):
    pos = 0
    while pos < len(data):
        size = be(data, pos)
        if size < 8 or pos+size > len(data):
            raise ValueError("invalid box")
        yield bytes(data[pos+4:pos+8]), memoryview(data)[pos+8:pos+size]
        pos += size


def get(data, kind):
    return next(d for k,d in children(data) if k == kind)


def metadata(data):
    out = []
    for kind, track in children(data):
        if kind != b"trak":
            continue
        media = get(track, b"mdia")
        handler = bytes(get(media, b"hdlr")[8:12])
        if handler not in (b"vide", b"soun"):
            continue
        table = get(get(media, b"minf"), b"stbl")
        entry = get(table, b"stsd")
        codec, desc = next(children(entry[8:]))
        fmt = codec.decode("ascii")
        stsz = get(table, b"stsz")
        fixed, frames = struct.unpack_from(">II", stsz, 4)
        if fixed:
            track_bytes = fixed*frames
            peak = fixed
        else:
            if len(stsz) != 12+frames*4:
                raise ValueError("invalid sample table")
            sizes = [item[0] for item in struct.iter_unpack(">I", stsz[12:])]
            track_bytes, peak = sum(sizes), max(sizes, default=0)
        if handler == b"vide":
            w,h = struct.unpack_from(">HH", desc, 24)
            mdhd = get(media, b"mdhd")
            if mdhd[0] == 0:
                scale, duration = struct.unpack_from(">II", mdhd, 12)
            else:
                scale, duration = struct.unpack_from(">IQ", mdhd, 20)
            if not (w and h and scale and duration and frames):
                raise ValueError("invalid video description")
            fmt += f" {w}x{h} {frames*scale/duration:.2f} fps"
        out.append((handler.decode("ascii"),fmt,track_bytes,peak))
    if not any(k == "vide" for k,*_ in out):
        raise ValueError("missing video")
    return out


def scan(path):
    size = path.stat().st_size
    formats = {"vide":Counter(), "soun":Counter()}
    total, peaks = Counter(), Counter()
    good = bad = 0
    with path.open("rb") as file, path.open("rb") as boxes:
        tail = b""
        while block := file.read(1024*1024):
            chunk = tail+block
            start = file.tell()-len(chunk)
            pos = chunk.find(b"moov")
            while pos >= 0:
                at = start+pos-4
                try:
                    if at < 0:
                        raise ValueError("bad offset")
                    boxes.seek(at)
                    length = be(boxes.read(4), 0)
                    if not 8 <= length <= min(8*1024*1024, size-at):
                        raise ValueError("invalid size")
                    boxes.seek(at+8)
                    records = metadata(boxes.read(length-8))
                except (StopIteration, ValueError, struct.error, IndexError):
                    bad += 1
                else:
                    good += 1
                    for typ, description, track_bytes, peak in records:
                        total[typ] += track_bytes
                        peaks[typ] = max(peaks[typ],peak)
                        formats[typ][description] += 1
                pos = chunk.find(b"moov", pos+4)
            tail = chunk[-3:]
    return dict(valid_moov=good, rejected=bad, tracks=formats, sample_bytes=total, peak_sample_bytes=peaks)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=DEFAULT)
    args = parser.parse_args()
    paks = args.root / GAME / "Content" / "Paks"
    print(json.dumps({p.name:scan(p) for p in paks.glob("*.pak")},sort_keys=True,indent=2))
