# Prefill Up-Gate ILP 总结

## 模型目标

当前 `prefill_upgate_problem.json` 用现有 `ilp_bank_solver` 建模
`multicore_prefill_up_gate_silu_dot()` 的 Core 稳态流水。

模型抽象单位是一轮 ping/pong super-iteration：

```text
mm_ping -> silu_mm_ping -> store_ping
mm_pong -> silu_mm_pong -> store_pong
```

它不是源码逐指令 trace，而是粗粒度资源流水图。Hlink、Vlink、A load 和 SiLU 都
按完整 ping/pong buffer 聚合。

## JSON 字段

| 字段 | 作用 |
| ---- | ---- |
| `N` | 节点数，当前是 `12` |
| `Tmax` | solver 时间变量上界，当前 `28058`，不是最终耗时 |
| `R` | 资源 ID 列表 |
| `cap` | 每种资源容量，当前全是 `1` |
| `commands` | 可读节点描述，和 `P` 保持一致 |
| `P` | solver 实际读取的节点集合 |
| `dep_edges` | 完成依赖边，格式 `[src, dst]` |
| `delta` | 每条依赖边的 iteration distance |
| `flows` | SRAM ping/pong bank flow 约束 |
| `versioned_buffers` | buffer 名字，辅助理解和可视化 |
| `metadata` | 人读说明，solver 不依赖它求解 |

资源 ID：

```text
0  tensor_core
1  vector_core
2  odma0
3  odma1
6  wsram.in
7  wsram.out
8  asram.in
9  asram.out
10 rsram
```

## 节点

当前 12 个节点：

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

cycle 聚合：

```text
load_A_full = 4 * 114 = 456
Hlink_A_full = 8 * 242 = 1936
Vlink_W_full = 4 * 600 = 2400
MM_full = 8 * 1052 = 8416
SiLU_full = 2 * 378 = 756
store_full = 2 * 30 = 60
```

## 依赖

`dep_edges` 约束形式：

```text
start(dst) >= start(src) + latency(src) - delta(src,dst) * II
```

`delta=0` 表示同一轮 super-iteration 内依赖。`delta=1` 表示跨到下一轮。

主要依赖：

| 依赖 | 含义 |
| ---- | ---- |
| `Vlink_Wping -> load_Aping -> Hlink_Aping` | 粗粒度固定 ping 输入准备顺序 |
| `Hlink_Aping -> mm_ping` | ping MM 消费 ASRAM A |
| `Vlink_Wping -> mm_ping` | ping MM 消费 WSRAM W |
| `Vlink_Wping -> Vlink_Wpong` | 固定图中 ping/pong Vlink 顺序 |
| `Vlink_Wpong -> load_Apong -> Hlink_Apong` | pong 输入准备 |
| `Hlink_Aping -> Hlink_Apong` | 固定图中 ping/pong Hlink 顺序 |
| `Hlink_Apong -> mm_pong` | pong MM 消费 ASRAM A |
| `Vlink_Wpong -> mm_pong` | pong MM 消费 WSRAM W |
| `mm_ping -> mm_pong` | 同一轮内 ping 先于 pong |
| `mm_ping -> silu_mm_ping -> store_ping` | ping MM 完整结果后处理 |
| `mm_pong -> silu_mm_pong -> store_pong` | pong MM 完整结果后处理 |
| `mm_pong -> mm_ping, delta=1` | 下一轮 ping 依赖上一轮 pong，形成 modulo recurrence |

注意：Hlink/Vlink 之间没有真实数据依赖。这里的部分顺序边只是为了让图按 ping/pong
phase 展示得更接近分析图。

## Flow

`flows` 用于 SRAM bank 约束，不只是普通依赖。当前 4 条：

| flow | SRAM |
| ---- | ---- |
| `Hlink_Aping -> mm_ping` | ASRAM |
| `Vlink_Wping -> mm_ping` | WSRAM |
| `Hlink_Apong -> mm_pong` | ASRAM |
| `Vlink_Wpong -> mm_pong` | WSRAM |

关键字段：

| 字段 | 作用 |
| ---- | ---- |
| `prod` / `cons` | producer / consumer 节点 ID |
| `mem` | `0=wsram`，`1=asram` |
| `w_off` / `w_dur` | 写阶段 offset / duration |
| `r_off` / `r_dur` | 读阶段 offset / duration |
| `write_resource` / `read_resource` | 写/读端口资源 ID |
| `fixed_bank=-1` | bank 由 solver 选择 |

## 当前求解结果

缩放 meta：

```text
target_resource = tensor_core
target_total_latency = 16832
faster = 1052
```

solver 结果：

```text
scaled II = 16
fixed scaled II=15 infeasible
real II = 16832
real makespan = 26360
verify.ok = true
```

因为一轮 super-iteration 包含 `mm_ping + mm_pong` 两个完整 MM，所以单个完整 MM
的平均吞吐可以看成：

```text
real II / 2 = 8416
```

关键真实窗口：

| 节点 | 窗口 |
| ---- | ---- |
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

## 结论

当前模型的吞吐瓶颈是 TensorCore：

```text
2 * MM_full = 2 * 8416 = 16832
```

因此在这个 Core 稳态模型里，Hlink/Vlink/SiLU/store 的重排不能把单个完整 MM 的
平均吞吐压到 `8416` 以下。要降低理论 II，需要减少 MM 总工作量、降低 TC latency，
或者改变切块方式。
