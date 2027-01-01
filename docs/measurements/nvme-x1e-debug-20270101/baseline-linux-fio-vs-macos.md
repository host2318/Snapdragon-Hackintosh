# NVMe 基线（Linux 原生 nvme0n1，Micron MTFDKCD1T0TGE-1BK1AABLA fw 1000V6LN）
fio 3.38, direct=1, libaio, runtime=10s, 2026-12-31 23:10, Ubuntu rootfs ext4 /dev/nvme0n1p3
读走裸设备（只读安全），写走 /root/fio-w.bin 文件 direct I/O，测后已删除。

## 读
| 项 | BW | IOPS | 延迟 |
|---|---|---|---|
| seq read 1M QD1 (raw) | 2353 MiB/s (2.41 GB/s) | 2353 | clat avg ~117us |
| randread 4k QD1 (raw) | 116.7 MiB/s | 29,876 | clat avg ~33us |
| randread 4k QD32 (raw) | 1056 MiB/s | 270,388 | clat avg ~118us |

## 写
| 项 | BW | IOPS |
|---|---|---|
| seq write 1M QD1 (file direct) | 3986 MiB/s (4180 MB/s) | 3,987 |
| randwrite 4k QD1 (file direct) | 299 MiB/s | 76,449 |
| randwrite 4k QD32 (file direct) | 635 MiB/s | 162,505 |
| seq write 128k QD32 (file direct) | 2223 MiB/s | 17,792 |

注意：seq write 1M QD1 4.1GB/s 疑含设备写缓存吸收（10s 窗口未 flush），实际稳态应低于此值。

## macOS 侧对照（PR60 shim 驱动，21:20 实测，见会话日志）
| 负载 | PR60 shim |
|---|---|
| 1GB 大块顺序写（page-cache 表观） | 542 MB/s |
| 2GB 内随机 4KB 写（python 单线程，表观） | 9.10 MB/s ← 病理 |

## 核心结论
硬件能力：4K 随机写 QD1 = 76.4k IOPS（299MB/s）。PR60 shim 的 9.1MB/s 表观吞吐意味着**串行化后每命令开销 ~110us/命令级别**（16 槽异步引擎预期可逼近并发上限）。

## macOS PR60 侧对齐基线（2027-01-01 00:20，fio 3.36 源码编译 @ /Users/xnu/fio-fio-3.36）

| 项目 | Linux fio 基线 | macOS PR60 实测 | 差距 | 说明 |
|---|---|---|---|---|
| 大块顺序读 1M QD1 | 2.41 GB/s | **853 MB/s**（purge 后真实） | 2.8x | 同步驱动路径上限 |
| 1GB 大块顺序写 1M QD1 | 542 MB/s | **991 MB/s（表观）** | — | F_NOCACHE 版 1271 MB/s；写入未被同步落盘，表观值 |
| 4K 顺序写 512M | 174 MB/s | **417 MB/s（表观）** | — | 107k IOPS；同上为页缓存吸收值 |
| 4K 随机读 QD1 | 29.9k IOPS / 119.6 MB/s | **14.5k IOPS / 58.1 MB/s**（真实） | 2.1x | 延迟受限，驱动单命令路径 |
| 4K 随机读 QD32 | 270k IOPS / 1.08 GB/s | **~15.2k IOPS / 60.8 MB/s**（真实） | 18x | posixaio 有效深度仅 4-8，读并行未建立 |
| 6 路并发 4K 顺序写 | ~326 MB/s | **643 MB/s（表观）** | — | 页缓存吸收 |
| 4K 内随机写 QD1 | 9.10 MB/s / 2.3k IOPS | **12.40 MB/s**（randtest.py）；fio 缓冲版 **29.1 MB/s / 7.4k IOPS** | — | 真实脏压回写；病理复现 |
| 4K 内随机写 QD32 | 162.5k IOPS | **29.6 MB/s / 7.6k IOPS**（真实脏压） | 21x | 写并行完全未建立，脏压即瘫痪 |

### 关键平台发现（重要）
1. **fsync() 在这套 APFS 栈上近乎空操作**：512MB 随机写 + 每 1MB fsync，iostat 显示 5 秒内仅 ~15-30MB 落盘；fsync-per-op 15k IOPS 物理不可能。→ 数据持久性保证失效，与本日多次 unclean unmount 升级互为印证；掉电丢数据风险真实存在。
2. **macOS fio direct=1 = F_NOCACHE，但本栈对写不生效**（写不产生同步磁盘 I/O），读生效（purge 后读速即真实）。
3. 稀疏洞读会给出假速度（0 字节洞零成本），读基线必须先真实填盘 + purge。
4. 随机写真实吞吐由脏页回写压力决定（表观 vs 真实差 20-30 倍），这正是 §11.3.6 病理的宏观表现。
