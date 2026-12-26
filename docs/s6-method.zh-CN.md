# S6-A 四盘性能对照方法

[英文原文](s6-method.md) · [四盘实测设置](s6-hardware.md)

[RAID10 挂载选项对照](s6-candidate.md)单独检验新选项，使用 QEMU 内存盘，
不计入 32 GiB 真机矩阵。

[矩阵工具](../benchmarks/hc620/s6matrix.py)只生成任务、核对 fio JSON 和统计结果。
本页的实测数字均来自历史 dm-zoned 归档。QEMU 缩小验证与 HC620 实机验收分别报告。

## 测量单元

每个 RAID0、RAID10、RAID5、RAID6 布局各做三轮。每轮内固定一个栈、一个文件和以下顺序。
轮内不清缓存、不重挂。轮间记录预处理写入量、空闲区、缓存水位和写回是否进入稳态。
历史对照每盘取 40 GiB，实际几何不同时必须单列。新建空卷的短测只能回答
短时性能问题。高占用、缓存耗尽和 GC 稳态需要独立的长测及时间序列。

| 栈 | 用途 | 每轮任务 |
|---|---|---:|
| shorafs-t1 | 主对照。8 GiB Optane 预算内分给干净读缓存 6 GiB、文件暂存和 RAID 条带暂存各 512 MiB，余量留给开销 | 6 |
| shorafs-hdd | 关闭 Optane 的机械盘参考组 | 6 |
| xfs、btrfs | 各自在原生 RAID 上测，顺序项参与目标对比，随机项单报 | 各 6 |
| raw | 独立原生分区导出，省略两项随机写 | 4 |

全矩阵 336 个任务，汇总 112 格。每格三个独立样本。每轮开始前核对成员、导出、容量、
缓存与版本。完成后验证重挂读回，保留错误计数和同步结果。执行器负责验证这些条件。
离线解析器只核验 fio 提供的测量证据，无法仅据 fio 判断持久性、真实介质、挂载或预热状态。

| 顺序 | workload | 操作 | 块大小 | QD | 计量 |
|---:|---|---|---|---:|---|
| 1 | seq-write | 顺写 | 1 MiB | 16 | 32 GiB 一遍，fallocate=none，end_fsync=1 |
| 2 | seq-read | 顺读 | 1 MiB | 16 | 32 GiB 一遍 |
| 3 | randread-qd1 | 随机读 | 4 KiB | 1 | 预热 10 秒，计量 60 秒 |
| 4 | randwrite-qd1 | 随机写 | 4 KiB | 1 | 同上 |
| 5 | randread-qd32 | 随机读 | 4 KiB | 32 | 同上 |
| 6 | randwrite-qd32 | 随机写 | 4 KiB | 32 | 同上 |

使用单任务 libaio、direct=1、randrepeat=1、randseed=47011。文件随机工作集 32 GiB。
所有读操作加 --readonly。原生 raw 从空的专用导出起点顺写，启用 ZBD，限制最多八个打开区，
禁止越过写指针读。raw 的 size 覆盖完整逻辑区，顺序 io_size 限定数据量。例如 RAID5
每个 1 GiB 区有效 768 MiB，32 GiB 跨 43 个区。随机读在这些区的已写范围内进行，
地址分布受 ZBD 约束。绝不向裸卷随机覆盖。
[2026-12-18 的 S1.5 裸卷复测](hc620-raw-retest.md)只含顺序项，保留为历史版本参考，
不能代填本轮的裸卷随机读或充当新版本的测量结果。

smoke 将数据量和文件工作集缩至 32 MiB，随机预热 1 秒、计量 2 秒，允许指定虚拟单盘区长。
任务名带 smoke 前缀。其几何、时长、缓存容量和 CPU 调度均与目标机器不同。compare 拒绝该配置。

## 数字如何解释

- 带宽用 fio 方向统计的 io_bytes 除以 runtime 换算为 MiB/s，同时校验 bw_bytes。
  IOPS 用 fio 报告值，核对 total_ios 和 runtime。预热结束时可能有一队在途请求。
  实测 fio 3.36 的 QD32 样本中，total_ios 为 983、总延迟样本数为 1014、数据量为
  1015 个块。保留三个计数，要求 total_ios ≤ lat_ns.N = clat_ns.N ≤ 块数 ≤ total_ios + QD。
  顺序项要求三个计数一致，完整传输指定数据量。
- 平均、P50、P95、P99、P99.9 和最大延迟均用 **lat_ns 总延迟**换算成毫秒。
  拒绝只提供 clat_ns 完成延迟的结果。fio 的直方图分位数可能略高于实际最大值。
  记录每轮独立分位数，再统计三轮的最小、中位和最大值，不合并样本或平均分位数。
- qd_pct 是 iodepth_level 中配置队深所在桶的比例。effective_qd 以各桶下界加权并按
  百分比总和归一，仅估算 fio 在途深度。fio 会把非零的小比例向上显示为 0.1%，
  因此总和可能略高于 100%。不能由此推知单盘硬件队列深度。
- end_fsync 表示成功任务要求结束刷盘。即使启用，fio 3.39 历史样本仍报告 sync.total_ios=0。
  sync_ios 保留原始计数，不据此推算最后一次刷盘用了多久。随机写沿用历史设置，无逐笔
  fsync/FUA。wall_ms 记录整个 fio 进程用时，post_sync_ms 记录执行器在进程结束后额外
  同步的用时。两者均在 fio 方向统计之外单列，缺失留空。同一格有计时就要三轮齐全。
  额外同步可能改变下一项的缓存状态，复测报告需注明执行位置及与历史的差异。
- 每格的带宽或 IOPS 选 ext4、XFS 中较高者，P99 独立取较低者。速率比和 P99 比都用
  新值除以对照。随机读 QD1 速率需不低于对照，其余速率需更高，P99 需不高于对照。
  主组的顺读/顺写进阶目标依次为 RAID0 800/800、RAID10 700/400、RAID5 650/550、
  RAID6 450/400 MiB/s，随机写目标为对照 IOPS 的十倍。上下文组仅列差值。
  不同 fio 版本会标注 same_fio=False。rate_ok 和 p99_ok 是数值比较，不自动签署硬件验收。

## 两套历史对照

11 月 27 日原始单轮与[12 月 19 日 S1.5 三轮](hc620-dm-controls.md)分别核对。
两者均为四盘 dm-zoned、md、8 GiB dm-cache 写穿、fio 3.39。已按任务逐一重读 48 份
原始 JSON 和 144 份 S1.5 带缓存 JSON，核对版本、任务参数、方向、总量、时长、队深、
延迟字段及 CSV 舍入精度。两套对照的顺序 QD16 桶均为 99.954224%，随机目标桶均为
100%。S1.5 无缓存组只有顺序数据，排除在此对照之外。

原始测试沿用前一组合的 dm-zoned 状态，空闲常规缓冲从每盘 486–490/520 降到约
161/520，可能压低后测的 RAID5 和 RAID6 成绩。未记录 WCE。md 使用 assume-clean
且无位图，不能用该结果证明崩溃一致性。S1.5 各轮重置 dm-zoned，WCE 开，
每项结束时每盘至少还有 436 个空闲常规缓冲。两批数据都无法代表缓冲耗尽后的稳态。
例如 RAID6 顺写两套对照相差超过三倍，报告应并列给出两次比较，不把两批合并取中位数。

下表顺序速率单位为 MiB/s，随机速率为 IOPS，P99 单位为毫秒。E 表示 ext4，X 表示 XFS，
相同数值优先列 E。11 月是一轮结果，12 月是各文件系统三轮中位数。比较使用未舍入值。

| 布局 | 负载 | 11 月速率 | 11 月 P99 | 12 月速率 | 12 月 P99 |
|---|---|---:|---:|---:|---:|
| RAID0 | seq-write | 556.92 E | 80.216 X | 569.28 X | 64.750 X |
| RAID0 | seq-read | 362.54 E | 375.390 E | 359.64 E | 421.528 E |
| RAID0 | randread-qd1 | 208.37 E | 15.139 E | 208.78 E | 15.401 E |
| RAID0 | randwrite-qd1 | 1108.20 X | 2.540 E | 1114.76 E | 2.441 E |
| RAID0 | randread-qd32 | 2016.40 E | 132.645 E | 2066.66 E | 128.451 E |
| RAID0 | randwrite-qd32 | 1324.51 E | 152.044 X | 1318.52 X | 162.529 X |
| RAID10 | seq-write | 268.12 E | 177.209 X | 284.41 E | 119.013 X |
| RAID10 | seq-read | 339.14 X | 274.727 X | 343.42 X | 320.864 X |
| RAID10 | randread-qd1 | 206.48 E | 12.648 E | 208.35 X | 11.207 X |
| RAID10 | randwrite-qd1 | 569.39 E | 3.260 E | 582.82 E | 3.326 E |
| RAID10 | randread-qd32 | 1502.69 X | 168.821 X | 1527.79 E | 170.918 E |
| RAID10 | randwrite-qd32 | 793.62 E | 162.529 E | 773.84 X | 156.238 X |
| RAID5 | seq-write | 112.46 E | 316.670 E | 222.52 X | 320.864 E |
| RAID5 | seq-read | 242.15 E | 467.665 E | 237.74 E | 492.831 E |
| RAID5 | randread-qd1 | 194.67 E | 16.908 E | 191.45 E | 17.433 E |
| RAID5 | randwrite-qd1 | 84.17 E | 21.103 E | 84.74 X | 22.675 X |
| RAID5 | randread-qd32 | 1485.74 E | 158.335 X | 1500.82 E | 164.626 E |
| RAID5 | randwrite-qd32 | 417.05 X | 283.116 X | 336.67 E | 367.002 X |
| RAID6 | seq-write | 82.65 E | 1216.348 E | 252.27 E | 509.608 X |
| RAID6 | seq-read | 188.56 E | 488.636 E | 201.40 E | 480.248 E |
| RAID6 | randread-qd1 | 190.75 E | 17.170 E | 192.54 E | 17.170 E |
| RAID6 | randwrite-qd1 | 93.40 X | 20.578 E | 93.08 X | 20.840 X |
| RAID6 | randread-qd32 | 1523.89 E | 152.044 E | 1559.24 E | 145.752 E |
| RAID6 | randwrite-qd32 | 397.71 X | 235.930 X | 324.95 E | 254.804 E |

## 离线复核

从仓库根目录使用 Python 3.11 或更高版本。原始 11 月归档仅在本地保留，
设 original 指向含 performance.csv 和 fio-raw.tar.gz 的目录。

```sh
tool=benchmarks/hc620/s6matrix.py
python3 -m unittest discover -s benchmarks/hc620 -p test_s6matrix.py
python3 "$tool" plan
python3 "$tool" plan --smoke --stack raw --raw-zone-mib 32
python3 "$tool" controls --csv "$original/performance.csv" --archive "$original/fio-raw.tar.gz"
python3 "$tool" controls --s15 --csv benchmarks/results/s15-hc620-dm-jobs.csv \
    --archive docs/evidence/s15-hc620-dm-controls.tar.gz
```

执行器使用 jobs(layout, stack, rep) 保持同一轮的先后顺序，通过 fio_args(job, filename, output)
取得参数列表。解析时调用 parse(job, raw, wall_ms=..., post_sync_ms=...)，raw 为已解码的
fio JSON。每行保存一条返回记录，不保存原始设备路径。下例的 input 指向这些记录组成的
JSONL，或包含每个任务的 NAME.json 的目录。目录模式只使用 fio 输出，额外计时留空。
默认检查完整矩阵。按范围复核时可重复传入 --layout 和 --stack，每个选定单元仍须有三轮。

```sh
python3 "$tool" summary --input "$input"
python3 "$tool" compare --input "$input" --csv "$original/performance.csv" \
    --archive "$original/fio-raw.tar.gz"
python3 "$tool" compare --input "$input" --s15 --csv benchmarks/results/s15-hc620-dm-jobs.csv \
    --archive docs/evidence/s15-hc620-dm-controls.tar.gz
```

## 可复核归档

[11 月汇总表](../benchmarks/results/s6-dm-november.csv)保留 48 个历史单元中用于计算门槛的指标。
它来自原始 fio JSON 和 performance.csv 的逐项核对，保留未按展示精度舍入的值。
[归档器](../benchmarks/hc620/s6archive.py)读取此表和仓库中的 12 月对照，分别取较高的速率和较低的 P99。
读写缓存组的 6 GiB 记录区包括 8 KiB 缓存头和 786,431 条 8 KiB 记录。
每条存一个 4 KiB 页，合计约 3 GiB 有效负载。再加两个 4 KiB 设备头，文件总长度为
6,442,459,136 字节。可用 `shora cache-file-plan 786431` 预先核对三项容量。
命中百分比仅针对实际发给该层的查询，未进入查询的冷缺失另计。

每个任务保存 `job`、原始 fio 对象 `raw`、`session`、`wall_ms`、`post_sync_ms`、
`io_before` 和 `io_after`。快照为五行，前四行是机械盘，第五行是傲腾。
每行按顺序记录读操作、读扇区、写操作和写扇区的累计数。区间写入比的分子含 fio
预热和额外同步。分母仅为计量阶段的写入字节，不能直接推断内部回收放大。

重挂检查单独一行，包含同一 `session`、`layout`、`stack`、`rep`、`verified`、
`sha256`、`elapsed_s` 和 `metrics`。记录摘要范围与核验方式。shoraFS 需要明确的脏页、
校验和错误计数。缓存组还需给出暂存和读缓存容量及实际暂存写入量。无缓存组拒绝外部缓存活动。
保存前移除主机路径、设备名和未列入指标的字段，再次解析核对结果。

```sh
python3 benchmarks/hc620/s6archive.py --jobs jobs.jsonl --checks checks.jsonl --output partial
python3 benchmarks/hc620/s6archive.py --jobs partial/evidence.jsonl.gz \
    --checks partial/checks.jsonl.gz --output replay
```

只有通过重挂核验的整轮才参与汇总。缺失数据的单元保留空值。
指定 `--final` 会拒绝少于 336 个任务或 60 次重挂验证的输入。
输出目录必须尚未存在。随仓库的合成测试覆盖归档、拒绝条件和逐字节复算。

## 从公开归档生成中文报告

[报告工具](../benchmarks/hc620/s6report.py)使用归档目录中的 `evidence.jsonl.gz` 和
`checks.jsonl.gz` 重算三轮统计及两套历史门槛，并逐行核对 `jobs.csv`、`checks.csv` 和
`cells.csv`。仅接受归档器输出的脱敏字段与任务顺序。预览筛选只影响展示，其他布局中的
数据不一致也会令核对失败。含分阶段统计的归档还须逐任务核对
[延迟附表](s6-hardware.md#attribute-long-requests) `tails.csv`，每个通过重挂验证的任务恰好一行。

```sh
python3 benchmarks/hc620/s6report.py partial --layout raid10 --stack shorafs-t1 --stack shorafs-hdd
python3 benchmarks/hc620/s6report.py complete --final --output summary.md
python3 benchmarks/hc620/s6report.py complete --final --check summary.md
```

默认预览报告列出全矩阵进度和所选范围内的完成度。未集齐三个完整重挂组的单元不进入对比。
终版只接受 `s6archive.py --final` 生成的完整归档，不能筛选。输出文件必须尚未存在。
`--check` 按字节核对已发布的 Markdown。

速率和 P99 各取三轮中位数再计算 T1/HDD 比值。两套 dm-zoned 对照的达标数分别计算。
速率短板按实测与门槛之比从小到大选取，P99 短板取该比值最大者。
归档简表最后两列按布局计数。T1 的六项分别要求速率、P99 同时达标。
XFS 和 Btrfs 各考核两项顺序吞吐。HDD 的 24 格、裸卷的 16 格及 XFS 和 Btrfs 的
32 格随机项仅供参考。T1 的进阶目标另计。逐项数值比较及速率与 P99 的三轮最小值、
中位数和最大值保留在 `cells.csv`。最慢请求取各轮 fio 总延迟最大值中的最大者。
额外同步按随机写任务单列。三轮的读缓存查询命中率用累计命中数除以累计查询数，
缺计数或无查询时留出说明。另在两个随机读阶段前后调用 `shorafs cache tier FILE`，
将 `eligible` 和 `eligible_hits` 的增量分别存为 `tier_qd1_eligible` / `tier_qd1_hits`
与 `tier_qd32_eligible` / `tier_qd32_hits`。统计含预热、未发起查询的冷缺失，
不含 RAM 命中、多页读取、手动预取和阶段结束后的抽样核验。

文件层会把多个离散改写打包成整条带。即使配有 RAID 暂存，也可能没有部分条带。
记录 `stripe_capacity`、`stripe_staged_bytes` 和 `stripe_bypass_bytes`。
只有容量和直写量都有证据时，才接受已配置但暂存量为零的样本。此时不能把加速归因于
RAID 暂存。文件层暂存仍须有真实流量。另列拆分校验缓存的字节数、命中、缺失和拒绝次数。
