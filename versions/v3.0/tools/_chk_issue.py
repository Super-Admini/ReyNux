#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""校验 user/init/init.c 里那份「内建兜底横幅」与 tools/banner.py 逐字节一致。

为什么必须有这个检查：
    /etc/issue（正常路径）与 init 的内建兜底（读不到 /etc/issue 时用）是同一段
    文案的**两份手抄**。tools/verify.py 的注释一直声称"那两份必须说同样的话"，
    但实际只比了 build/etc/issue 与 banner.py —— 兜底那份从来没被比过。
    结果它已经悄悄漂移了：少了 "(SMART SMP)"、少了 "(~42)"、内存还写着 256GB。

用法：
    python tools/_chk_issue.py            # 只检查，不一致就非零退出
    python tools/_chk_issue.py --emit     # 打印正确的 C 字面量块（可直接贴回去）
    python tools/_chk_issue.py --patch    # 直接改写 init.c
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import banner as _banner                                    # noqa: E402

INIT_C = os.path.join(ROOT, "user", "init", "init.c")
DECL = "static const char *DEF_ISSUE ="


def c_strings(text):
    """取出一段 C 代码里所有字符串字面量的值并拼接。

    够用就行：本文件里的字面量不含转义引号，只有 \\n。
    """
    out = []
    for m in re.finditer(r'"((?:[^"\\]|\\.)*)"', text):
        s = m.group(1)
        s = s.replace("\\n", "\n").replace("\\t", "\t").replace('\\"', '"')
        s = s.replace("\\\\", "\\")
        out.append(s)
    return "".join(out)


def extract(path):
    text = open(path, encoding="utf-8").read()
    i = text.find(DECL)
    if i < 0:
        raise SystemExit("找不到 %r" % DECL)
    j = text.find("\n;", i)
    if j < 0:
        j = text.find(";", i)
    return text[i:j + 1]


def emit():
    lines = _banner.banner_text(**_banner.shipped_kwargs()).split("\n")[:-1]
    body = []
    for ln in lines:
        esc = ln.replace("\\", "\\\\").replace('"', '\\"')
        body.append('    "%s\\n"' % esc)
    return DECL + "\n" + "\n".join(body) + "\n    ;"


def main():
    want = _banner.banner_text(**_banner.shipped_kwargs())
    got = c_strings(extract(INIT_C))
    if "--emit" in sys.argv:
        print(emit())
        return 0
    if "--patch" in sys.argv:
        text = open(INIT_C, encoding="utf-8").read()
        old = extract(INIT_C)
        if old not in text:
            raise SystemExit("定位失败，未做修改")
        open(INIT_C, "w", encoding="utf-8", newline="").write(
            text.replace(old, emit(), 1))
        print("已改写 user/init/init.c 的 DEF_ISSUE")
        return 0
    if got == want:
        print("  [ok]   init.c 内建横幅与 banner.py 逐字节一致（%d 字节）" % len(want))
        return 0
    print("  [FAIL] init.c 内建横幅与 banner.py 不一致")
    print("         banner.py = %d 字节, init.c = %d 字节" % (len(want), len(got)))
    for i, (a, b) in enumerate(zip(want.split("\n"), got.split("\n"))):
        if a != b:
            print("         第 %d 行:" % (i + 1))
            print("           banner.py: %r" % a)
            print("           init.c   : %r" % b)
    wn, gn = want.split("\n"), got.split("\n")
    if len(wn) != len(gn):
        print("         行数也不同: banner.py %d 行, init.c %d 行" % (len(wn), len(gn)))
    return 1


if __name__ == "__main__":
    sys.exit(main())
