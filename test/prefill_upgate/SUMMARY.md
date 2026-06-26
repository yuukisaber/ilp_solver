# Prefill Up-Gate ILP JSON 总结

## 当前抽象

`prefill_upgate_problem.json` 现在是 6-node 通用 pipeline：

```text
Vlink_W -> load_A -> Hlink_A -> tmm_mm -> silu_mm -> store
```

一个 ILP iteration 表示一个完整 MM result buffer。`P` 不区分 ping/pong；ping/pong
由 `flows` 在重复 iteration 之间做 bank 分配和可视化。

## JSON 字段

| 字段 | 作用 |
| ---- | ---- |
| `N` | 节点数，当前是 `6` |
| `Tmax` | solver 时间变量上界，当前 `14034`，不是最终耗时 |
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

| ID | 节点 | cycle | 资源 |
| --: | ---- | ----: | ---- |
| 0 | `load_A_full_to_RSRAM` | 456 | `odma0`, `rsram` |
| 1 | `Hlink_A_to_ASRAM` | 1936 | `odma1`, `asram.in` |
| 2 | `Vlink_W_to_WSRAM` | 2400 | `odma0`, `wsram.in` |
| 3 | `tmm_mm_full` | 8416 | `tensor_core`, `wsram.out`, `asram.out` |
| 4 | `silu_mm` | 756 | `vector_core`, `rsram` |
| 5 | `store` | 60 | `odma0`, `rsram` |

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

当前依赖：

| 依赖 | delta | 含义 |
| ---- | ----: | ---- |
| `Vlink_W -> load_A` | 0 | 粗粒度 phase 顺序 |
| `load_A -> Hlink_A` | 0 | A 先到 RSRAM，再 Hlink 到 ASRAM |
| `Hlink_A -> tmm_mm` | 0 | MM 消费 ASRAM A |
| `Vlink_W -> tmm_mm` | 0 | MM 消费 WSRAM W |
| `tmm_mm -> silu_mm` | 0 | 完整 MM 后处理 |
| `silu_mm -> store` | 0 | store SiLU 结果 |
| `tmm_mm -> tmm_mm` | 1 | 跨 iteration 递推，决定稳态 II |

`Vlink_W -> load_A` 不是数据依赖，只是为了保留当前粗粒度发射顺序。真正的数据消费
关系是 `Hlink_A/Vlink_W -> tmm_mm` 和 `tmm_mm -> silu_mm -> store`。

## Flow

当前 2 条 `flows`：

| flow | SRAM | 写端口 | 读端口 |
| ---- | ---- | ------ | ------ |
| `Hlink_A -> tmm_mm` | ASRAM | `asram.in` | `asram.out` |
| `Vlink_W -> tmm_mm` | WSRAM | `wsram.in` | `wsram.out` |

关键字段：

| 字段 | 作用 |
| ---- | ---- |
| `prod` / `cons` | producer / consumer 节点 ID |
| `mem` | `0=wsram`，`1=asram` |
| `w_off` / `w_dur` | 写窗口 |
| `r_off` / `r_dur` | 读窗口 |
| `write_resource` / `read_resource` | 写/读端口资源 |
| `fixed_bank=-1` | bank 由 solver 自动选 |

有了 `flows` 后，如果 ping/pong 只是同一套 pipeline 在不同 bank 上重复执行，就不需要
在 `P` 里再写 `A_ping` / `A_pong` 两套节点。只有 ping/pong 的行为本身不同，才需要
显式展开。

## 当前结果

```text
scaled II = 16
fixed scaled II=15 infeasible
scale factor = 526
real II = 8416
real makespan = 14788
verify.ok = true
```

真实窗口：

| 节点 | 窗口 |
| ---- | ---- |
| `Vlink_W_to_WSRAM` | `0-2400` |
| `load_A_full_to_RSRAM` | `2630-3086` |
| `Hlink_A_to_ASRAM` | `3156-5092` |
| `tmm_mm_full` | `5260-13676` |
| `silu_mm` | `13676-14432` |
| `store` | `14728-14788` |

## 结论

这个版本的最小真实 `II=8416`，等于一个完整 MM 的 TensorCore latency。也就是说，在
当前 6-node 稳态模型里，吞吐瓶颈就是 `tmm_mm_full`。
