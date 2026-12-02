# 第三方验收指南

> 给第一次接触本仓库的人或 AI：按本文走一遍，能在 2 小时内判断「文档里的结论是否可信」。
>
> **本文的目的不是让你相信结论，而是给你证伪的手段。** 如果一条结论你无法用命令复算，
> 它在本仓库里就不算「已验证」——这也是项目自己的标准（`HANDOFF.md` §2 第 4 条）。

## 0. 两条路径

| 路径 | 前提 | 耗时 | 能验什么 |
|---|---|---|---|
| **A. 静态审计** | 只要仓库目录 | 40 min | 文档自洽、代码完整、数字可追溯、有无 stub |
| **B. 全量复现** | 能 `ssh ubuntu-vm`（Ubuntu 22.04，4 vCPU） | 2 h | A 的全部 + 亲手跑通每个阶段 |

只有 A 也能给出可信度判断；有 B 才能把「文档说的」变成「我验过的」。

## 1. 先读这四份，别跳（20 分钟）

| 顺序 | 文件 | 看什么 |
|---|---|---|
| 1 | `README.md` 的「当前状态」表 | 阶段 0–7 八个主要验收阶段各一行，另列阶段 8（24 h 长稳）与阶段 9（文档证据）；每行声称了什么 |
| 2 | `docs/logs-index.md` | 结论 → 日志目录的映射，**这是唯一能对账的东西** |
| 3 | `docs/HANDOFF.md` §2.1 时间线 | 什么时候做了什么，与 git log 对不对得上 |
| 4 | `docs/benchmark.md` §8 | 一个被修掉的性能 bug，看它怎么承认自己判断错了 |

第 4 项是判断「作者是否诚实」的最高效样本：一份只写成功、不写误判的报告，可信度要打折。

## 2. 静态审计：10 条必查

每条给了**命令**、**通过标准**、**伪造特征**。伪造特征比通过标准更重要——验收是找假，不是找真。

### 2.1 提交历史与文档时间线是否一致

```bash
git log --oneline --date=iso --pretty='%h %ad %s'
```

- 通过：提交分布在 11-30 ~ 12-02（bootstrap 起步，验收日志先于对应提交是**正常**的「不回填」流程），与 `HANDOFF.md` §2.1 的日期一致
- 伪造特征：所有提交集中在同一分钟；或提交日期**早于**其声称完成的日志目录时间（先有“提交”后有证据，才是倒填）

### 2.2 单测数量和断言数是不是真的

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo && cmake --build build
ctest --test-dir build --output-on-failure          # 期望 9/9

# 可选：sanitizer 下再跑一遍（CI 的 sanitize job 已自动做，本地用来查 UAF / 数据竞争）
cmake -S . -B build-asan -G Ninja -DEDGE_SANITIZE=ON && cmake --build build-asan
(cd build-asan && ASAN_OPTIONS=detect_leaks=1 ctest --output-on-failure)
cmake -S . -B build-tsan -G Ninja -DEDGE_TSAN=ON && cmake --build build-tsan
(cd build-tsan && setarch $(uname -m) -R ctest --output-on-failure)   # TSan 必须关 ASLR

# 断言数：不要 grep 宏——数据驱动用例里一个宏会执行多次，grep 只能数到 361
for t in build/test_*; do
  [ -x "$t" ] && "$t" 2>&1 | grep -oE '^[a-z0-9_]+: [0-9]+ checks OK'
done
```

- 通过：9 行 `N checks OK`，求和 = **612**（各测试自报，不是宏出现次数）
- 伪造特征：文档写 612，实际求和只有 400 多；或者某个测试文件存在但没注册进 `ctest`
- 注意：历史阶段文档里的 559 / 564 是当时的快照，不是错。**当前值只看这条。**

### 2.3 有没有 stub / TODO 藏在「完成」里

```bash
grep -rn "TODO\|FIXME\|XXX\|not implemented\|未实现" src/ include/ scripts/ tools/ | grep -v "^Binary"
```

- 通过：0 命中；或命中都在注释里且写明了原因与影响
- 伪造特征：核心路径上有 `return 0; // TODO`

### 2.4 日志目录与索引是否一一对应

```bash
# 目录 → 索引的差集，两边都应为空
comm -3 <(ssh ubuntu-vm 'ls -d ~/work/project-2/logs/soak-*/' | sed 's|.*/logs/||;s|/$||' | sort) \
        <(grep -oE 'soak-[0-9]{8}-[0-9]{6}' docs/logs-index.md | sort -u)

comm -3 <(ssh ubuntu-vm 'ls -d ~/work/project-2/logs/stage*/' | sed 's|.*/logs/||;s|/$||' | sort) \
        <(grep -oE 'stage[0-9]-[0-9]{8}-[0-9]{6}' docs/logs-index.md | sort -u)
```

- 通过：两条命令都**无输出**（当前 23 个 `stage*` + 19 个 `soak-*`，与索引一一对应）
- **不要用「行数相等」判断**：`stage*` 索引里有些行会引用多个批次，行数与目录数天然不同；
  用上面的差集命令判断，不要数行数
- 伪造特征：索引里列了目录但 VM 上不存在；或 VM 上有一堆没进索引的目录
  （本次写指南时就踩到：7 个调试中途被杀的批次没记录，已清理）

### 2.5 关键数字能否在原始日志里 grep 到

```bash
# 4.87× 的两端：pool 5808.8 / inline 28299.4（纯 HTTP --no-shm，基线目录）
ssh ubuntu-vm 'grep -h "qps=" ~/work/project-2/logs/stage7-20261129-182837/load-*.txt'
```

- 通过：文档里的每个关键数字都能在 `logs/` 找到出处；4.87× 只在**纯 HTTP `--no-shm`** 口径下成立，不能外推到全链路
- 伪造特征：数字只存在于 markdown 里

### 2.6 24 h 是否真的跑满

```bash
ssh ubuntu-vm 'tail -6 ~/work/project-2/logs/soak-20261201-110346/summary.txt'
ssh ubuntu-vm 'head -2 ~/work/project-2/logs/soak-20261201-110346/samples.csv; tail -1 ~/work/project-2/logs/soak-20261201-110346/samples.csv'
```

- 通过：`用时 86406s，失败项 0`；`samples.csv` 首行 t≈10、末行 t≈86394
- 伪造特征：`samples.csv` 只有几百行，或首末 t 跨度远小于 86 400

### 2.7 文档声称的修复是不是真在代码里

```bash
git show bdbbe41 --stat
git diff bdbbe41^ bdbbe41 -- src/net/gateway_main.cpp

# 本地/当前副本也要真的带着这条修复（VM 与本地副本曾一度不同步）
grep -n "ring_.pending() == 0" src/net/gateway_main.cpp
```

- 通过：diff 就是 `drain_shm()` 开头新增几行（`ring_.pending() == 0` 预检），且当前工作副本里也能 grep 到同一行
- 伪造特征：文档写「已修复」但 diff 为空、改的是别处，或修复只存在于历史提交而不在当前代码里

### 2.8 文档一致性工具

```bash
python3 tools/check_docs_consistency.py; echo "exit=$?"
```

- 通过：`exit=0`
- **边界**：这个工具是作者自己写的，只能证明「文档之间自洽」，不能证明「文档与事实一致」。
  它检查路径存在性、表格列数、跨文档数字、日志基线与 `HANDOFF` 是否对得上——**别把它当独立证据**。

### 2.9 有没有「完成」但拿不出证据的阶段

逐行看 `README.md` 阶段表：每行的「实测记录」列指向一个文件，打开它，确认里面有
①执行命令 ②断言项 ③实测数字 ④日志目录名。四样缺一，就是「声称完成」。

### 2.10 规模是否与宣称相符

```bash
find src include -name '*.cpp' -o -name '*.h' | xargs wc -l | tail -1
find tests -name '*.cpp' -o -name '*.py' | xargs wc -l | tail -1
```

- 通过：核心代码约 3–5k 行、测试约 2.4k 行，与「单 Reactor + 线程池 + 共享内存 + 帧解析」的规模相符
- 伪造特征：宣称做了 8 个阶段但核心代码不到 1k 行

## 3. 全量复现（需要 VM）

**必须串行**——`verify_stage*.sh` 都会占用 18120 端口起网关，并行会互相踩。

```bash
cd ~/work/project-2

bash scripts/env_check.sh                    # 期望 FAIL 0 / WARN 几个（缺可选工具）
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
ctest --test-dir build                       # 期望 9/9

bash scripts/run_demo.sh                     # PTY → sensor → shm → HTTP，三个接口有响应

for n in 1 2 3 4 5 6 7; do
  bash scripts/verify_stage$n.sh; echo "stage$n exit=$?"
done

# 短长稳：2 分钟，看十项判定是否失败项 0
bash scripts/run_soak.sh 120 16 8 18120
```

复现时的关注点不是「脚本退出码是多少」，而是：

1. 退出码 0 的脚本，`summary.txt` 里的判定项是否真的都 `[ OK ]`（有些脚本 exit 0 但打印了 WARN）
2. 自己跑出的 QPS 与文档记录的偏差是否在 ±10% 内（虚拟机受宿主影响，正常波动）
3. `run_soak.sh` 的十项判定里第 10 项「帧链路零丢帧」是否通过

## 4. 三个最容易出问题的地方

### 4.1 性能数字的「口径」

本仓库有六个看起来矛盾、其实各自成立的数字。**引用时不带口径就是错**：

| 数字 | 模式 | 链路 | 时长 | 出处 |
|---|---:|---|---|---|
| 28–32k | inline | 纯 HTTP | 6 s × 5 轮 | `benchmark.md` §4 |
| **6 181.5** | pool | 全链路（200 Hz） | **1 800 s × 1 轮** | `benchmark.md` §8.4 |
| **6 222.4** | pool | 纯 HTTP | **1 800 s × 1 轮** | `benchmark.md` §8.4 |
| 5 746.8 | pool | 全链路（200 Hz） | 100 s + 120 s 各 1 轮 | `benchmark.md` §8.4 |
| 5 680 | pool | 纯 HTTP | 300 s × 2 轮 | `benchmark.md` §8.1 |
| 2 488 | pool | 全链路 | 24 h 均值 | `soak-24h.md` §3，**修复前版本** |

看到任何裸的「X qps」，先问：什么模式、带不带采集链路、跑多久。

**短窗和长窗不能混比**：短窗含进程预热与连接建立，比同条件长窗低 7~9%（5 746.8 vs 6 181.5、5 680 vs 6 222.4）。
所以「帧处理代价」只能在同窗长内比较——长窗 6 181.5 vs 6 222.4 差 0.66%，短窗 5 746.8 vs 5 680 差 1.2%，
两组正负号相反但都在轮间波动内，共同结论是帧处理不再是瓶颈。拿 6 181.5 去比 5 680 会得出「帧处理反而加速」。

### 4.2 「完成」的边界在哪

有意没做的项，必须被诚实标注。打开 `HANDOFF.md` §4 确认：

| 项 | 状态 | 该有的诚实表述 |
|---|---|---|
| 多 Reactor | 只出决策（2 进程 2.16×），未实现 | 不能说「支持多 Reactor」 |
| CI | GitHub Actions 跑「协议常量比对 → 文档一致性 → 构建 → 9/9 单测」，全部通过 | 不能说「CI 覆盖端到端脚本」；端到端仍靠本地/VM 的 `logs/stage*` |
| 物理机测试 | 全在同机 VM | 数字不能外推到生产 |

如果这三项被说成「已完成」，整个报告的可信度要下调。

### 4.3 修复前后的数据不能混用

24 h 长稳跑在 `c96611f`（`drain_shm` 修复前），吞吐 2 488；
修复后同条件 1 800 s 长窗是 6 181.5（短窗两轮均值 5 746.8）。稳定性结论仍成立（判据是 FD / RSS / 错误计数，与吞吐无关），
但**吞吐数字不能当现状引用**。`soak-24h.md` §3 已就此标注。

## 5. 一页结论模板

| 检查项 | 结论 | 证据 |
|---|---|---|
| 能否从零构建 | | |
| 单测是否全绿（N 项断言） | | |
| 8 个阶段是否都有可核对的日志 | | |
| 关键性能数字是否可复算 | | |
| 24 h 是否真跑满 86 400 s | | |
| 文档与代码是否一致（含修复是否落地） | | |
| 有意未做的项是否诚实标注 | | |
| **总体判断** | 可信 / 有保留 / 不可信 | |

「有保留」通常指：文档自洽、代码真实，但部分数字只有作者自己的环境能复现，或关键结论缺独立第三方对照。

## 6. 怎么提修改意见

验收的产出不只是「可信/不可信」，还包括「哪里该改」。但**低质量的评审意见比没有更糟**——
「这个函数太长了」「建议加注释」这类没有证据的话，作者无法执行、也无法反驳。

### 6.1 分层：先定级，再给理由

| 层级 | 判据 | 本仓库的例子 |
|---|---|---|
| **L1 缺陷** | 会导致错误行为、数据错、崩溃、安全或资源泄漏 | 帧解析边界、SIGTERM 时未 flush 在途响应、错误响应缺 `Content-Length` |
| **L2 性能** | 有对照实验证明的开销，不是「看起来慢」 | 已修：`drain_shm` 每请求一次信号量争用（2.4k → 5.9k qps） |
| **L3 可维护性** | 增加认知成本或重复，但不影响正确性 | `gateway_main.cpp` 760 行单文件，Reactor / 路由 / 统计混在一起 |
| **L4 工程化** | CI、构建、发布、可观测性 | CI 已跑通构建 + 9/9 单测，但端到端脚本未进 CI；无延迟分位导出，只有累计计数 |

定级决定优先级：**L1 必须修，L2 要有数据，L3/L4 可以议价**。不标层级的意见一律视为 L3。

### 6.2 每条意见必须四件套，缺一不收

```
[L2/性能] drain_shm 每请求一次 sem_timedwait
证据：perf 中 drain_shm <0.3%，但去掉后吞吐 2392 → 5696（对照实验）
影响：全链路 p50 52.9 → 22.7 ms，吞吐 +147%
建议：drain_shm 开头加 if (ring_.pending() == 0) return;
验证：bash scripts/run_soak.sh 120 16 8 18120，对比 qps 与 frames_ok 等式
状态：已修（bdbbe41）
```

- **证据**：命令 + 输出，或文件行号。不要写「我觉得」。
- **影响**：量化到数字，或说清「会导致什么具体的错」。
- **建议**：能落到代码位置或具体动作。
- **验证**：别人照着能复现的检查方式。

### 6.3 明确区分「必须改」和「可以不改」

评审最容易犯的错是把个人偏好当缺陷。给出判断标准：

| 说法 | 是否成立 |
|---|---|
| 「这个响应尺寸下线程池是负收益，但保留它做过多载保护」 | ✅ 成立：有 4.87× 对照，且说明了保留理由 |
| 「应该改成异步日志框架」 | ❌ 不成立：没有证据表明现有日志造成问题，是偏好 |
| 「`buf_overflow` 恒为 0，是个死计数器」 | ✅ 成立：README 已说明它是契约兜底，但若无人依赖可删 |
| 「代码风格不统一，建议全量 clang-format」 | ⚠️ 议价项：一次性 200 行 diff 会淹没真实改动，建议随改动增量格式化 |

### 6.4 优先往这五个方向扎

外部评审时间有限时，按「缺陷密度 × 影响」排序，优先看：

1. **并发正确性**：SPSC 环的内存序（`acquire`/`release` 配对）、`stats_` 的跨线程可见性、shutdown 与 in-flight 请求的竞态
2. **错误路径**：fd 耗尽、共享内存创建失败、磁盘满时日志写失败、信号量未 `sem_unlink` 的残留
3. **对抗输入**：用 fuzz 打帧解析（随机分块、超长 `LEN`、CRC 边界），跑 10 分钟看能否崩或卡死
4. **过载行为**：把并发从 16 拉到 512，看是「拒绝」还是「排队到 OOM」；`paused_conns` / `out_backlog_peak` 是否按预期触发
5. **可观测性**：现在只有累计计数，没有延迟分位与错误分类——出问题时无法定位到具体阶段

## 7. 已知识别区（避免重复提）

以下是作者已经知道、且**在文档里明确标注过**的项。提之前先确认你没在重复：

| 项 | 状态 | 出处 |
|---|---|---|
| `buf_overflow` 恒为 0，不可达 | 已知，作为契约兜底保留 | `HANDOFF.md` §5 |
| `payload_err` 无纯单测覆盖 | 已知，靠 e2e 正向覆盖 | `HANDOFF.md` §5 |
| `soak.py --load none` 下 CSV 的 `ok/err` 为 `-1` | 已修（S1） | `soak-24h.md` §7 |
| 帧率判定式曾按 200 Hz 算导致恒差 1% | 已修（S3），改为心跳等式 | `soak-24h.md` §7 |
| 多 Reactor 只出决策、未实现 | 有意为之，有 2.16× 数据支撑决策 | `benchmark.md` §7 |
| CI 只覆盖静态检查 + 构建 + 单测 | 已知，端到端脚本不进 CI，README 已写明 | `README.md` |
| 所有数字都在同机 VM 上测得 | 已知，`benchmark.md` §1 与 §9 声明了不可外推 | `benchmark.md` |
| 24 h 吞吐是修复前基线 | 已标注 | `soak-24h.md` §3 |

**真正值得提的**，是上表之外的：新的 L1/L2 缺陷、上表条目的更优解法、或 §6.4 五方向里的具体发现。

