#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""把 C/asm 源里的字符串字面量按「整条映射」替换成 ASCII 英文。

为什么不用子串替换：
    ``Rey -> ReyNux`` 那次已经吃过一次亏 —— 顺序替换会自己吃自己
    （先 REY_ -> REYNUX_，再 REY -> REYNUX 时会命中刚生成的 REYNUX_ 里的 REY，
    得到 REYNUXNIX_）。所以这里**只按整条字面量**匹配：解码 → 查表 → 重新编码，
    一条字面量要么整条被替换，要么原样不动。

为什么按「解码后的文本」当键：
    ``"\\n"`` 在源码里是两个字符，写成 JSON 键要再套一层转义，极易写错。
    本工具先把字面量解码成真实字符串（``\\n`` 变成真正的换行），用**真实文本**
    当键；写回时再编码成 C 字面量。映射表因此可以人肉核对。

用法：
    python tools/_i18n.py --dump  <files...>   # 打印所有含非 ASCII 的字面量（可读形式）
    python tools/_i18n.py --dry   <files...>   # 只报告会改成什么，不落盘
    python tools/_i18n.py --apply <files...>   # 真正改写
    python tools/_i18n.py --lines --apply <map.json>...   # 按行号改写（推荐）

两种映射方式：

A. 按「整条原文」映射（--dry/--apply）
   映射表：tools/_i18n_map*.json  {"<原文>": "<英文>", ...}
   按源文件分片（一片一个 JSON），运行时全部合并。

B. 按「文件:行号」映射（--lines，推荐）
   映射表：{"<相对路径>": {"<行号>": "<英文>" 或 ["<英文1>","<英文2>"]}}
   行号是**改之前的**行号（同一文件一次性替换，行号不会中途漂移）；
   一行上有多条非 ASCII 字面量时用数组，按出现顺序对应。
   为什么要有这一路：中文原文当键意味着每次都得**原样重打一遍中文**，
   一个标点打岔（,vs、, —— vs —）就对不上，而且对不上时悄无声息。
   按行号则完全不用碰中文，键是直接从 dump 里抄来的数字。
"""
import json
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOLS = os.path.dirname(os.path.abspath(__file__))
MAP_GLOB = "_i18n_map"

# 映射表按文件分片：tools/_i18n_map*.json 全部合并。
# 为什么不写成一个大 JSON：这个工程有 400+ 条文案，一个文件每次加几条都要
# 整体重写一遍，既费事又容易在覆盖时丢条目。分片后每个源文件一片，
# 改哪片碰哪片，合并顺序无关（键不重复；真重复了后面覆盖前面，也只在
# 同一片内部才会发生，不会跨片误伤）。

# 一个字符串字面量：双引号 + 任意非引号/转义序列。
# 注意 C 里相邻字面量 "a" "b" 会被拼接，但本工具不处理那种写法 ——
# 项目里也没有，真遇到会在 --dump 里露出来。
LIT = re.compile(r'"((?:[^"\\]|\\.)*)"')

_SIMPLE = {"n": "\n", "t": "\t", "r": "\r", "0": "\0", "\\": "\\", '"': '"', "'": "'"}
_ENC = {"\\": "\\\\", '"': '\\"', "\n": "\\n", "\t": "\\t", "\r": "\\r", "\0": "\\0"}


def decode(inner):
    """C 字面量内部文本 -> 真实字符串。"""
    out = []
    i = 0
    while i < len(inner):
        c = inner[i]
        if c == "\\" and i + 1 < len(inner):
            n = inner[i + 1]
            if n in _SIMPLE:
                out.append(_SIMPLE[n])
                i += 2
                continue
            if n == "x":                       # \xNN
                j = i + 2
                h = ""
                while j < len(inner) and inner[j] in "0123456789abcdefABCDEF" and len(h) < 2:
                    h += inner[j]
                    j += 1
                if h:
                    out.append(chr(int(h, 16)))
                    i = j
                    continue
            out.append(n)                      # 未知转义：原样保留后一个字符
            i += 2
            continue
        out.append(c)
        i += 1
    return "".join(out)


def encode(s):
    """真实字符串 -> C 字面量内部文本。"""
    out = []
    for ch in s:
        if ch in _ENC:
            out.append(_ENC[ch])
        elif ord(ch) < 0x20:
            out.append("\\x%02x" % ord(ch))
        else:
            out.append(ch)
    return "".join(out)


def has_nonascii(inner):
    return any(ord(c) > 127 for c in decode(inner))


def comment_mask(text, asm=False):
    """标出哪些字节位置落在注释里。

    注释不参与编译，里面的引号只是文字，不该被当成待翻译的字面量
    （pkg.c 的 /* 里面到底是什么 *​/ 这种说明就会被误抓）。所以先扫一遍注释
    与字符串边界：is_asm 时额外把 ';' 当行注释、并把单引号当字符串定界符。
    """
    mask = bytearray(len(text))
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            while i < n and text[i] != "\n":
                mask[i] = 1
                i += 1
        elif (c == ";" and asm) or (c == "#" and asm):
            while i < n and text[i] != "\n":
                mask[i] = 1
                i += 1
        elif c == "/" and i + 1 < n and text[i + 1] == "*":
            mask[i] = 1
            i += 1
            mask[i] = 1
            i += 1
            while i < n and not (text[i] == "*" and i + 1 < n and text[i + 1] == "/"):
                mask[i] = 1
                i += 1
            for _ in range(2):
                if i < n:
                    mask[i] = 1
                    i += 1
        elif c == "'":
            # 字符常量也要跳过：C 里合法存在 '"' 这种「单引号包着双引号」的写法，
            # 不跳的话会把后面整段代码当成一个字符串字面量（console.c 上实测过，
            # 吐出一个 2000 字的假字面量）。
            i += 1
            while i < n and text[i] != "'":
                if text[i] == "\\":
                    i += 1
                i += 1
            i += 1
        elif c == '"':
            i += 1
            while i < n and text[i] != '"':
                if text[i] == "\\":
                    i += 1
                i += 1
            i += 1
        else:
            i += 1
    return mask


def literals(text):
    return list(LIT.finditer(text))


def load_map():
    """合并 tools/_i18n_map*.json 的所有分片。"""
    table = {}
    shards = sorted(f for f in os.listdir(TOOLS)
                    if f.startswith(MAP_GLOB) and f.endswith(".json"))
    for name in shards:
        path = os.path.join(TOOLS, name)
        with open(path, encoding="utf-8") as fp:
            shard = json.load(fp)
        dup = set(shard) & set(table)
        if dup:
            print("  [warn] %s 与前面的分片有 %d 条重复键，后者覆盖前者"
                  % (name, len(dup)))
        table.update(shard)
    return table


def process(path, mode, table):
    asm = os.path.splitext(path)[1].lower() in (".asm", ".inc", ".s")
    with open(path, encoding="utf-8") as fp:
        text = fp.read()
    mask = comment_mask(text, asm=asm)
    # asm 里 db '...' 用的是单引号，也一并认。
    # 字面量里不允许出现**裸换行**：C 的字符串只能靠反斜杠续行接下一行，
    # 一旦正则允许跨行，词法一旦失步就会吐出一个几百字的假字面量。
    pat = re.compile(r'"((?:[^"\\\n]|\\.)*)"' + (r"|'((?:[^'\\\n]|\\.)*)'" if asm else ""))
    hits = 0
    missing = []
    pieces = []
    last = 0
    for m in pat.finditer(text):
        if mask[m.start()]:
            continue                            # 注释里的引号，不算文案
        inner = m.group(1) if m.group(1) is not None else m.group(2)
        if not has_nonascii(inner):
            continue
        hits += 1
        src = decode(inner)
        if src in table:
            dst = table[src]
            pieces.append(text[last:m.start()])
            pieces.append(m.group(0)[0] + encode(dst) + m.group(0)[0])
            last = m.end()
            if mode == "dry":
                print("  ~ %s:%d" % (os.path.relpath(path, ROOT), text.count("\n", 0, m.start()) + 1))
                print("      - %s" % repr(src))
                print("      + %s" % repr(dst))
        else:
            missing.append((text.count("\n", 0, m.start()) + 1, src))
            if mode == "dump":
                print("  %s:%d  %s" % (os.path.relpath(path, ROOT),
                                       text.count("\n", 0, m.start()) + 1, repr(src)))
    pieces.append(text[last:])
    if mode == "apply" and last:
        with open(path, "w", encoding="utf-8", newline="") as fp:
            fp.write("".join(pieces))
    return hits, missing


LITPAT_C = r'"((?:[^"\\\n]|\\.)*)"'
LITPAT_ASM = LITPAT_C + r"|'((?:[^'\\\n]|\\.)*)'"

# printf 转换说明：%[-+ #0][宽度][.精度][长度]转换符。
# 只关心「有几个、什么类型、什么顺序」，宽度/精度是否一致不影响正确性，
# 但类型错位（%d 配 %s）会当场崩，所以拿来当硬校验。
_SPEC = re.compile(r"%[-+ #0]*[0-9*]*(?:\.[0-9*]+)?(?:hh|h|ll|l|j|z|t|L)?[diouxXeEfFgGaAcspn]")


def specs(s):
    return _SPEC.findall(s.replace("%%", ""))


def _litpat(asm):
    return re.compile(LITPAT_ASM if asm else LITPAT_C)


def apply_bylines(mapping, mode):
    """按行号替换。mapping: {"相对路径": {"行号": 英文 | [英文,...]}}"""
    total = 0
    problems = []
    for rel in sorted(mapping):
        lines = mapping[rel]
        path = os.path.join(ROOT, rel.replace("/", os.sep))
        if not os.path.exists(path):
            problems.append((rel, 0, "", "源文件不存在"))
            continue
        asm = os.path.splitext(path)[1].lower() in (".asm", ".inc", ".s")
        with open(path, encoding="utf-8", newline="") as fp:
            text = fp.read()
        mask = comment_mask(text, asm=asm)
        pat = _litpat(asm)
        want = {}
        for ln, val in lines.items():
            want[int(ln)] = list(val) if isinstance(val, list) else [val]
        took = {}
        pieces = []
        last = 0
        nfile = 0
        for m in pat.finditer(text):
            if mask[m.start()]:
                continue
            inner = m.group(1) if m.group(1) is not None else m.group(2)
            if not has_nonascii(inner):
                continue
            ln = text.count("\n", 0, m.start()) + 1
            if ln not in want:
                problems.append((rel, ln, decode(inner), "该行没有翻译条目"))
                continue
            idx = took.get(ln, 0)
            if idx >= len(want[ln]):
                problems.append((rel, ln, decode(inner), "本行字面量比翻译条目多"))
                continue
            took[ln] = idx + 1
            dst = want[ln][idx]
            src = decode(inner)
            if specs(src) != specs(dst):
                problems.append((rel, ln, "%r <=> %r" % (src, dst),
                                 "格式说明符不一致：%s vs %s"
                                 % (specs(src), specs(dst))))
                continue                       # 宁可不改，也不能改错
            if mode == "dry":
                print("  %s:%d" % (rel, ln))
                print("      - %r" % decode(inner))
                print("      + %r" % dst)
            q = m.group(0)[0]
            pieces.append(text[last:m.start()])
            pieces.append(q + encode(dst) + q)
            last = m.end()
            nfile += 1
            total += 1
        for ln in sorted(want):
            for k in range(took.get(ln, 0), len(want[ln])):
                problems.append((rel, ln, want[ln][k], "本行已无对应字面量（多写了条目）"))
        pieces.append(text[last:])
        if mode == "apply" and last:
            with open(path, "w", encoding="utf-8", newline="") as fp:
                fp.write("".join(pieces))
        print("  %-38s %3d 处已替换" % (rel, nfile))
    print("\n合计替换 %d 处" % total)
    if problems:
        print("⚠ %d 个问题：" % len(problems))
        for rel, ln, s, why in problems[:200]:
            print("  %s:%s  %r  <- %s" % (rel, ln, s, why))
    else:
        print("无遗留问题。")
    return len(problems)


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        sys.exit(1)
    mode = sys.argv[1].lstrip("-")            # --apply -> apply
    if mode == "lines":
        sub = sys.argv[2].lstrip("-")
        if sub not in ("apply", "dry"):
            print(__doc__)
            sys.exit(1)
        mapping = {}
        for mp in sys.argv[3:]:
            with open(mp, encoding="utf-8") as fp:
                shard = json.load(fp)
            for k, v in shard.items():
                mapping.setdefault(k, {}).update(v)
        sys.exit(1 if apply_bylines(mapping, sub) else 0)
    if mode not in ("dump", "dry", "apply"):
        print(__doc__)
        sys.exit(1)
    paths = sys.argv[2:]
    table = load_map()
    total = 0
    allmissing = []
    for p in paths:
        hits, missing = process(p, mode, table)
        total += hits
        allmissing += [(os.path.relpath(p, ROOT), ln, s) for ln, s in missing]
        if mode == "apply" and hits:
            print("  %-34s %3d 处含非 ASCII，其中 %d 处已替换"
                  % (os.path.relpath(p, ROOT), hits, hits - len(missing)))
    if mode != "dump":
        print("\n合计 %d 处含非 ASCII" % total)
        if allmissing:
            print("仍未映射 %d 处：" % len(allmissing))
            for f, ln, s in allmissing[:400]:
                print("  %s:%d  %s" % (f, ln, repr(s)))
            if len(allmissing) > 400:
                print("  ...（还有 %d 处）" % (len(allmissing) - 400))
        else:
            print("全部已映射。")


if __name__ == "__main__":
    main()
