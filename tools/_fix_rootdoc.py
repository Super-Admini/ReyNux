#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""把 build_reyai.py 里进镜像的文本资源改成英文（带断言，改不到就报错）。

单独写成脚本的原因：这些是**多行中文块**，用编辑器逐条替换时出现过
"报成功但内容没变"的情况（文件被并发重写）。这里用精确子串替换 +
`assert` 断言替换确实发生，改不到就非零退出，不会静默漏改。

幂等：已经是英文时，第 2 次运行会因为找不到中文原文而报 "skip"（不是错误）。
"""
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TARGET = os.path.join(ROOT, "build_reyai.py")

PATCHES = [
    # ---- /etc/fstab --------------------------------------------------
    ('        "# ReyaiOS 目前只有一个内存文件系统（ramfs），由内核在启动时挂载。\\n"\n'
     '        "# 这份表是给用户看的说明，不是挂载配置 —— 保留了它是因为每个\\n"\n'
     '        "# 类 Unix 系统都该有它，而且 /etc/fstab 缺席会让很多脚本困惑。\\n"\n',

     '        "# ReyaiOS currently has a single in-memory filesystem (ramfs), mounted by\\n"\n'
     '        "# the kernel at boot. This table is documentation for the reader, not mount\\n"\n'
     '        "# configuration -- it is kept because every Unix-like system should have one,\\n"\n'
     '        "# and a missing /etc/fstab confuses a lot of scripts.\\n"\n'),

    # ---- /root/README ------------------------------------------------
    ('        f"这是 {PRODUCT} {VERSION} 的 root 家目录。\\n"\n'
     '        "试试：\\n"\n'
     '        "  notepad hello.txt    写点东西（Ctrl+S 保存，Ctrl+Q 退出）\\n"\n'
     '        "  cat hello.txt        读回来\\n"\n'
     '        "  pkg repo             看看仓库里有什么可装\\n"\n'
     '        "  pkg install calc     装一个计算器\\n"\n'
     '        "  fm                   打开文件管理器\\n")',

     '        f"This is the root home directory of {PRODUCT} {VERSION}.\\n"\n'
     '        "Try:\\n"\n'
     '        "  notepad hello.txt    write something (Ctrl+S saves, Ctrl+Q quits)\\n"\n'
     '        "  cat hello.txt        read it back\\n"\n'
     '        "  pkg repo             see what is available to install\\n"\n'
     '        "  pkg install calc     install a calculator\\n"\n'
     '        "  fm                   open the file manager\\n")'),

    # ---- /home/user/README -------------------------------------------
    ('        "这是普通用户的家目录。\\n")',
     '        "This is the normal user\'s home directory.\\n")'),
]


def main():
    text = open(TARGET, encoding="utf-8", newline="").read()
    changed = 0
    for old, new in PATCHES:
        if new in text:
            print("  [skip] 已经是英文，跳过一条")
            continue
        if old not in text:
            print("  [FAIL] 找不到待替换的中文块：%r ..." % old[:40])
            return 1
        assert text.count(old) == 1, "待替换块不唯一: %r" % old[:40]
        text = text.replace(old, new, 1)
        changed += 1
    if changed:
        open(TARGET, "w", encoding="utf-8", newline="").write(text)
    print("  [ok]   替换 %d 条，build_reyai.py 已更新" % changed)

    # 复查：这些中文不该再出现
    left = ["内存文件系统（ramfs），由内核", "的 root 家目录", "这是普通用户的家目录"]
    text2 = open(TARGET, encoding="utf-8", newline="").read()
    bad = [s for s in left if s in text2]
    if bad:
        print("  [FAIL] 仍有残留: %s" % bad)
        return 1
    print("  [ok]   残留复查通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())
