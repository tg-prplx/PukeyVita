"""Static look at native game functions in the owner's Win64 Shipping EXE (R023).

Read-only: the EXE is opened for reading after its SHA-256 check, never executed or copied.
The disassembly comes from dumpbin (Visual Studio) and is printed, nothing is stored.

  x64.py natives <Class>            UFUNCTION names of a class and their exec thunks
  x64.py offsets <Class|Struct>     property names, offsets and types
  x64.py dis <Class.Function|0xVA>... [--deep N]   code of functions, annotated
  x64.py impl <Class.Function>... [--deep N]       the function behind the exec thunk
"""
import bisect
import os
import re
import struct
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import reflect  # noqa: E402
from inventory import DEFAULT  # noqa: E402


class Code(reflect.Image):
    def __init__(self, path):
        super().__init__(path)
        start, size, raw = self.section(".pdata")
        rows = struct.iter_unpack("<III", self.m[raw:raw + size // 12 * 12])
        self.funcs = sorted((self.base + a, self.base + b, self.base + c) for a, b, c in rows if a)
        self.starts = [f[0] for f in self.funcs]
        self.pairs = None

    def bounds(self, va):
        i = bisect.bisect_right(self.starts, va) - 1
        if i < 0 or va >= self.funcs[i][1]:
            # Leaf function without unwind data: up to the int3 padding.
            o = self.off(va)
            end = self.m.find(b"\xcc\xcc", o, o + 4096)
            return va, va + (end - o if end > 0 else 64)
        a, b, _ = self.funcs[i]
        # Chained pieces of the same function follow directly.
        while i + 1 < len(self.funcs) and self.funcs[i + 1][0] == b and self.chained(self.funcs[i + 1][2]):
            i += 1
            b = self.funcs[i][1]
        return a, b

    def chained(self, info):
        return bool(self.m[self.off(info)] >> 3 & 4)

    def natives(self):
        """FNameNativePtrPair {const char* Name, FNativeFuncPtr} tables in .rdata, one per class."""
        if self.pairs is None:
            self.pairs = []
            tlo, tsz, _ = self.section(".text")
            for sec in (".rdata", ".data"):
                start, size, raw = self.section(sec)
                words = struct.unpack_from(f"<{size // 8}Q", self.m, raw)
                k, run = 0, []
                while k + 1 < len(words):
                    n, f = words[k], words[k + 1]
                    s = self.cstr(n, 128) if tlo <= f < tlo + tsz and self.inside(n, ".rdata") else None
                    if s and reflect.IDENT.fullmatch(s):
                        run.append((s, f))
                        k += 2
                        continue
                    if run:
                        self.pairs.append((start + 8 * (k - 2 * len(run)), run))
                        run = []
                    k += 1
        return self.pairs


def class_record(img, name):
    schema = reflect.Schema(img)
    return schema, next((c for c in schema.classes if c["name"] == name), None)


def function_names(img, c):
    """FClassFunctionLinkInfo {CreateFuncPtr, FuncNameUTF8}: the qword before the property pointer."""
    links = img.q(c["va"] + 32)
    return [img.cstr(img.q(links + 16 * i + 8), 160) for i in range(c["nfuncs"])]


def thunks(img, name):
    _, c = class_record(img, name)
    if not c:
        raise SystemExit(f"class {name} not found")
    names = {n for n in function_names(img, c) if n}
    best = {}
    links = img.q(c["va"] + 32)
    for at, run in img.natives():
        # The {CreateFunc, Name} link table read one word later looks like name/pointer pairs.
        if links <= at < links + 16 * c["nfuncs"]:
            continue
        hit = {n: f for n, f in run if n in names}
        if len(hit) > len(best):
            best = hit
    return names, best


def dumpbin(found=[]):
    if found:
        return found[0]
    root = r"C:\Program Files\Microsoft Visual Studio"
    for base, _, files in os.walk(root):
        if "dumpbin.exe" in files and base.lower().endswith(r"hostx64\x64"):
            found.append(os.path.join(base, "dumpbin.exe"))
            return found[0]
    raise SystemExit("dumpbin not found")


# Parameter readers, allocation, reference barriers and the stack cookie: called everywhere.
NOISE = {0x1414D55B0, 0x1414D55E0, 0x14149E440, 0x14149DD60, 0x14149D680, 0x1411C4430, 0x14113F360,
         0x1467CA590, 0x14141A300, 0x14115D520, 0x1467D6675, 0x1467D667B, 0x1411400D0, 0x14113FD70}
TARGET = re.compile(r"^(call|jmp)\s+([0-9A-F]{16})$")


def listing(path, a, b):
    out = subprocess.run([dumpbin(), "/nologo", "/disasm:nobytes", f"/range:{a:#x},{b - 1:#x}", str(path)],
                         capture_output=True, text=True, errors="replace").stdout
    for line in out.splitlines():
        m = re.match(r"\s+([0-9A-F]{16}): (.*)", line)
        if m:
            yield int(m.group(1), 16), m.group(2).strip()


def implementation(img, path, thunk):
    a, b = img.bounds(thunk)
    last = None
    for _, text in listing(path, a, b):
        # int 3 padding ends the thunk: bounds() may span the next thunk when the getter is
        # inlined (GetLP reads +0x244 itself and has no call; R025).
        if re.match(r"int\s+3\b", text):
            break
        m = TARGET.match(text)
        t = int(m.group(2), 16) if m else 0
        if t and t not in NOISE and not a <= t < b:
            last = t
    return last or thunk


def describe(img, va):
    if img.inside(va, ".text"):
        return ""
    s = img.wstr(va) or img.cstr(va)
    if s and len(s) > 2:
        return f'"{s[:90]}"'
    o = img.off(va)
    if o is None:
        return ""
    f = struct.unpack_from("<f", img.m, o)[0]
    d = struct.unpack_from("<d", img.m, o)[0]
    i = struct.unpack_from("<i", img.m, o)[0]
    return f"float {f:g} double {d:g} int {i}"


def disassemble(img, path, va, names, depth, seen):
    if va in seen:
        return
    seen.add(va)
    a, b = img.bounds(va)
    print(f"\n; ---- {names.get(a, '')} {a:#x}..{b:#x} ({b - a} bytes)")
    calls = []
    for at, text in listing(path, a, b):
        note = ""
        m = TARGET.match(text)
        if m:
            t = int(m.group(2), 16)
            if t not in NOISE and not a <= t < b:
                calls.append(t)
            note = " ; " + names[t] if t in names else " ; noise" if t in NOISE else ""
        for h in re.findall(r"\b([0-9A-F]{16})h\b", text):
            t = int(h, 16)
            d = names.get(t) or describe(img, t)
            note += " ; " + d if d else ""
        print(f"{at & 0xffffffff:08x}  {re.sub(r'0{7}(?=1)', '', text)}{note}")
    if depth > 0:
        for t in calls:
            x, y = img.bounds(t)
            if y - x < 4000:
                disassemble(img, path, t, names, depth - 1, seen)


def main():
    path = DEFAULT / reflect.REL
    reflect.check_hash(path)
    img = Code(path)
    what, arg = sys.argv[1], sys.argv[2]
    if what == "natives":
        names, found = thunks(img, arg)
        for n in sorted(names):
            print(f"{found.get(n, 0):#x} {n}")
    elif what == "offsets":
        schema, c = class_record(img, arg)
        params = reflect.param_array(img, c["props"], c["nprops"]) if c else None
        if not c:
            s = next(s for s in schema.structs.values() if s["name"] == arg)
            params = s["props"]
            print("struct size", s["size"])
        offsets = {img.cstr(img.q(p), 160): img.u16(p + 50) for p in params}
        for n, d, t in schema.properties(params):
            print(f"{offsets[n]:#06x} {n} {d} {reflect.flat(t)}")
    elif what in ("dis", "impl"):
        args = sys.argv[2:]
        depth = 0
        if "--deep" in args:
            k = args.index("--deep")
            depth = int(args[k + 1])
            del args[k:k + 2]
        names = {}
        for _, run in img.natives():
            for n, f in run:
                names.setdefault(f, "exec " + n)
        seen = set()
        for arg in args:
            if arg.startswith("0x"):
                va = int(arg, 16)
            else:
                cls, fn = arg.split(".")
                va = thunks(img, cls)[1].get(fn)
                if not va:
                    print(f"; {arg} has no native thunk")
                    continue
                if what == "impl":
                    va = implementation(img, path, va)
                    names[va] = "impl " + arg
            disassemble(img, path, va, names, depth, seen)

if __name__ == "__main__":
    main()
