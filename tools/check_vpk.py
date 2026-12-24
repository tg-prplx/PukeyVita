"""Sanity check a local diagnostic package. Does not emulate the console."""
from pathlib import Path
import hashlib
import struct
import sys
import zipfile


def require(ok, message):
    if not ok:
        raise ValueError(message)


def verify(path):
    with zipfile.ZipFile(path) as z:
        require(z.testzip() is None, "CRC")
        require(z.read("eboot.bin")[:4] == b"SCE\0", "SELF signature")
        live = "sce_sys/livearea/contents/"
        expected = {"eboot.bin", "sce_sys/param.sfo", "sce_sys/icon0.png", live+"bg.png",
                    live+"startup.png", live+"template.xml"}
        require(set(z.namelist()) == expected and len(z.namelist()) == 6, "unexpected package files")
        require(b"<livearea " in z.read(live+"template.xml"), "LiveArea XML")
        for name, size in (("sce_sys/icon0.png", (128, 128)), (live+"bg.png", (840, 500)),
                           (live+"startup.png", (280, 158))):
            header = z.read(name)
            require(struct.unpack_from(">IIBB", header, 16) == (*size, 8, 3), name)
        sfo = z.read("sce_sys/param.sfo")
        magic, _, keys, values, n = struct.unpack_from("<4s4I", sfo)
        require(magic == b"\0PSF" and n <= 256, "SFO header")
        fields = {}
        for i in range(n):
            key, _, length, _, offset = struct.unpack_from("<HHIII", sfo, 20+i*16)
            name = sfo[keys+key:].split(b"\0", 1)[0].decode("ascii")
            fields[name] = sfo[values+offset:values+offset+length].rstrip(b"\0")
        require(fields["TITLE_ID"] == b"PKVT00001", "title id")
        require(fields["APP_VER"] == b"00.40", "version")
        print("Verified", fields["TITLE"], path.stat().st_size, "bytes")
        print("SHA256", hashlib.sha256(path.read_bytes()).hexdigest())


if __name__ == "__main__":
    verify(Path(sys.argv[1]))
