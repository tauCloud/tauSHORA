"""Audit cold.csv and summarize device traffic and side effects of the public S6 runs."""

import argparse
import csv
import re
from collections import defaultdict
from pathlib import Path
from statistics import median

import s6archive as archive
import s6capture as capture
import s6matrix as matrix
import s6report as report

COLD = ["layout", "stack", "rep", "warm_bytes", "warm_MiB_s", "warm_p99_ms", "warm_max_ms",
        "warm_ms", "sample_pages", "sample_page_bytes", "sample_sha256", "cold_method",
        "verify_ms", *capture.COLD_COLUMNS]
F3 = ("gc_slices", "resets", "relocated", "gc_blocking", "staged", "replaced", "drained",
      "bypass", "capacity", "stripe_capacity", "stripe_staged_bytes", "stripe_bypass_bytes")
MIB = matrix.MIB


class EffectsError(ValueError):
    pass


def require(ok, reason):
    if not ok:
        raise EffectsError(reason)


def cold_record(row, check):
    require(None not in row and None not in row.values(), "Ragged cold.csv record")
    require(row["sample_pages"] == "256" and row["sample_page_bytes"] == "4096"
            and row["sample_sha256"] == check["sha256"], "Invalid 256-page sample")
    require(row["warm_bytes"] == str(capture.SIZE) and check["warm_bytes"] == capture.SIZE,
            "Expected a 32 GiB warm write")
    for key in ("warm_MiB_s", "warm_p99_ms", "warm_max_ms", "warm_ms", "verify_ms"):
        row[key] = archive.number(float(row[key]), positive=True)
    require(row["warm_ms"] == check["warm_ms"] and row["verify_ms"] == check["verify_ms"],
            "Cold and warm timings disagree with checks.csv")
    require(row["warm_p99_ms"] <= 1.01 * row["warm_max_ms"] + .001 and row["warm_max_ms"] <= row["warm_ms"]
            and (row["warm_MiB_s"] + .0005) * (row["warm_ms"] + 1) >= 1000 * capture.SIZE / MIB,
            "Inconsistent warm throughput or latency")
    require(type(check["peak_rss_kib"]) is int and check["peak_rss_kib"] > 0
            and archive.number(check["open_ms"], positive=False) + row["warm_ms"] + row["verify_ms"]
            <= check["elapsed_s"] * 1000 + 1, "Invalid memory or mount metrics")
    if not check["stack"].startswith("shorafs-"):
        require(row["cold_method"] == "sample" and all(row[k] == "" for k in capture.COLD_COLUMNS),
                "Sample-only verification has unexpected tree fields")
        return row
    require(row["cold_method"] == "tree+sample" and row["algorithm"] == "shoraFS-4K-v1"
            and re.fullmatch("[0-9a-f]{64}", row["sha256_tree"]), "Invalid Format 3 tree fields")
    for key in capture.COLD_FIELDS:
        require(re.fullmatch("[0-9]+", row[key]), "Invalid tree counter")
        row[key] = int(row[key])
    require(row["bytes"] == row["live_bytes"] == capture.SIZE <= row["read_bytes"]
            and row["segments"] and row["windows"], "Invalid full cold read")
    require(row["index_cache_pages"] == 65536 and 0 < row["index_used_pages"] <= capture.METADATA_PAGES,
            "Invalid index cache size or allocated page count")
    require(row["payload_ms"] > 0 and row["assembly_ms"] + row["metadata_ms"] + row["payload_ms"]
            <= row["elapsed_ms"] <= row["verify_ms"], "Invalid cold read timing")
    budget = capture.STAGE if check["stack"] == report.T1 else 0
    require(all(type(check[k]) is int and check[k] >= 0 for k in F3)
            and check["staged"] == check["drained"] + check["replaced"]
            and check["capacity"] == check["stripe_capacity"] == budget, "Invalid Format 3 counters")
    return row


def read_cold(path, checks):
    pending = {(r["layout"], r["stack"], str(r["rep"])): r for r in checks}
    result = {}
    with path.open(encoding="utf8", newline="") as src:
        reader = csv.DictReader(src, strict=True)
        require(reader.fieldnames == COLD, "Unexpected cold.csv schema")
        for row in reader:
            key = row["layout"], row["stack"], row["rep"]
            require(key in pending, "Duplicate or unexpected cold.csv group")
            check = pending.pop(key)
            result[check["session"]] = cold_record(row, check)
    require(not pending, "Missing cold.csv groups")
    return result


def _load(directory, final):
    samples, checks, _ = report.load(directory, final=final)
    require(all(r["status"] in ("verified", "missing") for r in samples)
            and all(c["status"] == "verified" or (not c["jobs"] and c["verified"] is None)
                    for c in checks), "Only complete groups may enter a capture archive")
    checks = [c for c in checks if c["status"] == "verified"]
    cold = read_cold(directory / "cold.csv", checks)
    # load() validated fio records, snapshots and derived CSV fields. The four
    # per-member deltas are available only in the public evidence stream.
    jobs = {r["name"]: r for r in samples if r["status"] == "verified"}
    by_session = defaultdict(list)
    for record in archive.records(directory / "evidence.jsonl.gz"):
        row = jobs.pop(record["job"]["name"])
        require((row["post_sync_ms"] is not None) == (row["op"] == "randwrite"),
                "Unexpected post-sync measurement")
        for direction, index in (("read", 1), ("write", 3)):
            sectors = [b[index] - a[index] for a, b in zip(record["io_before"][:4], record["io_after"][:4])]
            require(len(sectors) == 4 and min(sectors) >= 0 and sum(sectors) == row[f"hdd_{direction}_sectors"],
                    "Invalid member sector deltas")
            row[direction] = sectors
        by_session[row["session"]].append(row)
    require(not jobs, "Incomplete per-member counters")
    return [dict(check=check, cold=cold[check["session"]], jobs=by_session[check["session"]])
            for check in checks]


def load(directory, *, final=False):
    try:
        return _load(directory, final)
    except EffectsError:
        raise
    except (OSError, EOFError, csv.Error, KeyError, TypeError, ValueError, OverflowError):
        raise EffectsError("Unable to validate public S6 evidence or cold.csv") from None


def groups(runs):
    """A two-run intermediate result is shown as two individual observations."""
    stacks = defaultdict(list)
    for run in runs:
        c = run["check"]
        stacks[c["layout"], c["stack"]].append(run)
    for (layout, stack), series in stacks.items():
        label = f"{layout.upper()} {report.LABEL[stack]}"
        if len(series) == 3:
            yield label + " ×3", series
        else:
            for run in series:
                yield f"{label} #{run['check']['rep']}", [run]


def number(value):
    if value == 0:
        return "0"
    return f"{value:.2g}" if value < .01 else f"{value:.2f}"


def traffic(series, op):
    """Median directional ratios and pooled directional sector shares by slot."""
    direction = op.removeprefix("rand")
    ratios, slots = [], [0] * 4
    for run in series:
        jobs = [j for j in run["jobs"] if j["op"] == op]
        if not jobs:
            return "—"
        sectors = [sum(j[direction][i] for j in jobs) for i in range(4)]
        logical = sum(j["io_bytes"] for j in jobs)
        ratios.append(512 * sum(sectors) / logical)
        slots = [s + n for s, n in zip(slots, sectors)]
    total = sum(slots)
    if not total:
        return "0× 无流量"
    shares = ["<1" if 0 < n * 100 < total else f"{n * 100 / total:.0f}" for n in slots]
    return f"{number(median(ratios))}× " + "/".join(shares)


def exceedances(values):
    if not values:
        return "—"
    peak = max(values)
    display = "<1000" if peak < 1000 <= round(peak, 2) else number(peak)
    return f"{sum(t >= 1000 for t in values)}/{len(values)} · {display}"


def resources(label, series):
    jobs = [j for run in series for j in run["jobs"]]
    checks = [run["check"] for run in series]
    return [label, number(max(c["peak_rss_kib"] for c in checks) / 1024),
            number(median(c["open_ms"] for c in checks) / 1000),
            number(median(run["cold"]["warm_MiB_s"] for run in series)),
            number(median(c["warm_ms"] for c in checks) / 1000),
            number(median(c["verify_ms"] for c in checks) / 1000),
            exceedances([j["max_ms"] for j in jobs]),
            exceedances([j["post_sync_ms"] for j in jobs if j["post_sync_ms"] is not None])]


def filesystem(label, series):
    checks = [run["check"] for run in series]

    def mib(k):
        return number(median(c[k] for c in checks) / MIB)

    def observed(k):
        return str(sum(c[k] > 0 for c in checks))

    return [label, "/".join(observed(k) for k in ("gc_slices", "resets", "relocated", "gc_blocking")),
            mib("relocated"),
            f"{mib('staged')} / {mib('bypass')}" if checks[0]["capacity"] else "未启用",
            f"{mib('stripe_staged_bytes')} / {mib('stripe_bypass_bytes')}" if checks[0]["stripe_capacity"] else "未启用",
            number(median(run["cold"]["read_bytes"] for run in series) / (1 << 30)),
            number(median(run["cold"]["payload_ms"] for run in series) / 1000),
            str(max(run["cold"]["index_used_pages"] for run in series))]


def render(directory, *, final=False):
    runs = load(directory, final=final)
    sections = list(groups(runs))
    complete = sum(len(series) == 3 for _, series in sections)
    mode = "终版" if final else "预览"
    lines = [f"# S6 设备流量与运行开销（{mode}）", "",
             f"已验证 {len(runs)}/60 轮，{complete}/20 个布局与栈组合已集齐三轮。"
             "带 # 的行是指定单轮，×3 的行合并三轮。"]
    if not runs:
        return "\n".join(lines) + "\n"
    lines.extend(["", "## HDD 流量", "",
                  "每格为同方向流量比和四个成员按槽位排列的扇区占比（%，取整）。"
                  "随机项合并 QD1 和 QD32。三轮流量比取中位数，盘间占比由三轮扇区合计计算。"
                  "横杠表示未执行。", "",
                  "分子是对应任务期间 HDD 同方向的扇区增量乘 512，覆盖启停、随机预热和额外同步。"
                  "分母只含 fio 计量字节。此比值不能分离 GC 放大，扇区占比也不代表磁盘忙碌时间。"])
    report._table(lines, ["组合", "顺写", "顺读", "随机写", "随机读"],
                  [[label, *(traffic(series, op) for op in ("write", "read", "randwrite", "randread"))]
                   for label, series in sections])
    lines.extend(["## 内存、预处理和长延迟", "",
                  "RSS 取导出或挂载进程的最高水位。启动、32 GiB 预写和重挂核验取中位数。"
                  "最后两列给出达到 1 秒的任务数 / 任务总数及最大毫秒数。"
                  "fio 每项只看总延迟最大值，无法由此统计慢请求次数。"
                  "额外同步只计随机写后单独执行的同步。"])
    report._table(lines, ["组合", "峰值 RSS MiB", "启动 s", "预写 MiB/s", "预写 s", "重挂核验 s",
                          "fio ≥1s · 最大 ms", "同步 ≥1s · 最大 ms"],
                  [resources(label, series) for label, series in sections])
    fs = [filesystem(label, series) for label, series in sections
          if series[0]["check"]["stack"].startswith("shorafs-")]
    if fs:
        lines.extend(["## Format 3 回收和缓存", "",
                      "GC 列为观察到回收切片、重置、有效数据搬迁和阻塞回收的轮数。"
                      "卸载时计数涵盖预写后的清理，不能定位到具体负载。"
                      "搬迁与两层暂存量分别取中位数。旁路表示绕过该层暂存，不能据此判断刷盘时点。"])
        report._table(lines, ["组合", "GC 切片/重置/搬迁/阻塞", "搬迁 MiB", "文件暂存/旁路 MiB",
                              "条带暂存/旁路 MiB", "冷读 GiB", "读数据 s", "最多已分配页"], fs)
        lines.extend(["冷读量与数据阶段耗时取中位数。Format 3 冷读整份文件并计算树摘要，"
                      "没有写入前的整树摘要可对照。已分配索引页上限为 393,216，"
                      "驻留缓存上限为 65,536 页。"])
    lines.append("所有栈都比对重挂前后 256 个 4 KiB 页的抽样摘要。裸卷、XFS 和 Btrfs 仅做抽样比对。")
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("--final", action="store_true", help="require the full final matrix")
    out = parser.add_mutually_exclusive_group()
    out.add_argument("--output", type=Path, help="create a new Markdown report")
    out.add_argument("--check", type=Path, help="verify an existing report byte for byte")
    args = parser.parse_args()
    try:
        text = render(args.archive, final=args.final)
        if args.check:
            require(args.check.read_bytes() == text.encode("utf8"), "Report differs from evidence")
        elif args.output:
            with args.output.open("x", encoding="utf8", newline="") as f:
                f.write(text)
        else:
            print(text, end="")
    except EffectsError as exc:
        parser.error(str(exc))
    except OSError:
        parser.error("Unable to read or write the report")


if __name__ == "__main__":
    main()
