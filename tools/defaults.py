"""Default values that the native constructors of the game's classes write to reflected fields.

Read only: disassembles the owner's Win64 EXE (tools/x64.py) and writes src/core/native_defaults.inc,
a table "class, field, value" of plain numbers. Cooked assets omit a field that equals its default,
so the engine needs these numbers to tell "omitted" from zero (R083).

    python tools/defaults.py [--print Class ...]
"""
import re
import struct
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import reflect
import x64
from inventory import DEFAULT

ROOT = Path(__file__).resolve().parent.parent
PREFIX = ("BCS_", "CBS_")
VOLATILE = {"rax", "rcx", "rdx", "r8", "r9", "r10", "r11"} | {f"xmm{i}" for i in range(6)}
WIDE = {"eax": "rax", "ax": "rax", "al": "rax", "ecx": "rcx", "cx": "rcx", "cl": "rcx", "edx": "rdx", "dx": "rdx",
        "dl": "rdx", "ebx": "rbx", "bx": "rbx", "bl": "rbx", "esi": "rsi", "si": "rsi", "sil": "rsi", "edi": "rdi",
        "di": "rdi", "dil": "rdi", "ebp": "rbp", "bp": "rbp", "bpl": "rbp"}
SIZES = {"byte": 1, "word": 2, "dword": 4, "qword": 8, "xmmword": 16}
MEM = re.compile(r"(byte|word|dword|qword|xmmword) ptr \[(r\w+)(?:\+([0-9A-F]+)h?)?\]$")


def reg(r):
    return WIDE.get(r, re.sub(r"^(r\d+)[dwb]$", r"\1", r))


def number(t):
    if re.fullmatch(r"[0-9A-F]+h", t):
        return int(t[:-1], 16)
    return int(t) if re.fullmatch(r"\d+", t) else None


BUILTIN = {"Vector2D": {0: ("X", "Double"), 8: ("Y", "Double")},
           "Vector": {0: ("X", "Double"), 8: ("Y", "Double"), 16: ("Z", "Double")},
           "Rotator": {0: ("Pitch", "Double"), 8: ("Yaw", "Double"), 16: ("Roll", "Double")},
           "LinearColor": {0: ("R", "Float"), 4: ("G", "Float"), 8: ("B", "Float"), 12: ("A", "Float")},
           "IntPoint": {0: ("X", "Int"), 4: ("Y", "Int")}}


class Constructors:
    def __init__(self, path):
        self.path = path
        self.img = x64.Code(path)
        self.schema = reflect.Schema(self.img)
        self.classes = {}
        for c in self.schema.classes:
            self.classes.setdefault(c["name"], c)
        self.structs = {s["name"]: s for s in self.schema.structs.values()}

    def super_of(self, name):
        c = self.classes.get(name)
        if not c or not c["ndeps"]:
            return None
        s = reflect.static_class_name(self.img, self.img.q(c["deps"]))
        return s[0] if s else None

    def thunk(self, name):
        """InClassConstructor of GetPrivateStaticClassBody: lea rax,[f]; mov [r11-30h],rax."""
        img = self.img
        a, b = img.bounds(self.classes[name]["static"])
        o = img.off(a)
        code = img.m[o:o + (b - a)]
        for m in re.finditer(rb"\x48\x8d\x05(....)\x49\x89\x43\xd0", code, re.S):
            return a + m.start() + 7 + struct.unpack("<i", m.group(1))[0]
        return None

    def struct_constructor(self, name):
        """Fourth word of the table that StructOpsFunc stores into the new ICppStructOps."""
        img, ops = self.img, self.structs[name]["ops"]
        if not ops:
            return None
        a, b = img.bounds(ops)
        for t in img.leas(a, span=b - a):
            if not img.inside(t, ".text"):
                f = img.q(t + 24)
                return f if f and img.inside(f, ".text") else None
        return None

    def run(self, va, indirect, memory, depth=0):
        """Follow a constructor in address order; `memory` collects the constant bytes of *this."""
        img = self.img
        a, b = img.bounds(va)
        if img.m[img.off(b) - 1] not in (0xc3, 0xcc):              # leaf function cut by a table entry
            b = a + 0x600
        this = {} if indirect else {"rcx": 0}
        const = {}
        stored = False
        for at, text in x64.listing(self.path, a, b):
            op, _, rest = text.partition(" ")
            args = [x.strip() for x in rest.split(",")] if rest.strip() else []
            if op == "int":
                break
            if op in ("call", "jmp", "jne", "je") and args:
                t = number(args[0].lstrip("0") + "h") if re.fullmatch(r"[0-9A-F]{16}", args[0]) else None
                inside = t is not None and a <= t < b
                if t and not inside and img.inside(t, ".text") and depth < 2 and this.get("rcx") == 0 and t not in x64.NOISE:
                    if op != "call" or not stored:
                        stored |= self.run(t, False, memory, depth + 1)
                if op == "call":
                    for r in VOLATILE:
                        const.pop(r, None)
                        this.pop(r, None)
                continue
            if len(args) != 2:
                if op in ("pop", "inc", "dec", "neg", "not") and args:
                    const.pop(reg(args[0]), None)
                    this.pop(reg(args[0]), None)
                continue
            dst, src = args
            m = MEM.match(dst)
            if m and op.startswith("mov") or m and op in ("or", "and"):
                size, base, off = SIZES[m.group(1)], m.group(2), int(m.group(3) or "0", 16)
                if base not in this:
                    continue
                off += this[base]
                v = number(src)
                if v is None and re.fullmatch(r"\w+", src):
                    v = const.get(reg(src))
                    if v is None and off == 0 and op == "mov":
                        stored = True
                if op == "mov" and size == 8 and v is not None and v >> 31 == 1 and number(src) is not None:
                    v |= 0xffffffff00000000                       # sign-extended imm32
                for k in range(size):
                    if v is None:
                        memory.pop(off + k, None)
                    elif op == "or":
                        memory[off + k] = memory.get(off + k, 0) | (v >> 8 * k & 255)
                    elif op == "and":
                        memory[off + k] = memory.get(off + k, 0) & (v >> 8 * k & 255)
                    else:
                        memory[off + k] = v >> 8 * k & 255
                continue
            d = reg(dst)
            if op == "xor" and dst == src or op in ("xorps", "pxor", "xorpd") and dst == src:
                const[d] = 0
                this.pop(d, None)
                continue
            value, alias = None, None
            if op in ("mov", "movzx", "movaps", "movups", "movss", "movsd", "movdqa", "movdqu", "movd", "movq"):
                value = number(src)
                if value is None and re.fullmatch(r"\w+", src):
                    value, alias = const.get(reg(src)), this.get(reg(src))
                m = re.match(r"(byte|word|dword|qword|xmmword) ptr \[([0-9A-F]{16})h\]$", src)
                if m:
                    o = img.off(int(m.group(2), 16))
                    if o is not None:
                        value = int.from_bytes(img.m[o:o + SIZES[m.group(1)]], "little")
                if indirect and src == "qword ptr [rcx]":
                    alias = 0
            elif op == "lea":
                m = re.match(r"\[(r\w+)(?:\+([0-9A-F]+)h?)?\]$", src)
                if m and reg(m.group(1)) in this:
                    alias = this[reg(m.group(1))] + int(m.group(2) or "0", 16)
                elif m and reg(m.group(1)) in const:
                    value = const[reg(m.group(1))] + int(m.group(2) or "0", 16)
            elif op in ("cmp", "test"):
                continue
            const.pop(d, None)
            this.pop(d, None)
            if value is not None:
                const[d] = value
            if alias is not None:
                this[d] = alias
        return stored

    def bool_bit(self, p):
        """SetBitFunc of FBoolPropertyParams: mov/or byte ptr [rcx+off],mask."""
        o = self.img.off(self.img.q(p + 56))
        if o is None:
            return None
        c = self.img.m[o:o + 8]
        for head, wide in ((b"\xc6\x41", 0), (b"\x80\x49", 0), (b"\xc6\x81", 1), (b"\x80\x89", 1)):
            if c[:2] == head:
                return (struct.unpack_from("<I", c, 2)[0], c[6]) if wide else (c[2], c[3])
        if c[:2] == b"\xc6\x01" or c[:2] == b"\x80\x09":
            return 0, c[2]
        if c[:2] == b"\x83\x09":
            return 0, c[2]
        if c[:2] == b"\x83\x49":
            return c[2], c[3]
        if c[:2] == b"\x83\x89":
            return struct.unpack_from("<I", c, 2)[0], c[6]
        return None

    def fields(self, params, base=0, prefix="", depth=0):
        """(path, kind, offset, mask) of every number in the property list, structs included."""
        out = []
        items = list(params)
        while items:
            p = items[-1]
            name = prefix + self.img.cstr(self.img.q(p), 160)
            dim, off = self.img.u16(p + 48), base + self.img.u16(p + 50)
            t = self.schema.type_of(items)
            if dim != 1:
                continue
            if t[0] == "Bool":
                bit = self.bool_bit(p)
                if bit:
                    out.append((name, "Bool", base + bit[0], bit[1]))
            elif t[0] in ("Int", "Int64", "UInt32", "UInt16", "Int16", "Int8", "UInt64", "Float", "Double", "Byte", "Enum"):
                out.append((name, t[-1] if t[0] != "Enum" else flatten(t[2]), off, 0))
            elif t[0] == "Struct" and t[1] in BUILTIN:
                out += [(name + "." + n, kind, off + k, 0) for k, (n, kind) in BUILTIN[t[1]].items()]
            elif t[0] == "Struct" and depth < 3 and t[1] in self.structs:
                out += self.fields(self.structs[t[1]]["props"], off, name + ".", depth + 1)
        return out


def flatten(t):
    while isinstance(t, list):
        t = t[0]
    return t


FORMAT = {"Int": "<i", "UInt32": "<I", "Int64": "<q", "UInt64": "<Q", "Int16": "<h", "UInt16": "<H", "Int8": "<b",
          "Float": "<f", "Double": "<d"}


def value_of(memory, kind, off, mask):
    if kind == "Bool":
        return 1 if memory.get(off, 0) & mask else 0
    f = FORMAT.get(kind, "<B")
    raw = bytes(memory.get(off + k, 0) for k in range(struct.calcsize(f)))
    v = struct.unpack(f, raw)[0]
    return float(f"{v:.7g}") if isinstance(v, float) else v


def main():
    path = DEFAULT / reflect.REL
    reflect.check_hash(path)
    c = Constructors(path)
    x64.dumpbin()
    names = sorted(n for n in c.classes if n.startswith(PREFIX))
    need = set(names)
    for n in names:                                            # parents outside the game's modules are not read
        s = c.super_of(n)
        if s and s.startswith(PREFIX):
            need.add(s)
    own = {}

    def read(n):
        memory = {}
        t = c.thunk(n)
        if t is None:
            return n, None
        c.run(t, True, memory)
        return n, memory

    with ThreadPoolExecutor(8) as pool:
        for n, memory in pool.map(read, sorted(need)):
            own[n] = memory
    order, state = [], {}

    def total(n):
        if n in state:
            return state[n]
        s = c.super_of(n)
        base = dict(total(s)) if s in own else {}
        base.update(own.get(n) or {})
        state[n] = base
        order.append(n)
        return base

    rows, missing = {}, [n for n in names if own[n] is None]
    chain_fields = {}

    def all_fields(n):
        if n in chain_fields:
            return chain_fields[n]
        r = c.classes.get(n)
        if not r:
            return []
        params = reflect.param_array(c.img, r["props"], r["nprops"]) or []
        s = c.super_of(n)
        chain_fields[n] = (all_fields(s) if s and s.startswith(PREFIX) else []) + c.fields(params)
        return chain_fields[n]

    for n in names:
        memory, s = total(n), c.super_of(n)
        parent = state.get(s, {}) if s in own else {}
        inherited = {f[0] for f in all_fields(s)} if s and s.startswith(PREFIX) else set()
        got = []
        for name, kind, off, mask in all_fields(n):
            v = value_of(memory, kind, off, mask)
            if v != v or v in (float("inf"), float("-inf")):          # not a constant this reader understood
                continue
            if name in inherited:
                if v == value_of(parent, kind, off, mask):
                    continue
            elif not v:
                continue
            got.append((name, v))
        if got:
            rows[n] = got
    struct_names = sorted(n for n in c.structs if n.startswith(PREFIX))

    def read_struct(n):
        memory, f = {}, c.struct_constructor(n)
        if f:
            c.run(f, False, memory)
        return n, [(name, v) for name, kind, off, mask in c.fields(c.structs[n]["props"])
                   if (v := value_of(memory, kind, off, mask))]

    with ThreadPoolExecutor(8) as pool:
        struct_rows = {n: r for n, r in pool.map(read_struct, struct_names) if r}
    rows.update(struct_rows)
    if "--print" in sys.argv:
        for n in sys.argv[sys.argv.index("--print") + 1:]:
            print(n, own.get(n) is not None, rows.get(n))
        return
    out = ["// Written by tools/defaults.py from the owner's Win64 EXE: numbers the native constructors store in",
           "// reflected fields. A cooked asset omits a field that has its default value (DECISIONS 149)."]
    for n in sorted(rows):
        out.append(" ".join(f'{{"{n}","{k}",{v!r}}},' for k, v in rows[n]))
    target = ROOT / "src" / "core" / "native_defaults.inc"
    target.write_text("\n".join(out) + "\n", encoding="utf-8")
    print(f"classes {len(names)}, with defaults {len(rows)}, values {sum(len(r) for r in rows.values())}, "
          f"structs {len(struct_names)} with defaults {len(struct_rows)}, constructor not found {len(missing)}: {' '.join(missing[:12])}")
    print("written", target.relative_to(ROOT), target.stat().st_size, "bytes")


if __name__ == "__main__":
    main()