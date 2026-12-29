"""Verify and summarize the optional per-job S6 latency and cache evidence."""

import argparse
import csv
import io
import math
from pathlib import Path

import s6report as report


def _label(row):
    return f"{row['layout'].upper()} {report.LABEL[row['stack']]} #{row['rep']}"


def _phases(row, metric):
    def format_cell(value):
        if value is None:
            return "—"
        return str(value) if metric == "n" else f"{value:.3f}"
    return " / ".join(format_cell(row[k + "_" + metric]) for k in ("slat", "clat", "lat"))


def progress_floor(n, depth, wall_ms, longest_clat_ms, p50_ms):
    """Lower bound conditional on half the latencies reaching half the median bin."""
    if depth == 1 or p50_ms <= 0:
        return 0
    # Across all slots we can spend at most this much time outside the
    # longest completion interval, allowing for the wall clock tolerance.
    # Drop any lifetimes crossing either end, even if counted twice.
    outside = depth * max(0, wall_ms + 1 - longest_clat_ms)
    if outside >= (n // 2) * (p50_ms / 2):
        return 0
    return max(0, n // 2 - 2 * depth - math.ceil(outside / (p50_ms / 2)))


def _progress(row, job):
    return progress_floor(row["lat_n"], row["qd"], job["wall_ms"], row["clat_max_ms"], job["p50_ms"])


def overlap_csv(directory, *, final=False):
    """Expose the calculation inputs for verified jobs with phase data."""
    samples, _, _, phases = report.load(directory, final=final, with_tails=True)
    verified = {r["name"]: r for r in samples if r["status"] == "verified"}
    stream = io.StringIO()
    writer = csv.writer(stream, lineterminator="\n")
    writer.writerow(("name", "qd", "lat_n", "runtime_ms", "wall_ms", "p50_ms", "lat_max_ms", "clat_max_ms",
                     "slat_at_peak_clat_us_upper", "within_peak_clat_lower"))
    for r in phases:
        job = verified.get(r["name"])
        if job is None:
            continue
        # The operation with max clat has lat <= max lat. Its submission
        # time is bounded even when the two maxima refer to distinct I/Os.
        # A submission that predates the end of the ramp may be absent
        # from the separate slat population. Do not cap it at slat_max.
        slat_us = (r["lat_max_ms"] - r["clat_max_ms"]) * 1000
        count = _progress(r, job)
        writer.writerow((r["name"], r["qd"], r["lat_n"], job["runtime_ms"], job["wall_ms"], job["p50_ms"],
                         r["lat_max_ms"], r["clat_max_ms"], f"{slat_us:.3f}", count))
    return stream.getvalue()


def render(directory, *, final=False):
    samples, _, _, rows = report.load(directory, final=final, with_tails=True)
    verified = sum(r["status"] == "verified" for r in samples)
    lines = ["# S6 逐任务延迟" + ("（终版）" if final else "（预览）"), "",
             f"通过重挂核验的任务共 {verified}/336 项。"]
    if not rows:
        lines.append("当前归档没有可核对的分阶段数据，缺失值不按零计算。")
        return "\n".join(lines) + "\n"

    ranked = sorted(rows, key=lambda r: r["lat_max_ms"], reverse=True)
    slow = sum(r["lat_max_ms"] >= 1000 for r in ranked)
    lines.extend([f"其中 {slow} 项的总延迟最大值达到 1 秒。下表按最大值列出前 {min(6, len(rows))} 项。"
                  "完整记录见 tails.csv。", "",
                  "每格依次为提交 / 完成 / 总延迟，时间单位为 ms。横杠表示 fio 未提供该值。"
                  "队列中跨越预热边界的请求可能使样本数不同。各阶段的最大值和分位数不能相加。"])
    report._table(lines, ["组别", "负载", "样本数", "均值", "P99", "最大值", "≥2,000 ms 桶 %"],
                  [[_label(r), report.WORK[r["workload"]], *(_phases(r, field) for field in
                    ("n", "mean_ms", "p99_ms", "max_ms")), f"{r['latency_ge_2000_ms_pct']:.6f}"]
                   for r in ranked[:6]])
    lines.extend(["桶占比直接来自 fio 的 latency_ms，显示精度有限，不能据此还原精确请求数。"
                  "完成延迟覆盖提交后到收到完成通知的路径，无法单独判断盘内等待时间。", ""])
    jobs = {r["name"]: r for r in samples if r["status"] == "verified"}
    groups = {}
    for row in rows:
        if row["stack"].startswith("shorafs-") and row["name"] in jobs:
            groups.setdefault(row["workload"], []).append(row)
    if groups:
        lines.extend(["## shoraFS 最慢请求期间的并发进展", "",
                      "合并 HDD 和 T1。末列仅统计总延迟最大值达到一秒、且最长完成区间内"
                      "可推得至少一个其他请求开始并结束的任务。下界为零时无法判断。"
                      "计算假设至少一半请求的总延迟达到 P50 桶值的一半，详见 s6-hardware.md。"])
        table = []
        for work, group in groups.items():
            peaks = [r["lat_max_ms"] for r in group]
            slow = [r for r in group if r["lat_max_ms"] >= 1000]
            concurrent = sum(_progress(r, jobs[r["name"]]) > 0 for r in slow)
            table.append([report.WORK[work], str(len(group)), str(len(slow)), f"{min(peaks):.3f}",
                          f"{max(peaks):.3f}", str(concurrent)])
        report._table(lines, ["负载", "任务数", "≥1 秒", "最小峰值 ms", "最大峰值 ms", "有并发进展"], table)
    reads = [r for r in rows if r["tier_writes"] is not None]
    if reads:
        lines.extend(["## shoraFS 随机读", "",
                      "IOPS 为 fio 采样区间的最小值和最大值。读缓存计数覆盖整项任务，含随机预热。"
                      "写入指新增写记录次数，不能当作命中次数。空间量取任务结束后的文件系统快照。"])

        def pair(a, b):
            return f"{a} / {b}" if a is not None and b is not None else "—"

        report._table(lines, ["组别", "QD", "IOPS 最小 / 最大", "命中 / 符合条件", "读缓存写入",
                              "live / written 字节"],
                      [[_label(r), str(r["qd"]), pair(r["iops_min"], r["iops_max"]),
                        pair(r["tier_hits"], r["tier_eligible"]), str(r["tier_writes"]),
                        pair(r["live_bytes"], r["written_bytes"])] for r in reads])
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("--final", action="store_true", help="require the complete final archive")
    parser.add_argument("--overlap-csv", action="store_true",
                        help="report conditional progress bounds during the longest completion interval")
    actions = parser.add_mutually_exclusive_group()
    actions.add_argument("--output", type=Path, help="create a new report file")
    actions.add_argument("--check", type=Path, help="verify an existing report byte for byte")
    args = parser.parse_args()
    try:
        text = (overlap_csv if args.overlap_csv else render)(args.archive, final=args.final)
        if args.check:
            if args.check.read_bytes() != text.encode("utf8"):
                parser.error("Report differs from verified evidence")
        elif args.output:
            with args.output.open("x", encoding="utf8", newline="") as f:
                f.write(text)
        else:
            print(text, end="")
    except (report.ReportError, OSError):
        parser.error("Unable to verify the public archive or access the report")


if __name__ == "__main__":
    main()
