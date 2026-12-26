#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""静态取证：交付 ISO 里的 stage2，失败时**屏幕和串口都能看到原因**。

历史（这份脚本原来的样子）：8.1 的 `fail32` 在保护模式里手写 `0xB8000`
偏移把失败文本刷到屏幕上，本脚本按机器码核对那两个立即数
（`0xB8E60` / `0xB8F00`）确实在交付物里。8.2 把载荷读取搬回实模式后，
**整个 `fail32` 连同那段手写 VGA 代码一起删掉了** —— 引导器不再有"在保护
模式里失败"的路径，所以原来的核对目标已不存在。

但"失败必须看得见"这条要求还在，只是换了实现：`fail16` 用 BIOS 的
`int 10h`（`mov ah,0x0E` 电传打字）往当前光标写，同时写串口。这比手写
`0xB8000` 偏移更稳 —— 不用自己管滚动、光标位置和换行。

所以本脚本改成核对**交付产物里**这几件事：
  1. `fail16` 的 VGA 路径存在：`B4 0E`（mov ah,0x0E）+ `CD 10`（int 0x10）；
  2. 手写 `0xB8000` 的立即数**已消失**（`BF 60 8E 0B 00` / `BF 00 8F 0B 00`）；
  3. 停机是 `sti; hlt`（`FB F4`），不是裸 `hlt`；
  4. 交付的 stage2 里没有硬编码 ATA/ATAPI 端口（`BA F0 01` / `BA 70 01`）。

`tools/verify.py` 里已经有更完整的同类检查（`v_stage2()`），这份脚本留着
是因为它直接从**最终交付的 ISO** 里切 `biosboot.img` 出来核对 —— 校验对象
是交付物本身，不是 `build/` 下的中间文件。
"""
import os
import re

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ISO = os.path.join(ROOT, "build", "reyaios-8.2.iso")
BOOT_RBA = 33 * 2048
SIZE = 8704


def main():
    if not os.path.exists(ISO):
        print(f"先构建：{ISO} 不存在")
        return 1
    iso = open(ISO, "rb").read()
    img = iso[BOOT_RBA:BOOT_RBA + SIZE]
    out = os.path.join(ROOT, "build", "_stage2_iso_real.bin")
    open(out, "wb").write(img)
    print(f"从交付 ISO 切出 biosboot.img：{len(img)} 字节 -> {out}")

    # 期望存在的（want=True）/ 期望消失的（want=False）
    checks = [
        ("fail16 的 VGA 电传打字 int 10h", b"\xb4\x0e", True),
        ("VGA int 0x10 调用", b"\xcd\x10", True),
        ("停机收尾 sti; hlt", b"\xfb\xf4", True),
        ("手写 0xB8000 第23行（8.1 遗留）", b"\xbf\x60\x8e\x0b\x00", False),
        ("手写 0xB8000 第24行（8.1 遗留）", b"\xbf\x00\x8f\x0b\x00", False),
        ("硬编码 ATAPI 端口 mov dx,0x170", b"\xba\x70\x01", False),
        ("硬编码 ATA 端口 mov dx,0x1F0", b"\xba\xf0\x01", False),
    ]
    ok = True
    for name, pat, want in checks:
        offs = [hex(m.start()) for m in re.finditer(re.escape(pat), img)]
        good = bool(offs) == want
        if not good:
            ok = False
        tag = "应存在" if want else "应消失"
        print(f"  [{'OK ' if good else 'MISS'}] {name:34} "
              f"{pat.hex(' '):<14} {tag}，实测 {offs}")

    print("\n=== 结果:", "通过" if ok else "失败", "===")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
