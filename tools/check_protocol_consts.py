#!/usr/bin/env python3
"""比对 docs/protocol.md 与 include/common/protocol.h 的数值常量。

方案 §2.2 的约束：「文档与头文件数值不一致即视为 bug，CI 或脚本需比对」。
这个脚本就是那条约束的执行者：退出码 = 不一致项数（0 = 全部一致）。

只比对**数值**（长度常量、CRC 参数），不比对文字描述——文字靠评审，数字靠脚本。
"""
from __future__ import annotations

import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
HEADER = ROOT / "include" / "common" / "protocol.h"
DOC = ROOT / "docs" / "protocol.md"

# 期望在两边都能找到的常量（名字 -> 文档里的呈现方式）
EXPECT_CONST = ["kHeaderLen", "kTrailerLen", "kMaxPayload", "kMaxFrameLen", "kRxBufferCap"]
EXPECT_CRC = {"poly": "kCrcPoly", "init": "kCrcInit"}


def cpp_constants(text: str) -> dict[str, int]:
    """抽出 inline constexpr 的整数常量，支持 a + b + c 形式的简单推导。"""
    raw: dict[str, str] = {}
    for m in re.finditer(r"inline\s+constexpr\s+\w+\s+(k\w+)\s*=\s*([^;]+);", text):
        raw[m.group(1)] = m.group(2).strip()

    out: dict[str, int] = {}
    for name, expr in raw.items():
        if re.fullmatch(r"0[xX][0-9A-Fa-f]+|\d+", expr):
            out[name] = int(expr, 0)

    changed = True
    while changed:
        changed = False
        for name, expr in raw.items():
            if name in out:
                continue
            parts = [p.strip() for p in expr.split("+")]
            if parts and all(p in out for p in parts):
                out[name] = sum(out[p] for p in parts)
                changed = True
    return out


def md_length_table(text: str) -> dict[str, int]:
    """解析 '## 3. 长度定义' 那张表：| `kHeaderLen` | 10 | ... |"""
    out: dict[str, int] = {}
    for line in text.splitlines():
        m = re.match(r"^\|\s*`?(k\w+)`?\s*\|\s*(\d+)\s*\|", line)
        if m:
            out[m.group(1)] = int(m.group(2))
    return out


def md_crc_table(text: str) -> dict[str, int]:
    """解析 CRC 参数表：| poly | `0x1021` |"""
    out: dict[str, int] = {}
    for key in EXPECT_CRC:
        m = re.search(rf"^\|\s*{key}\s*\|\s*`?(0[xX][0-9A-Fa-f]+|\d+)`?\s*\|", text, re.M)
        if m:
            out[key] = int(m.group(1), 0)
    return out


def main() -> int:
    for p in (HEADER, DOC):
        if not p.exists():
            print(f"缺少文件：{p}", file=sys.stderr)
            return 1

    hdr = cpp_constants(HEADER.read_text(encoding="utf-8"))
    md_text = DOC.read_text(encoding="utf-8")
    md_len = md_length_table(md_text)
    md_crc = md_crc_table(md_text)

    rows: list[tuple[str, str, str, bool]] = []

    for name in EXPECT_CONST:
        h = hdr.get(name)
        d = md_len.get(name)
        ok = h is not None and d is not None and h == d
        rows.append((name, "—" if h is None else str(h), "—" if d is None else str(d), ok))

    for key, cname in EXPECT_CRC.items():
        h = hdr.get(cname)
        d = md_crc.get(key)
        ok = h is not None and d is not None and h == d
        rows.append(
            (f"crc.{key} ({cname})",
             "—" if h is None else f"0x{h:04X}",
             "—" if d is None else f"0x{d:04X}",
             ok)
        )

    bad = [r for r in rows if not r[3]]
    print(f"协议常量比对：{HEADER.relative_to(ROOT)}  vs  {DOC.relative_to(ROOT)}")
    print(f"{'常量':<24}{'头文件':>8}{'文档':>8}  结果")
    for name, h, d, ok in rows:
        print(f"{name:<24}{h:>8}{d:>8}  {'OK' if ok else 'MISMATCH'}")
    print(f"\n不一致项：{len(bad)}")
    return len(bad)


if __name__ == "__main__":
    sys.exit(main())
