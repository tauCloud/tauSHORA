"""Recompute a public S6 archive, check its CSVs and render a Chinese Markdown report."""

import argparse
import csv
import json
import zlib
from collections import Counter
from pathlib import Path

import s6archive as archive
import s6matrix as matrix

ROOT = Path(__file__).resolve().parents[2]
T1, HDD = "shorafs-t1", "shorafs-hdd"
LABEL = {T1: "T1", HDD: "HDD", "xfs": "XFS", "btrfs": "Btrfs", "raw": "裸卷"}
WORK = {"seq-write": "顺写", "seq-read": "顺读", "randread-qd1": "随读 QD1",
        "randwrite-qd1": "随写 QD1", "randread-qd32": "随读 QD32", "randwrite-qd32": "随写 QD32"}


class ReportError(ValueError):
    """Only fixed messages and public matrix labels may appear in errors."""


def _check_json(path, expected):
    # Do not silently discard a private field from an alleged public export.
    def canonical(record):
        return json.dumps(record, allow_nan=False, sort_keys=True, separators=(",", ":"))

    actual = archive.records(path)
    for row in expected:
        if canonical(row) != canonical(next(actual, None)):
            raise ReportError("输入不是归档器生成的公开记录，或任务顺序不一致")
    if next(actual, None) is not None:
        raise ReportError("存在多余的归档记录")


def _check_csv(path, rows):
    with path.open(encoding="utf8", newline="") as src:
        reader = csv.reader(src, strict=True)
        if next(reader, None) != list(rows[0]):
            raise ReportError(f"{path.name} 表头与归档格式不符")
        for index, row in enumerate(rows, 2):
            expected = ["" if v is None else str(v) for v in row.values()]
            if next(reader, None) != expected:
                raise ReportError(f"{path.name} 第 {index} 行与重算结果不一致")
        if next(reader, None) is not None:
            raise ReportError(f"{path.name} 存在多余记录")


def load(directory, *, final=False, root=ROOT, with_tails=False):
    """Validate the entire archive, even when rendering just one layout."""
    try:
        with (directory / "cells.csv").open(encoding="utf8", newline="") as src:
            mode = next(csv.DictReader(src), {}).get("report")
        if mode not in ("provisional", "final") or (final and mode != "final"):
            raise ReportError("归档模式不符，终版必须读取完整的 final 归档")
        jobs, checks = directory / "evidence.jsonl.gz", directory / "checks.jsonl.gz"
        rows, raw, verified, complete = archive.ingest(jobs, checks, final=mode == "final")
        _check_json(jobs, (raw[n] for n in archive.JOBS if n in raw))
        _check_json(checks, (verified[k] for k in archive.GROUPS if k in verified))
        tables = archive.report_tables(mode, rows, verified, complete, archive.references(root))
        for name, table in zip(("jobs.csv", "checks.csv", "cells.csv"), tables):
            _check_csv(directory / name, table)
        tails = archive.tail_rows(raw, verified, complete)
        if tails:
            _check_csv(directory / "tails.csv", tails)
        elif (directory / "tails.csv").exists():
            raise ReportError("旧版证据缺少阶段延迟，无法核对附表")
        return (*tables, tails) if with_tails else tables
    except ReportError:
        raise
    except (ValueError, TypeError, OSError, KeyError, EOFError, OverflowError, csv.Error, zlib.error):
        raise ReportError("公开归档或历史对照缺失、损坏或不完整") from None


def _table(lines, header, rows):
    lines.extend(["", "| " + " | ".join(header) + " |", "|---|" + "---:|" * (len(header) - 1)])
    lines.extend("| " + " | ".join(row) + " |" for row in rows)
    lines.append("")


def _num(x):
    return f"{x:.3g}" if 0 < x < .01 else f"{x:.2f}"


def _name(row):
    return row["layout"].upper() + " " + WORK[row["workload"]]


def _shortfall(rows, label, measure):
    key = label + "_" + measure
    misses = [r for r in rows if not r[key + "_ok"]]
    if not misses:
        return "全部达标"
    rate = measure == "rate"
    row = (min if rate else max)(misses, key=lambda r: r[key + "_ratio"])
    unit = ("MiB/s" if row["metric"] == "MiB_s" else "IOPS") if rate else "ms"
    actual = row["median_rate" if rate else "median_p99_ms"]
    target = row[label + ("_reference_rate" if rate else "_reference_p99_ms")]
    return f"{_name(row)} {_num(actual)} / {_num(target)} {unit}"


def _targets(lines, cells, pairs):
    lines.append("## T1 对照")
    if pairs:
        faster = sum(x["median_rate"] > y["median_rate"] for x, y in pairs)
        lower = sum(x["median_p99_ms"] < y["median_p99_ms"] for x, y in pairs)
        both = sum(x["median_rate"] > y["median_rate"] and x["median_p99_ms"] < y["median_p99_ms"]
                   for x, y in pairs)
        lines.extend(["", f"与 HDD 同布局、同负载的 {len(pairs)} 项中，T1 速率更高 {faster} 项，"
                      f"P99 更低 {lower} 项，两项同时改善 {both} 项。"])
    else:
        lines.extend(["", "T1 和 HDD 暂无可按同布局、同负载配对的三轮结果。"])
    if not cells:
        lines.extend(["", "T1 尚无可用于历史对照的完整三轮数据。", ""])
        return
    lines.extend(["", "按未舍入值逐项比较。速率须超过 ext4 和 XFS 中较高者，QD1 随机读允许相等。"
                  "P99 须不高于两者中较低者。最后两列列出相对差距最大的未达标项，格式为实测 / 门槛。"])
    rows = []
    for label, title in (("original", "11 月单轮"), ("s15", "S1.5 三轮")):
        rates = [r[label + "_rate_ok"] for r in cells]
        p99 = [r[label + "_p99_ok"] for r in cells]
        both = sum(x and y for x, y in zip(rates, p99))
        rows.append([title, f"{sum(rates)}/{len(cells)}", f"{sum(p99)}/{len(cells)}", f"{both}/{len(cells)}",
                     _shortfall(cells, label, "rate"), _shortfall(cells, label, "p99")])
    _table(lines, ["dm-zoned", "速率达标", "P99 达标", "同时达标", "速率差距", "P99 差距"], rows)


def _additional_targets(lines, cells):
    """Keep filesystem requirements and T1 stretch goals out of the primary count."""
    rows = []
    for stack, prefix, title in (("xfs", "seq-", "XFS 顺序速率"), ("btrfs", "seq-", "Btrfs 顺序速率"),
                                 (T1, "randwrite", "T1 随写至少十倍")):
        subset = [r for r in cells if r["stack"] == stack and r["workload"].startswith(prefix)]
        if subset:
            field = "_aspirational_met" if stack == T1 else "_rate_ok"
            rows.append([title, *(f"{sum(r[label + field] for r in subset)}/{len(subset)}"
                                  for label in ("original", "s15"))])
    if not rows:
        return
    lines.extend(["## 顺序吞吐门槛与 T1 进阶目标", "",
                  "XFS、Btrfs 只考核顺序速率，须超过对应对照。T1 随机写进阶目标为各对照的十倍 IOPS。"])
    _table(lines, ["项目", "11 月单轮", "S1.5 三轮"], rows)
    fixed = [r for r in cells if r["stack"] == T1 and r["workload"].startswith("seq-")]
    if fixed:
        passed = sum(r["original_aspirational_met"] for r in fixed)
        lines.extend([f"T1 达到各布局固定顺序读写进阶目标的有 {passed}/{len(fixed)} 项。"
                      "进阶目标不计入历史对照达标数。", ""])


def _hit_ratio(checks):
    if len(checks) != 3:
        return "待齐"
    if any(c["tier_hits"] is None or c["tier_misses"] is None for c in checks):
        return "计数不全"
    hits = sum(c["tier_hits"] for c in checks)
    queries = hits + sum(c["tier_misses"] for c in checks)
    if queries == 0:
        return "无查询"
    return f"{_num(100 * hits / queries)}%（{hits:,}/{queries:,}）"


def _eligible_ratio(checks, qd):
    if len(checks) != 3:
        return "待齐"
    counts = [c[f"tier_qd{qd}_eligible"] for c in checks]
    if None in counts:
        return "计数不全"
    if not sum(counts):
        return "无请求"
    hits = sum(c[f"tier_qd{qd}_hits"] for c in checks)
    return f"{_num(100 * hits / sum(counts))}%（{hits:,}/{sum(counts):,}）"


def _sync(lines, checks, available, layouts, stacks):
    writable = [stack for stack in stacks if stack != "raw"]
    if not any(r["workload"].startswith("randwrite") for r in available.values()):
        return
    lines.extend(["## 随机写后的额外同步与读缓存", "",
                  "各栈列出 QD1 / QD32 两项写完后的额外同步耗时中位数（ms），单独计时。"])
    header = ["布局", *(LABEL[stack] for stack in writable)]
    if T1 in stacks:
        header.extend(["T1 查询命中率", "T1 单页随机读 QD1", "T1 单页随机读 QD32"])
    rows = []
    for layout in layouts:
        if not any((layout, stack, "randwrite-qd1") in available for stack in writable):
            continue
        fields = [layout.upper()]
        for stack in writable:
            values = [available.get((layout, stack, w)) for w in ("randwrite-qd1", "randwrite-qd32")]
            fields.append(" / ".join(_num(v["median_post_sync_ms"]) for v in values) if all(values) else "待齐")
        if T1 in stacks:
            group = [c for c in checks if c["layout"] == layout and c["stack"] == T1 and c["status"] == "verified"]
            fields.append(_hit_ratio(group))
            fields.extend(_eligible_ratio(group, qd) for qd in (1, 32))
        rows.append(fields)
    _table(lines, header, rows)
    if T1 in stacks:
        lines.extend(["查询命中率只覆盖整轮实际进入读缓存的查询，不含绕过查询的冷缺失。"
                      "后两列按随机读阶段前后的计数差计算，包括预热和无校验证据的冷缺失，"
                      "排除 RAM 命中、多页读取和手动预取。各列先对三轮计数求和，再计算比值。", ""])
    timed = [r for r in available.values() if r["workload"].startswith("randwrite")]
    if timed:
        worst = max(timed, key=lambda r: r["max_post_sync_ms"])
        lines.extend([f"最慢一次额外同步为 {_num(worst['max_post_sync_ms'])} ms"
                      f"（{_name(worst)}，{LABEL[worst['stack']]}）。", ""])


def _selection(requested, allowed):
    if requested is None:
        return list(allowed)
    if not requested or len(set(requested)) != len(requested) or set(requested) - set(allowed):
        raise ReportError("预览范围为空、重复或未知")
    return [item for item in allowed if item in requested]


def render(directory, *, final=False, layouts=None, stacks=None, root=ROOT):
    if final and (layouts is not None or stacks is not None):
        raise ReportError("终版不能筛选布局或栈")
    layouts = _selection(layouts, matrix.LAYOUTS)
    stacks = _selection(stacks, matrix.STACKS)
    samples, checks, cells = load(directory, final=final, root=root)
    total = sum(r["status"] != "missing" for r in samples)
    groups = sum(c["status"] == "verified" for c in checks)
    count = sum(c["verified_rounds"] == 3 for c in cells)
    title = "三轮汇总" if final else "预览（不作验收结论）"
    lines = [f"# 四盘 HC620 S6 {title}", "", f"全矩阵已收到 {total}/336 项任务，"
             f"通过重挂核验 {groups}/60 组，具备完整三轮数据 {count}/112 格。"]
    visible = [r for r in cells if r["layout"] in layouts and r["stack"] in stacks]
    available = {(r["layout"], r["stack"], r["workload"]): r for r in visible if r["verified_rounds"] == 3}
    if len(visible) < len(cells):
        lines.append(f"本页筛选范围内，{len(available)}/{len(visible)} 格已完成。")
    if len(available) != len(visible):
        lines.extend(["", "每格列出已通过重挂核验的轮数。仅满三轮的格子参与比较。"])
        progress = Counter((c["layout"], c["stack"]) for c in checks if c["status"] == "verified")
        _table(lines, ["布局", *(LABEL[x] for x in stacks)],
               [[layout.upper(), *(f"{progress[layout, x]}/3" for x in stacks)] for layout in layouts])
    else:
        lines.append("")
    if not available:
        return "\n".join(lines) + "所选范围暂无完整三轮结果。\n"
    versions = {r["fio_version"] for r in available.values()}
    if versions != {"fio-3.39"}:
        lines.extend(["本轮 fio 版本与历史 fio 3.39 不同，比较需考虑版本差异。", ""])
    paired = T1 in stacks and HDD in stacks
    if T1 in stacks:
        pairs = [(v, available[l, HDD, w]) for (l, k, w), v in available.items()
                 if k == T1 and (l, HDD, w) in available]
        _targets(lines, [v for v in available.values() if v["stack"] == T1], pairs)
    _additional_targets(lines, available.values())
    lines.extend(["## 各布局速率与尾延迟", "",
                  "各栈列出三轮的速率中位数 / 总延迟 P99 中位数（ms）。顺序速率用 MiB/s，随机用 IOPS。"
                  "每格三轮速率、P99 和单次最大值的范围见归档 cells.csv。"
                  "横杠表示不执行，待齐表示未集齐三轮。"])
    header = ["布局", "负载", *(LABEL[x] for x in stacks)]
    if paired:
        header.append("T1/HDD 倍数")
        lines.append("倍数列依次为速率比 / P99 比。速率比越大越好，P99 比越小越好。")
    table = []
    for layout in layouts:
        for w in WORK:
            part = {x: available.get((layout, x, w)) for x in stacks}
            if not any(part.values()):
                continue
            fields = [layout.upper(), WORK[w]]
            for stack, row in part.items():
                if row:
                    fields.append(f"{_num(row['median_rate'])} / {_num(row['median_p99_ms'])}")
                else:
                    fields.append("—" if stack == "raw" and w.startswith("randwrite") else "待齐")
            if paired:
                a, b = part[T1], part[HDD]
                fields.append(" / ".join(_num(a[k] / b[k]) for k in ("median_rate", "median_p99_ms"))
                              if a and b else "待齐")
            table.append(fields)
    _table(lines, header, table)
    worst = max(available.values(), key=lambda r: r["max_max_ms"])
    lines.extend([f"所列任务中最慢一次 I/O 为 {_num(worst['max_max_ms'])} ms"
                  f"（{_name(worst)}，{LABEL[worst['stack']]}）。", ""])
    _sync(lines, checks, available, layouts, stacks)
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("--final", action="store_true")
    parser.add_argument("--layout", choices=matrix.LAYOUTS, action="append")
    parser.add_argument("--stack", choices=matrix.STACKS, action="append")
    out = parser.add_mutually_exclusive_group()
    out.add_argument("--output", type=Path, help="new Markdown file")
    out.add_argument("--check", type=Path, help="compare byte for byte with an existing report")
    args = parser.parse_args()
    try:
        content = render(args.archive, final=args.final, layouts=args.layout, stacks=args.stack)
        if args.check:
            if args.check.read_bytes() != content.encode("utf8"):
                raise ReportError("Markdown 与当前归档重算结果不一致")
        elif args.output:
            with args.output.open("x", encoding="utf8", newline="") as f:
                f.write(content)
        else:
            print(content, end="")
    except ReportError as exc:
        parser.error(str(exc))
    except OSError:
        parser.error("报告读写失败，请核对输入与输出文件")


if __name__ == "__main__":
    main()
