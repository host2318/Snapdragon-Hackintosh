# X1E NVMe Stage-1 驱动调试报告（v3→v10，2026-12-31 至 2027-01-01）

机型：联想 Yoga Air 14s Q8X9（Yoga Slim 7x，83ED；Snapdragon X Plus X1P-64-100，10 核 4+3+3；32 GB LPDDR5X；SoC 平台 qcom,x1e80100），UniXNU/macOS 27.3
盘：Micron MTFDKCD1T0TGE 1TB。存储布局：p4 主 APFS 容器 632.4GB + p5 ISC 引导容器 511.3MB（磁盘最尾部）。

## 症状

- paravirt NVMe 盘回写路径仅 ~5-7MB/s，随机 4KB 写时脏页堆积即系统瘫痪（§11.3.6 病理）。
- 新驱动线（v3-v8，异步引擎 + Stage-1 同步路径重构）全部启动失败，卡死在同一位置：
  `apfs_extract_root_hash_arm: could not retrieve system-volume-auth-blob from device tree`
  → 根挂载失败 → `IOSetRecoveryBoot(BSD_BOOTFAIL_MEDIA_MISSING)` → 写 boot-picker-bringup-reason
  → `IOServiceWaitForMatchingResource("IONVRAM", UINT64_MAX)` 永久挂起。

## 排除项（重要的红鲱鱼）

1. **auth-blob ENOENT 是红鲱鱼**：macOS 侧 `ioreg` 证实 `/chosen/system-volume-auth-blob` 在**成功的 PR60 启动里同样不存在**（count=0），根卷 Sealed: Broken 照样挂载成功。报错两条路径都发生，不是死因。
2. **ADT 的 `ane` 节点排除**：Test-A（v8 KC + PR60 无 ane ADT）死在同一位置。
3. **APFS 容器状态排除**：Test-B（PR60 四件套原样还原）进桌面成功。
4. 引导链（UniXNU.efi/DarwinBoot.efi/unixnu.toml，`rootauth=0`）两版完全相同，排除。

## 决定性证据：v9-diag 全量 I/O 追踪

给驱动加全量 I/O 追踪（前 256 条逐条 + 1/64 采样 + 全部写/错误/BLOCKED/flush，带 uptime 时间戳，落盘 klog 环）后拿到铁证：

- 整个启动过程 **0 写、0 拦截、0 Flush、0 错误**，纯读。
- 两条读流交替：主容器 checkpoint 描述符区（LBA ~677.78M）+ ISC 容器超级块区（LBA ~1999.36M）。
- 每条读 NVMe 线上仅 **1.5ms** 完成，但请求间隔**整整 1.000 秒** → 1 IOPS 龟速爬行。

**这不是死机，是挂载在以 1 IOPS 爬行**：checkpoint 重放要数小时，ISC 小容器先爬完即报 auth ENOENT，此时主容器还没挂上 → root 判定 media missing → NVRAM 等待假死。

## 根因：一个字符级的 IOLock 唤醒不匹配

```c
completerLoop:  IOLockSleepDeadline(done_lock_, this, deadline, THREAD_UNINT);   // 睡在 this
finish_ctx:     IOLockWakeup(done_lock_, &done_list_, true);                     // 唤醒 &done_list_
```

event 不匹配 → 唤醒永远打不中 → completer 线程只能靠 1 秒 deadline 超时醒来捞一次结果。**每个 I/O 完成都被拖到 ~1 秒才交付给 APFS。**

这一个 bug 解释了全部历史现象：
- v1-v8 全部阵亡（1 IOPS 爬行 → 挂载超时假死）；
- PR60 独活（其完成路径直接交付，不经 completer）；
- 大概率也是最初 5-7MB/s 写病理的根（写完成同样被拖 1 秒）。

## 修复（v10）与验证结果

sleep event 改为与 wakeup 对齐（`&done_list_`），deadline 1000ms→100ms 作兜底。v10 部署后：

| 项目 | PR60（修复前） | v10 | Linux fio 硬件基线 |
|---|---|---|---|
| 引导到桌面 | ✅ 但病理在 | ✅ **3 分半完整走通** | — |
| 1M 顺序写回写（iostat 实测落盘） | 5-7 MB/s | **543-938 MB/s** | 542 MB/s |
| fsync 持久性 | **近乎空操作**（15k IOPS 假象，掉电丢数据） | **181 IOPS 真实落盘**（5.5ms/op） | — |
| 驱动线级 I/O 延迟 | — | **p50 = 17μs**（klog dt 分解） | ~33μs（QD1 randread） |
| 4K 随机写脏压 | 9-12 MB/s | ~7-15 MB/s | 299 MB/s（76k IOPS） |

- 写病理的**灾难性部分已消除**：顺序回写打平硬件水平，fsync 从空操作变为真实持久化（此前与本栈反复 unclean unmount 互为因果）。
- 随机写并行瓶颈仍在（单同步队列，脏压 ~10MB/s 量级）→ 第二阶段 ASYNC=1 十六槽并发引擎的目标。

## 附属工具

- `parse_klog.py`：klog 环解析器（sector 2000407183 起 1MiB，magic X1ELOG01，头 64B：seq/pos/cap/wrapped，pos 为累计写入量需取模）。
- `bench.c`：macOS 侧 C 基准（F_NOCACHE/脏压两模式）。注意本栈平台特性：fio `direct=1`(F_NOCACHE) 对写不生效、对读生效；稀疏洞读会给假速度，读基线必须先真实填盘 + purge。
- `baseline-linux-fio-vs-macos.md`：Linux fio 基线 + macOS PR60/v10 对照全表。

## 构建备注

- KC 构建须 `X1E_KC_PROFILE=26C60`（kernelcache 取 build/26C60/kc-26C60-vma2.bin）。
- 驱动源路径：`tools/stage1-kc/native-nvme/X1ENVMeBlock.cpp`。
- macOS 关机问题（"Userspace teardown took 85774ms → 看门狗强制 PSCI SYSTEM_RESET"）与 fsync 空操作同源，v10 后待复测验证。
