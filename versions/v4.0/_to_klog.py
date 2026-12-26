#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
把内核里 `kprintf("[tag] ...")` 形式的**内部诊断**改成 `klog(7, ...)`，
让默认日志级别（4）下开机屏幕保持干净。

为什么用脚本而不是逐个手改：47 处、14 个文件，手改必然漏几个，
而"漏了哪一个"没有任何提示 —— 屏幕上看只是"多了一行"，
很容易被当成正常的。脚本改完可以直接 grep 复核。

判定规则（保守，宁可漏改不可错改）：
  * 只改形如  kprintf("[xxx] ...")  的行 —— 方括号标签是"内核内部状态转储"
    的既有约定，凡是这种前缀都不是给最终用户看的内容。
  * **不动**任何不含 "[标签]" 的 kprintf —— 品牌横幅、登录提示、
    panic 信息都在这一类，它们必须始终可见。
  * 不动 klog 自己。
"""
import re
import os

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# 多行 kprintf 也要处理：以 kprintf("[tag] ... 开头，参数可能续到下一行。
# 这里只替换"起首的 kprintf(  → klog(7, "，续行不动 —— 因为续行是参数，
# 语法上贴着 kprintf 的调用，替换起首就够了。
PAT = re.compile(r'(?<![\w.])kprintf\((\s*)("\[)')

def process(path):
    with open(path, "r", encoding="utf-8") as f:
        src = f.read()
    if "kprintf(" not in src:
        return 0, src
    out = []
    n = 0
    for line in src.split("\n"):
        m = PAT.search(line)
        if m and not line.lstrip().startswith("*") and \
           not line.lstrip().startswith("//"):
            line = PAT.sub(lambda mm: f'klog(7,{mm.group(1)}{mm.group(2)}',
                           line, count=1)
            n += 1
        out.append(line)
    return n, "\n".join(out)

def main():
    total = 0
    for dp, _dn, fn in os.walk(ROOT):
        if ".git" in dp or "build" in dp:
            continue
        for f in fn:
            if not f.endswith(".c"):
                continue
            p = os.path.join(dp, f)
            n, new = process(p)
            if n:
                with open(p, "w", encoding="utf-8", newline="\n") as fh:
                    fh.write(new)
                rel = os.path.relpath(p, ROOT)
                print(f"  {rel:32s} {n} 处")
                total += n
    print(f"共替换 {total} 处")

if __name__ == "__main__":
    main()
