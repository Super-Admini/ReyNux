#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""定位两份 ISO 字节差异的确切位置（不靠猜）。"""
import sys, os

a = open(sys.argv[1], "rb").read()
b = open(sys.argv[2], "rb").read()
print(f"len A={len(a)} len B={len(b)}  {'same size' if len(a)==len(b) else 'SIZE DIFF'}")
if len(a) != len(b):
    sys.exit(1)

# 找出所有不同的字节区间，合并成段
runs = []
i = 0
while i < len(a):
    if a[i] != b[i]:
        j = i
        while j < len(a) and a[j] != b[j]:
            j += 1
        runs.append((i, j))
        i = j
    else:
        i += 1

print(f"不同区间数: {len(runs)}")
SECT = 2048
for (s, e) in runs[:40]:
    lba = s // SECT
    off_in = s % SECT
    print(f"  偏移 {s:#010x}..{e:#010x}  (len {e-s})  "
          f"扇区 {lba} 内偏移 {off_in}")
    print(f"    A: {a[s:min(e, s+48)]!r}")
    print(f"    B: {b[s:min(e, s+48)]!r}")
if len(runs) > 40:
    print(f"  ... 还有 {len(runs)-40} 段")
