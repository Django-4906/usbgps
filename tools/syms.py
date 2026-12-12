#!/usr/bin/env python3
"""列出 so 里的符号（按地址排序），用来找回调/转换函数。

用法:
    python syms.py <so 路径> [过滤关键词]
    python syms.py impl.so Sv
    python syms.py impl.so            # 默认过滤 Cb/Status 相关
"""
import struct
import sys

if len(sys.argv) < 2:
    print(__doc__)
    sys.exit(1)

path = sys.argv[1]
keys = sys.argv[2:] or ("SvStatus", "svStatus", "StatusCb", "statusCb", "Cb")

data = open(path, "rb").read()
e_shoff = struct.unpack_from("<Q", data, 0x28)[0]
e_shentsize = struct.unpack_from("<H", data, 0x3A)[0]
e_shnum = struct.unpack_from("<H", data, 0x3C)[0]
e_shstrndx = struct.unpack_from("<H", data, 0x3E)[0]

secs = []
for i in range(e_shnum):
    off = e_shoff + i * e_shentsize
    f = struct.unpack_from("<IIQQQQIIQQ", data, off)
    secs.append(dict(name=f[0], typ=f[1], addr=f[3], offset=f[4], size=f[5], link=f[6]))

shstr = secs[e_shstrndx]


def sname(i):
    e = data.index(b"\0", shstr["offset"] + i)
    return data[shstr["offset"] + i : e].decode("latin1")


for s in secs:
    s["sname"] = sname(s["name"])

out = []
for s in secs:
    if s["typ"] in (11, 2):
        st = secs[s["link"]]
        for i in range(s["size"] // 24):
            o = s["offset"] + i * 24
            nm, info, other, shndx, value, size = struct.unpack_from("<IBBHQQ", data, o)
            e = data.index(b"\0", st["offset"] + nm)
            name = data[st["offset"] + nm : e].decode("latin1")
            if name and any(k in name for k in keys):
                out.append((value, size, name))

out.sort()
for v, sz, n in out:
    print(f"{v:#08x} {sz:5d} {n}")