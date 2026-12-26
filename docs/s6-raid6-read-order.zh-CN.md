# S6 RAID6 连续读的乱序与预读

[English](s6-raid6-read-order.md)

[首轮四盘数据](evidence/s6-hc620/jobs.csv)中，T1 RAID6 的 32 GiB 顺序读为
390 MiB/s，P99 为 80.22 ms，最长 83.94 s。四盘读到的总字节等于文件长度。
这轮没有显示明显的重复读取，也没有逐请求地址。下面的模拟专门检验乱序敏感性，
不能用来解释最长停顿或预测真机提速。

## 实现与边界

在 `shorafs mount` 中指定 `--join-raid6-reads` 启用。挂载要求使用原生 v9 RAID6、
Format 3 和条带缓存，只读及读写挂载都支持。卸载时报告 `join_raid6_reads=1`。
`--parallel-reads` 单独控制 4 KiB 提示路径，两者可以分别测试。

`array_options::join_raid6_reads` 默认关闭。仅 native v9 RAID6 在开启后对已封闭的
完整条带复用 RAID10 的读流表。补齐缺口时合并近期相邻区间，有未接上的前向片段时
暂缓补充。半窗边界允许补充，避免每轮增加短尾命令。刚填补缺口时，若独立的预读
小于本次需求则等下一轮，避免大幅乱序时的短命令。这里没有镜像分工，两个校验盘仍
按原规则参与恢复。条带缓存、在途预算、封闭边界、物理带固定、快照及校验要求保持原状。

[同一份模拟镜像](../benchmarks/shorafs-read-sequence.cpp)上逐项开关，四个 256 MiB
分区尺寸的内存成员，64 KiB 单元，130 个逻辑区。Format 3 的 128 MiB 文件每个
4 KiB 页面带有不同标识。使用 8 MiB 追加窗口创建数据，每次冷开重新建立挂载状态。
文件 RAM 16 MiB，干净层 6 GiB，两个暂存设备各 512 MiB，拆分校验与条带缓存各
64 MiB，索引缓存 65,536 页，创建时校验索引脏页限额 8,192。干净层复用已初始化
的模拟设备，每次重新连接且不沿用旧证明。逐请求比对所有返回字节，交叉检查
阵列和适配器的调用计数。

## 四盘合计读调用和流量

[80 行结果](../benchmarks/results/s6-raid6-read-order.csv)中每对按关闭、开启排列。
请求顺序定义与 [RAID10 探针](shorafs-read-sequence.zh-CN.md)相同。
1 MiB 的 shuffle4、shuffle16 和 random 对种子 47011 至 47020 求算术平均。
其余使用 47011。放大按四个成员读取量除以实际请求量计算。

| 轨迹 | 调用次数 | 放大 | 同盘地址跳变次数 |
|---|---:|---:|---:|
| 1 MiB 顺读 | 108 → 74 | 1 → 1 | 0 → 0 |
| 1 MiB 相邻互换 | 256 → 86 | 1 → 1 | 254 → 20 |
| 1 MiB shuffle4 | 253.4 → 99.4 | 1.0867 → 1 | 201.6 → 21.2 |
| 1 MiB shuffle16 | 255.2 → 249 | 1.0557 → 1 | 241.6 → 234.2 |
| 1 MiB 全文件打乱 | 256 → 256 | 1.0027 → 1.0006 | 252.4 → 252.4 |
| 1 MiB 逆读 | 256 → 256 | 1 → 1 | 254 → 254 |
| 128 KiB shuffle4 | 1308 → 102 | 1.2383 → 1 | 828 → 12 |
| 4 KiB 随机冷读 | 4096 → 4096 | 16 → 16 | 4090 → 4090 |

**代价集中在单次补充量和局部逆序**。顺读时涉及成员 I/O 的请求从 31 增到 36。
1 MiB shuffle4 每轮最重请求对单盘的读取量均值从 1 增到 3 MiB。
双流交错的地址跳变从 72 增到 78。全文件打乱的种子 47013 多读了 256 KiB。
每条轨迹的 peak_member_kib 记录一个请求在一块成员盘上的最大读取总量，
peak_extra_kib 记录任意请求前缀累计成员读取超过累计需求的最大字节差，单位 KiB。
这个差值包括校验放大及重复读取，不能解读成当前缓存大小。

**4 KiB 冷读仍需完整校验片**。全文件打乱后取前 4,096 页，需求 16 MiB。
每次先尝试锁外提示，再走正常文件读取。4,096 次条带命中均伴随提示取数，
仍需 4,096 次成员读取，累计 256 MiB。不能将命中数直接换算为避免的机械盘
命令。对照未覆盖先前随机写后已打包的热页，参见[地址复用](s6-seeded-read.zh-CN.md)。

一个调用者同步按给定顺序读，每个成员有独立线程。没有实际 FUSE 派发、锁竞争、
机械寻道、内核拆分或设备延迟。乱序组大小与 fio 队深没有对应关系。真机复测应
同时比较回调 P99、持锁峰值、成员读调用和读取量。仅凭调用次数下降无法判断收益。

## 复现

以下命令使用 Clang 18 和 libstdc++。不同标准库的 shuffle 排列可能不同。
不传参数仍运行原有 RAID10 探针。

```sh
xmake f -m release --benchmarks=y
xmake build shora_fs_read_sequence
build/linux/x86_64/release/shora_fs_read_sequence --raid6 > build/read-order.csv
cmp build/read-order.csv benchmarks/results/s6-raid6-read-order.csv
python3 -m unittest discover -s benchmarks -p test_shorafs_read_order.py
```
