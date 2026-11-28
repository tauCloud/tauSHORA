#!/usr/bin/env python3
"""Fail when the modules under include/tau/shora and src/ include each other in a cycle.

    python3 scripts/check_layers.py          # check, print the module graph on failure
    python3 scripts/check_layers.py --graph  # always print the module graph

A module is the first directory below include/tau/shora/ or src/. An edge A -> B means
some file of module A includes <tau/shora/B/...>.
"""

import argparse
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parent.parent
INCLUDE = re.compile(r'^\s*#\s*include\s*<tau/shora/([a-z_]+)/', re.M)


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


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--graph", action="store_true", help="print the module graph")
    arguments = parser.parse_args()
    edges = graph()
    cycle = find_cycle(edges)
    if arguments.graph or cycle:
        for node in sorted(edges):
            print(f"{node} -> {', '.join(sorted(edges[node])) or '(none)'}")
    if cycle:
        print("module include cycle: " + " -> ".join(cycle), file=sys.stderr)
        return 1
    print(f"{len(edges)} modules, no include cycles")
    return 0


if __name__ == "__main__":
    sys.exit(main())
