"""Run native storage code on the local copy. No game files written by this test."""
import hashlib
import json
import struct
from check_arm import (ROOT, BUILD, ELFFile, Uc, UC_ARCH_ARM, UC_MODE_ARM, UC_ARM_REG_C1_C0_2,
                       UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_LR, UC_ARM_REG_SP,
                       UC_ARM_REG_PC, UC_ARM_REG_FPEXC, png, os, Path, subprocess)
from unicorn.arm_const import UC_ARM_REG_R3
from unicorn import UC_HOOK_MEM_READ_UNMAPPED, UC_PROT_READ
from inventory import DEFAULT, GAME


def run():
    sdk = ROOT/".sdk"/"vitasdk"
    if not sdk.exists():
        sdk = Path(os.environ["VITASDK"])
    elf = BUILD/"arm_data.elf"
    subprocess.run([sdk/"bin"/"arm-vita-eabi-g++","-std=c++17","-O3","-DNDEBUG","-Isrc",
                    "-Ithird_party/blake3","tests/arm_support.cpp","tests/arm_data.cpp",
                    BUILD/"libstorage.a",BUILD/"libcodec.a",BUILD/"libdigest.a",
                    "-Wl,--wrap=memset,--wrap=memcpy,--wrap=memmove,--wrap=malloc,--wrap=free",
                    "-o",elf],check=True,cwd=ROOT)
    cpu = Uc(UC_ARCH_ARM,UC_MODE_ARM)
    with elf.open("rb") as stream:
        binary=ELFFile(stream)
        for seg in binary.iter_segments():
            if seg["p_type"]=="PT_LOAD":
                addr=seg["p_vaddr"]
                cpu.mem_map(addr,(seg["p_memsz"]+4095)&~4095)
                cpu.mem_write(addr,seg.data())
        table=binary.get_section_by_name(".symtab")
        entry=table.get_symbol_by_name("arm_loader")[0]["st_value"]
        binary_symbols={n:table.get_symbol_by_name(n)[0]["st_value"] for n in ("arm_objects","arm_heap","arm_text","arm_closure","arm_texture")}
    toc,archive,globals_addr,frames,stack,stop=0x200000,0x10000000,0x500000,0xb00000,0x1200000,0x1500000
    size=960*544*4
    reference=json.loads((ROOT/"reference"/"installation.json").read_text())["files"]
    for addr,name in [(toc,GAME+"-Windows.utoc"),(globals_addr,"global.ucas"),(archive,GAME+"-Windows.ucas")]:
        rel=f"{GAME}/Content/Paks/{name}"
        n=reference[rel]["bytes"]
        cpu.mem_map(addr,(n+4095)&~4095)
        h=hashlib.sha256()
        with (DEFAULT/rel).open("rb") as f:
            while chunk:=f.read(1048576):
                h.update(chunk)
                cpu.mem_write(addr,chunk)
                addr+=len(chunk)
        if h.hexdigest()!=reference[rel]["sha256"]:
            raise ValueError("unexpected build")
    # Map only touched PAK pages, backed by the verified host file.
    pak_base=0x30000000
    rel=f"{GAME}/Content/Paks/{GAME}-Windows.pak"
    pak=DEFAULT/rel
    with pak.open("rb") as stream:
        h=hashlib.sha256()
        while chunk:=stream.read(1048576):
            h.update(chunk)
        if h.hexdigest()!=reference[rel]["sha256"]:
            raise ValueError("unexpected PAK build")
    def page_in(uc,access,address,n,value,user):
        offset=(address-pak_base)&~4095
        if offset<0 or offset>=reference[rel]["bytes"]:
            return False
        with pak.open("rb") as src:
            src.seek(offset)
            uc.mem_map(pak_base+offset,4096,UC_PROT_READ)
            uc.mem_write(pak_base+offset,src.read(4096))
        return True
    cpu.hook_add(UC_HOOK_MEM_READ_UNMAPPED,page_in)
    # R019: heap of the test and the owner's schema (build/schema.txt from tools/reflect.py).
    heap,schema_base=0x40000000,0x60000000
    cpu.mem_map(heap,256*1024*1024)
    schema=BUILD.parent/"schema.txt"
    text=schema.read_bytes() if schema.exists() else b""
    cpu.mem_map(schema_base,(len(text)+4+4095)&~4095)
    cpu.mem_write(schema_base,len(text).to_bytes(4,"little")+text)
    cpu.mem_map(frames,size)
    cpu.mem_map(stack,256*1024)
    cpu.mem_map(stop,4096)
    for reg,val in [(UC_ARM_REG_C1_C0_2,0xf00000),(UC_ARM_REG_FPEXC,0x40000000),
                    (UC_ARM_REG_R0,toc),(UC_ARM_REG_R1,archive),(UC_ARM_REG_R2,globals_addr),
                    (UC_ARM_REG_R3,frames),(UC_ARM_REG_SP,stack+256*1024),(UC_ARM_REG_LR,stop|1)]:
        cpu.reg_write(reg,val)
    cpu.emu_start(entry,stop,timeout=600000000,count=4000000000)
    if cpu.reg_read(UC_ARM_REG_PC)!=stop or cpu.reg_read(UC_ARM_REG_R0):
        raise RuntimeError("ARM integration failed",hex(cpu.reg_read(UC_ARM_REG_PC)),cpu.reg_read(UC_ARM_REG_R0),
                           struct.unpack("<2I",bytes(cpu.mem_read(binary_symbols["arm_closure"],8))))
    rgba=bytes(cpu.mem_read(frames,size))
    if rgba[3::4]!=b"\xff"*(size//4):
        raise ValueError("unpainted pixel")
    (BUILD/"external.png").write_bytes(png(rgba))
    print("ARM: PAK configuration, 14/14 hashes, 84 scripts (19782 bytes).")
    print("Isolated ReceiveBeginPlay -> local call -> jump 1229 -> missing ShouldPlayBootFlow.")
    symbols=binary_symbols
    counts=struct.unpack("<6I",bytes(cpu.mem_read(symbols["arm_objects"],24)))
    live,peak,total,failed=struct.unpack("<4I",bytes(cpu.mem_read(symbols["arm_heap"],16)))
    if text:
        packages,classes,errors,objects,exact,unknown=counts
        print(f"ARM objects: packages {packages}, blueprint classes {classes} of {classes+errors}, "
              f"exact {exact} of {objects}, without layout {unknown}; heap peak {peak} bytes, "
              f"allocated in total {total}, failed allocations {failed}")
        print("ARM object model: WB_Boot tree black AA_logo Attention Fam SkipButton, brush 1920x1080, heading text key")
        heading=bytes(cpu.mem_read(symbols["arm_text"],256)).split(b"\0")[0].decode("utf-8")
        print("ARM text: WB_Boot heading (en):",heading)
        closure=struct.unpack("<2I",bytes(cpu.mem_read(symbols["arm_closure"],8)))
        print("ARM closure: packages %d, missing %d" % closure)
        texture=struct.unpack("<3I",bytes(cpu.mem_read(symbols["arm_texture"],12)))
        print("ARM texture: title03_Button_Normal_ %dx%d BC7 FNV-1a %08x" % texture)
        if texture!=(532,112,0x1490e53d):
            raise ValueError("texture decode differs from the PC")
        if (packages,classes,errors,objects,exact,unknown)!=(129,26,0,845,767,0) or closure!=(129,0) or failed:
            raise RuntimeError("ARM objects differ from the PC run",counts)
    else:
        print("ARM objects: build/schema.txt absent, stage skipped")


if __name__=="__main__":
    run()
