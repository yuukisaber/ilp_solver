# final_ilp 使用说明

## 1. 这套工具是干什么的

这个目录里主要有 4 类东西：

- `src/ilp_bank_solver`：已经编译好的 standalone ILP 求解器
- `src/util/make_resource_balanced_problem.py`：把原始问题做缩放，降低 latency 数值，便于求解
- `src/util/adjust_solution_for_plot.py`：把“缩放后问题”的解还原回真实时间尺度，方便画图
- `src/util/final_visual.py`：把解画成 4 张图

推荐工作流是：

1. 先构造 `problem.json`
2. 可选：先用 `make_resource_balanced_problem.py` 生成一个缩放后的问题
3. 用 `src/ilp_bank_solver` 求解
4. 如果求的是缩放后的问题，再用 `adjust_solution_for_plot.py` 还原
5. 用 `final_visual.py` 画图

---

## 2. 目录里哪些文件最重要

- `src/ilp_bank.cpp`：求解器源码
- `src/ilp_bank_solver`：求解器二进制
- `test/kernel/kernel_problem.json`：kernel 样例输入
- `test/fa/flashattn_bank_ilp_problem.json`：flash-attn 样例输入
- `output/kernel_output/*.json`：求解结果样例
- `output/kernel_output/figure/...`：可视化样例
- `output/flash_attn/*.json`：另一组求解结果样例

---

## 3. 输入怎么构建：`problem.json`

### 3.1 顶层字段

求解器真正要求的字段是：

- `N`：节点数
- `Tmax`：时间上界，填一个足够大的整数
- `R`：资源 ID 列表
- `cap`：每种资源的容量
- `P`：所有节点/命令
- `dep_edges`：依赖边
- `delta`：依赖边的 iteration distance
- `flows`：需要建 bank 约束的内部数据流

可选字段：

- `commands`：通常是 `P` 的副本，便于和别的脚本兼容；`solver` 本身不依赖它
- `versioned_buffers`：可选字符串数组

注意：

- 这个 JSON 解析器只支持整数，不支持浮点数、科学计数法
- `P` 里的 key 必须是 `"0"` 到 `"<N-1>"`
- `dep_edges`、`delta`、`flows` 之间要自洽

### 3.2 资源 ID 含义

| ID | 名字 |
|---|---|
| `0` | `tensor_core` |
| `1` | `vector_core` |
| `2` | `odma0` |
| `3` | `odma1` |
| `6` | `wsram.in` |
| `7` | `wsram.out` |
| `8` | `asram.in` |
| `9` | `asram.out` |
| `10` | `rsram` |

### 3.3 `P` 怎么写

`P` 里每个节点至少要有：

- `latency`：整数时延
- `resources`：这个节点会占用的资源 ID 列表
- `name`：可选，建议保留，后续输出和画图更容易看

示例：

```json
"P": {
  "0": {"latency": 4, "resources": [2, 6], "name": "load K"},
  "1": {"latency": 10, "resources": [0, 7, 9], "name": "mma"},
  "2": {"latency": 20, "resources": [1], "name": "softmax"}
}
```

### 3.4 `dep_edges` 和 `delta` 怎么写

- `dep_edges` 是边列表：`[[src, dst], ...]`
- `delta` 是字符串 key 的 map：`"src,dst" -> 整数`

如果是同一次 iteration 内的依赖，通常填 `0`。

示例：

```json
"dep_edges": [[0, 1], [1, 2]],
"delta": {
  "0,1": 0,
  "1,2": 0
}
```

### 3.5 `flows` 怎么写

`flows` 代表需要做 SRAM ping/pong bank 约束的内部流。

常用字段：

- `prod`：producer 节点 ID
- `cons`：consumer 节点 ID
- `delta`：这条 flow 的 iteration distance；不写时会从 `delta["prod,cons"]` 里取
- `mem`：`0` 表示 `wsram`，`1` 表示 `asram`
- `fixed_bank`：当前 standalone solver 会读取，但没有实际拿它做约束；建议先按样例填 `-1`
- `fp`：当前 standalone solver 会读取，但没有实际使用；建议填 `1`
- `initial_time`：当前 standalone solver 会读取，但没有实际使用；建议填 `0`
- `w_off` / `w_dur`：写阶段相对 `prod` 起点的 offset 和 duration
- `r_off` / `r_dur`：读阶段相对 `cons` 起点的 offset 和 duration
- `write_resource` / `read_resource`：对应读写口

端口通常这样配：

- `wsram`：`write_resource=6`，`read_resource=7`
- `asram`：`write_resource=8`，`read_resource=9`

示例：

```json
"flows": [
  {
    "kind": "internal",
    "prod": 0,
    "cons": 1,
    "delta": 0,
    "mem": 0,
    "fixed_bank": -1,
    "fp": 1,
    "initial_time": 0,
    "w_off": 0,
    "w_dur": 4,
    "r_off": 0,
    "r_dur": 10,
    "write_resource": 6,
    "read_resource": 7
  }
]
```

注意：

- `kind: "resident"` 目前不被这个 standalone solver 支持，会直接报错
- 如果某条 flow 的 `mem` 是 `0`，通常它对应的节点资源里也应该真的出现 `wsram.in/out`
- `w_dur` 和 `r_dur` 一般应和实际 producer/consumer 的访存阶段长度一致

### 3.6 一个最小骨架

```json
{
  "N": 3,
  "Tmax": 200,
  "R": [0, 1, 2, 6, 7],
  "cap": {"0": 1, "1": 1, "2": 1, "6": 1, "7": 1},
  "P": {
    "0": {"latency": 4, "resources": [2, 6], "name": "load A"},
    "1": {"latency": 10, "resources": [0, 7], "name": "mma"},
    "2": {"latency": 20, "resources": [1], "name": "post"}
  },
  "dep_edges": [[0, 1], [1, 2]],
  "delta": {"0,1": 0, "1,2": 0},
  "flows": [
    {
      "kind": "internal",
      "prod": 0,
      "cons": 1,
      "delta": 0,
      "mem": 0,
      "fixed_bank": -1,
      "fp": 1,
      "initial_time": 0,
      "w_off": 0,
      "w_dur": 4,
      "r_off": 0,
      "r_dur": 10,
      "write_resource": 6,
      "read_resource": 7
    }
  ],
  "versioned_buffers": []
}
```

### 3.7 `Tmax` 怎么填

`Tmax` 只是时间变量的上界，保守一点即可。

常见做法：

- 直接填一个明显足够大的数
- 或者填所有节点 latency 之和再加一点余量

仓库里的缩放脚本就是按：

```text
Tmax = 所有节点 latency 之和 + 10
```

来生成的。

---

## 4. 工具怎么用

## 4.1 直接求解：`src/ilp_bank_solver`

命令：

```bash
src/ilp_bank_solver <problem.json> [solution.json] [--threads N] [--fixed-ii N] [--disable-vector-issue-gap]
```

例子：

```bash
cd /home/yesimeng/final_ilp
src/ilp_bank_solver test/kernel/kernel_problem.json output/kernel_output/my_case.json --threads 4
```

参数说明：

- 第 1 个位置参数：输入问题文件
- 第 2 个位置参数：输出解文件；不写时默认输出到当前目录的 `ilp_solution.json`
- `--threads N`：HiGHS 线程数
- `--fixed-ii N`：只在给定 `II` 上求解，不自动搜索最小 `II`
- `--disable-vector-issue-gap`：关闭 vector issue gap 约束

默认行为：

- 不加 `--fixed-ii` 时，会先找最小可行 `II`
- 找到最小可行 `II` 后，再在这个 `II` 上优化 makespan

环境变量：

- `HIGHS_THREADS`：默认线程数；命令行 `--threads` 会覆盖它

如果二进制启动时报找不到 `libhighs.so`，先补运行时库路径，例如：

```bash
LD_LIBRARY_PATH=/home/yesimeng/Tilelang-fresh/3rdparty/highs/lib:$LD_LIBRARY_PATH \
src/ilp_bank_solver test/kernel/kernel_problem.json
```

### 输出是什么

输出是一个 `solution.json`，核心字段有：

- `ii`
- `makespan`
- `vector_issue_gap_enabled`
- `bank_slot_period`
- `bank_capacity`
- `nodes`
- `flows`
- `verify`

其中最重要的是：

- `nodes`：每个节点的开始时间、slot、iteration、phase
- `flows`：每条 flow 的 bank、读写时间
- `verify.ok`：是否通过内部校验

---

## 4.2 问题缩放：`make_resource_balanced_problem.py`

当原始 latency 很大时，建议先缩放再求解。

命令：

```bash
python3 src/util/make_resource_balanced_problem.py <input_problem.json> <output_problem.json> [--target-upper 69] [--meta-out META.json]
```

例子：

```bash
python3 src/util/make_resource_balanced_problem.py \
  test/kernel/kernel_problem.json \
  /tmp/kernel_problem_scaled.json \
  --meta-out /tmp/kernel_problem_scaled_meta.json
```

这个脚本会：

- 缩小 `P[*].latency`
- 如果存在 `commands`，也会同步更新
- 缩小 `flows[*].w_dur` / `flows[*].r_dur`
- 重写 `Tmax`

输出：

- 你传进去的 `<output_problem.json>`
- 可选的 `META.json`

`META.json` 里最重要的字段是：

- `faster`

后面如果你要把解还原回真实时间，`adjust_solution_for_plot.py` 的 `--factor` 应该和这个 `faster` 保持一致。

`faster` 不是硬件参数，而是这个脚本选出来的整数时间缩放系数。
选择逻辑在 `src/util/make_resource_balanced_problem.py` 里：

1. 先统计每个 resource 上的总 latency。
2. 找总 latency 最大的 resource，作为当前瓶颈资源。
3. 根据 `--target-upper` 生成一批候选缩放系数。默认
   `--target-upper 69`，意思是希望瓶颈资源缩放后的总 latency 不要太大。
4. 对候选系数逐个尝试，把 latency / flow duration 做
   `ceil(value / faster)`。
5. 如果某些瓶颈节点只差 1 cycle 就能被候选系数整除，脚本允许先把这些
   节点 `+1 cycle`，这些节点会记录在 meta 的 `bump_indices`。
6. 缩放后重新检查各 resource 的总 latency，避免因为 `ceil` 误差把非瓶颈
   resource 变成更大的瓶颈。

缩放便于求解，是因为这个 solver 在整数时间轴上建模。`II`、`Tmax` 和
每个 node 的 latency 越大，slot 变量和资源/Bank 约束越多，MILP 搜索空间
越大。缩放后求的是一个量化后的近似问题，通常更快；代价是时间精度变粗，
还原后的开始时间会按缩放粒度对齐，不是逐 cycle 精确最优。

---

## 4.3 把缩放解还原回真实时间：`adjust_solution_for_plot.py`

这个脚本用于：

- 输入：缩放后问题的解
- 再配合：真实的原始问题
- 输出：一个适合画图的“真实时间尺度”解

命令：

```bash
python3 src/util/adjust_solution_for_plot.py <scaled_solution.json> <real_problem.json> <output.json> [--factor N] [--quantum N] [--no-compress]
```

例子：

```bash
python3 src/util/adjust_solution_for_plot.py \
  /tmp/kernel_problem_scaled_solution.json \
  test/kernel/kernel_problem.json \
  /tmp/kernel_problem_real_solution.json \
  --factor 216
```

说明：

- `--factor`：通常取缩放 meta 里的 `faster`
- `--quantum`：如果写了，就优先用它，不用 `--factor`
- 默认会压掉空的 group，使图更紧凑
- `--no-compress`：关闭这个压缩，只做时间还原

输出：

- 你传进去的 `<output.json>`

---

## 4.4 画图：`final_visual.py`

命令：

```bash
python3 src/util/final_visual.py <solution.json> [--num-iterations 4] [--output-root DIR] [--suffix TEXT]
```

例子：

```bash
python3 src/util/final_visual.py output/kernel_output/36.json
```

或者：

```bash
python3 src/util/final_visual.py \
  /tmp/kernel_problem_real_solution.json \
  --output-root /tmp/figs \
  --num-iterations 4 \
  --suffix real
```

默认输出目录：

- 如果不传 `--output-root`，输出到：

```text
<solution.json 所在目录>/figure/<solution文件名去后缀>/
```

比如输入：

```text
output/kernel_output/36.json
```

默认输出就在：

```text
output/kernel_output/figure/36/
```

输出文件固定是 4 张：

- `ilp4_gantt*.png`
- `ilp4_sram_io*.png`
- `ilp4_sram*.png`
- `ilp4_pingpong_io*.png`

依赖：

- 需要 `matplotlib`

如果环境里没装，会报：

```text
ModuleNotFoundError: No module named 'matplotlib'
```

---

## 4.5 依赖图脚本：`make_dependency_graph.py`

这个脚本目前不是通用 CLI，而是一个硬编码模板。

当前脚本里写死了：

- `problem_path = /home/yesimeng/tryilp/kernel_problem.json`
- `dot_path = /home/yesimeng/tryilp/kernel_problem_dep_graph.dot`
- `png_path = /home/yesimeng/tryilp/kernel_problem_dep_graph.png`

而且它当前实际做的是：

- 读取 problem
- 生成 `.dot`
- 打印 dot 和 png 路径

它不会自动调用 Graphviz 生成 PNG。

所以如果你想用它，有两种方式：

1. 直接改脚本里的 3 个路径再运行
2. 运行后再手工执行：

```bash
dot -Tpng <xxx.dot> -o <xxx.png>
```

如果你只是想正常完成“求解 -> 还原 -> 画图”，这个脚本不是必需的。

---

## 5. 输出会在哪

### 5.1 solver

- 如果你写了输出路径，就在你指定的位置
- 如果你没写，就在当前工作目录下的 `ilp_solution.json`

### 5.2 `make_resource_balanced_problem.py`

- 输出到你指定的 `<output_problem.json>`
- 如果传了 `--meta-out`，meta 也会输出到你指定的位置

### 5.3 `adjust_solution_for_plot.py`

- 输出到你指定的 `<output.json>`

### 5.4 `final_visual.py`

- 默认输出到：

```text
<solution.json 所在目录>/figure/<solution文件名去后缀>/
```

- 如果传了 `--output-root`，输出到：

```text
<output-root>/<solution文件名去后缀>/
```

### 5.5 仓库里现有样例输出

- kernel 解：`output/kernel_output/*.json`
- kernel 图：`output/kernel_output/figure/...`
- flash-attn 解：`output/flash_attn/*.json`
- flash-attn 图：`output/flash_attn/figure/...`

---

## 6. 推荐的完整命令链

## 6.1 直接求原问题

```bash
cd /home/yesimeng/final_ilp
src/ilp_bank_solver test/kernel/kernel_problem.json output/kernel_output/my_case.json --threads 4
python3 src/util/final_visual.py output/kernel_output/my_case.json
```

输出：

- 解：`output/kernel_output/my_case.json`
- 图：`output/kernel_output/figure/my_case/`

## 6.2 先缩放再求解

```bash
cd /home/yesimeng/final_ilp

python3 src/util/make_resource_balanced_problem.py \
  test/kernel/kernel_problem.json \
  /tmp/kernel_problem_scaled.json \
  --meta-out /tmp/kernel_problem_scaled_meta.json

src/ilp_bank_solver \
  /tmp/kernel_problem_scaled.json \
  /tmp/kernel_problem_scaled_solution.json \
  --threads 2

python3 src/util/adjust_solution_for_plot.py \
  /tmp/kernel_problem_scaled_solution.json \
  test/kernel/kernel_problem.json \
  /tmp/kernel_problem_real_solution.json \
  --factor <把这里替换成 meta 里的 faster>

python3 src/util/final_visual.py \
  /tmp/kernel_problem_real_solution.json \
  --output-root /tmp/final_ilp_figs
```

输出：

- 缩放问题：`/tmp/kernel_problem_scaled.json`
- 缩放 meta：`/tmp/kernel_problem_scaled_meta.json`
- 缩放解：`/tmp/kernel_problem_scaled_solution.json`
- 真实时间解：`/tmp/kernel_problem_real_solution.json`
- 图：`/tmp/final_ilp_figs/kernel_problem_real_solution/`

---

## 7. 最后几个容易踩坑的点

- `solver` 真正读的是 `P`，不是 `commands`
- `commands` 如果保留，最好和 `P` 保持一致
- 所有数值都要是整数
- `kind: resident` 目前不能给 standalone solver 用
- `fixed_bank`、`fp`、`initial_time` 目前更像兼容字段，建议先按样例填
- `final_visual.py` 读的是 `solution.json`，不是 `problem.json`
- 如果是缩放问题的解，最好先 `adjust_solution_for_plot.py` 再画图
