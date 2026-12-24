"""Static reader of UHT reflection tables in the owner's Win64 Shipping EXE.

Read-only. The EXE is never executed, patched or copied; its SHA-256 must match
reference/installation.json. The output is a schema of native classes, structs
and enums (names, property order, types, offsets) written to build/schema.json.
Layouts below were established empirically on 1.0.1.3088 (UE 5.8), see LOG R017;
re-verified on the supported 1.0.2 (Steam build 27430232): same layout, schema changes
are limited to a test class, three ChobiScript classes and BCS_DifficultyModifiers (R042).
"""
import array
import hashlib
import json
import mmap
import re
import struct
import sys
from pathlib import Path

from inventory import DEFAULT, GAME

ROOT = Path(__file__).resolve().parents[1]
REL = f"{GAME}/Binaries/Win64/{GAME}-Win64-Shipping.exe"

# EPropertyGenFlags in this build (low 6 bits; 0x40 marks TObjectPtr members).
GEN = ["Byte", "Int8", "Int16", "Int", "Int64", "UInt16", "UInt32", "UInt64", "UnsizedInt",
       "UnsizedUInt", "Float", "Double", "Bool", "SoftClass", "WeakObject", "LazyObject",
       "SoftObject", "Class", "Object", "Interface", "Name", "Str", "Array", "Map", "Set",
       "Struct", "Delegate", "InlineMulticastDelegate", "SparseMulticastDelegate", "Text",
       "Enum", "FieldPath", "LargeWorldCoordinatesReal", "Optional", "VValue", "Verse"]
LEA = re.compile(rb"[\x48\x4c]\x8d[\x05\x0d\x15\x1d\x25\x2d\x35\x3d]", re.S)


class Image:
    def __init__(self, path):
        self.file = open(path, "rb")
        self.m = m = mmap.mmap(self.file.fileno(), 0, access=mmap.ACCESS_READ)
        pe = struct.unpack_from("<I", m, 0x3C)[0]
        if m[:2] != b"MZ" or m[pe:pe + 4] != b"PE\0\0" or struct.unpack_from("<H", m, pe + 24)[0] != 0x20B:
            raise ValueError("not a PE32+ image")
        count = struct.unpack_from("<H", m, pe + 6)[0]
        opt = struct.unpack_from("<H", m, pe + 20)[0]
        self.base = struct.unpack_from("<Q", m, pe + 48)[0]
        self.sections = {}
        for i in range(count):
            o = pe + 24 + opt + 40 * i
            name = m[o:o + 8].rstrip(b"\0").decode()
            vsize, va, rsize, raw = struct.unpack_from("<IIII", m, o + 8)
            self.sections[name] = (self.base + va, min(vsize, rsize), raw)

    def section(self, name):
        return self.sections[name]

    def inside(self, va, *names):
        for n in names:
            start, size, _ = self.sections[n]
            if start <= va < start + size:
                return True
        return False

    def off(self, va):
        for start, size, raw in self.sections.values():
            if start <= va < start + size:
                return raw + va - start
        return None

    def q(self, va):
        o = self.off(va)
        return struct.unpack_from("<Q", self.m, o)[0] if o is not None else None

    def u32(self, va):
        return struct.unpack_from("<I", self.m, self.off(va))[0]

    def u16(self, va):
        return struct.unpack_from("<H", self.m, self.off(va))[0]

    def cstr(self, va, limit=256):
        o = self.off(va) if va else None
        if o is None:
            return None
        e = self.m.find(b"\0", o, o + limit)
        if e < 0:
            return None
        raw = self.m[o:e]
        return raw.decode("utf-8") if raw and all(32 <= c < 127 for c in raw) else None

    def wstr(self, va, limit=256):
        o = self.off(va) if va else None
        if o is None:
            return None
        out = []
        while len(out) < limit:
            c = struct.unpack_from("<H", self.m, o)[0]
            if not c:
                return "".join(out) if out else None
            if not 32 <= c < 127:
                return None
            out.append(chr(c))
            o += 2
        return None

    def leas(self, fva, span=160):
        o = self.off(fva)
        code = self.m[o:o + span + 8]
        end = code.find(b"\xcc\xcc")  # MSVC pads between functions with int3
        span = min(span, end) if end > 0 else span
        for mt in LEA.finditer(code, 0, span):
            i = mt.start()
            yield fva + i + 7 + struct.unpack_from("<i", code, i + 3)[0]


def static_class_name(img, fva, cache={}):
    """GetPrivateStaticClass passes TEXT("Name") and TEXT("/Script/Module") by LEA."""
    if fva in cache:
        return cache[fva]
    name = package = None
    if fva and img.inside(fva, ".text"):
        for t in img.leas(fva):
            if not img.inside(t, ".rdata"):
                continue
            s = img.wstr(t, 128)
            if not s:
                continue
            if s.startswith("/Script/"):
                package = package or s
            elif name is None and re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", s):
                name = s
            if name and package:
                break
    cache[fva] = (name, package) if name and package else None
    return cache[fva]


def check_hash(path):
    facts = json.loads((ROOT / "reference" / "installation.json").read_text(encoding="utf-8"))
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while chunk := f.read(1 << 22):
            h.update(chunk)
    if h.hexdigest() != facts["files"][REL]["sha256"]:
        raise SystemExit("EXE does not match the supported 1.0.2 (Steam build 27430232); layouts were not verified for it")


def find_classes(img):
    """FClassParams, 64 bytes from the qword before index k+1: StaticClass, ConfigName, CppClassInfo, Dependencies,
    FunctionLinks, Properties, Interfaces, u32 counts (4/11/11/6 bits), u32 ClassFlags."""
    start, size, raw = img.section(".rdata")
    words = array.array("Q")
    words.frombytes(img.m[raw:raw + size // 8 * 8])
    tlo, tsz, _ = img.section(".text")
    rlo, rhi = start, start + size
    dlo, dsz, _ = img.section(".data")
    found = []
    for k in range(len(words) - 9):
        a = words[k + 1]
        if not (tlo <= a < tlo + tsz):
            continue
        if not (rlo <= words[k + 3] < rhi):
            continue
        c = words[k + 8] & 0xffffffff
        counts = (c & 15, (c >> 4) & 0x7ff, (c >> 15) & 0x7ff, c >> 26)
        ok = words[k + 2] == 0 or rlo <= words[k + 2] < rhi
        for n, p in zip(counts, (words[k + 4], words[k + 5], words[k + 6], words[k + 7])):
            inside = rlo <= p < rhi or dlo <= p < dlo + dsz
            ok = ok and (inside if n else p == 0)
        if not ok:
            continue
        named = static_class_name(img, a)
        if not named:
            continue
        found.append(dict(va=start + 8 * k + 8, static=a, name=named[0], package=named[1],
                          deps=words[k + 4], ndeps=counts[0], nfuncs=counts[1],
                          props=words[k + 6], nprops=counts[2], flags=words[k + 8] >> 32,
                          config=img.cstr(words[k + 2]) if words[k + 2] else None))
    return found


IDENT = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")
ENUMERATOR = re.compile(r"[A-Za-z_][A-Za-z0-9_]*(?:::[A-Za-z_][A-Za-z0-9_]*)*")


def valid_param(img, p):
    """FPropertyParamsBase: Name, RepNotify, u64 PropertyFlags, u8 GenFlags, u32 ObjectFlags,
    Setter, Getter, u16 ArrayDim at +48, then u16 Offset (or bool sizes) and type fields."""
    if not p or img.off(p) is None or not img.inside(p, ".rdata", ".data"):
        return False
    name = img.cstr(img.q(p), 160)
    gen = img.m[img.off(p) + 24] & 0x3f
    return bool(name) and gen < len(GEN) and 1 <= img.u16(p + 48) <= 4096


def param_array(img, va, count):
    if not count:
        return []
    if not img.inside(va, ".rdata", ".data"):
        return None
    out = [img.q(va + 8 * i) for i in range(count)]
    return out if all(valid_param(img, p) for p in out) else None


def find_structs(img):
    """FStructParams, 56 bytes: OuterFunc, SuperFunc, StructOpsFunc, NameUTF8, Properties,
    u16 NumProperties, u16 SizeOf, u16 AlignOf, u16, u32 ObjectFlags, u32 StructFlags."""
    tlo, tsz, _ = img.section(".text")
    found = {}
    for sec in (".rdata", ".data"):
        start, size, raw = img.section(sec)
        words = array.array("Q")
        words.frombytes(img.m[raw:raw + size // 8 * 8])
        for k in range(len(words) - 7):
            if not (tlo <= words[k] < tlo + tsz):
                continue
            if words[k + 1] and not (tlo <= words[k + 1] < tlo + tsz):
                continue
            if words[k + 2] and not (tlo <= words[k + 2] < tlo + tsz):
                continue
            c = words[k + 5]
            n, size_of, align = c & 0xffff, (c >> 16) & 0xffff, (c >> 32) & 0xffff
            if not size_of or align not in (1, 2, 4, 8, 16, 32, 64) or (n == 0) != (words[k + 4] == 0):
                continue
            name = img.cstr(words[k + 3], 160) if img.inside(words[k + 3], ".rdata") else None
            if not name or not IDENT.fullmatch(name):
                continue
            props = param_array(img, words[k + 4], n)
            if props is None:
                continue
            va = start + 8 * k
            found[va] = dict(va=va, name=name, super=words[k + 1], ops=words[k + 2], props=props,
                             size=size_of, align=align, flags=words[k + 6] >> 32)
    return found


def find_enums(img):
    """FEnumParams, 48 bytes: OuterFunc, DisplayNameFunc, NameUTF8, CppTypeUTF8, EnumeratorParams,
    u32 ObjectFlags, u16 NumEnumerators, u8 EnumFlags, u8 CppForm; each FEnumeratorParam is
    {NameUTF8, i64 Value}. Returns unique-by-name records in scan order."""
    tlo, tsz, _ = img.section(".text")
    found = {}
    for sec in (".rdata", ".data"):
        start, size, raw = img.section(sec)
        words = array.array("Q")
        words.frombytes(img.m[raw:raw + size // 8 * 8])
        for k in range(len(words) - 5):
            if not (tlo <= words[k] < tlo + tsz):
                continue
            if words[k + 1] and not (tlo <= words[k + 1] < tlo + tsz):
                continue
            name_va, cpp_va, ep = words[k + 2], words[k + 3], words[k + 4]
            if not (img.inside(name_va, ".rdata") and img.inside(cpp_va, ".rdata")):
                continue
            name = img.cstr(name_va, 160)
            if not name or not IDENT.fullmatch(name) or not img.cstr(cpp_va, 160):
                continue
            n = (words[k + 5] >> 32) & 0xffff
            if not 1 <= n <= 4096:
                continue
            if not img.inside(ep, ".rdata", ".data") or img.off(ep + 16 * n - 1) is None:
                continue
            values = []
            for j in range(n):
                p = ep + 16 * j
                sva = img.q(p)
                if not img.inside(sva, ".rdata", ".data"):
                    values = None
                    break
                s = img.cstr(sva, 256)
                if not s or not ENUMERATOR.fullmatch(s):
                    values = None
                    break
                values.append((s, struct.unpack_from("<q", img.m, img.off(p + 8))[0]))
            if values is not None:
                found.setdefault(name, values)
    return found


def struct_by_func(img, structs, fva, cache={}):
    """Z_Construct_UScriptStruct_* loads its FStructParams with one LEA."""
    if fva in cache:
        return cache[fva]
    hit = None
    if fva and img.inside(fva, ".text"):
        for t in img.leas(fva):
            if t in structs:
                hit = structs[t]
                break
    cache[fva] = hit
    return hit


def first_wide_ident(img, fva):
    if fva and img.inside(fva, ".text"):
        for t in img.leas(fva):
            s = img.wstr(t, 128) if img.inside(t, ".rdata") else None
            if s and IDENT.fullmatch(s):
                return s
    return None


class Schema:
    def __init__(self, img):
        self.img = img
        self.structs = find_structs(img)
        # Compiled-in ClassFlags always carry CLASS_Native (0x80). Text and code mistaken
        # for FClassParams do not (R019: BCS_LanguageSelectWidget had a false first record).
        self.classes = [c for c in find_classes(img)
                        if c["flags"] & 0x80 and param_array(img, c["props"], c["nprops"]) is not None]
        self.unresolved = 0

    def ref(self, fva):
        """Name of the class, struct or enum a type field points to."""
        named = static_class_name(self.img, fva)
        if named:
            return named[0]
        s = struct_by_func(self.img, self.structs, fva)
        if s:
            return s["name"]
        w = first_wide_ident(self.img, fva)
        if w:
            return w
        self.unresolved += 1
        return "?"

    def type_of(self, items):
        """Consume one property from the end of items, as ConstructFProperties does."""
        p = items.pop()
        img = self.img
        gen = GEN[img.m[img.off(p) + 24] & 0x3f]
        if gen in ("Array", "Set", "Optional"):
            return [gen, self.type_of(items)]
        if gen == "Map":
            key = self.type_of(items)
            return [gen, key, self.type_of(items)]
        if gen == "Enum":
            under = self.type_of(items)
            return [gen, self.ref(img.q(p + 56)), under]
        if gen in ("Struct", "Object", "WeakObject", "LazyObject", "SoftObject", "SoftClass", "Interface"):
            return [gen, self.ref(img.q(p + 56))]
        if gen == "Class":
            return [gen, self.ref(img.q(p + 64))]
        if gen == "Byte":
            e = img.q(p + 56)
            return [gen, self.ref(e)] if e else [gen]
        return [gen]

    def properties(self, params):
        items = list(params)
        out = []
        while items:
            p = items[-1]
            name = self.img.cstr(self.img.q(p), 160)
            dim = self.img.u16(p + 48)
            out.append((name, dim, self.type_of(items)))
        out.reverse()
        return out


def flat(t):
    return " ".join(flat(x) if isinstance(x, list) else x for x in t)


def main():
    path = Path(sys.argv[1]) if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else DEFAULT / REL
    check_hash(path)
    img = Image(path)
    schema = Schema(img)
    lines, seen = [], set()
    dup = 0
    for c in schema.classes:
        key = (c["package"], c["name"])
        if key in seen:
            dup += 1
            continue
        seen.add(key)
        deps = [img.q(c["deps"] + 8 * i) for i in range(c["ndeps"])]
        sup = static_class_name(img, deps[0]) if deps else None
        props = schema.properties(param_array(img, c["props"], c["nprops"]))
        lines.append(f"C {c['package']} {c['name']} {sup[0] if sup else '-'} {len(props)}")
        lines += [f"P {n} {d} {flat(t)}" for n, d, t in props]
    snames = set()
    for s in schema.structs.values():
        if s["name"] in snames:
            continue
        snames.add(s["name"])
        sup = struct_by_func(img, schema.structs, s["super"]) if s["super"] else None
        props = schema.properties(s["props"])
        lines.append(f"S {s['name']} {sup['name'] if sup else '-'} {len(props)} {s['size']} {s['flags']:x}")
        lines += [f"P {n} {d} {flat(t)}" for n, d, t in props]
    enums = find_enums(img)
    for name, values in enums.items():
        lines.append(f"E {name} {len(values)}")
        prefix = f"{name}::"
        for vname, value in values:
            lines.append(f"V {vname[len(prefix):] if vname.startswith(prefix) else vname} {value}")
    out = ROOT / "build" / "schema.txt"
    out.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"classes {len(seen)} (duplicate records {dup}), structs {len(snames)} of {len(schema.structs)} records, "
          f"enums {len(enums)}, unresolved type references {schema.unresolved}")
    print("written", out.relative_to(ROOT), out.stat().st_size, "bytes")


if __name__ == "__main__":
    main()
