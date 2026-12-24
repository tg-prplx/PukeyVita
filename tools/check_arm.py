"""CPU-only test of our own Vita engine library. No Vita OS, device APIs or SELF loader."""
import os
from pathlib import Path
import struct
import subprocess
import sys
import zipfile
import zlib

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT/"build"/"vita"
sys.path.insert(0,str(ROOT/"build"/"arm-tools"))
from elftools.elf.elffile import ELFFile
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM
from unicorn.arm_const import (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_PC,
                               UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_FPEXC, UC_ARM_REG_C1_C0_2)


def png(rgba):
    def chunk(tag, data):
        return struct.pack(">I",len(data))+tag+data+struct.pack(">I",zlib.crc32(tag+data))
    scan = b"".join(b"\0"+rgba[p:p+3840] for p in range(0,len(rgba),3840))
    return (b"\x89PNG\r\n\x1a\n"+chunk(b"IHDR",struct.pack(">IIBBBBB",960,544,8,6,0,0,0))
            +chunk(b"IDAT",zlib.compress(scan))+chunk(b"IEND",b""))


def run():
    sdk = ROOT/".sdk"/"vitasdk"
    if not sdk.exists():
        sdk = Path(os.environ["VITASDK"])
    elf = BUILD/"arm_frames.elf"
    subprocess.run([sdk/"bin"/"arm-vita-eabi-g++","-std=c++17","-O3","-DNDEBUG","-Isrc",
                    "tests/arm_frames.cpp",BUILD/"libengine.a",
                    "-Wl,--wrap=memset,--wrap=memcpy,--wrap=memmove","-o",elf],check=True,cwd=ROOT)
    cpu = Uc(UC_ARCH_ARM,UC_MODE_ARM)
    with elf.open("rb") as stream:
        binary = ELFFile(stream)
        for seg in binary.iter_segments():
            if seg["p_type"]=="PT_LOAD":
                addr = seg["p_vaddr"]
                cpu.mem_map(addr,(seg["p_memsz"]+4095)&~4095)
                cpu.mem_write(addr,seg.data())
        entry = binary.get_section_by_name(".symtab").get_symbol_by_name("arm_frames")[0]["st_value"]
    # The legacy fixture is no longer packaged in the runtime.
    data = (ROOT/"content"/"demo.pvs").read_bytes()
    script, frames, stack, stop = 0x200000,0x400000,0x1200000,0x1500000
    size = 960*544*4
    cpu.mem_map(script,4096)
    cpu.mem_write(script,data)
    cpu.mem_map(frames,size*3)
    cpu.mem_map(stack,65536)
    cpu.mem_map(stop,4096)
    for reg,val in [(UC_ARM_REG_C1_C0_2,0xf00000),(UC_ARM_REG_FPEXC,0x40000000),
                    (UC_ARM_REG_R0,script),(UC_ARM_REG_R1,len(data)),(UC_ARM_REG_R2,frames),
                    (UC_ARM_REG_SP,stack+65536),(UC_ARM_REG_LR,stop|1)]:
        cpu.reg_write(reg,val)
    cpu.emu_start(entry,stop,timeout=20000000,count=30000000)
    if cpu.reg_read(UC_ARM_REG_PC)!=stop or cpu.reg_read(UC_ARM_REG_R0):
        raise RuntimeError("ARM frames did not complete",hex(cpu.reg_read(UC_ARM_REG_PC)),cpu.reg_read(UC_ARM_REG_R0))
    for i,name in enumerate(("menu","scene","end")):
        rgba = bytes(cpu.mem_read(frames+i*size,size))
        if rgba[3::4] != b"\xff"*(size//4):
            raise ValueError("unpainted pixel")
        pc = (ROOT/"build"/"pc"/(name+".rgba")).read_bytes()
        if rgba != pc:
            raise ValueError("different framebuffer: "+name)
        (BUILD/(name+".png")).write_bytes(png(rgba))
        print(name,"ARM matches reference",len(rgba),"bytes")


if __name__=="__main__":
    run()
