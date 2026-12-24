"""Prototype reader of unversioned (cooked) properties, driven by build/schema.txt.

Input: package export data and the global ScriptObjects table dumped locally by
build/pc/native_census.exe --dump ... / --dump-global into build/dump (ignored by Git).
The test is structural: every export with a native class must be consumed exactly.
Port to C++ once the formats are settled (DECISIONS 20).
"""
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
# Public exports of every loaded package: package name -> export hash -> export name (R019).
PUBLIC = {}
DUMP = ROOT / "build" / "dump"
TRACE = False


def names_batch(b, pos):
    count, size = struct.unpack_from("<II", b, pos)
    heads = pos + 16 + 8 * count
    text = heads + 2 * count
    out = []
    for i in range(count):
        code = (b[heads + 2 * i] << 8) | b[heads + 2 * i + 1]
        n = code & 0x7fff
        if code & 0x8000:
            out.append(b[text:text + 2 * n].decode("utf-16le"))
            text += 2 * n
        else:
            out.append(b[text:text + n].decode("latin1"))
            text += n
    return out, text


class Globals:
    def __init__(self, path):
        b = path.read_bytes()
        self.names, end = names_batch(b, 0)
        count = struct.unpack_from("<I", b, end)[0]
        self.objects = {}
        for i in range(count):
            r = end + 4 + 32 * i
            name, number, key, outer = struct.unpack_from("<IIQQ", b, r)
            self.objects[key] = (self.names[name & 0x3fffffff], outer)

    def path(self, key):
        parts = []
        while key in self.objects and len(parts) < 12:
            name, outer = self.objects[key]
            parts.append(name)
            key = outer
        return ".".join(reversed(parts))


class Schema:
    def __init__(self, path):
        self.classes, self.structs = {}, {}
        cur = None
        for line in path.read_text(encoding="utf-8").splitlines():
            p = line.split(" ")
            if p[0] == "C":
                cur = self.classes.setdefault(p[2], dict(super=p[3], props=[], package=p[1]))
                cur = cur if not cur["props"] else dict(super=p[3], props=[])
            elif p[0] == "S":
                cur = self.structs.setdefault(p[1], dict(super=p[2], props=[], size=int(p[4])))
                cur = cur if not cur["props"] else dict(super=p[2], props=[])
            elif p[0] == "P":
                cur["props"].append((p[1], int(p[2]), p[3:]))

    def flat(self, table, name):
        """Schema indices follow TFieldIterator: the class's own properties first, then each
        super in turn (measured on OverlaySlot in R017), ArrayDim expanded."""
        chain = []
        while name and name != "-" and name in table:
            chain.append(table[name])
            name = table[name]["super"]
        out = []
        for entry in chain:
            for n, dim, t in entry["props"]:
                out += [(n, t)] * dim
        return out


def parse_type(tokens, i=0):
    """Prefix notation from schema.txt -> nested list, returns (type, next index)."""
    head = tokens[i]
    if head in ("Array", "Set", "Optional"):
        inner, j = parse_type(tokens, i + 1)
        return [head, inner], j
    if head == "Map":
        k, j = parse_type(tokens, i + 1)
        v, j = parse_type(tokens, j)
        return [head, k, v], j
    if head == "Enum":
        u, j = parse_type(tokens, i + 2)
        return [head, tokens[i + 1], u], j
    if head in ("Struct", "Object", "WeakObject", "LazyObject", "SoftObject", "SoftClass",
                "Interface", "Class"):
        return [head, tokens[i + 1]], i + 2
    if head == "Byte" and i + 1 < len(tokens) and tokens[i + 1][0] == "E":
        return [head, tokens[i + 1]], i + 2
    return [head], i + 1


FIXED = {"Int8": 1, "Byte": 1, "Bool": 1, "Int16": 2, "UInt16": 2, "Int": 4, "UInt32": 4,
         "Float": 4, "Int64": 8, "UInt64": 8, "Double": 8, "LargeWorldCoordinatesReal": 8,
         "Object": 4, "Class": 4, "WeakObject": 4, "Interface": 4, "Name": 8, "LazyObject": 16}
# Structs with a native binary serializer in cooked data (size in bytes, -1: special).
BINARY = {"Vector": 24, "Vector2D": 16, "Vector4": 32, "Rotator": 24, "Quat": 32, "Color": 4,
          "LinearColor": 16, "Guid": 16, "IntPoint": 8, "IntVector": 12, "Plane": 32,
          "Matrix": 128, "DateTime": 8, "Timespan": 8, "FrameNumber": 4, "Vector3f": 12,
          "Vector2f": 8, "Vector4f": 16, "Box": 49, "Box2D": 33, "IntVector2": 8,
          "SoftObjectPath": -1, "SoftClassPath": -1, "GameplayTagContainer": -1,
          "PerPlatformFloat": -1, "PerPlatformInt": -1, "PerPlatformBool": -1}


class Reader:
    def __init__(self, data, schema, pkg):
        self.b, self.p, self.schema, self.pkg = data, 0, schema, pkg
        self.log = []

    def take(self, n):
        if self.p + n > len(self.b):
            raise ValueError(f"read past end at {self.p}+{n}")
        v = self.b[self.p:self.p + n]
        self.p += n
        return v

    def i32(self):
        return struct.unpack("<i", self.take(4))[0]

    def fstring(self):
        n = self.i32()
        if n < 0:
            return self.take(-2 * n)[:-2].decode("utf-16le")
        return self.take(n)[:-1].decode("latin1") if n else ""

    def name(self):
        i, num = struct.unpack("<II", self.take(8))
        return self.pkg.name(i) + (f"_{num - 1}" if num else "")

    def text(self):
        flags = self.i32()
        kind = struct.unpack("<b", self.take(1))[0]
        if kind == -1:
            return self.fstring() if self.i32() else ""
        if kind == 0:
            return (self.fstring(), self.fstring(), self.fstring())
        if kind == 11:
            return (self.name(), self.fstring())
        raise ValueError(f"text history {kind}")

    def soft_path(self):
        return (self.name(), self.name(), self.fstring())

    def struct_value(self, sname):
        # A property-less subclass of a binary struct (DeprecateSlateVector2D : Vector2f)
        # serializes as its base.
        s = self.schema.structs.get(sname)
        while s and not s["props"] and s["super"] in self.schema.structs and sname not in BINARY:
            sname = s["super"]
            s = self.schema.structs.get(sname)
        size = BINARY.get(sname)
        if size and size > 0:
            return self.take(size).hex()
        if sname in ("SoftObjectPath", "SoftClassPath"):
            return self.soft_path()
        if sname in ("MovieSceneFloatChannel", "MovieSceneDoubleChannel"):
            # Pre/post extrapolation bytes, bulk arrays (element size, count, raw elements) of
            # key times and values, default value, has-default flag, tick resolution, u32.
            keys = [self.take(2)]
            for _ in range(2):
                size, count = struct.unpack("<ii", self.take(8))
                keys.append(self.take(size * count))
            self.take(4 if sname == "MovieSceneFloatChannel" else 8)
            self.take(4 + 8 + 4)
            return keys
        if sname == "MovieSceneFrameRange":    # TRange<FFrameNumber>: (u8 kind, i32) x 2
            return self.take(10).hex()
        if sname == "GameplayTagContainer":
            return [self.name() for _ in range(self.i32())]
        if sname.startswith("PerPlatform"):
            cooked = self.i32()
            return self.take({"PerPlatformFloat": 4, "PerPlatformInt": 4, "PerPlatformBool": 4}[sname])
        if sname not in self.schema.structs:
            raise ValueError(f"no schema for struct {sname}")
        return self.properties(self.schema.flat(self.schema.structs, sname), sname)

    def value(self, t):
        head = t[0]
        if head == "Struct":
            return self.struct_value(t[1])
        if head in FIXED:
            return self.take(FIXED[head]).hex()
        if head == "Enum":
            return self.value(t[2])
        if head == "Str":
            return self.fstring()
        if head == "Text":
            return self.text()
        if head in ("SoftObject", "SoftClass"):
            return self.soft_path()
        if head in ("Array", "Set"):
            if head == "Set" and self.i32():
                raise ValueError("set removals")
            return [self.value(t[1]) for _ in range(self.i32())]
        if head == "Map":
            if self.i32():
                raise ValueError("map removals")
            return [(self.value(t[1]), self.value(t[2])) for _ in range(self.i32())]
        if head == "Delegate":
            return (self.take(4).hex(), self.name())
        if head in ("InlineMulticastDelegate", "SparseMulticastDelegate"):
            return [(self.take(4).hex(), self.name()) for _ in range(self.i32())]
        if head == "FieldPath":
            path = [self.name() for _ in range(self.i32())]
            return (path, self.take(4).hex())
        raise ValueError(f"type {head}")

    def properties(self, schema, owner):
        frags = []
        start = self.p
        while True:
            v = struct.unpack("<H", self.take(2))[0]
            frags.append((v & 0x7f, bool(v & 0x80), v >> 9))
            if v & 0x100:
                break
        zero_bits = sum(n for _, z, n in frags if z)
        mask = 0
        if zero_bits:
            width = 1 if zero_bits <= 8 else 2 if zero_bits <= 16 else 4 * ((zero_bits + 31) // 32)
            mask = int.from_bytes(self.take(width), "little")
        if TRACE:
            print(f"   header {owner} @{start} frags {frags} mask {mask:b}")
        out, index, bit = {}, 0, 0
        for skip, zeroes, count in frags:
            index += skip
            for _ in range(count):
                if index >= len(schema):
                    raise ValueError(f"{owner}: schema index {index} beyond {len(schema)}")
                name, tokens = schema[index]
                t, _ = parse_type(tokens)
                if TRACE:
                    print(f"    {owner}[{index}] {name} {' '.join(tokens)} @{self.p} zero={zeroes and (mask >> bit) & 1}")
                if zeroes and (mask >> bit) & 1:
                    out[name] = 0
                else:
                    out[name] = self.value(t)
                bit += zeroes
                index += 1
        return out


class Package:
    def __init__(self, path):
        b = self.b = path.read_bytes()
        self.header = struct.unpack_from("<I", b, 4)[0]
        hashes, imports, exports, bundles = struct.unpack_from("<IIII", b, 24)
        self.names, _ = names_batch(b, 60)
        self.hashes = [struct.unpack_from("<Q", b, p)[0] for p in range(hashes, imports, 8)]
        self.self = self.name(struct.unpack_from("<I", b, 8)[0])
        self.imports = [struct.unpack_from("<Q", b, imports + 8 * i)[0] for i in range((exports - imports) // 8)]
        self.exports = []
        for pos in range(exports, bundles, 72):
            off, size, name, num, outer, cls = struct.unpack_from("<QQIIQQ", b, pos)
            flags = struct.unpack_from("<I", b, pos + 64)[0]
            self.exports.append(dict(off=off, size=size, name=self.name(name), cls=cls, outer=outer,
                                     flags=flags, hash=struct.unpack_from("<Q", b, pos + 56)[0]))
        PUBLIC.setdefault(self.self, {}).update({e["hash"]: e["name"] for e in self.exports if e["hash"]})
        listed = struct.unpack_from("<I", b, 48)[0]
        self.imported = names_batch(b, listed)[0] if bundles <= listed < self.header else []

    def name(self, i):
        return self.names[i & 0x3fffffff]


    def data(self, e):
        start = self.header + e["off"]
        return self.b[start:start + e["size"]]

    def resolve(self, index, glob):
        """FPackageIndex from export data -> (kind, name)."""
        if index == 0:
            return ("null", None)
        if index > 0:
            return ("export", self.exports[index - 1]["name"])
        key = self.imports[-index - 1]
        if key >> 62 == 1:
            return ("script", glob.path(key))
        if key >> 62 == 2:
            pkg = (key >> 32) & 0x3fffffff
            name = self.imported[pkg] if pkg < len(self.imported) else "?"
            h = self.hashes[key & 0xffffffff] if (key & 0xffffffff) < len(self.hashes) else None
            if h in PUBLIC.get(name, {}):
                return ("export", PUBLIC[name][h])
            return ("package", name)
        return ("null", None)


# FProperty class names of cooked UStructs -> schema.txt type heads.
KIND = {"MulticastInlineDelegate": "InlineMulticastDelegate",
        "MulticastSparseDelegate": "SparseMulticastDelegate"}


class StructReader(Reader):
    """UStruct part of a cooked UClass/UFunction export, after its unversioned properties
    and the 4-byte GUID flag: SuperStruct, Children, ChildProperties, script."""

    def index(self):
        return self.i32()

    def ref(self, glob):
        kind, name = self.pkg.resolve(self.index(), glob)
        return name.rsplit(".", 1)[-1].rsplit("/", 1)[-1] if name else "-"

    def field(self, glob, depth=0):
        """FProperty record: type FName, Name FName, u32 (1 in all records seen),
        u32 ElementSize, u64 PropertyFlags, u16 RepIndex, FName RepNotify, u8 condition,
        then the type's own references (43 bytes + extras)."""
        kind = self.name()
        name = self.name()
        dim, size = struct.unpack("<II", self.take(8))
        flags = struct.unpack("<Q", self.take(8))[0]
        self.take(2)
        self.name()
        self.take(1)
        head = kind[:-8] if kind.endswith("Property") else kind
        head = KIND.get(head, head)
        if head == "Bool":
            self.take(6)
            t = ["Bool"]
        elif head in ("Array", "Set", "Optional"):
            t = [head, self.field(glob, depth + 1)[2]]
        elif head == "Map":
            t = [head, self.field(glob, depth + 1)[2], self.field(glob, depth + 1)[2]]
        elif head == "Enum":
            enum = self.ref(glob)
            t = ["Enum", enum, self.field(glob, depth + 1)[2]]
        elif head == "Byte":
            enum = self.ref(glob)
            t = ["Byte", enum] if enum != "-" else ["Byte"]
        elif head in ("Class", "SoftClass"):
            cls = self.ref(glob)
            meta = self.ref(glob)
            t = [head, meta]
        elif head in ("Object", "WeakObject", "LazyObject", "SoftObject", "Interface", "Struct",
                      "Delegate", "InlineMulticastDelegate", "SparseMulticastDelegate"):
            t = [head, self.ref(glob)]
        elif head == "FieldPath":
            self.name()
            t = [head]
        elif head in FIXED or head in ("Str", "Text", "Name"):
            t = [head]
        else:
            raise ValueError(f"property kind {kind}")
        return (name, dim, t, flags)

    def ustruct(self, glob):
        out = dict(super=self.pkg.resolve(self.index(), glob))
        out["children"] = [self.index() for _ in range(self.i32())]
        out["props"] = [self.field(glob) for _ in range(self.i32())]
        logical, stored = struct.unpack("<II", self.take(8))
        out["script"] = self.take(stored)
        return out

    def uclass(self, glob):
        out = self.ustruct(glob)
        out["funcs"] = [(self.name(), self.index()) for _ in range(self.i32())]
        out["flags"] = self.i32() & 0xffffffff
        out["within"] = self.index()
        out["config"] = self.name()
        out["interfaces"] = [(self.index(), self.i32(), self.i32()) for _ in range(self.i32())]
        return out


def ancestors(schema, cname):
    out = []
    while cname and cname != "-" and cname in schema.classes and len(out) < 64:
        out.append(cname)
        cname = schema.classes[cname]["super"]
    return out


def native_tail(r, schema, cname, cdo=False):
    """Bytes after the unversioned properties, measured in R018. Returns True if the
    object was consumed exactly. Unknown layouts return False and leave r.p unchanged."""
    start = r.p
    chain = ancestors(schema, cname)
    try:
        if r.take(4) != b"\0\0\0\0":           # UObject: no lazy-pointer GUID
            raise ValueError
        if cdo:                                 # class default objects end here
            pass
        elif cname == "World":
            r.level = r.i32()                   # PersistentLevel, then two empty lists
            if r.i32() or r.i32():
                raise ValueError
        elif cname == "Level":
            r.actors = [r.i32() for _ in range(r.i32())]
            r.url = [r.fstring() for _ in range(4)]          # FURL protocol, host, map, portal
            r.url += [[r.fstring() for _ in range(r.i32())], r.i32(), r.i32()]  # options, port, valid
            r.model = r.i32()
            r.components = [r.i32() for _ in range(r.i32())]
            r.script_actor = r.i32()
            r.level_rest = len(r.b) - r.p      # precomputed visibility and navigation data
            if any(r.b[r.p:]):
                raise ValueError
            r.p = len(r.b)
        elif "ActorComponent" in chain:
            n = r.i32()                         # list of (import, FName, 16 zero bytes)
            for _ in range(n):
                r.take(28)
            if "StaticMeshComponent" in chain:
                if r.i32():                     # LODData count; only empty data seen
                    raise ValueError
                r.take(8)
        elif "Actor" in chain:
            if r.i32() != 1:                    # always 1: label, GUID, 16 zero bytes
                raise ValueError
            r.fstring()
            r.take(32)
        return r.p == len(r.b)
    except (ValueError, struct.error):
        r.p = start
        return False


def flat_type(t):
    out = []
    for x in t:
        out += flat_type(x) if isinstance(x, list) else [x]
    return out


def bp_schema(schema, glob, pkg, leaf, cache):
    """Parse every *GeneratedClass export of the package and register its properties as a
    class in the schema under its export name."""
    for i, e in enumerate(pkg.exports):
        if e["cls"] >> 62 != 1 or not glob.path(e["cls"]).endswith("GeneratedClass"):
            continue
        cname = glob.path(e["cls"]).rsplit(".", 1)[-1]
        r = StructReader(pkg.data(e), schema, pkg)
        try:
            own = r.properties(schema.flat(schema.classes, cname), cname)
            if r.take(4) != b"\0\0\0\0":
                raise ValueError("GUID flag")
            c = r.uclass(glob)
            c["tail"] = r.b[r.p:]
            c["at"] = r.p
            sup = c["super"][1].rsplit(".", 1)[-1].rsplit("/", 1)[-1] if c["super"][1] else "-"
            schema.classes[e["name"]] = dict(super=sup, package=leaf,
                                             props=[(n, d, flat_type(t)) for n, d, t, _ in c["props"]])
            cache[(leaf, e["name"])] = c
        except (ValueError, IndexError, KeyError, struct.error) as x:
            cache[(leaf, e["name"])] = dict(error=f"{x} at {r.p}/{e['size']}")


def main():
    schema = Schema(ROOT / "build" / "schema.txt")
    glob = Globals(DUMP / "ScriptObjects.bin")
    total = good = 0
    classes = {}
    leaves = sys.argv[1:] or ["Boot", "WB_Boot", "BP_GameMode_Boot", "WB_Title"]
    packages = {leaf: Package(DUMP / f"{leaf}.bin") for leaf in leaves}
    for leaf, pkg in packages.items():
        bp_schema(schema, glob, pkg, leaf, classes)
    for (leaf, name), c in classes.items():
        if "error" in c:
            print(f"class {leaf}.{name}: error {c['error']}")
        else:
            print(f"class {leaf}.{name}: super {c['super']}, {len(c['props'])} properties, "
                  f"{len(c['children'])} children, {len(c['funcs'])} functions, flags {c['flags']:x}, "
                  f"tail {len(c['tail'])} bytes at {c['at']}: {c['tail'][:48].hex(' ')}")
    for leaf, pkg in packages.items():
        for e in pkg.exports:
            kind = e["cls"] >> 62
            if kind == 1:
                cpath = glob.path(e["cls"])
                cname = cpath.rsplit(".", 1)[-1]
                if cpath.endswith("GeneratedClass") or cname == "Function":
                    continue  # UStruct exports, parsed above
            elif kind == 0:
                cname = pkg.exports[e["cls"]]["name"]
            elif kind == 2:
                cname = (pkg.resolve(-1 - pkg.imports.index(e["cls"]), glob)[1] or "-").rsplit("/", 1)[-1]
            else:
                continue
            if cname not in schema.classes:
                print(f"{leaf}.{e['name']}: no schema for {cname}")
                continue
            total += 1
            r = Reader(pkg.data(e), schema, pkg)
            try:
                props = r.properties(schema.flat(schema.classes, cname), cname)
                status = f"{r.p}/{e['size']}"
                tail = r.b[r.p:r.p + 8].hex()
                exact = native_tail(r, schema, cname, bool(e["flags"] & 0x10))
                good += exact
                status = "exact" if exact else status
            except (ValueError, IndexError, KeyError, struct.error) as x:
                props, status, tail = {}, f"error {x} at {r.p}/{e['size']}", ""
            print(f"{leaf}.{e['name']} [{cname}] {status} {tail} {list(props)[:6]}")
    bad = sum(1 for c in classes.values() if "error" in c)
    print(f"blueprint classes parsed {len(classes) - bad} of {len(classes)}")
    print(f"exports consumed exactly (properties + native tail): {good} of {total}")


if __name__ == "__main__":
    main()
