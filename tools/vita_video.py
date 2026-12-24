"""Re-encodes the movies of the user's own copy of the game for PS Vita (R037, DECISIONS 93).

The game keeps 85 H.264 movies in its Pak (PUKEY_GODDESS_SHOT_TRICK-Windows.pak, stored, not
compressed); 66 of them are 2560x1440 Main@5.0, beyond the hardware decoder of the Vita. This tool
reads them from the Pak (read only), runs the user's ffmpeg and writes H.264 Main@3.1 no wider than
960 (16:9 -> 960x540) with AAC-LC 48 kHz stereo into an output folder that mirrors the Pak paths below
Content/, for ux0:data/PukeyVita/video/ on the console. Nothing is downloaded and the output is not
part of the repository (game data).

usage: python tools/vita_video.py <Paks folder> <output folder> [--ffmpeg PATH] [--jobs N]
                                  [--only NAME] [--force]
"""
import argparse
import concurrent.futures
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

PAK_NAME = "PUKEY_GODDESS_SHOT_TRICK-Windows.pak"
PREFIX = "PUKEY_GODDESS_SHOT_TRICK/Content/"
SETTINGS = "h264 main 3.1, width<=960, crf 20, gop 24, aac 128k 48k stereo, faststart"


class Cursor:
    def __init__(self, data, pos=0):
        self.d, self.p, self.ok = data, pos, True

    def take(self, n):
        if not self.ok or n < 0 or self.p + n > len(self.d):
            self.ok = False
            return b""
        r = self.d[self.p:self.p + n]
        self.p += n
        return r

    def u32(self):
        r = self.take(4)
        return struct.unpack("<I", r)[0] if r else 0

    def u64(self):
        r = self.take(8)
        return struct.unpack("<Q", r)[0] if r else 0

    def fstring(self, terminated=True):
        n = struct.unpack("<i", self.take(4))[0] if self.ok else 0
        if n < 0:
            s = self.take(-n * 2).decode("utf-16le", "replace")
        elif n == 0:
            return ""
        else:
            s = self.take(n).decode("utf-8", "replace")
        return s[:-1] if terminated and s.endswith("\0") else s


class Pak:
    """Unreal Pak v12 with the full directory index (same layout as src/core/pak.cpp)."""

    def __init__(self, path):
        self.file = open(path, "rb")
        size = self.file.seek(0, 2)
        self.file.seek(size - 205)
        footer = self.file.read(205)
        if footer[0] != 0 or struct.unpack_from("<I", footer, 1)[0] != 0x5a6f12e1 or struct.unpack_from("<I", footer, 5)[0] != 12:
            raise ValueError("not an Unreal pak v12: %s" % path)
        at, length = struct.unpack_from("<QQ", footer, 9)
        self.file.seek(at)
        c = Cursor(self.file.read(length))
        if c.fstring() != "../../../":
            raise ValueError("unexpected mount point")
        count = c.u32()
        c.u64()
        if c.u32():
            c.take(8 + 8 + 20)
        if c.u32() != 1:
            raise ValueError("no full directory index")
        dir_at, dir_bytes = c.u64(), c.u64()
        c.take(20)
        self.encoded = c.take(c.u32())
        self.file.seek(dir_at)
        d = Cursor(self.file.read(dir_bytes))
        self.entries = {}
        for _ in range(d.u32()):
            folder = d.fstring(True)
            for _ in range(d.u32()):
                name = d.fstring(False)
                self.entries[name if folder == "/" else folder + name] = d.u32()
        if not c.ok or not d.ok or len(self.entries) != count:
            raise ValueError("bad pak index")

    def locate(self, path):
        c = Cursor(self.encoded, self.entries[path])
        v = c.u32()
        if (v & 0x3f) == 0x3f:
            c.u32()
        offset = c.u32() if (v >> 31) else c.u64()
        size = c.u32() if ((v >> 30) & 1) else c.u64()
        method, encrypted = (v >> 23) & 0x3f, (v >> 22) & 1
        if method or encrypted:
            raise ValueError("compressed or encrypted entry: %s" % path)
        return offset + 8 + 8 + 8 + 4 + 20 + 1 + 4, size   # FPakEntry header in front of the data

    def copy(self, path, dest):
        offset, size = self.locate(path)
        with open(dest, "wb") as out:
            self.file.seek(offset)
            left = size
            while left:
                chunk = self.file.read(min(1 << 20, left))
                if not chunk:
                    raise IOError("short read: %s" % path)
                out.write(chunk)
                left -= len(chunk)
        return size


def encode(ffmpeg, src, dst):
    tmp = dst.with_suffix(".part.mp4")
    cmd = [ffmpeg, "-hide_banner", "-v", "error", "-y", "-i", str(src),
           "-map", "0:v:0", "-map", "0:a:0?",
           "-vf", "scale='min(960,iw)':-2:flags=lanczos,format=yuv420p",
           "-c:v", "libx264", "-profile:v", "main", "-level:v", "3.1", "-preset", "slow", "-crf", "20",
           "-g", "24", "-bf", "2", "-refs", "3",
           "-c:a", "aac", "-b:a", "128k", "-ar", "48000", "-ac", "2",
           "-movflags", "+faststart", str(tmp)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0 or not tmp.exists():
        raise RuntimeError(r.stderr.strip() or "ffmpeg exit %d" % r.returncode)
    os.replace(tmp, dst)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("paks")
    ap.add_argument("out")
    ap.add_argument("--ffmpeg", default=shutil.which("ffmpeg") or "ffmpeg")
    ap.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 2))
    ap.add_argument("--only", default="", help="only movies whose path contains this text")
    ap.add_argument("--force", action="store_true", help="re-encode existing outputs")
    a = ap.parse_args()
    pak = Pak(Path(a.paks) / PAK_NAME)
    movies = sorted(p for p in pak.entries if p.lower().endswith(".mp4") and a.only in p)
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="pv_video_", dir=out))
    print("%d movies -> %s (%s), %d jobs" % (len(movies), out, SETTINGS, a.jobs), flush=True)
    todo = []
    for i, p in enumerate(movies):
        rel = p[len(PREFIX):] if p.startswith(PREFIX) else p
        dst = out / rel
        if dst.exists() and not a.force:
            continue
        dst.parent.mkdir(parents=True, exist_ok=True)
        src = work / ("%03d.mp4" % i)
        todo.append((p, rel, src, dst))

    failed = 0
    # Extraction is sequential (one Pak handle), encoding runs in parallel.
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        running = {}
        for p, rel, src, dst in todo:
            in_size = pak.copy(p, src)
            running[pool.submit(encode, a.ffmpeg, src, dst)] = (rel, src, dst, in_size, time.time())
            while len(running) >= a.jobs * 2:
                done, _ = concurrent.futures.wait(running, return_when=concurrent.futures.FIRST_COMPLETED)
                for f in done:
                    failed += report(f, running.pop(f))
        for f in concurrent.futures.as_completed(list(running)):
            failed += report(f, running.pop(f))
    shutil.rmtree(work, ignore_errors=True)
    lines = []
    for p in movies:
        rel = p[len(PREFIX):] if p.startswith(PREFIX) else p
        dst = out / rel
        if dst.exists():
            lines.append("%s\t%d" % (rel, dst.stat().st_size))
    (out / "manifest.txt").write_text("# PukeyVita movies for PS Vita: %s\n%s\n" % (SETTINGS, "\n".join(lines)), encoding="utf-8")
    total = sum(int(l.split("\t")[1]) for l in lines)
    print("done: %d/%d present, %d failed, %.1f MiB" % (len(lines), len(movies), failed, total / 1048576), flush=True)
    return 1 if failed or len(lines) != len(movies) else 0


def report(future, info):
    rel, src, dst, in_size, start = info
    try:
        src.unlink(missing_ok=True)
    except OSError:
        pass
    try:
        future.result()
        print("ok %8.1f KiB -> %8.1f KiB %5.1f s  %s" % (in_size / 1024, dst.stat().st_size / 1024, time.time() - start, rel), flush=True)
        return 0
    except Exception as e:  # noqa: BLE001
        print("FAILED %s: %s" % (rel, e), flush=True)
        return 1


if __name__ == "__main__":
    sys.exit(main())
