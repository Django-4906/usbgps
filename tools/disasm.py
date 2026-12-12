#!/usr/bin/env python3
"""把某个符号反汇编出来（用于分析 MTK gnss impl 的结构体偏移）。

用法:
    python disasm.py <so 路径> [符号关键词]
    python disasm.py impl.so
    python disasm.py impl.so convertToGnssLocation

依赖: pip install capstone
"""
import struct
import sys

from capstone import CS_ARCH_ARM64, CS_MODE_ARM, Cs

if len(sys.argv) < 2:
    print(__doc__)
    sys.exit(1)

path = sys.argv[1]
keywords = sys.argv[2:] or [
    "convertToGnssLocation",
    "gnssLocationCb",
    "locationCb",
    "gnssSvStatusCb",
    "GnssSvStatus",
]

data = open(path, "rb").read()
assert data[:4] == b"\x7fELF", "不是 ELF 文件"

# --- 极简 ELF64 解析 ---
e_shoff = struct.unpack_from("<Q", data, 0x28)[0]
e_shentsize = struct.unpack_from("<H", data, 0x3A)[0]
e_shnum = struct.unpack_from("<H", data, 0x3C)[0]
e_shstrndx = struct.unpack_from("<H", data, 0x3E)[0]

sections = []
for i in range(e_shnum):
    off = e_shoff + i * e_shentsize
    name, typ, flags, addr, offset, size, link, info, align, entsize = struct.unpack_from(
        "<IIQQQQIIQQ", data, off
    )
    sections.append(
        dict(name=name, typ=typ, addr=addr, offset=offset, size=size, link=link, entsize=entsize)
    )

shstr = sections[e_shstrndx]


def sname(idx):
    end = data.index(b"\0", shstr["offset"] + idx)
    return data[shstr["offset"] + idx : end].decode("latin1")


for s in sections:
    s["sname"] = sname(s["name"])

# --- 符号表 ---
syms = []
for s in sections:
    if s["typ"] in (11, 2):  # DYNSYM / SYMTAB
        strtab = sections[s["link"]]
        n = s["size"] // 24
        for i in range(n):
            off = s["offset"] + i * 24
            nm, info, other, shndx, value, size = struct.unpack_from("<IBBHQQ", data, off)
            end = data.index(b"\0", strtab["offset"] + nm)
            name = data[strtab["offset"] + nm : end].decode("latin1")
            if name:
                syms.append((name, value, size, s["sname"]))


def vaddr_to_off(addr):
    for s in sections:
        if s["addr"] and s["addr"] <= addr < s["addr"] + s["size"] and s["typ"] != 8:
            return s["offset"] + (addr - s["addr"])
    return None


md = Cs(CS_ARCH_ARM64, CS_MODE_ARM)


def disasm(addr, size, label):
    off = vaddr_to_off(addr)
    if off is None:
        print(f"-- {label}: 无法定位地址 {addr:#x}")
        return
    code = data[off : off + size]
    print(f"\n===== {label}  @ {addr:#x} size={size} =====")
    for ins in md.disasm(code, addr):
        print(f"  {ins.address:#x}: {ins.mnemonic}\t{ins.op_str}")


targets = [s for s in syms if any(k in s[0] for k in keywords)]
if not targets:
    print("没有匹配的符号，试试 syms.py 看完整列表")
for name, value, size, tab in targets:
    disasm(value, min(size, 0x300), name)