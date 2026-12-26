#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""扫描 C 源里出现在字符串字面量中的非 ASCII 字符。

控制台是 CP437，非 ASCII 会被打成 '?'（见 kernel/console.c 的 utf8_to_cp437）。
所以「用户可见的字符串」必须是纯 ASCII —— 这个脚本把违规行全找出来。

用法: python tools/_scan_nonascii.py user/apps/reyfm.c [more.c ...]
"""
import re
import sys

STR = re.compile(r'"((?:[^"\\]|\\.)*)"')


def scan(path):
    hits = []
    with open(path, encoding="utf-8") as fp:
        for ln, line in enumerate(fp.read().split("\n"), 1):
            stripped = line.lstrip()
            # 整行注释直接跳过
            if stripped.startswith(("*", "/*", "//")):
                continue
            for m in STR.finditer(line):
                text = m.group(1)
                nonascii = [c for c in text if ord(c) > 127]
                if nonascii:
                    hits.append((ln, text, "".join(sorted(set(nonascii)))))
                    break
    return hits


def main():
    total = 0
    for path in sys.argv[1:]:
        hits = scan(path)
        total += len(hits)
        print(f"=== {path}: {len(hits)} 处 ===")
        for ln, text, chars in hits:
            print(f"  {ln:5d}  [{chars}]  {text}")
        print()
    print(f"合计 {total} 处非 ASCII 字符串字面量")


if __name__ == "__main__":
    main()
