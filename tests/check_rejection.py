"""Verify the shipped loader rejects absent, truncated and changed inputs before decoding."""
from pathlib import Path
import json
import subprocess
import tempfile

root=Path(__file__).resolve().parents[1]
exe=root/"build/pc/check_data.exe"
facts=json.loads((root/"reference/installation.json").read_text(encoding="utf-8"))
files={Path(k).name:v["bytes"] for k,v in facts["files"].items() if "/Content/Paks/" in k}


def check(directory,phase):
    run=subprocess.run([exe,directory,"--reject"],capture_output=True,check=True,text=True)
    if f"phase {phase} current 0" not in run.stdout or "probes 0" not in run.stdout:
        raise RuntimeError(run.stdout)
    print(run.stdout.splitlines()[0])


with tempfile.TemporaryDirectory(dir=root/"build") as directory:
    check(directory,0)
    for name,length in files.items():
        with (Path(directory)/name).open("xb") as f:
            f.truncate(length-1 if name=="global.utoc" else length)
    check(directory,1)
    with (Path(directory)/"global.utoc").open("ab") as f:
        f.write(b"\0")
    check(directory,1)
print("Absent, short, and correct-size invalid data rejected.")
