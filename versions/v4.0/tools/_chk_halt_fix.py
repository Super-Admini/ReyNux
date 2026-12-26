#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""静态取证：确认引导器各失败路径的收尾已经从裸 `hlt` 改成安全形式。

- 实模式两处（boot/mbr.asm、stage2 的 fail16）应为 `sti; hlt; jmp $-2`
  —— IF=1 的 HLT 不会被 VMware 判成"客户机禁用了 CPU"。
- 8.2 起 stage2 里**不再有** 32 位保护模式的 fail32（载荷读取搬回实模式后，
  引导器没有"在保护模式里失败"的路径），所以这里改成正向断言：
  忙等 `jmp $`（EB FE）必须**一个都没有**。见 README「引导器失败路径的收尾」。
"""
import os
import re

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def find(data, pat):
    return [hex(m.start()) for m in re.finditer(re.escape(pat), data)]


def main():
    iso = open(os.path.join(ROOT, "build", "reyaios-8.2.iso"), "rb").read()
    stage2 = iso[33 * 2048:33 * 2048 + 8704]
    img = open(os.path.join(ROOT, "build", "reyaios-8.2.img"), "rb").read()
    mbr = img[:512]

    checks = [
        ("stage2 fail16  sti;hlt; jmp $-2", stage2, b"\xfb\xf4\xeb\xfc", True),
        ("stage2 fail32 忙等 jmp $", stage2, b"\xeb\xfe", False),   # 8.2 起不该有
        ("mbr    .halt   sti;hlt; jmp $-2", mbr, b"\xfb\xf4\xeb\xfc", True),
    ]
    ok = True
    for name, data, pat, want in checks:
        offs = find(data, pat)
        good = bool(offs) == want
        if not good:
            ok = False
        note = "" if want else "（8.2 起应为 0 处）"
        print(f"  [{'OK ' if good else 'MISS'}] {name:34} "
              f"{pat.hex(' '):<12} {offs}{note}")

    sti_hlt = find(stage2, b"\xfb\xf4")
    print(f"  [info] stage2 里 sti;hlt 共 {len(sti_hlt)} 处：{sti_hlt}")
    print("\n=== 结果:", "通过" if ok else "失败", "===")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
