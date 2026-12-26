#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
全镜像可复现性检查 —— 同一份输入连跑 N 次，产出的 release/img/iso 必须逐字节一致。

为什么值得单独一个脚本：可复现性是"安装器能校验它写下的东西"的前提。
只要构建里有任何一处 os.urandom / 时间戳 / dict 迭代序 / 临时路径泄漏进产物，
字节就会漂，而这个漂移**平时完全看不出来**（编译通过、能启动、功能正常），
只有在拿两次构建做 diff 时才暴露 —— 那时已经晚了几十次构建。

用法：
    python tools/repro.py            # 默认 2 次全量构建
    python tools/repro.py --times 3
"""
import hashlib
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
PY = sys.executable


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def main():
    times = 2
    for i, a in enumerate(sys.argv):
        if a == "--times":
            times = int(sys.argv[i + 1])

    targets = ["reyaios-8.2.img", "reyaios-8.2.iso", "initrd.tar",
               "reynux.bin", "stage2.bin", "stage2_iso.bin", "uefi.efi",
               "mbr.bin", "ap_trampoline.bin"]

    runs = []
    for n in range(times):
        print(f"=== 构建第 {n + 1}/{times} 次 ===", flush=True)
        env = dict(os.environ)
        env["REYNUX_FORCE"] = "1"        # 强制全量重编，否则第二次会全 [skip]
        r = subprocess.run([PY, os.path.join(ROOT, "build_reyai.py")],
                           cwd=ROOT, capture_output=True, text=True,
                           encoding="utf-8", errors="replace", env=env)
        if r.returncode != 0:
            print(r.stdout[-3000:])
            print(r.stderr[-3000:])
            return 1
        digest = {}
        for t in targets:
            p = os.path.join(BUILD, t)
            digest[t] = sha256(p) if os.path.exists(p) else "(缺失)"
        runs.append(digest)

    print()
    print("=== 对比 ===")
    base = runs[0]
    ok = True
    for t in targets:
        vals = [r[t] for r in runs]
        same = len(set(vals)) == 1
        ok = ok and same
        mark = "一致" if same else "**不一致**"
        print(f"  {t:22s} {vals[0][:16]}  {mark}")
        if not same:
            for i, v in enumerate(vals):
                print(f"      run{i+1}: {v[:32]}")

    print()
    if ok:
        print(f"[repro] 通过：{times} 次构建的 {len(targets)} 个产物逐字节一致")
        return 0
    print(f"[repro] **失败**：有产物在 {times} 次构建之间不一致")
    return 1


if __name__ == "__main__":
    sys.exit(main())
