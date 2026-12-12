#!/usr/bin/env python3
"""按地址反汇编一段代码（地址从 disasm.py / readelf 拿）。

用法:
    python dis1.py <so 路径> <地址> [长度]
    python dis1.py impl.so 0x1ebe8 0x43c

依赖: pip install capstone
"""
import struct
import sys

from capstone import CS_ARCH_ARM64, CS_MODE_ARM, Cs

if len(sys.argv) < 3:
    print(__doc__)
    sys.exit(1)

path = sys.argv[1]
data = open(path, "rb").read()

e_shoff = struct.unpack_from("<Q", data, 0x28)[0]
e_shentsize = struct.unpack_from("<H", data, 0x3A)[0]
e_shnum = struct.unpack_from("<H", data, 0x3C)[0]

secs = []
for i in range(e_shnum):
    off = e_shoff + i * e_shentsize
    f = struct.unpack_from("<IIQQQQIIQQ", data, off)
    secs.append(dict(typ=f[1], addr=f[3], offset=f[4], size=f[5]))


def v2o(addr):
    for s in secs:
        if s["addr"] and s["addr"] <= addr < s["addr"] + s["size"] and s["typ"] != 8:
            return s["offset"] + (addr - s["addr"])
    return None


target = int(sys.argv[2], 0)
size = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x100

off = v2o(target)
if off is None:
    print(f"地址 {target:#x} 不在任何可执行段里")
    sys.exit(2)

md = Cs(CS_ARCH_ARM64, CS_MODE_ARM)
for ins in md.disasm(data[off : off + size], target):
    print(f"{ins.address:#x}: {ins.mnemonic}\t{ins.op_str}")