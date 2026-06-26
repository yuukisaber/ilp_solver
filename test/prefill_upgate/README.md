# Prefill Up-Gate ILP

这个目录用现有 `ilp_bank_solver` 试建
`a4e_multi_core/src/kernels/kernel_lib_llama3.1_bf16/prefill_ffn.c`
里 `multicore_prefill_up_gate_silu_dot()` 的 Core 稳态流水。

当前版本是 6-node 简化模型：一个 ILP iteration 表示一个完整 MM result buffer。
`P` 里不再手动区分 `ping` / `pong`，重复画多个 iteration 时，`flows` 会让
ASRAM/WSRAM bank 在 iteration 之间交替，所以图上仍然能看 ping/pong 行为。

```text
Vlink_W -> load_A -> Hlink_A -> tmm_mm -> silu_mm -> store
```

这里的 `II` 单位就是“一个完整 MM result buffer”的间隔。这个抽象比显式写
`mm_ping` / `mm_pong` 更适合当前试用：如果 ping 和 pong 的 latency、资源和依赖
完全一致，就不需要在 `P` 里复制两套节点。

## 能力边界

当前不修改 solver，只用 raw `problem.json` 表达现有工具能支持的约束：

- 固定节点集合的 modulo schedule。
- 节点资源互斥和资源容量。
- SRAM ping/pong bank flow。
- `dep_edges` 这种“producer 完成后 consumer 才能开始”的完成依赖。

它仍然不能精确表达源码里的 start-only issue order，例如“TC 发射后 Vector 可以继续
发射，但不等 TC 完成”。因此这张图是 Core 稳态的粗粒度资源流水图，不是逐指令 trace。

## 节点

`prefill_upgate_problem.json` 是手写 raw problem。当前只有 6 个真实 work node：

| ID | 节点 | cycle | 资源 |
| --: | ---- | ----: | ---- |
| 0 | `load_A_full_to_RSRAM` | 456 | `odma0`, `rsram` |
| 1 | `Hlink_A_to_ASRAM` | 1936 | `odma1`, `asram.in` |
| 2 | `Vlink_W_to_WSRAM` | 2400 | `odma0`, `wsram.in` |
| 3 | `tmm_mm_full` | 8416 | `tensor_core`, `wsram.out`, `asram.out` |
| 4 | `silu_mm` | 756 | `vector_core`, `rsram` |
| 5 | `store` | 60 | `odma0`, `rsram` |

cycle 聚合来源：

```text
load_A_full = 4 * 114 = 456
Hlink_A_full = 8 * 242 = 1936
Vlink_W_full = 4 * 600 = 2400
MM_full = 8 * 1052 = 8416
SiLU_full = 2 * 378 = 756
store_full = 2 * 30 = 60
```

这里的 `MM_full` 是一个完整 result buffer 的 MM 计算；`SiLU_full` 是整块 MM 结果的
后处理，不再拆成 row block。

## 依赖

`dep_edges` 是方向边，格式是 `[src, dst]`，含义是：

```text
start(dst) >= start(src) + latency(src) - delta(src,dst) * II
```

当前依赖：

| 规则 | delta | 含义 |
| ---- | ----: | ---- |
| `Vlink_W -> load_A` | 0 | 粗粒度保持源码里 W 准备先发、A load 后发的相对顺序 |
| `load_A -> Hlink_A` | 0 | A 先进入 RSRAM，再 Hlink 到 ASRAM |
| `Hlink_A -> tmm_mm` | 0 | MM 消费 ASRAM A |
| `Vlink_W -> tmm_mm` | 0 | MM 消费 WSRAM W |
| `tmm_mm -> silu_mm` | 0 | 整个 MM 完成后做整块 SiLU |
| `silu_mm -> store` | 0 | SiLU 完成后 store |
| `tmm_mm -> tmm_mm` | 1 | 下一轮 iteration 的 MM 递推，形成稳态 II |

注意：Hlink/Vlink 之间没有真实数据依赖。这里的 `Vlink_W -> load_A` 是为了表达当前
粗粒度 phase 顺序，不表示 A load 读取 W 的结果。

## Flow

`flows` 用于 SRAM bank 约束，不只是普通依赖。当前 2 条：

| flow | SRAM | 含义 |
| ---- | ---- | ---- |
| `Hlink_A -> tmm_mm` | ASRAM | Hlink 写 ASRAM，MM 从 ASRAM 读 A |
| `Vlink_W -> tmm_mm` | WSRAM | Vlink 写 WSRAM，MM 从 WSRAM 读 W |

关键字段：

| 字段 | 作用 |
| ---- | ---- |
| `prod` / `cons` | producer / consumer 节点 ID |
| `delta` | flow 的 iteration distance，当前都在同一轮内 |
| `mem` | `0=wsram`，`1=asram` |
| `w_off` / `w_dur` | 写阶段 offset / duration |
| `r_off` / `r_dur` | 读阶段 offset / duration |
| `write_resource` / `read_resource` | 写/读端口资源 ID |
| `fixed_bank=-1` | bank 由 solver 选择 |

所以，`flows` 已经能处理“同一类 buffer 在不同 iteration 之间走不同 ping/pong bank”。
只有当 ping 和 pong 的 latency、资源或依赖本身不同，才需要在 `P` 里显式拆成两套节点。

## 运行

从 `ilp_solver` 仓库根目录运行。

```bash
python3 src/util/make_resource_balanced_problem.py \
  test/prefill_upgate/prefill_upgate_problem.json \
  output/prefill_upgate/prefill_upgate_measured_problem_scaled.json \
  --meta-out output/prefill_upgate/prefill_upgate_measured_problem_scaled_meta.json
```

这个命令按主瓶颈资源做 latency 缩放，输出更小的整数模型，便于 solver 搜索。
`--meta-out` 记录缩放因子，后面展开真实 cycle 要用。

```bash
LD_LIBRARY_PATH=/tmp/ilp_solver/3rdparty/highs/build/lib \
  src/ilp_bank_solver \
  output/prefill_upgate/prefill_upgate_measured_problem_scaled.json \
  output/prefill_upgate/prefill_upgate_measured_scaled_solution.json \
  --threads 4
```

这个命令求解缩放后的 ILP。`--threads 4` 表示 HiGHS 使用 4 个线程。

```bash
python3 src/util/adjust_solution_for_plot.py \
  output/prefill_upgate/prefill_upgate_measured_scaled_solution.json \
  test/prefill_upgate/prefill_upgate_problem.json \
  output/prefill_upgate/prefill_upgate_measured_solution_real.json \
  --factor 526 \
  --no-compress
```

这个命令把 scaled solution 展开回真实 cycle。`--factor 526` 来自 meta 里的
`faster`；`--no-compress` 保留原始相对空隙，不再把图压紧。

```bash
MPLCONFIGDIR=output/prefill_upgate/matplotlib-cache \
  python3 src/util/final_visual.py \
  output/prefill_upgate/prefill_upgate_measured_solution_real.json \
  --output-root output/prefill_upgate/figs \
  --num-iterations 4 \
  --suffix balanced
```

这个命令生成 Gantt、SRAM IO、SRAM flow、pingpong IO 图。`--num-iterations 4` 用来把
多个重复 iteration 画出来，方便看 ping/pong bank 交替。

## 当前结果

缩放 meta：

```json
{
  "target_resource_name": "tensor_core",
  "target_total_latency": 8416,
  "faster": 526,
  "resource_totals_after": {
    "0": 16,
    "7": 16,
    "9": 16,
    "2": 7,
    "6": 5,
    "3": 4,
    "8": 4,
    "10": 4,
    "1": 2
  },
  "violations": {}
}
```

solver 结果：

- scaled `II=16`
- fixed scaled `II=15` infeasible
- real `II = 16 * 526 = 8416`
- real `makespan=14788`
- `verify.ok=true`
- 图里每个 iteration 只有 1 个 MM、1 个整块 SiLU、1 个 store

real-cycle 关键窗口：

| 节点 | 真实 cycle 窗口 |
| ---- | --------------: |
| `Vlink_W_to_WSRAM` | `0-2400` |
| `load_A_full_to_RSRAM` | `2630-3086` |
| `Hlink_A_to_ASRAM` | `3156-5092` |
| `tmm_mm_full` | `5260-13676` |
| `silu_mm` | `13676-14432` |
| `store` | `14728-14788` |

图片输出目录：

```text
output/prefill_upgate/figs/prefill_upgate_measured_solution_real/
```

## 结论

这个 6-node 版本回答的是“单个完整 MM result buffer 的稳态流水”。因为 TensorCore
单次完整 MM 已经是 `8416` cycle，且 `tmm_mm -> tmm_mm, delta=1` 形成递推，所以当前
最小真实 `II` 正好是 `8416`。

如果后续要分析完整函数的 pre/core/post，或者 ping/pong 两边真的存在不同 latency/依赖，
再把模型提升成 super-iteration 会更合适。
