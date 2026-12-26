#!/usr/bin/env python3
# 找出源码字符串里用到、但 genfont.py CJK_CHARS 子集没有的 CJK 字符。
# 用法：python tools/cjkcheck.py user/apps/shell10.c [more.c ...]
# 配合加字流程：把缺的字补进 genfont.py 的 CJK_CHARS，再重跑 genfont.py。
import re
import sys
import os

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def cjk_chars_in_text(t):
    return {ch for ch in t if 0x4E00 <= ord(ch) <= 0x9FFF or ord(ch) in (0xB7,)}


def main():
    gen = open(os.path.join(ROOT, "tools", "genfont.py"), encoding="utf-8").read()
    m = re.search(r"CJK_CHARS\s*=\s*\((.*?)\n\)", gen, re.S)
    have = cjk_chars_in_text(m.group(1))
    used = set()
    for src in sys.argv[1:]:
        path = src if os.path.isabs(src) else os.path.join(ROOT, src)
        used |= cjk_chars_in_text(open(path, encoding="utf-8").read())
    missing = sorted(used - have)
    print("have %d, used %d, missing %d" % (len(have), len(used), len(missing)))
    if missing:
        print("".join(missing))
    else:
        print("OK: no missing glyphs")


if __name__ == "__main__":
    main()
