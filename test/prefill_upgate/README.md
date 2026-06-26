# Prefill Up-Gate Ping/Pong ILP

这个目录用现有 `ilp_bank_solver` 试建
`a4e_multi_core/src/kernels/kernel_lib_llama3.1_bf16/prefill_ffn.c`
里 `multicore_prefill_up_gate_silu_dot()` 的 Core 稳态流水。

当前模型按 ping/pong result buffer 建模，不再按 `acc0..acc3` 和
`row0/row1` 展开。一个 ILP iteration 表示一对完整的：

```text
mm_ping -> silu_mm_ping -> store_ping
mm_pong -> silu_mm_pong -> store_pong
```

所以这里的 `II` 单位是“一对 ping/pong MM”的间隔。如果要和单个完整 MM 的吞吐
对比，用 `II / 2` 辅助理解。

## 能力边界

当前不修改 solver，只用 raw `problem.json` 表达现有工具能支持的约束：

- 固定节点集合的 modulo schedule。
- 节点资源互斥和资源容量。
- SRAM ping/pong bank flow。
- `dep_edges` 这种“producer 完成后 consumer 才能开始”的完成依赖。

它仍然不能精确表达源码里的 start-only issue order，例如“TC 发射后 Vector 可以继续
发射，但不等 TC 完成”。因此这张图是 Core 稳态的粗粒度资源流水图，不是逐指令 trace。

## 节点

`prefill_upgate_problem.json` 是手写 raw problem。当前只有 12 个真实 work node：

| ID | 节点 | cycle | 资源 |
| --: | ---- | ----: | ---- |
| 0 | `load_Aping_full_to_RSRAM` | 456 | `odma0`, `rsram` |
| 1 | `Hlink_Aping_to_ASRAM` | 1936 | `odma1`, `asram.in` |
| 2 | `Vlink_Wping_to_WSRAM` | 2400 | `odma0`, `wsram.in` |
| 3 | `tmm_mm_Aping_full` | 8416 | `tensor_core`, `wsram.out`, `asram.out` |
| 4 | `silu_mm_ping` | 756 | `vector_core`, `rsram` |
| 5 | `store_ping` | 60 | `odma0`, `rsram` |
| 6 | `load_Apong_full_to_RSRAM` | 456 | `odma0`, `rsram` |
| 7 | `Hlink_Apong_to_ASRAM` | 1936 | `odma1`, `asram.in` |
| 8 | `Vlink_Wpong_to_WSRAM` | 2400 | `odma0`, `wsram.in` |
| 9 | `tmm_mm_Apong_full` | 8416 | `tensor_core`, `wsram.out`, `asram.out` |
| 10 | `silu_mm_pong` | 756 | `vector_core`, `rsram` |
| 11 | `store_pong` | 60 | `odma0`, `rsram` |

cycle 聚合来源：

```text
load_A_full = 4 * 114 = 456
Hlink_A_full = 8 * 242 = 1936
Vlink_W_full = 4 * 600 = 2400
MM_full = 8 * 1052 = 8416
SiLU_full = 2 * 378 = 756
store_full = 2 * 30 = 60
```

这里的 `MM_full` 是一个完整 ping 或 pong result buffer 的 MM 计算；`SiLU_full`
是整块 MM 结果的后处理，不再拆成 `silu_row0` / `silu_row1`。

## 依赖

`dep_edges` 是方向边，格式是 `[src, dst]`，含义是：

```text
start(dst) >= start(src) + latency(src) - delta(src,dst) * II
```

当前依赖按 ping/pong buffer 写：

| 规则 | delta | 含义 |
| ---- | ----: | ---- |
| `Vlink_Wping -> load_Aping -> Hlink_Aping` | 0 | 粗粒度保持源码里 Vlink 先发、A load/Hlink 后发的相对顺序 |
| `Hlink_Aping -> mm_ping` | 0 | ping MM 消费 ASRAM A |
| `Vlink_Wping -> mm_ping` | 0 | ping MM 消费 WSRAM W |
| `Vlink_Wping -> Vlink_Wpong` | 0 | 固定图中 ping/pong 的 Vlink 展示顺序 |
| `Vlink_Wpong -> load_Apong -> Hlink_Apong` | 0 | pong A/W 准备 |
| `Hlink_Aping -> Hlink_Apong` | 0 | 固定图中 ping/pong 的 Hlink 展示顺序 |
| `Hlink_Apong -> mm_pong` | 0 | pong MM 消费 ASRAM A |
| `Vlink_Wpong -> mm_pong` | 0 | pong MM 消费 WSRAM W |
| `mm_ping -> mm_pong` | 0 | 一轮 super-iteration 内先 ping 后 pong |
| `mm_ping -> silu_mm_ping -> store_ping` | 0 | 整个 ping MM 完成后做整块 SiLU/store |
| `mm_pong -> silu_mm_pong -> store_pong` | 0 | 整个 pong MM 完成后做整块 SiLU/store |
| `mm_pong -> mm_ping` | 1 | 下一轮 super-iteration 的 ping 依赖上一轮 pong 完成，形成 modulo recurrence |

`flows` 只保留 4 条 SRAM 数据流：

- `Hlink_Aping -> mm_ping`：ASRAM
- `Vlink_Wping -> mm_ping`：WSRAM
- `Hlink_Apong -> mm_pong`：ASRAM
- `Vlink_Wpong -> mm_pong`：WSRAM

注意：Hlink/Vlink 之间没有真实数据依赖。JSON 里少量 H/V 顺序边是为了让图按
`ping -> pong` 的粗粒度 phase 顺序展示，不代表 Hlink 读取 Vlink 的结果。

## 运行

从 `ilp_solver` 仓库根目录运行。

```bash
python3 src/util/make_resource_balanced_problem.py \
  test/prefill_upgate/prefill_upgate_problem.json \
  output/prefill_upgate/prefill_upgate_measured_problem_scaled.json \
  --meta-out output/prefill_upgate/prefill_upgate_measured_problem_scaled_meta.json
```

```bash
LD_LIBRARY_PATH=/tmp/ilp_solver/3rdparty/highs/build/lib \
  src/ilp_bank_solver \
  output/prefill_upgate/prefill_upgate_measured_problem_scaled.json \
  output/prefill_upgate/prefill_upgate_measured_scaled_solution.json \
  --threads 4
```

```bash
python3 src/util/adjust_solution_for_plot.py \
  output/prefill_upgate/prefill_upgate_measured_scaled_solution.json \
  test/prefill_upgate/prefill_upgate_problem.json \
  output/prefill_upgate/prefill_upgate_measured_solution_real.json \
  --factor 1052 \
  --no-compress
```

```bash
MPLCONFIGDIR=output/prefill_upgate/matplotlib-cache \
  python3 src/util/final_visual.py \
  output/prefill_upgate/prefill_upgate_measured_solution_real.json \
  --output-root output/prefill_upgate/figs \
  --num-iterations 3 \
  --suffix balanced
```

## 当前结果

缩放 meta：

```json
{
  "target_resource_name": "tensor_core",
  "target_total_latency": 16832,
  "faster": 1052,
  "resource_totals_after": {
    "0": 16,
    "7": 16,
    "9": 16,
    "2": 10,
    "6": 6,
    "3": 4,
    "8": 4,
    "10": 6,
    "1": 2
  },
  "violations": {}
}
```

solver 结果：

- scaled `II=16`
- fixed scaled `II=15` infeasible
- real `II = 16 * 1052 = 16832`
- real `II / 2 = 8416`，对应单个完整 MM ping 或 pong 的平均吞吐
- real `makespan=26360`
- `verify.ok=true`
- 图里每个 super-iteration 只有 2 个 MM 和 2 个整块 SiLU

real-cycle 关键窗口：

| 节点 | 真实 cycle 窗口 |
| ---- | --------------: |
| `Vlink_Wping_to_WSRAM` | `2104-4504` |
| `load_Aping_full_to_RSRAM` | `5260-5716` |
| `Hlink_Aping_to_ASRAM` | `6312-8248` |
| `tmm_mm_Aping_full` | `8416-16832` |
| `silu_mm_ping` | `16832-17588` |
| `store_ping` | `17884-17944` |
| `Vlink_Wpong_to_WSRAM` | `6312-8712` |
| `load_Apong_full_to_RSRAM` | `10520-10976` |
| `Hlink_Apong_to_ASRAM` | `11572-13508` |
| `tmm_mm_Apong_full` | `16832-25248` |
| `silu_mm_pong` | `25248-26004` |
| `store_pong` | `26300-26360` |

图片输出目录：

```text
output/prefill_upgate/figs/prefill_upgate_measured_solution_real/
```

## 结论

这个 ping/pong 版本更接近 Excel 图的抽象：SiLU 依赖的是完整 `mm_ping/mm_pong`
结果，而不是单个 row block。H/V link 也按目标 ping/pong buffer 命名，图上更容易看。

吞吐结论不变：Core 仍然被 TensorCore 总占用卡住。一个 super-iteration 有两个
完整 MM：

```text
2 * 8416 = 16832 cycle
```

所以 Hlink/Vlink/SiLU/store 的重排不能把单个完整 MM 的平均吞吐压到 `8416`
以下。要降低理论 Core II，需要减少 MM 总工作量、降低单次 TC latency，或改变切块。
