#!/usr/bin/env python3
"""文档一致性检查：README 声称的产物/数字，是否还能在仓库里对上。

三件事：
  1. README 里用反引号引用的相对路径必须存在（防止目录树写「verify_stage1~6.sh」这种漂移）；
  2. 所有 Markdown 表格在同一块内列数一致（`\\|` 转义不算分隔符）；
  3. 几组必须跨文档一致的数字（单测总数、inline 倍数、多 Reactor 伸缩比、修复后 QPS）
     + 声称的修复必须真的在当前代码里 + 长稳基线与 HANDOFF 对得上

退出码 = 不一致项数（0 才算过）。不做「语义正确」判断，只抓机械漂移。
"""
import glob
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DOCS = ["README.md"] + sorted(os.path.relpath(p, ROOT) for p in glob.glob(os.path.join(ROOT, "docs", "*.md")))
problems = []


def read(p):
    with open(os.path.join(ROOT, p), encoding="utf-8") as f:
        return f.read()


def present(p):
    return os.path.exists(os.path.join(ROOT, p))


def existing(paths):
    """`docs/stages/` 是本地过程记录（不入库）：在仓库/CI 里这些文件本来就不存在，
    依赖它们的检查要整体跳过，而不是报「找不到文件」。"""
    return [p for p in paths if present(p)]


# ---------- 1. README 引用的路径存在 ----------
readme = read("README.md")
refs = set(re.findall(r"`((?:docs|scripts|tests|tools|include|src|\.github)/[A-Za-z0-9_\-./]+)`", readme))
for r in sorted(refs):
    if not os.path.exists(os.path.join(ROOT, r)):
        problems.append(f"README 引用了不存在的路径：{r}")

# ---------- 2. 表格列数 ----------
for p in DOCS:
    lines = read(p).split("\n")
    block = []
    for i, line in enumerate(lines, 1):
        if line.startswith("|"):
            block.append((i, line.replace("\\|", "").count("|")))
        else:
            if len(block) > 1 and len({c for _, c in block}) > 1:
                problems.append(f"{p}:{block[0][0]} 起表格列数不一致 {sorted({c for _, c in block})}")
            block = []
    if len(block) > 1 and len({c for _, c in block}) > 1:
        problems.append(f"{p}:{block[0][0]} 起表格列数不一致 {sorted({c for _, c in block})}")

# ---------- 3. 跨文档数字 ----------
def find_one(pattern, where, label):
    """在 where 里抓一个数；抓不到记问题，抓到返回 int/float。"""
    m = re.search(pattern, read(where))
    if not m:
        problems.append(f"{where} 里找不到 {label}（期望能被正则 {pattern} 命中）")
        return None
    return m.group(1)


# 单测总数：README 两处口径（快速开始 / 测试）必须一致，且等于当前报告
pairs = set(re.findall(r"(\d+)\s*个(?:可执行)?测试[，,]\s*(\d+)\s*项断言", read("README.md")))
if len(pairs) > 1:
    problems.append(f"README 里单测口径不唯一（个/项）：{sorted(pairs)}")
m = (re.search(r"单测 \*\*(\d+) 个 / (\d+) 项", read("README.md"))
     or re.search(r"(\d+)\s*个测试[，,]\s*(\d+)\s*项断言", read("README.md")))
if not m:
    problems.append("README 里找不到单测数量（N 个测试，M 项断言）")
else:
    n_cases, total = int(m.group(1)), int(m.group(2))
    # 只跟「当前」报告比：stage6 是历史快照，允许写当时的 559（后面会跟括号说明）
    for doc in existing(["docs/stages/stage7-verify.md"]):
        mm = re.search(r"=\s*(\d+)\s*项", read(doc))
        if mm and int(mm.group(1)) != total:
            problems.append(f"单测总数不一致：README={total}，{doc}={mm.group(1)}")
    # README 的单测明细表逐项相加也应等于总数
    detail = re.findall(r"^\| \d \| `(\w+)`\((\d+)\)", read("README.md"), flags=re.M)
    if detail:
        s = sum(int(n) for _, n in detail)
        if s != total:
            problems.append(f"README 单测明细表相加={s}，但声明总数={total}")
        if len(detail) != n_cases:
            problems.append(f"README 单测明细表 {len(detail)} 个用例，但声明 {n_cases} 个")

# inline 倍数：README / HANDOFF / benchmark / interview 都写 4.87
for doc in existing(["README.md", "docs/stages/HANDOFF.md", "docs/benchmark.md", "docs/stages/interview-notes.md"]):
    vals = set(re.findall(r"(4\.\d\d)×", read(doc)))
    if len(vals) > 1:
        problems.append(f"{doc} 里 inline 倍数不唯一：{sorted(vals)}")

# 多 Reactor 伸缩比
for doc in existing(["README.md", "docs/stages/HANDOFF.md", "docs/benchmark.md", "docs/stages/stage7-verify.md"]):
    vals = set(re.findall(r"(2\.1\d)×", read(doc)))
    if len(vals) > 1:
        problems.append(f"{doc} 里多 Reactor 伸缩比不唯一：{sorted(vals)}")

# inline 加速比：统一为 4.87×（28 299 / 5 809，纯 HTTP、6 s x 5 轮、同参数）。
# architecture.md 曾写 5.3×，因为它不在任何数字检查列表里，一直没被发现。
for doc in ("README.md", "docs/architecture.md", "docs/benchmark.md"):
    text = read(doc)
    if re.search(r"5\.3\s*[×倍]", text):
        problems.append(f"{doc} 里 inline 加速比仍写 5.3×，应以 benchmark 的 4.87× 为准")
    if "4.87" not in text:
        problems.append(f"{doc} 里找不到 inline 加速比 4.87×")

# 修复后全链路 QPS：各文档必须至少出现一个有日志支撑的口径——
# 短窗 5 746.8（100/120 s 两轮）或长窗 6 181.5（1 800 s）。
# 不允许出现无日志支撑的 5 909 / 6 020.5（logs-index 记录的原始值为 5 696.1 / 5 797.5）
for doc in existing(["docs/benchmark.md", "docs/stages/HANDOFF.md", "docs/soak-24h.md", "docs/stages/acceptance.md"]):
    text = read(doc)
    if not re.search(r"5 746\.8|6 181\.5", text):
        problems.append(f"{doc} 里找不到修复后全链路 QPS（5 746.8 短窗 / 6 181.5 长窗）")
    stale = sorted(set(re.findall(r"5 909(?:\.0)?|6 020\.5", text)))
    if stale:
        problems.append(f"{doc} 里仍有无日志支撑的修复后 QPS：{stale}")

# 文档声称 drain_shm 修复时，当前工作副本的代码必须真的带着预检
# （历史提交里有、本地没有，曾经真的发生过）
gateway_src = read("src/net/gateway_main.cpp")
if "if (ring_.pending() == 0) return;" not in gateway_src:
    problems.append("src/net/gateway_main.cpp 缺少文档声称的 ring_.pending()==0 预检")

# README 不允许残留已过时的状态自相矛盾文案
for stale_text in ("阶段 8 / 9（未开始）", "仓库尚未初始化", "至今未 `git init`"):
    if stale_text in readme:
        problems.append(f"README 里残留过时状态文案：{stale_text}")

# 阶段报告必须给出结论行：阶段 1~7 用「失败项 N」，阶段 0 用「FAIL N / WARN N」
# （docs/stages/ 只留本地，仓库/CI 里没有这些文件，跳过）
for p in sorted(glob.glob(os.path.join(ROOT, "docs", "stages", "stage*-verify.md"))):
    rel = os.path.relpath(p, ROOT)
    body = read(rel)
    if "失败项" not in body and "FAIL" not in body:
        problems.append(f"{rel} 未写「失败项 / FAIL」结论")

# ---------- 4. logs 索引 ↔ HANDOFF §2.1 基线一致 ----------
# logs/ 在 .gitignore 里，原始日志不入库；docs/logs-index.md 是唯一还能说清「哪批是基线」的地方。
# 这里只校验文档之间的目录名对得上（目录是否存在属于运行时事实，要 ssh 才能证明）。
if not os.path.exists(os.path.join(ROOT, "docs", "logs-index.md")):
    problems.append("docs/logs-index.md 不存在（logs/ 不入库，这份索引丢了就再也说不清批次）")
else:
    idx = read("docs/logs-index.md")
    index_base = {}
    for m in re.finditer(r"^\| (\d) \| \[`stage\d-verify\.md`\]\([^)]*stage\d-verify\.md\) \| `(stage\d-\d{8}-\d{6})` \|", idx, re.M):
        index_base[int(m.group(1))] = m.group(2)

    # HANDOFF 是本地过程记录（不入库）：仓库/CI 里没有它时，只校验 logs-index 自身完整性
    if not present("docs/stages/HANDOFF.md"):
        for st in range(1, 8):
            if not index_base.get(st):
                problems.append(f"logs-index.md 缺阶段 {st} 的基线行")
        for label in ("3（1800 s）", "8（24 h）"):
            if not re.search(
                rf"^\| {re.escape(label)} \| \[[^\]]+\]\([^)]+\) \| `soak-\d{{8}}-\d{{6}}` \|",
                idx,
                re.M,
            ):
                problems.append(f"logs-index.md 缺长稳基线行：{label}")
    else:
        h = read("docs/stages/HANDOFF.md")
        a = h.find("### 2.1")
        b = h.find("### 2.2")
        if a < 0 or b < 0:
            problems.append("HANDOFF 找不到 §2.1 / §2.2 边界，无法校验基线目录")
        else:
            sec = h[a:b]
            handoff_base = {}
            for m in re.finditer(r"^\| (\d) \| `(stage\d-\d{8}-\d{6})` \|", sec, re.M):
                handoff_base[int(m.group(1))] = m.group(2)
            for st in range(1, 8):
                i, hb = index_base.get(st), handoff_base.get(st)
                if not i:
                    problems.append(f"logs-index.md 缺阶段 {st} 的基线行")
                elif not hb:
                    problems.append(f"HANDOFF §2.1 缺阶段 {st} 的目录行")
                elif i != hb:
                    problems.append(f"阶段 {st} 基线不一致：logs-index={i}，HANDOFF §2.1={hb}")

            # 长稳基线（阶段 3 的 1800 s 与阶段 8 的 24 h）
            soak_index = {}
            for m in re.finditer(
                r"^\| (3（1800 s）|8（24 h）) \| \[[^\]]+\]\([^)]+\) \| `(soak-\d{8}-\d{6})` \|", idx, re.M
            ):
                soak_index[m.group(1)] = m.group(2)
            soak_handoff = {}
            for m in re.finditer(r"^\| (3（1800 s）|8（24 h）) \| `(soak-\d{8}-\d{6})` \|", sec, re.M):
                soak_handoff[m.group(1)] = m.group(2)
            for label, st in (("3（1800 s）", 3), ("8（24 h）", 8)):
                si, sh = soak_index.get(label), soak_handoff.get(label)
                if not si:
                    problems.append(f"logs-index.md 缺长稳基线行：{label}")
                elif not sh:
                    problems.append(f"HANDOFF §2.1 缺阶段 {st} 的长稳基线行")
                elif si != sh:
                    problems.append(f"{label} 基线不一致：logs-index={si}，HANDOFF §2.1={sh}")

# ---------- 输出 ----------
if problems:
    print(f"文档一致性：{len(problems)} 处问题")
    for x in problems:
        print("  -", x)
else:
    stage_note = (
        "10 个阶段的日志基线"
        if present("docs/stages/HANDOFF.md")
        else "logs-index 基线（本地过程文档未入库，HANDOFF 对账已跳过）"
    )
    print(f"文档一致性：OK（{len(DOCS)} 个文档，{len(refs)} 个路径引用，4 组跨文档数字，修复落地检查，{stage_note}）")
sys.exit(len(problems))
