import json
from pathlib import Path


RESOURCE_NAMES = {
    0: "tensorcore",
    1: "vectorcore",
    2: "odma0",
    3: "odma1",
    6: "wsram.in",
    7: "wsram.out",
    8: "asram.in",
    9: "asram.out",
    10: "rsram",
}

MEM_NAMES = {
    0: "wsram",
    1: "asram",
}

NODE_STYLES = {
    "odma0": {"fill": "#d8ecff", "border": "#4c78a8"},
    "odma1": {"fill": "#dff7e3", "border": "#3a7d44"},
    "tensorcore": {"fill": "#ffe3d6", "border": "#e4572e"},
    "vectorcore": {"fill": "#f5dcff", "border": "#9c4dcc"},
    "other": {"fill": "#f3f4f6", "border": "#7f7f7f"},
}


def esc(value: str) -> str:
    return value.replace("\\", "\\\\").replace("\"", "\\\"")


def format_resources(resources):
    return ", ".join(RESOURCE_NAMES.get(r, str(r)) for r in resources)


def node_kind(resources):
    resource_names = [RESOURCE_NAMES.get(r, str(r)) for r in resources]
    if "tensorcore" in resource_names:
        return "tensorcore"
    if "vectorcore" in resource_names:
        return "vectorcore"
    if "odma1" in resource_names:
        return "odma1"
    if "odma0" in resource_names:
        return "odma0"
    return "other"


def main():
    problem_path = Path("/home/yesimeng/tryilp/kernel_problem.json")
    dot_path = Path("/home/yesimeng/tryilp/kernel_problem_dep_graph.dot")
    png_path = Path("/home/yesimeng/tryilp/kernel_problem_dep_graph.png")

    problem = json.loads(problem_path.read_text())

    flows_by_edge = {}
    for flow in problem["flows"]:
        key = (flow["prod"], flow["cons"])
        flows_by_edge.setdefault(key, []).append(flow)

    lines = []
    lines.append("digraph KernelProblem {")
    lines.append('  graph [rankdir=LR, splines=true, nodesep=0.55, ranksep=0.85, fontsize=18, labelloc=t, label="kernel_problem.json dependency graph"];')
    lines.append('  node [shape=box, style="rounded,filled", color="#4c78a8", fontname="Helvetica", fontsize=11, margin="0.18,0.12"];')
    lines.append('  edge [fontname="Helvetica", fontsize=10, color="#6b6b6b"];')

    for idx in range(problem["N"]):
        cmd = problem["P"][str(idx)]
        stmt = cmd.get("name", f"cmd_{idx}")
        kind = node_kind(cmd["resources"])
        style = NODE_STYLES[kind]
        label = (
            f"{idx}: {stmt}\\n"
            f"latency={cmd['latency']}\\n"
            f"resources={format_resources(cmd['resources'])}"
        )
        lines.append(
            f'  n{idx} [label="{esc(label)}", fillcolor="{style["fill"]}", color="{style["border"]}", penwidth=1.8];'
        )

    for src, dst in problem["dep_edges"]:
        delta = problem["delta"].get(f"{src},{dst}", 0)
        flows = flows_by_edge.get((src, dst), [])
        if flows:
            flow_parts = []
            for flow in flows:
                mem_name = MEM_NAMES.get(flow["mem"], str(flow["mem"]))
                flow_parts.append(
                    f"flow {mem_name}"
                    f" [w_dur={flow['w_dur']}, r_dur={flow['r_dur']}, "
                    f"wr={RESOURCE_NAMES.get(flow['write_resource'], flow['write_resource'])}, "
                    f"rr={RESOURCE_NAMES.get(flow['read_resource'], flow['read_resource'])}]"
                )
            edge_label = f"dep delta={delta}\\n" + "\\n".join(flow_parts)
            lines.append(
                f'  n{src} -> n{dst} [label="{esc(edge_label)}", color="#d62728", penwidth=2.2, fontcolor="#b22222"];'
            )
        else:
            edge_label = f"dep delta={delta}"
            lines.append(
                f'  n{src} -> n{dst} [label="{esc(edge_label)}", color="#7f7f7f", style=dashed, penwidth=1.5];'
            )

    lines.append('  legend_dep [shape=note, fillcolor="#fff7f7", color="#d62728", label="Red solid edge: dependency with internal flow"];')
    lines.append('  legend_plain [shape=note, fillcolor="#f5f5f5", color="#7f7f7f", label="Gray dashed edge: dependency without flow"];')
    lines.append(
        f'  legend_odma0 [shape=note, fillcolor="{NODE_STYLES["odma0"]["fill"]}", color="{NODE_STYLES["odma0"]["border"]}", label="Node type: odma0"];'
    )
    lines.append(
        f'  legend_odma1 [shape=note, fillcolor="{NODE_STYLES["odma1"]["fill"]}", color="{NODE_STYLES["odma1"]["border"]}", label="Node type: odma1"];'
    )
    lines.append(
        f'  legend_tc [shape=note, fillcolor="{NODE_STYLES["tensorcore"]["fill"]}", color="{NODE_STYLES["tensorcore"]["border"]}", label="Node type: tensorcore"];'
    )
    lines.append(
        f'  legend_vc [shape=note, fillcolor="{NODE_STYLES["vectorcore"]["fill"]}", color="{NODE_STYLES["vectorcore"]["border"]}", label="Node type: vectorcore"];'
    )
    lines.append("}")

    dot_path.write_text("\n".join(lines) + "\n")
    print(dot_path)
    print(png_path)


if __name__ == "__main__":
    main()
