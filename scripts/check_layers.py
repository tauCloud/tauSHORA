#!/usr/bin/env python3
"""Fail when a module under include/tau/shora and src/ includes a module that is not below it.

    python3 scripts/check_layers.py          # check, print the module graph on failure
    python3 scripts/check_layers.py --graph  # always print the module graph

A module is the first directory below include/tau/shora/ or src/. An edge A -> B means
some file of module A includes <tau/shora/B/...>. Every module has a layer in LAYERS, and an
edge must go to a strictly lower layer, which also rules out include cycles.
"""

import argparse
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parent.parent
INCLUDE = re.compile(r'^\s*#\s*include\s*<tau/shora/([a-z_]+)/', re.M)

# The dependency order of RFC 0023 section 7: base <- raid, device <- io <- meta <- array <- pool <- block,
# and cache <- device. Modules of one layer do not include each other.
LAYERS = {
    "base": 0,
    "raid": 1,
    "device": 1,
    "io": 2,
    "cache": 2,
    "meta": 3,
    "array": 4,
    "pool": 5,
    "block": 6,
    "fs": 6,
    "frontend": 7,
    "control": 7,
}


def module_of(path):
    parts = path.relative_to(ROOT).parts
    if parts[:3] == ("include", "tau", "shora") and len(parts) > 4:
        return parts[3]
    if parts[0] == "src" and len(parts) > 2:
        return parts[1]
    return None


def graph():
    edges = {}
    for base in (ROOT / "include" / "tau" / "shora", ROOT / "src"):
        for path in base.rglob("*"):
            if path.suffix not in {".cpp", ".hpp"} or not path.is_file():
                continue
            source = module_of(path)
            if source is None:
                continue
            edges.setdefault(source, set())
            for target in INCLUDE.findall(path.read_text()):
                if target != source:
                    edges[source].add(target)
                    edges.setdefault(target, set())
    return edges


def find_cycle(edges):
    state = {}
    stack = []

    def visit(node):
        state[node] = "active"
        stack.append(node)
        for target in sorted(edges[node]):
            if state.get(target) == "active":
                return stack[stack.index(target):] + [target]
            if target not in state:
                cycle = visit(target)
                if cycle:
                    return cycle
        stack.pop()
        state[node] = "done"
        return None

    for node in sorted(edges):
        if node not in state:
            cycle = visit(node)
            if cycle:
                return cycle
    return None


def layer_problems(edges):
    problems = []
    for source in sorted(edges):
        if source not in LAYERS:
            problems.append(f"module {source} has no layer in LAYERS")
            continue
        for target in sorted(edges[source]):
            if target in LAYERS and LAYERS[target] >= LAYERS[source]:
                problems.append(f"{source} (layer {LAYERS[source]}) includes {target} (layer {LAYERS[target]})")
    return problems


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--graph", action="store_true", help="print the module graph")
    arguments = parser.parse_args()
    edges = graph()
    cycle = find_cycle(edges)
    problems = layer_problems(edges)
    if arguments.graph or cycle or problems:
        for node in sorted(edges):
            print(f"{node} -> {', '.join(sorted(edges[node])) or '(none)'}")
    if cycle:
        print("module include cycle: " + " -> ".join(cycle), file=sys.stderr)
    for problem in problems:
        print(problem, file=sys.stderr)
    if cycle or problems:
        return 1
    print(f"{len(edges)} modules, no include cycles, every include goes to a lower layer")
    return 0


if __name__ == "__main__":
    sys.exit(main())
