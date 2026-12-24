"""Re-encodes the sounds of the user's own copy of the game for PS Vita (R038, DECISIONS 99).

Step 1: build/pc/export_audio.exe writes every SoundWave (Bink Audio, UE "UEBA" stream) as a .ueba
file with manifest.tsv (read only from the Paks folder). Step 2 (this tool): the user's ffmpeg decodes
each stream (binka demuxer, Bink Audio 2), the sample count is checked against the asset's
TotalSamples, and the sound is encoded at 48 kHz:
  BGM, Voice -> AAC-LC in ADTS (.aac; decoded by the Vita's hardware, sceAudiodec)
  SE, ME, other -> IMA ADPCM in WAV (.wav; trivial to decode, no latency, mixable)
The output mirrors the asset paths below Content/ (Bacchus/Audio/...), for ux0:data/PukeyVita/audio/,
with manifest.tsv: path, file, channels, samples (at 48 kHz) and the AAC encoder delay. Game data:
not part of the repository.

usage: python tools/vita_audio.py <ueba folder> <output folder> [--ffmpeg PATH] [--jobs N] [--only TEXT] [--force]
"""
import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

AAC_DELAY = 1024   # priming samples of ffmpeg's native AAC encoder (written to the manifest)


def kind(path):
    top = path.split("/")[2] if path.startswith("Bacchus/Audio/") else ""
    return "aac" if top in ("BGM", "Voice") else "adpcm"


def run(cmd):
    r = subprocess.run(cmd, capture_output=True)
    if r.returncode != 0:
        raise RuntimeError(r.stderr.decode("utf-8", "replace").strip()[-400:] or "exit %d" % r.returncode)
    return r


def convert(ffmpeg, src, dst, channels, rate, samples, work):
    pcm = Path(work) / (dst.name + ".s16")
    # Decode the Bink Audio stream to 16-bit PCM at the source rate; errors are fatal.
    run([ffmpeg, "-hide_banner", "-v", "error", "-xerror", "-y", "-f", "binka", "-i", str(src),
         "-f", "s16le", "-c:a", "pcm_s16le", str(pcm)])
    got = pcm.stat().st_size // (2 * channels)
    if got != samples:
        raise RuntimeError("decoded %d samples, the asset has %d" % (got, samples))
    out48 = samples if rate == 48000 else (samples * 48000 + rate // 2) // rate
    tmp = dst.with_name(dst.name + ".part" + dst.suffix)
    if kind_of(dst) == "aac":
        bitrate = (80 if channels == 2 else 64) * 1000 if "/Voice/" in str(dst).replace("\\", "/") else 80000 * channels
        run([ffmpeg, "-hide_banner", "-v", "error", "-y", "-f", "s16le", "-ar", str(rate), "-ac", str(channels), "-i", str(pcm), "-ar", "48000",
             "-c:a", "aac", "-b:a", str(bitrate), "-f", "adts", str(tmp)])
    else:
        run([ffmpeg, "-hide_banner", "-v", "error", "-y", "-f", "s16le", "-ar", str(rate), "-ac", str(channels), "-i", str(pcm), "-ar", "48000",
             "-c:a", "adpcm_ima_wav", str(tmp)])
    os.replace(tmp, dst)
    pcm.unlink()
    return out48


def kind_of(dst):
    return "aac" if dst.suffix == ".aac" else "adpcm"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("ueba")
    ap.add_argument("out")
    ap.add_argument("--ffmpeg", default=shutil.which("ffmpeg") or "ffmpeg")
    ap.add_argument("--jobs", type=int, default=max(1, os.cpu_count() or 2))
    ap.add_argument("--only", default="")
    ap.add_argument("--force", action="store_true")
    a = ap.parse_args()
    src_root, out = Path(a.ueba), Path(a.out)
    rows = []
    with open(src_root / "manifest.tsv", encoding="utf-8") as f:
        next(f)
        for line in f:
            path, ch, rate, samples, _ = line.rstrip("\n").split("\t")
            if a.only in path:
                rows.append((path, int(ch), int(rate), int(samples)))
    out.mkdir(parents=True, exist_ok=True)
    work = tempfile.mkdtemp(prefix="pv_audio_", dir=out)
    print("%d sounds -> %s, %d jobs" % (len(rows), out, a.jobs), flush=True)
    results, failed = {}, 0

    def job(row):
        path, ch, rate, samples = row
        dst = out / (path + (".aac" if kind(path) == "aac" else ".wav"))
        dst.parent.mkdir(parents=True, exist_ok=True)
        if dst.exists() and not a.force:
            return row, dst, (samples if rate == 48000 else (samples * 48000 + rate // 2) // rate)
        return row, dst, convert(a.ffmpeg, src_root / (path + ".ueba"), dst, ch, rate, samples, work)

    with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        for fut in concurrent.futures.as_completed([pool.submit(job, r) for r in rows]):
            try:
                row, dst, n48 = fut.result()
                results[row[0]] = (dst, row[1], n48)
            except Exception as e:  # noqa: BLE001
                failed += 1
                print("FAILED: %s" % e, flush=True)
    shutil.rmtree(work, ignore_errors=True)
    lines, total = [], 0
    for path, ch, rate, samples in rows:
        if path in results:
            dst, ch, n48 = results[path]
            size = dst.stat().st_size
            total += size
            lines.append("%s\t%s\t%d\t%d\t%d" % (path, dst.relative_to(out).as_posix(), ch, n48, AAC_DELAY if dst.suffix == ".aac" else 0))
    (out / "manifest.tsv").write_text("path\tfile\tchannels\tsamples48k\tencoder_delay\n" + "\n".join(lines) + "\n", encoding="utf-8")
    print("done: %d/%d, %d failed, %.1f MiB" % (len(lines), len(rows), failed, total / 1048576), flush=True)
    return 1 if failed or len(lines) != len(rows) else 0


if __name__ == "__main__":
    sys.exit(main())
