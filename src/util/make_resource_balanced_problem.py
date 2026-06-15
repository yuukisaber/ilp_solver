import argparse
import copy
import json
import math
from functools import reduce
from pathlib import Path


RESOURCE_NAMES = {
    0: "tensor_core",
    1: "vector_core",
    2: "odma0",
    3: "odma1",
    6: "wsram.in",
    7: "wsram.out",
    8: "asram.in",
    9: "asram.out",
    10: "rsram",
}


def gcd_list(values):
    vals = [abs(int(v)) for v in values if int(v) != 0]
    if not vals:
        return 0
    return reduce(math.gcd, vals)


def ceil_div(x, y):
    return (x + y - 1) // y


def resource_usage(problem):
    usage = {}
    for key, cmd in problem["P"].items():
        idx = int(key)
        latency = cmd["latency"]
        for resource in cmd["resources"]:
            usage.setdefault(resource, []).append((idx, latency))
    return usage


def resource_totals(problem):
    usage = resource_usage(problem)
    return {r: sum(lat for _, lat in items) for r, items in usage.items()}


def find_target_resource(problem):
    totals = resource_totals(problem)
    resource, total = max(totals.items(), key=lambda kv: kv[1])
    return resource, total, totals


def candidate_gcds(latencies):
    values = sorted({v for v in latencies if v > 0}, reverse=True)
    gcds = set()
    for v in values:
        divisors = set()
        for d in range(1, int(math.sqrt(v)) + 1):
            if v % d == 0:
                divisors.add(d)
                divisors.add(v // d)
        gcds.update(divisors)
    return sorted(gcds, reverse=True)


def try_gcd_with_optional_bumps(items, target_total, target_upper=69):
    latencies = [lat for _, lat in items]
    target_gcd_floor = max(1, math.ceil(target_total / target_upper))

    base_g = gcd_list(latencies)
    if base_g >= target_gcd_floor:
        return base_g, []

    candidates = [g for g in candidate_gcds(latencies) if g >= target_gcd_floor]
    if not candidates:
        return max(1, base_g), []

    indices = [idx for idx, _ in items]
    latency_map = {idx: lat for idx, lat in items}

    for g in candidates:
        bumpable = [idx for idx in indices if (latency_map[idx] + 1) % g == 0]
        must_match = [idx for idx in indices if latency_map[idx] % g == 0]
        if len(must_match) + len(bumpable) == len(indices):
            bump_indices = [idx for idx in indices if latency_map[idx] % g != 0]
            return g, bump_indices

    return max(1, base_g), []


def candidate_fasters(target_total, target_upper=69):
    lower = max(2, math.ceil(target_total / target_upper))
    upper = max(lower, math.ceil(target_total / 10))
    return list(range(upper, lower - 1, -1))


def try_factor_with_optional_bumps(items, factor):
    bump_indices = []
    for idx, lat in items:
        if lat % factor == 0:
            continue
        if (lat + 1) % factor == 0:
            bump_indices.append(idx)
        else:
            return None
    return bump_indices


def scaled_total_for_resource(problem, resource, faster):
    total = 0
    for cmd in problem["P"].values():
        if resource in cmd["resources"]:
            total += ceil_div(cmd["latency"], faster)
    return total


def apply_bumps(problem, bump_indices):
    bumped = copy.deepcopy(problem)
    for idx in bump_indices:
        key = str(idx)
        bumped["P"][key]["latency"] += 1
        if "commands" in bumped and key in bumped["commands"]:
            bumped["commands"][key]["latency"] += 1
    for flow in bumped.get("flows", []):
        if flow["prod"] in bump_indices:
            flow["w_dur"] += 1
        if flow["cons"] in bump_indices:
            flow["r_dur"] += 1
    return bumped


def scale_problem(problem, faster):
    scaled = copy.deepcopy(problem)
    for key in scaled["P"]:
        scaled["P"][key]["latency"] = ceil_div(problem["P"][key]["latency"], faster)
    if "commands" in scaled:
        for key in scaled["commands"]:
            scaled["commands"][key]["latency"] = ceil_div(problem["commands"][key]["latency"], faster)
    for flow, src_flow in zip(scaled.get("flows", []), problem.get("flows", [])):
        flow["w_dur"] = ceil_div(src_flow["w_dur"], faster)
        flow["r_dur"] = ceil_div(src_flow["r_dur"], faster)
    scaled["Tmax"] = sum(cmd["latency"] for cmd in scaled["P"].values()) + 10
    return scaled


def build_balanced_problem(problem, target_upper=69):
    target_resource, target_total, totals = find_target_resource(problem)
    usage = resource_usage(problem)
    selected = None
    for faster in candidate_fasters(target_total, target_upper=target_upper):
        bump_indices = try_factor_with_optional_bumps(usage[target_resource], faster)
        if bump_indices is None:
            continue
        adjusted = apply_bumps(problem, bump_indices)
        scaled_totals = {
            r: scaled_total_for_resource(adjusted, r, faster) for r in totals
        }
        max_scaled_total = scaled_totals[target_resource]
        violations = {
            r: t for r, t in scaled_totals.items() if t > max_scaled_total
        }
        if not violations:
            selected = (faster, bump_indices, adjusted, scaled_totals, violations)
            break

    if selected is None:
        gcd_value, bump_indices = try_gcd_with_optional_bumps(
            usage[target_resource], target_total, target_upper=target_upper
        )
        faster = max(1, gcd_value)
        adjusted = apply_bumps(problem, bump_indices)
        scaled_totals = {
            r: scaled_total_for_resource(adjusted, r, faster) for r in totals
        }
        max_scaled_total = scaled_totals[target_resource]
        violations = {
            r: t for r, t in scaled_totals.items() if t > max_scaled_total
        }
    else:
        faster, bump_indices, adjusted, scaled_totals, violations = selected

    scaled = scale_problem(adjusted, faster)
    meta = {
        "target_resource": target_resource,
        "target_resource_name": RESOURCE_NAMES.get(target_resource, str(target_resource)),
        "target_total_latency": target_total,
        "faster": faster,
        "bump_indices": bump_indices,
        "resource_totals_before": totals,
        "resource_totals_after": scaled_totals,
        "target_upper": target_upper,
        "violations": violations,
    }
    return scaled, meta


def main():
    parser = argparse.ArgumentParser(
        description="Build a faster-scaled problem by balancing resource total latencies."
    )
    parser.add_argument("input", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--target-upper", type=int, default=69)
    parser.add_argument("--meta-out", type=Path, default=None)
    args = parser.parse_args()

    problem = json.loads(args.input.read_text())
    scaled, meta = build_balanced_problem(problem, target_upper=args.target_upper)
    args.output.write_text(json.dumps(scaled, indent=2))
    if args.meta_out is not None:
        args.meta_out.write_text(json.dumps(meta, indent=2))
    print(args.output)
    if args.meta_out is not None:
        print(args.meta_out)


if __name__ == "__main__":
    main()
