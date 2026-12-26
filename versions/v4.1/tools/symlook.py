"""ReyNux Kernel — 无 nm 环境下从 ELF 反查地址所属符号。

用法: python tools/symlook.py build/reynux.elf 0xffffffff801066ef [more addrs...]

只用标准库解析 ELF64 的 .symtab/.dynsym，找出包含目标地址的 FUNC 符号，
并附带最近的符号（用于确认没落在符号之间的空隙里）。
"""
import struct
import sys


def load(path):
    with open(path, "rb") as fp:
        f = fp.read()
    assert f[:4] == b"\x7fELF", "not an ELF file"
    e_shoff = struct.unpack_from("<Q", f, 0x28)[0]
    e_shentsize = struct.unpack_from("<H", f, 0x3A)[0]
    e_shnum = struct.unpack_from("<H", f, 0x3C)[0]
    e_shstrndx = struct.unpack_from("<H", f, 0x3E)[0]

    secs = []
    for i in range(e_shnum):
        o = e_shoff + i * e_shentsize
        vals = struct.unpack_from("<IIQQQQIIQQ", f, o)
        secs.append(dict(typ=vals[1], addr=vals[3], off=vals[4],
                         size=vals[5], link=vals[6], entsize=vals[9]))

    shstr = secs[e_shstrndx]
    syms = []
    for s in secs:
        if s["typ"] not in (2, 11):          # SYMTAB / DYNSYM
            continue
        strtab = secs[s["link"]]
        for i in range(s["size"] // 24):
            nm, info, _other, _shndx, val, size = struct.unpack_from(
                "<IBBHQQ", f, s["off"] + i * 24)
            if val == 0:
                continue
            e = f.index(b"\0", strtab["off"] + nm)
            name = f[strtab["off"] + nm:e].decode(errors="replace")
            syms.append((val, size, name, info & 0xF))
    syms.sort()
    return syms


def main():
    syms = load(sys.argv[1])
    for a in sys.argv[2:]:
        target = int(a, 16)
        print("target   = 0x%016x" % target)
        prev = None
        for val, size, name, _t in syms:
            if val > target:
                break
            prev = (val, size, name)
        best = None
        for val, size, name, t in syms:
            if t == 2 and val <= target and (size == 0 or target < val + size):
                if best is None or val > best[0]:
                    best = (val, size, name)
        if prev:
            print("  nearest= %s + 0x%x  (0x%x)" % (prev[2], target - prev[0], prev[0]))
        if best:
            print("  FUNC   = %s + 0x%x  (start 0x%x size 0x%x)"
                  % (best[2], target - best[0], best[0], best[1]))
        else:
            print("  FUNC   = <no containing symbol>")
        print()


if __name__ == "__main__":
    main()
