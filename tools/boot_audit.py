"""Read-only startup metadata audit, limited to index records. No payload reads."""
import argparse
import json
from pathlib import Path
from profile_install import DEFAULT, GAME, ensure, number, profile_toc, string, toc

# These are groups of observed labels, not a reconstruction of level order.
def group(name):
    name = name.lower()
    if name in ("entry.umap","boot.umap"):
        return "entry_maps"
    if name.startswith("lv_sandbox_opening_") and name.endswith(".umap"):
        return "opening_maps"
    if name in ("bp_gamemode_boot.uasset","bp_playercontroller_boot.uasset"):
        return "boot_classes"
    if name in ("wb_title.uasset","wb_boot.uasset","wb_title_logo.uasset"):
        return "title_widgets"
    if name.startswith("cs_title_") and name.endswith(".uasset"):
        return "title_components"
    return None


def audit(path):
    ensure(path.stat().st_size <= 32*1024*1024, "UTOC too large")
    buf = path.read_bytes()
    profile_toc(buf, path.with_suffix(".ucas").stat().st_size)
    hdr = toc(buf)
    n = hdr["entries"]
    block_start = 144+22*n+4*(number(buf,84)+number(buf,96))
    methods = block_start+12*hdr["blocks"]
    start = methods + hdr["methods"]*hdr["method_name_bytes"]
    data = buf[start:start+hdr["index_bytes"]]
    _, p = string(data,0)
    p += 4+number(data,p)*16
    files = number(data,p)
    p += 4
    refs = [(number(data,p+i*12),number(data,p+i*12+8)) for i in range(files)]
    p += 12*files
    names = []
    count = number(data,p)
    p += 4
    for _ in range(count):
        name,p = string(data,p)
        names.append(name)
    report = {}
    seen = set()
    for name_id,record in refs:
        key = group(names[name_id])
        if not key:
            continue
        ensure(record not in seen, "duplicate record")
        seen.add(record)
        loc = 144+12*n+10*record
        offset = number(buf,loc,5,"big")
        length = number(buf,loc+5,5,"big")
        size = hdr["block_bytes"]
        indices = range(offset//size,(offset+length+size-1)//size)
        codes = {buf[block_start+12*i+11] for i in indices}
        info = report.setdefault(key,dict(records=0,logical_bytes=0,compressed_records=0))
        info["records"] += 1
        info["logical_bytes"] += length
        info["compressed_records"] += int(any(codes))
    return report


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--root", type=Path, default=DEFAULT)
    cli.add_argument("--check", action="store_true")
    args = cli.parse_args()
    facts = audit(args.root / GAME / "Content" / "Paks" / (GAME+"-Windows.utoc"))
    if args.check:
        ref = Path(__file__).resolve().parents[1] / "reference" / "startup.json"
        ensure(json.loads(ref.read_text(encoding="utf-8")) == facts, "changed startup metadata")
        print("Startup index matches",sum(x["records"] for x in facts.values()),"records")
    else:
        print(json.dumps(facts,sort_keys=True,indent=2))
