// Clean-room NVMe IOBlockStorageDevice for the Yoga Slim 7x (X1E80100), stage 2.2b.
// Written from the NVMe Base Specification and Apple IOStorageFamily headers; no Linux/Windows driver code.
//
// Safety: Hardware-enforced LBA write whitelist. On startup, the driver reads the GPT and searches for
// Apple APFS (7C3457EF-0000-11AA-AA11-00306543ECAC) and iSC (69646961-6700-11AA-AA11-00306543ECAC) partitions
// strictly inside the safe gap [X1E_NVME_SAFE_FIRST, X1E_NVME_SAFE_LAST] (the free space you carved out for macOS,
// set per machine in config/machine.env and passed in by tools/stage1-kc/build-kc-x1e.sh).
// Only writes whose [lba, lba+nblks-1] fall 100% inside those Apple partitions are permitted; every other write
// (MBR/GPT/Windows/ESP/WINRE/etc.) is rejected with kIOReturnNotWritable. If the check fails, the disk stays RO.
//
// 2026-12-31 async rework (dirty-writeback fix), DEPLOYED AS STAGE-1: the original design ran every I/O
// fully synchronously —
// one command in flight, global io_lock_, busy-poll with IOFlushProcessorCache + DSB per poll iteration,
// data through a single 128 KiB bounce buffer. Large chunks amortized the overhead (~700 MB/s cached), but
// APFS dirty-page writeback is 4 KiB granular and collapsed to ~5-7 MB/s, stalling the whole system under
// dirty pressure (see 故障调试交接-20261224.md §11.3.6). Rework:
//   * qid1 = async queue, up to kAsyncSlots (16) commands in flight, harvested by a dedicated poller thread
//     that owns the CQ exclusively. SQ/CQ mapped cache-inhibited so polling needs no per-iteration flush.
//   * qid2 = sync queue for the legacy synchronous paths (klog ring, panic flush, whitelist discovery,
//     doSynchronize, and fallback when the slot pool is exhausted inside completion context). Panic/klog
//     behaviour is byte-for-byte the upstream logic, just pointed at qid2. Admin queue untouched.
//   * Exactly one IOStorage::complete per doAsyncReadWrite call (chunks tracked by CmdCtx), preserving
//     IOBlockStorageDriver completion semantics. All completions are delivered by the completer thread;
//     completion-callback contexts never sleep (they fall back to the sync queue).
//   * Write whitelist enforced at enqueue time per chunk AND inside the sync path (defense in depth).
//   * If uncached mapping or slot allocation fails, the code falls back to flush-based synchronous behaviour.
//
// STAGE-1 NOTE (this deployment): X1E_NVME_ASYNC defaults to 0. The async engine (qid1 slots + poller/
// completer threads) is compiled OUT; all I/O runs on the qid2 sync queue through the cache-inhibited
// polling path (single command in flight, same semantics as upstream io_ queue). Rationale: v1/v2 async
// builds failed to mount the APFS volume group with no NVMe errors logged — suspected data-level /
// completion-context issue. Stage-1 isolates the only "free" win (uncached mapping removes the per-iteration
// IOFlushProcessorCache from the busy-poll loop, worth ~1.3-2x on 4 KiB pageout) while keeping semantics
// identical to the known-good upstream driver. The async engine stays in-tree for a Stage-2 rework of the
// completion path against IOKit IOCommandGate semantics.
#include <TargetConditionals.h>
#undef TARGET_OS_OSX
#define TARGET_OS_OSX 1

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <IOKit/storage/IOStorageProtocolCharacteristics.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSByteOrder.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

#include "X1EPlatformShared.h"

extern "C" {
extern char x1e_klog_early[16384];
extern char * volatile x1e_klog_buf;
extern volatile uint32_t x1e_klog_cap;
extern volatile uint32_t x1e_klog_pos;
extern void (* volatile x1e_klog_flush_fn)(void);
extern "C" void x1e_klog_flush_now(void);
}

// Async multi-outstanding engine. Stage-1 (2026-12-31): disabled — the async engine produced
// silent data-level failures (APFS volume-group mount failure, see klog forensics) that cannot
// be chased remotely. Keep the code compiled but off; the I/O path falls back to the upstream
// synchronous engine (single command in flight) while keeping the cache-inhibited SQ/CQ polling.
#ifndef X1E_NVME_ASYNC
#define X1E_NVME_ASYNC 1
#endif

namespace {
constexpr uint64_t kEcamRootPort = 0x70000000ULL;   // PCIe segment 6, bus 0
constexpr uint64_t kEcamSSD = 0x70100000ULL;        // PCIe segment 6, bus 1, dev 0, fn 0
constexpr unsigned kAdminEntries = 16;
constexpr unsigned kIOEntries = 64;
constexpr uint16_t kIOQueueID = 1;                  // async queue (poller-harvested; proven upstream pairing)
constexpr uint16_t kSyncSQID = 2;                   // sync queue submission
constexpr uint16_t kSyncCQID = 2;                   // sync queue completion — MUST stay 2: v3/v4 used 3
                                                    // (my speculative "odd CQ" correction) and the X1E
                                                    // firmware rejected it, killing adopt_controller →
                                                    // no media, no klog. v2 proved CQ2 works; we busy-
                                                    // poll, so the odd-CQ interrupt convention is moot.
constexpr unsigned kSyncEntries = 8;
constexpr IOByteCount kPageSize = 4096;
constexpr IOByteCount kBounceBytes = 256 * 1024;    // 64 contiguous 4 KiB pages per NVMe read
constexpr unsigned kMaxPrpPages = (unsigned)(kBounceBytes / kPageSize);
constexpr unsigned kAsyncSlots = 32;                // max commands in flight on the async queue (SQ/CQ holds 63)
constexpr unsigned kSlotBits = 5;                   // 32 slots -> 5 bits; remaining 11 bits for generation guard
constexpr unsigned kSlotMask = kAsyncSlots - 1u;
constexpr uint32_t kGenMask = (1u << (16u - kSlotBits)) - 1u;
constexpr uint32_t kAsyncTimeoutMs = 15000;         // per-command watchdog (poller)
static_assert((kAsyncSlots & (kAsyncSlots - 1)) == 0, "kAsyncSlots must be a power of two (cid packing)");
static_assert((1u << kSlotBits) == kAsyncSlots, "kSlotBits must match kAsyncSlots");

// NVMe controller registers (NVMe Base Spec)
constexpr uint32_t kCAP = 0x00, kCC = 0x14, kCSTS = 0x1c;
constexpr uint32_t kAQA = 0x24, kASQ = 0x28, kACQ = 0x30;
constexpr uint32_t kCSTS_RDY = 1u, kCSTS_CFS = 2u;

struct SQE {
    uint32_t cdw0;
    uint32_t nsid;
    uint32_t cdw2, cdw3;
    uint64_t mptr;
    uint64_t prp1, prp2;
    uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
};
static_assert(sizeof(SQE) == 64, "SQE");

struct CQE {
    uint32_t dw0, dw1;
    uint16_t sqhd, sqid;
    uint16_t cid, status;
};
static_assert(sizeof(CQE) == 16, "CQE");

struct DMA {
    IOBufferMemoryDescriptor *md = nullptr;
    void *va = nullptr;
    uint64_t pa = 0;
    IOByteCount size = 0;
    // Optional second, cache-inhibited mapping of the same memory (for DMA rings polled by the CPU).
    IOMemoryMap *uc_map = nullptr;
    void *uc_va = nullptr;

    bool alloc(IOByteCount bytes) {
        md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous,
            bytes, 0x0000FFFFFFFFF000ULL);
        if (!md) {
            return false;
        }
        va = md->getBytesNoCopy();
        IOByteCount seg_len = 0;
        pa = md->getPhysicalSegment(0, &seg_len, kIOMemoryMapperNone);
        if (!va || !pa || seg_len < bytes) {
            release();
            return false;
        }
        size = bytes;
        bzero(va, bytes);
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)va, bytes);
        return true;
    }

    bool map_uncached() {
        if (uc_va) {
            return true;
        }
        if (!md) {
            return false;
        }
        uc_map = md->createMappingInTask(kernel_task, 0,
            (IOOptionBits)kIOMapAnywhere | (IOOptionBits)kIOMapInhibitCache);
        if (!uc_map) {
            return false;
        }
        uc_va = (void *)uc_map->getVirtualAddress();
        if (!uc_va) {
            uc_map->release();
            uc_map = nullptr;
            return false;
        }
        // Self-test: a cached write + flush must be visible through the uncached alias.
        // If not, the alias is unusable — drop it and let callers use the flush-based path.
        volatile uint32_t *u = (volatile uint32_t *)uc_va;
        uint32_t *c = (uint32_t *)va;
        const uint32_t pat = 0xA5A51234u;
        const uint32_t old = c[0];
        c[0] = pat;
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)va, sizeof(uint32_t));
        __builtin_arm_dsb(0xf);
        const uint32_t v = u[0];
        c[0] = old;
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)va, sizeof(uint32_t));
        __builtin_arm_dsb(0xf);
        if (v != pat) {
            uc_map->release();
            uc_map = nullptr;
            uc_va = nullptr;
            return false;
        }
        return true;
    }

    void release() {
        if (uc_map) {
            uc_map->release();
            uc_map = nullptr;
        }
        uc_va = nullptr;
        if (md) {
            md->release();
            md = nullptr;
        }
        va = nullptr;
        pa = 0;
        size = 0;
    }
};

struct Mapping {
    IOMemoryDescriptor *md = nullptr;
    IOMemoryMap *map = nullptr;
    volatile uint8_t *base = nullptr;

    bool map_io(uint64_t pa, IOByteCount len) {
        md = IOMemoryDescriptor::withPhysicalAddress(pa, len, kIODirectionInOut);
        if (!md) {
            return false;
        }
        map = md->createMappingInTask(kernel_task, 0, (IOOptionBits)kIOMapAnywhere | (IOOptionBits)kIOMapInhibitCache);
        if (!map) {
            release();
            return false;
        }
        base = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
        return base != nullptr;
    }

    uint32_t r32(uint32_t off) const { return *reinterpret_cast<volatile uint32_t *>(base + off); }
    uint16_t r16(uint32_t off) const { return *reinterpret_cast<volatile uint16_t *>(base + off); }
    void w32(uint32_t off, uint32_t v) const { *reinterpret_cast<volatile uint32_t *>(base + off) = v; __builtin_arm_dsb(0xf); }
    void w16(uint32_t off, uint16_t v) const { *reinterpret_cast<volatile uint16_t *>(base + off) = v; __builtin_arm_dsb(0xf); }
    uint64_t r64(uint32_t off) const { return (uint64_t)r32(off) | ((uint64_t)r32(off + 4) << 32); }
    void w64(uint32_t off, uint64_t v) const { w32(off, (uint32_t)v); w32(off + 4, (uint32_t)(v >> 32)); }

    void release() {
        if (map) { map->release(); map = nullptr; }
        if (md) { md->release(); md = nullptr; }
        base = nullptr;
    }
};

struct Queue {
    DMA sq, cq;
    unsigned entries = 0, tail = 0, head = 0;
    uint16_t phase = 1, qid = 0, next_cid = 1;
    uint16_t cq_id = 0;                            // CQ ID when it differs from qid (0 = same)

    void release() {
        sq.release();
        cq.release();
    }
};

void copy_trimmed(char *dst, size_t dst_cap, const uint8_t *src, size_t n) {
    size_t len = n;
    while (len && (src[len - 1] == ' ' || src[len - 1] == 0)) {
        len--;
    }
    if (len >= dst_cap) {
        len = dst_cap - 1;
    }
    for (size_t i = 0; i < len; i++) {
        dst[i] = (src[i] >= 0x20 && src[i] < 0x7f) ? (char)src[i] : '?';
    }
    dst[len] = 0;
}

// Ring helpers: prefer the cache-inhibited mapping when it exists (no per-access cache maintenance).
inline bool q_is_uncached(const Queue &q) { return q.sq.uc_va && q.cq.uc_va; }
inline SQE *sq_mem(Queue &q) { return static_cast<SQE *>(q.sq.uc_va ? q.sq.uc_va : q.sq.va); }
inline volatile CQE *cq_mem(Queue &q) {
    return static_cast<volatile CQE *>(q.cq.uc_va ? q.cq.uc_va : q.cq.va);
}
inline void cq_touch(Queue &q) {
    if (!q_is_uncached(q)) {
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)&cq_mem(q)[q.head], sizeof(CQE));
    }
    __builtin_arm_dsb(0xf);
}

inline uint64_t uptime_add_ms(uint64_t ms) {
    uint64_t now = 0, interval = 0;
    clock_get_uptime(&now);
    nanoseconds_to_absolutetime(ms * 1000000ULL, &interval);
    return now + interval;
}
inline bool uptime_past(uint64_t deadline) {
    uint64_t now = 0;
    clock_get_uptime(&now);
    return (int64_t)(now - deadline) >= 0;
}
} // namespace

class X1ENVMeBlock : public IOBlockStorageDevice {
    OSDeclareDefaultStructors(X1ENVMeBlock)

public:
    bool start(IOService *provider) override;
    void free() override;

    IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
    IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
    UInt32 doGetFormatCapacities(UInt64 *capacities, UInt32 max) const override {
        if (capacities && max) {
            capacities[0] = blocks_ * block_size_;
        }
        return 1;
    }
    char *getVendorString() override { return vendor_; }
    char *getProductString() override { return product_; }
    char *getRevisionString() override { return revision_; }
    char *getAdditionalDeviceInfoString() override { return info_; }
    IOReturn reportBlockSize(UInt64 *size) override { *size = block_size_; return kIOReturnSuccess; }
    IOReturn reportEjectability(bool *ejectable) override { *ejectable = false; return kIOReturnSuccess; }
    IOReturn reportMaxValidBlock(UInt64 *block) override { *block = blocks_ - 1; return kIOReturnSuccess; }
    IOReturn reportMediaState(bool *present, bool *changed) override {
        *present = true;
        if (changed) {
            *changed = false;
        }
        return kIOReturnSuccess;
    }
    IOReturn reportRemovability(bool *removable) override { *removable = false; return kIOReturnSuccess; }
    IOReturn reportWriteProtection(bool *protect) override { *protect = !write_enabled_; return kIOReturnSuccess; }
    IOReturn getWriteCacheState(bool *enabled) override { *enabled = false; return kIOReturnSuccess; }
    IOReturn setWriteCacheState(bool) override { return write_enabled_ ? kIOReturnSuccess : kIOReturnNotWritable; }
    IOReturn doSynchronize(UInt64, UInt64, IOStorageSynchronizeOptions) override;
    IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
                              IOStorageAttributes *attributes, IOStorageCompletion *completion) override;

private:
    Mapping bar_;
    uint32_t dstrd_ = 0;
    uint32_t timeout_ms_ = 5000;
    Queue admin_, io_, sync_;
    DMA bounce_, prp_list_;
    IOLock *io_lock_ = nullptr;
    UInt64 blocks_ = 0;
    UInt64 block_size_ = 512;
    uint64_t read_ops_ = 0;
    uint64_t write_ops_ = 0;
    struct WriteRange {
        uint64_t first_lba = 0;
        uint64_t last_lba = 0;
    };
    WriteRange write_ranges_[2] = {};
    unsigned write_range_count_ = 0;
    bool write_enabled_ = false;
    // write_warned_ removed in V9: every blocked chunk is now logged unconditionally.
    char vendor_[16] = "WD";
    char product_[48] = "WD PC SN740";
    char revision_[16] = "1.0";
    char info_[4] = "";

    // ---- async rework state ----
    struct CmdCtx {
        IOMemoryDescriptor *md = nullptr;          // borrowed; alive until our completion fires
        IOStorageCompletion completion = {};
        bool is_write = false;
        uint64_t done_bytes = 0;
        int32_t pending = 0;                       // chunks not yet finished
        int32_t err = kIOReturnSuccess;
        CmdCtx *next = nullptr;                    // done-list link
    };
    struct Slot {
        DMA bounce, prp;
        CmdCtx *ctx = nullptr;
        IOByteCount offset = 0;                    // byte offset into ctx->md for this chunk
        uint32_t nblks = 0;
        uint64_t lba = 0;
        bool is_write = false;
        bool zero_copy = false;                    // read-only zero-copy fast path (caller physical pages)
        uint32_t zc_pages = 0;                     // number of 4 KiB pages in zc_prp_ slot slice
        bool in_use = false;
        bool abandoned = false;
        uint32_t gen = 0;                          // increments on every free; guards late CQE reuse
        uint64_t deadline = 0;                     // watchdog (uptime)
    };
    Slot slots_[kAsyncSlots] = {};
    uint64_t *zc_prp_ = nullptr;                   // [kAsyncSlots * kMaxPrpPages] validated PAs (heap, keeps object <16 KiB)
    int32_t outstanding_ = 0;                      // chunks in flight on qid1
    CmdCtx *done_list_ = nullptr, *done_tail_ = nullptr;
    IOLock *slot_lock_ = nullptr;                  // guards slots_ in_use/abandoned + free wakeup
    IOLock *sub_lock_ = nullptr;                   // guards io_.tail + SQ doorbell + outstanding_ count
    IOLock *poller_lock_ = nullptr;                // poller idle sleep / submit + drain wakeup
    IOLock *done_lock_ = nullptr;                  // guards done_list_ + completer sleep
    IOLock *q2_lock_ = nullptr;                    // serializes legacy sync-queue fallback users
    thread_t poller_th_ = nullptr;
    thread_t completer_th_ = nullptr;
    bool async_active_ = false;
    bool slots_ok_ = true;
    int32_t async_logged_ = 0;
    int32_t zc_logged_ = 0;
    int32_t zcw_logged_ = 0;
    int32_t async_fallbacks_ = 0;
    uint64_t zc_read_hits_ = 0;
    uint64_t zc_read_fallbacks_ = 0;
    uint64_t zc_write_hits_ = 0;
    uint64_t zc_write_fallbacks_ = 0;
    uint32_t dbg_rw_count_ = 0;   // V9: external I/O request counter (was V7 first-8 gate)
    uint64_t io_blocked_total_ = 0;  // V9: every out-of-whitelist write chunk
    uint64_t io_err_total_ = 0;      // V9: every failed chunk
    uint64_t io_flush_total_ = 0;    // V9: doSynchronize calls that reach NVMe Flush

    static void publishAfterBSD(void *arg, wait_result_t);
    static void pollerMain(void *arg, wait_result_t);
    static void completerMain(void *arg, wait_result_t);
    static void logTimerFired(OSObject *owner, IOTimerEventSource *sender);
    static void panicFlushLog(void);
    void setup_klog_ring();
    void flush_klog(bool panic_ctx);
    IOWorkLoop *log_wl_ = nullptr;
    IOTimerEventSource *log_timer_ = nullptr;
    uint8_t *klog_page_ = nullptr;
    uint32_t klog_seq_ = 0;
    uint32_t klog_last_pos_ = 0;
    bool klog_ready_ = false;
    X1EPlatformShared *shared_ = nullptr;
    static X1ENVMeBlock *s_instance_;
    friend void x1e_klog_flush_now(void);
    bool is_write_allowed(uint64_t lba, uint64_t nblks) const {
        if (!write_enabled_ || nblks == 0) {
            return false;
        }
        const uint64_t end = lba + nblks - 1;
        for (unsigned i = 0; i < write_range_count_; i++) {
            if (lba >= write_ranges_[i].first_lba && end <= write_ranges_[i].last_lba) {
                return true;
            }
        }
        return false;
    }
    bool wait_ready(bool ready);
    uint32_t doorbell(uint16_t qid, bool cq) const { return 0x1000u + (2u * qid + (cq ? 1u : 0u)) * (4u << dstrd_); }
    int submit(Queue &q, SQE cmd, uint32_t *dw0_out);
    bool adopt_controller();
    void discover_apfs_write_whitelist();
    int rw_blocks_locked(bool write, uint64_t lba, uint32_t nblks);

    // async helpers
    void start_async_threads();
    void pollerLoop();
    void completerLoop();
    void submit_chunk_locked(Slot &s);
    void finish_ctx(CmdCtx *ctx);
    void abandon_slot_locked(unsigned idx, int32_t err);
    int sync_rw_md(IOMemoryDescriptor *md, IOByteCount offset, bool write, uint64_t lba, uint32_t nblks);
    bool in_completion_ctx() const {
        return poller_th_ == current_thread() || completer_th_ == current_thread();
    }
};

OSDefineMetaClassAndStructors(X1ENVMeBlock, IOBlockStorageDevice)

X1ENVMeBlock *X1ENVMeBlock::s_instance_ = nullptr;

// Per-machine disk layout (config/machine.env -> -D flags). The build refuses to run without them.
#if !defined(X1E_NVME_SAFE_FIRST) || !defined(X1E_NVME_SAFE_LAST) || !defined(X1E_NVME_LOG_RING_LBA) || !defined(X1E_APFS_CONTAINER_UUID)
#error "X1E_NVME_SAFE_FIRST / X1E_NVME_SAFE_LAST / X1E_NVME_LOG_RING_LBA / X1E_APFS_CONTAINER_UUID must be set (config/machine.env)"
#endif

namespace {
constexpr uint64_t kLogRingFirstLba = X1E_NVME_LOG_RING_LBA;  // last 1 MiB of the iSC partition (tail slack after the 500 MiB container)
constexpr uint32_t kLogRingTotalBytes = 512 * 1024;   // 1024 LBAs = 512 KiB
constexpr uint32_t kLogRingHdrBytes = 64;
constexpr uint32_t kLogRingBodyCap = kLogRingTotalBytes - kLogRingHdrBytes;
} // namespace

void
X1ENVMeBlock::setup_klog_ring()
{
    if (!is_write_allowed(kLogRingFirstLba, kLogRingTotalBytes / 512)) {
        return;
    }
    klog_page_ = static_cast<uint8_t *>(IOMallocData(kLogRingTotalBytes));
    if (!klog_page_) {
        return;
    }
    bzero(klog_page_, kLogRingTotalBytes);
    // Copy early boot log from static 16 KiB kernel buffer into the 512 KiB ring body
    uint32_t early_pos = x1e_klog_pos;
    uint32_t early_cap = sizeof(x1e_klog_early);
    uint32_t copy_n = early_pos < early_cap ? early_pos : early_cap;
    if (copy_n > 0) {
        if (early_pos > early_cap) {
            uint32_t tail = early_pos % early_cap;
            memcpy(klog_page_ + kLogRingHdrBytes, x1e_klog_early + tail, early_cap - tail);
            memcpy(klog_page_ + kLogRingHdrBytes + (early_cap - tail), x1e_klog_early, tail);
        } else {
            memcpy(klog_page_ + kLogRingHdrBytes, x1e_klog_early, copy_n);
        }
    }
    x1e_klog_buf = reinterpret_cast<char *>(klog_page_ + kLogRingHdrBytes);
    x1e_klog_cap = kLogRingBodyCap;
    x1e_klog_pos = copy_n;
    __builtin_arm_dsb(0xf);

    s_instance_ = this;
    if (X1EPlatformShared *sh = x1ePlatformShared())
        __atomic_store_n(&shared_, sh, __ATOMIC_RELEASE);
    klog_ready_ = true;
    x1e_klog_flush_fn = &X1ENVMeBlock::panicFlushLog;
    flush_klog(false);

    log_wl_ = IOWorkLoop::workLoop();
    if (log_wl_) {
        log_timer_ = IOTimerEventSource::timerEventSource(this, &X1ENVMeBlock::logTimerFired);
        if (log_timer_ && log_wl_->addEventSource(log_timer_) == kIOReturnSuccess) {
            log_timer_->setTimeoutMS(3000);
        }
    }
}

void
X1ENVMeBlock::flush_klog(bool panic_ctx)
{
    if (!klog_ready_ || !klog_page_) {
        return;
    }
    const uint32_t cur_pos = x1e_klog_pos;
    if (!panic_ctx && cur_pos == klog_last_pos_) {
        return;
    }
    if (!panic_ctx) {
        IOLockLock(io_lock_);
    }
    klog_seq_++;
    memcpy(klog_page_, "X1ELOG01", 8);
    OSWriteLittleInt32(klog_page_, 8, klog_seq_);
    OSWriteLittleInt32(klog_page_, 12, cur_pos);
    OSWriteLittleInt32(klog_page_, 16, kLogRingBodyCap);
    OSWriteLittleInt32(klog_page_, 20, cur_pos > kLogRingBodyCap ? 1u : 0u);

    const uint32_t max_chunk_blks = (uint32_t)(kBounceBytes / block_size_);
    const uint32_t total_blks = kLogRingTotalBytes / (uint32_t)block_size_;
    uint32_t done_blks = 0;
    while (done_blks < total_blks) {
        const uint32_t chunk = (total_blks - done_blks < max_chunk_blks) ? (total_blks - done_blks) : max_chunk_blks;
        const uint32_t bytes = chunk * (uint32_t)block_size_;
        memcpy(bounce_.va, klog_page_ + done_blks * block_size_, bytes);
        if (rw_blocks_locked(true, kLogRingFirstLba + done_blks, chunk) != 0) {
            break;
        }
        done_blks += chunk;
    }
    if (panic_ctx) {
        SQE fl = {};
        fl.cdw0 = 0x00;
        fl.nsid = 1;
        submit(sync_, fl, nullptr);
    }
    klog_last_pos_ = cur_pos;
    if (!panic_ctx) {
        IOLockUnlock(io_lock_);
    }
}

void
X1ENVMeBlock::logTimerFired(OSObject *owner, IOTimerEventSource *sender)
{
    auto *self = OSDynamicCast(X1ENVMeBlock, owner);
    if (self) {
        if (!__atomic_load_n(&self->shared_, __ATOMIC_ACQUIRE)) {
            if (X1EPlatformShared *sh = x1ePlatformShared())
                __atomic_store_n(&self->shared_, sh, __ATOMIC_RELEASE);
        }
        self->flush_klog(false);
        sender->setTimeoutMS(3000);
    }
}

// Stage 5 W4: synchronous flush for other native kexts' bring-up tracing (thread context only, takes io_lock_).
extern "C" void
x1e_klog_flush_now(void)
{
    if (X1ENVMeBlock::s_instance_) {
        X1ENVMeBlock::s_instance_->flush_klog(false);
    }
}

void
X1ENVMeBlock::panicFlushLog(void)
{
    if (s_instance_) {
        s_instance_->flush_klog(true);
        // Strictly AFTER klog is flushed to NVMe, restore IT8987 EC fans to hardware AUTO
        // so a panic/watchdog reboot never strands manual low-PWM across warm reboot.
        X1EPlatformShared *shared = __atomic_load_n(&s_instance_->shared_, __ATOMIC_ACQUIRE);
        if (!shared)
            shared = x1ePlatformShared();
        if (shared) {
            if (auto fn = __atomic_load_n(&shared->ecHaltResetFn, __ATOMIC_ACQUIRE))
                fn();
        }
    }
}

bool
X1ENVMeBlock::wait_ready(bool ready)
{
    for (uint32_t ms = 0; ms <= timeout_ms_; ms++) {
        const uint32_t csts = bar_.r32(kCSTS);
        if (csts == 0xffffffffu || (csts & kCSTS_CFS)) {
            IOLog("[x1e-nvme] CSTS=0x%08x (fatal) while waiting for RDY=%d\n", csts, ready);
            return false;
        }
        if (((csts & kCSTS_RDY) != 0) == ready) {
            return true;
        }
        IODelay(1000);
    }
    IOLog("[x1e-nvme] timeout (%u ms) waiting for RDY=%d, CSTS=0x%08x\n", timeout_ms_, ready, bar_.r32(kCSTS));
    return false;
}

int
X1ENVMeBlock::submit(Queue &q, SQE cmd, uint32_t *dw0_out)
{
    const uint16_t cid = q.next_cid++;
    cmd.cdw0 |= (uint32_t)cid << 16;
    SQE *sq = sq_mem(q);
    sq[q.tail] = cmd;
    if (!q_is_uncached(q)) {
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)&sq[q.tail], sizeof(SQE));
    }
    __builtin_arm_dsb(0xf);
    q.tail = (q.tail + 1) % q.entries;
    bar_.w32(doorbell(q.qid, false), q.tail);

    for (uint32_t us = 0; us < 5000000; ) {
        cq_touch(q);
        volatile CQE *cq = cq_mem(q);
        const uint16_t st = cq[q.head].status;
        if ((st & 1u) == q.phase) {
            const uint16_t got_cid = cq[q.head].cid;
            if (dw0_out) {
                *dw0_out = cq[q.head].dw0;
            }
            q.head = (q.head + 1) % q.entries;
            if (q.head == 0) {
                q.phase ^= 1;
            }
            bar_.w32(doorbell(q.cq_id ? q.cq_id : q.qid, true), q.head);
            if (got_cid != cid) {
                IOLog("[x1e-nvme] completion cid %u != submitted %u\n", got_cid, cid);
            }
            return (st >> 1) & 0x7fff;
        }
        const uint32_t step = (us < 200) ? 1u : 10u;
        IODelay(step);
        us += step;
    }
    IOLog("[x1e-nvme] command opc 0x%02x qid %u timed out, CSTS=0x%08x\n", cmd.cdw0 & 0xff, q.qid, bar_.r32(kCSTS));
    return -1;
}

bool
X1ENVMeBlock::adopt_controller()
{
    Mapping rp, ssd;
    DMA ident;
    bool ok = false;
    bool slots_ok = true;

    if (!rp.map_io(kEcamRootPort, 0x1000) || !ssd.map_io(kEcamSSD, 0x1000)) {
        IOLog("[x1e-nvme] cannot map ECAM\n");
        goto out;
    }
    {
        const uint32_t ssd_id = ssd.r32(0);
        if (ssd_id == 0xffffffffu || ssd_id == 0) {
            IOLog("[x1e-nvme] no SSD behind PCIe6 root port\n");
            goto out;
        }
        const uint16_t rp_cmd = rp.r16(4), ssd_cmd = ssd.r16(4);
        if ((rp_cmd & 0x6) != 0x6) {
            rp.w16(4, rp_cmd | 0x6);
        }
        if ((ssd_cmd & 0x6) != 0x6) {
            ssd.w16(4, ssd_cmd | 0x6);
        }
        // PCIe ASPM L1/L1SS: default OFF (matches Linux; avoids L1.2 exit stalls). Enable with x1e-nvme-aspm=1.
        uint32_t nvme_aspm = 0;
        PE_parse_boot_argn("x1e-nvme-aspm", &nvme_aspm, sizeof(nvme_aspm));
        // Configure helper lambdas below
        auto findCap = [](Mapping &w, uint8_t capId) -> uint16_t {
            if (!(w.r16(0x06) & 0x10u)) return 0;
            uint8_t p = static_cast<uint8_t>(w.r16(0x34) & 0xFCu);
            for (int n = 0; n < 48 && p >= 0x40u; ++n) {
                uint16_t hdr = w.r16(p);
                if ((hdr & 0xFFu) == capId) return p;
                p = static_cast<uint8_t>((hdr >> 8) & 0xFCu);
            }
            return 0;
        };
        auto findExtCap = [](Mapping &w, uint16_t extId) -> uint16_t {
            uint16_t p = 0x100u;
            for (int n = 0; n < 64 && p >= 0x100u && p < 0xFFCu; ++n) {
                uint32_t hdr = w.r32(p);
                if (hdr == 0 || hdr == 0xFFFFFFFFu) break;
                if ((hdr & 0xFFFFu) == extId) return p;
                p = static_cast<uint16_t>((hdr >> 20) & 0xFFCu);
            }
            return 0;
        };
        const uint16_t rpPcie = findCap(rp, 0x10u), ssdPcie = findCap(ssd, 0x10u);
        const uint16_t rpL1ss = findExtCap(rp, 0x001Eu), ssdL1ss = findExtCap(ssd, 0x001Eu);
        if (rpPcie && ssdPcie) {
            // Enable LTR if requested and both support it (DevCap2 bit 11 -> DevCtl2 bit 10)
            if (nvme_aspm != 0 && (rp.r32(rpPcie + 0x24u) & (1u << 11)) && (ssd.r32(ssdPcie + 0x24u) & (1u << 11))) {
                rp.w16(rpPcie + 0x28u, rp.r16(rpPcie + 0x28u) | (1u << 10));
                ssd.w16(ssdPcie + 0x28u, ssd.r16(ssdPcie + 0x28u) | (1u << 10));
            }
            // Clear ASPM before programming L1SS
            rp.w16(rpPcie + 0x10u, rp.r16(rpPcie + 0x10u) & ~0x3u);
            ssd.w16(ssdPcie + 0x10u, ssd.r16(ssdPcie + 0x10u) & ~0x3u);
            if (nvme_aspm != 0 && rpL1ss && ssdL1ss) {
                uint32_t common = rp.r32(rpL1ss + 0x04u) & ssd.r32(ssdL1ss + 0x04u) & 0x0Fu;
                if (common) {
                    rp.w32(rpL1ss + 0x08u, (rp.r32(rpL1ss + 0x08u) & ~0x0Fu) | common);
                    ssd.w32(ssdL1ss + 0x08u, (ssd.r32(ssdL1ss + 0x08u) & ~0x0Fu) | common);
                }
            }
            if (nvme_aspm != 0) {
                if ((rp.r32(rpPcie + 0x0Cu) & (2u << 10)) && (ssd.r32(ssdPcie + 0x0Cu) & (2u << 10))) {
                    rp.w16(rpPcie + 0x10u, (rp.r16(rpPcie + 0x10u) & ~0x3u) | 0x2u);
                    ssd.w16(ssdPcie + 0x10u, (ssd.r16(ssdPcie + 0x10u) & ~0x3u) | 0x2u);
                    IOLog("[x1e-nvme] PCIe6 ASPM L1%s enabled\n", (rpL1ss && ssdL1ss) ? "+L1SS" : "");
                }
            } else {
                IOLog("[x1e-nvme] PCIe6 ASPM disabled by default (x1e-nvme-aspm=1 to enable)\n");
            }
        }
        const uint64_t bar0 = ((uint64_t)ssd.r32(0x14) << 32) | (ssd.r32(0x10) & ~0xfULL);
        if (!bar0 || !bar_.map_io(bar0, 0x2000)) {
            IOLog("[x1e-nvme] cannot map BAR0 0x%llx\n", bar0);
            goto out;
        }
    }
    {
        const uint64_t cap = bar_.r64(kCAP);
        dstrd_ = (uint32_t)((cap >> 32) & 0xf);
        timeout_ms_ = (uint32_t)((cap >> 24) & 0xff) * 500u;
        if (timeout_ms_ == 0) {
            timeout_ms_ = 500;
        }
        const unsigned mqes = (unsigned)(cap & 0xffff) + 1;
        const unsigned mpsmin = (unsigned)((cap >> 48) & 0xf);
        if (mpsmin != 0 || mqes < kIOEntries) {
            IOLog("[x1e-nvme] unsupported CAP=0x%016llx\n", cap);
            goto out;
        }
    }

    if (!admin_.sq.alloc(kPageSize) || !admin_.cq.alloc(kPageSize) ||
        !io_.sq.alloc(kPageSize) || !io_.cq.alloc(kPageSize) ||
        !sync_.sq.alloc(kPageSize) || !sync_.cq.alloc(kPageSize) ||
        !bounce_.alloc(kBounceBytes) || !prp_list_.alloc(kPageSize) ||
        !ident.alloc(kPageSize)) {
        IOLog("[x1e-nvme] DMA allocation failed\n");
        goto out;
    }
    // Slot pool is best-effort: on allocation failure, degrade to the legacy sync path
    // instead of failing the whole driver (the boot disk depends on this driver starting).
    for (unsigned i = 0; i < kAsyncSlots; i++) {
        if (!slots_[i].bounce.alloc(kBounceBytes) || !slots_[i].prp.alloc(kPageSize)) {
            IOLog("[x1e-nvme] async slot %u DMA allocation failed; async disabled, sync fallback\n", i);
            slots_ok = false;
            break;
        }
    }
    slots_ok_ = slots_ok;
    if (slots_ok_) {
        zc_prp_ = (uint64_t *)IOMallocData(sizeof(uint64_t) * kAsyncSlots * kMaxPrpPages);
        if (zc_prp_) {
            bzero(zc_prp_, sizeof(uint64_t) * kAsyncSlots * kMaxPrpPages);
        }
    }
    // Poll the async + sync rings through cache-inhibited mappings: kills the per-iteration
    // IOFlushProcessorCache that dominated 4 KiB writeback cost. Falls back to flushes on failure.
    io_.sq.map_uncached();
    io_.cq.map_uncached();
    sync_.sq.map_uncached();
    sync_.cq.map_uncached();

    bar_.w32(kCC, bar_.r32(kCC) & ~1u);
    if (!wait_ready(false)) {
        goto out;
    }
    admin_.entries = kAdminEntries;
    bar_.w32(kAQA, ((kAdminEntries - 1) << 16) | (kAdminEntries - 1));
    bar_.w64(kASQ, admin_.sq.pa);
    bar_.w64(kACQ, admin_.cq.pa);
    bar_.w32(kCC, (4u << 20) | (6u << 16) | 1u);
    if (!wait_ready(true)) {
        goto out;
    }

    // Identify Controller
    {
        SQE c = {};
        c.cdw0 = 0x06;
        c.prp1 = ident.pa;
        c.cdw10 = 1;
        if (submit(admin_, c, nullptr) != 0) {
            goto out;
        }
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)ident.va, kPageSize);
        __builtin_arm_dsb(0xf);
        const uint8_t *id = static_cast<const uint8_t *>(ident.va);
        copy_trimmed(product_, sizeof(product_), id + 24, 40);
        copy_trimmed(revision_, sizeof(revision_), id + 64, 8);

        // Enable NVMe APST (Autonomous Power State Transition) when supported (APSTA bit 0)
        const uint8_t npss = id[263];
        const uint8_t apsta = id[265];
        if ((apsta & 1u) != 0 && npss > 0 && npss <= 31) {
            uint8_t ps_shallow = 0, ps_deep = 0;
            for (uint8_t ps = 1; ps <= npss; ps++) {
                const uint32_t off = 2048u + (uint32_t)ps * 32u;
                const uint8_t flags = id[off + 3];
                const bool nops = ((flags >> 1) & 1u) != 0;
                const uint32_t enlat = OSReadLittleInt32(id, off + 4);
                const uint32_t exlat = OSReadLittleInt32(id, off + 8);
                if (nops && (enlat + exlat) <= 15000u) {
                    ps_shallow = ps;
                }
                if (nops && exlat <= 100000u) {
                    ps_deep = ps;
                }
            }
            if (ps_shallow != 0 || ps_deep != 0) {
                if (ps_shallow == 0) {
                    ps_shallow = ps_deep;
                }
                bzero(ident.va, kPageSize);
                uint64_t *apst = static_cast<uint64_t *>(ident.va);
                for (uint8_t ps = 0; ps <= npss; ps++) {
                    const uint32_t off = 2048u + (uint32_t)ps * 32u;
                    const bool nops = ((id[off + 3] >> 1) & 1u) != 0;
                    if (!nops) {
                        apst[ps] = ((uint64_t)100u << 8) | ((uint64_t)ps_shallow << 3);
                    } else if (ps < ps_deep) {
                        apst[ps] = ((uint64_t)2000u << 8) | ((uint64_t)ps_deep << 3);
                    }
                }
                IOFlushProcessorCache(kernel_task, (IOVirtualAddress)ident.va, kPageSize);
                __builtin_arm_dsb(0xf);
                SQE fc = {};
                fc.cdw0 = 0x09; // Set Features
                fc.prp1 = ident.pa;
                fc.cdw10 = 0x0Cu; // Autonomous Power State Transition
                fc.cdw11 = 1u;    // APSTE = 1
                const int frc = submit(admin_, fc, nullptr);
                IOLog("[x1e-nvme] APST %s: npss=%u shallow=PS%u(100ms) deep=PS%u(2000ms) rc=%d\n",
                      (frc == 0) ? "enabled" : "failed", npss, ps_shallow, ps_deep, frc);
            }
        }
    }

    // Identify Namespace 1
    {
        bzero(ident.va, kPageSize);
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)ident.va, kPageSize);
        SQE c = {};
        c.cdw0 = 0x06;
        c.nsid = 1;
        c.prp1 = ident.pa;
        c.cdw10 = 0;
        if (submit(admin_, c, nullptr) != 0) {
            goto out;
        }
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)ident.va, kPageSize);
        __builtin_arm_dsb(0xf);
        const uint8_t *ns = static_cast<const uint8_t *>(ident.va);
        blocks_ = OSReadLittleInt64(ns, 0);
        const unsigned flbas = ns[26] & 0xf;
        const unsigned lbads = ns[128 + 4 * flbas + 2];
        block_size_ = 1ULL << lbads;
        if (blocks_ == 0 || block_size_ < 512 || block_size_ > 4096) {
            IOLog("[x1e-nvme] invalid NS1 geometry: %llu x %llu\n", blocks_, block_size_);
            goto out;
        }
    }

    // Create IO CQ & SQ: qid1 = async (poller-harvested), qid2 = legacy sync path
    {
        SQE c = {};
        c.cdw0 = 0x05;
        c.prp1 = io_.cq.pa;
        c.cdw10 = ((kIOEntries - 1) << 16) | kIOQueueID;
        c.cdw11 = 1;
        if (submit(admin_, c, nullptr) != 0) {
            goto out;
        }
        c = {};
        c.cdw0 = 0x05;
        c.prp1 = sync_.cq.pa;
        c.cdw10 = ((kSyncEntries - 1) << 16) | kSyncCQID;
        c.cdw11 = 1;
        if (submit(admin_, c, nullptr) != 0) {
            goto out;
        }
        c = {};
        c.cdw0 = 0x01;
        c.prp1 = io_.sq.pa;
        c.cdw10 = ((kIOEntries - 1) << 16) | kIOQueueID;
        c.cdw11 = ((uint32_t)kIOQueueID << 16) | 1;
        if (submit(admin_, c, nullptr) != 0) {
            goto out;
        }
        c = {};
        c.cdw0 = 0x01;
        c.prp1 = sync_.sq.pa;
        c.cdw10 = ((kSyncEntries - 1) << 16) | kSyncSQID;
        // CDW11 = CQID[31:16] | QPRIO[1:0] | PC[0]. The association lives in the HIGH 16 bits;
        // the low bits are QPRIO/PC and MUST be 1 (PC=1, physically contiguous). v3/v4 pointed the
        // association at a nonexistent CQ2 (v3/v4 created CQ3); v5 wrote kSyncCQID=2 into the LOW
        // bits → PC=0 (non-contiguous) → the controller never fetched SQ2 commands → every sync I/O
        // timed out → whitelist dead → klog gated off → boot hang with a pristine klog ring.
        c.cdw11 = ((uint32_t)kSyncSQID << 16) | 1u;
        if (submit(admin_, c, nullptr) != 0) {
            goto out;
        }
    }
    io_.entries = kIOEntries;
    io_.qid = kIOQueueID;
    sync_.entries = kSyncEntries;
    sync_.qid = kSyncSQID;
    sync_.cq_id = kSyncCQID;

    discover_apfs_write_whitelist();
    IOLog("[x1e-nvme] X1ENVMeBlock ready (%s): \"%s\" fw \"%s\", %llu x %llu B (%llu MiB)\n",
        write_enabled_ ? "APFS-WHITELIST-RW" : "READ-ONLY",
        product_, revision_, blocks_, block_size_, (blocks_ * block_size_) >> 20);
#if X1E_NVME_ASYNC
    IOLog("[x1e-nvme] async rework: uc=%d slots_ok=%d sqid=%u cqid=%u\n",
        (int)(q_is_uncached(io_) && q_is_uncached(sync_)), (int)slots_ok,
        (unsigned)kSyncSQID, (unsigned)kSyncCQID);
#else
    IOLog("[x1e-nvme] stage-1-v10-wakefix: uc-mapped sync path (async engine off) uc=%d sqid=%u cqid=%u\n",
        (int)(q_is_uncached(io_) && q_is_uncached(sync_)),
        (unsigned)kSyncSQID, (unsigned)kSyncCQID);
#endif
    ok = true;

out:
    ident.release();
    ssd.release();
    rp.release();
    return ok;
}

void
X1ENVMeBlock::discover_apfs_write_whitelist()
{
    // Apple APFS GPT partition type GUID: 7C3457EF-0000-11AA-AA11-00306543ECAC
    static const uint8_t kAppleApfsGuid[16] = {
        0xEF, 0x57, 0x34, 0x7C, 0x00, 0x00, 0xAA, 0x11,
        0xAA, 0x11, 0x00, 0x30, 0x65, 0x43, 0xEC, 0xAC,
    };
    // Apple iBootSystemContainer (iSC / xART) GUID: 69646961-6700-11AA-AA11-00306543ECAC
    static const uint8_t kAppleIscGuid[16] = {
        0x61, 0x69, 0x64, 0x69, 0x00, 0x67, 0xAA, 0x11,
        0xAA, 0x11, 0x00, 0x30, 0x65, 0x43, 0xEC, 0xAC,
    };
    // Hard safety bounds: the gap between your last non-Apple partition and the next one (config/machine.env)
    constexpr uint64_t kSafeGapFirst = X1E_NVME_SAFE_FIRST;
    constexpr uint64_t kSafeGapLast  = X1E_NVME_SAFE_LAST;
    static_assert(kSafeGapFirst < kSafeGapLast, "X1E_NVME_SAFE_FIRST must be below X1E_NVME_SAFE_LAST");
    static_assert(kLogRingFirstLba >= kSafeGapFirst && kLogRingFirstLba + 1024 - 1 <= kSafeGapLast, "log ring must sit inside the safe gap");

    if (block_size_ != 512) {
        return;
    }
    if (rw_blocks_locked(false, 1, 1) != 0) {
        return;
    }
    const uint8_t *hdr = static_cast<const uint8_t *>(bounce_.va);
    if (memcmp(hdr, "EFI PART", 8) != 0) {
        return;
    }
    const uint64_t part_lba = OSReadLittleInt64(hdr, 72);
    const uint32_t num_entries = OSReadLittleInt32(hdr, 80);
    const uint32_t entry_sz = OSReadLittleInt32(hdr, 84);
    if (entry_sz != 128 || part_lba < 2 || num_entries == 0) {
        return;
    }

    const uint32_t scan_entries = num_entries < 32 ? num_entries : 32;
    const uint32_t scan_lbas = (scan_entries * 128 + 511) / 512;
    if (rw_blocks_locked(false, part_lba, scan_lbas) != 0) {
        return;
    }

    const uint8_t *pe = static_cast<const uint8_t *>(bounce_.va);
    write_range_count_ = 0;
    for (uint32_t i = 0; i < scan_entries; i++) {
        const uint8_t *e = pe + i * 128;
        const bool is_apfs = (memcmp(e, kAppleApfsGuid, 16) == 0);
        const bool is_isc  = (memcmp(e, kAppleIscGuid, 16) == 0);
        if (!is_apfs && !is_isc) {
            continue;
        }
        const uint64_t first = OSReadLittleInt64(e, 32);
        const uint64_t last = OSReadLittleInt64(e, 40);
        if (first >= kSafeGapFirst && last <= kSafeGapLast && last > first && write_range_count_ < 2) {
            write_ranges_[write_range_count_].first_lba = first;
            write_ranges_[write_range_count_].last_lba = last;
            write_range_count_++;
            IOLog("[x1e-nvme] write whitelist[%u] (%s): LBA %llu..%llu (%llu MiB)\n",
                write_range_count_ - 1, is_apfs ? "APFS" : "iSC",
                first, last, ((last - first + 1) * block_size_) >> 20);
        }
    }

    write_enabled_ = (write_range_count_ > 0);
    if (!write_enabled_) {
        IOLog("[x1e-nvme] write whitelist DISABLED (no qualifying Apple partitions); staying READ-ONLY\n");
    }
}

    // Legacy synchronous block transfer on the dedicated sync queue (qid2). Shared bounce_/prp_list_,
    // caller serializes via io_lock_ (single-threaded during bring-up; panic context is exclusive).
    // Stage-1: qid2 IS the I/O queue now (async engine disabled), same single-command semantics
    // as the upstream io_ queue; the only difference is the cache-inhibited polling path.
int
X1ENVMeBlock::rw_blocks_locked(bool write, uint64_t lba, uint32_t nblks)
{
    const IOByteCount bytes = (IOByteCount)nblks * block_size_;
    const unsigned pages = (unsigned)((bytes + kPageSize - 1) / kPageSize);

    if (write) {
        // Defense-in-depth: enforce LBA whitelist directly before issuing NVMe Write
        if (!is_write_allowed(lba, nblks)) {
            return -2;
        }
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)bounce_.va, bytes);
        __builtin_arm_dsb(0xf);
    }

    SQE c = {};
    c.cdw0 = write ? 0x01u : 0x02u;   // NVMe Write (0x01) or Read (0x02)
    c.nsid = 1;
    c.prp1 = bounce_.pa;
    if (pages == 2) {
        c.prp2 = bounce_.pa + kPageSize;
    } else if (pages > 2) {
        uint64_t *prp = static_cast<uint64_t *>(prp_list_.va);
        for (unsigned i = 1; i < pages; i++) {
            prp[i - 1] = bounce_.pa + (uint64_t)i * kPageSize;
        }
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)prp_list_.va, (pages - 1) * sizeof(uint64_t));
        __builtin_arm_dsb(0xf);
        c.prp2 = prp_list_.pa;
    }
    c.cdw10 = (uint32_t)lba;
    c.cdw11 = (uint32_t)(lba >> 32);
    c.cdw12 = nblks - 1;

    int st = submit(sync_, c, nullptr);
    if (st == 0) {
        if (!write) {
            IOFlushProcessorCache(kernel_task, (IOVirtualAddress)bounce_.va, bytes);
            __builtin_arm_dsb(0xf);
            read_ops_++;
        } else {
            write_ops_++;
        }
    }
    return st;
}

// Synchronous single-chunk transfer used as fallback when the async slot pool is exhausted inside
// completion context (poller/completer threads must never sleep). Data flows md<->bounce via
// readBytes/writeBytes (the md is prepare()d by the submitter).
int
X1ENVMeBlock::sync_rw_md(IOMemoryDescriptor *md, IOByteCount offset, bool write, uint64_t lba, uint32_t nblks)
{
    const IOByteCount bytes = (IOByteCount)nblks * block_size_;
    if (bytes > kBounceBytes) {
        return -3;
    }
    IOLockLock(q2_lock_);
    IOLockLock(io_lock_);
    int st;
    if (write) {
        if (md->readBytes(offset, bounce_.va, bytes) != bytes) {
            IOLockUnlock(io_lock_);
            IOLockUnlock(q2_lock_);
            return -1;
        }
        st = rw_blocks_locked(true, lba, nblks);
    } else {
        st = rw_blocks_locked(false, lba, nblks);
        if (st == 0 && md->writeBytes(offset, bounce_.va, bytes) != bytes) {
            st = -1;
        }
    }
    IOLockUnlock(io_lock_);
    IOLockUnlock(q2_lock_);
    return st;
}

// ---- async path ----

// Push a fully-finished CmdCtx to the completer (single delivery point for every completion).
void
X1ENVMeBlock::finish_ctx(CmdCtx *ctx)
{
    IOLockLock(done_lock_);
    ctx->next = nullptr;
    if (done_tail_) {
        done_tail_->next = ctx;
    } else {
        done_list_ = ctx;
    }
    done_tail_ = ctx;
    IOLockWakeup(done_lock_, &done_list_, true);
    IOLockUnlock(done_lock_);
}

// Caller holds slot_lock_.
void
X1ENVMeBlock::abandon_slot_locked(unsigned idx, int32_t err)
{
    Slot &s = slots_[idx];
    if (!s.in_use || s.abandoned) {
        return;
    }
    s.abandoned = true;
    CmdCtx *ctx = s.ctx;
    if (ctx) {
        if (ctx->err == kIOReturnSuccess) {
            __atomic_store_n(&ctx->err, err, __ATOMIC_RELEASE);
        }
        if (__atomic_sub_fetch(&ctx->pending, 1, __ATOMIC_ACQ_REL) == 0) {
            finish_ctx(ctx);
        }
    }
    s.ctx = nullptr;
    s.zero_copy = false;
    s.zc_pages = 0;
    s.in_use = false;
    s.gen = (s.gen + 1u) & kGenMask;
    IOLockWakeup(slot_lock_, &slots_[0].in_use, true);
}

void
X1ENVMeBlock::submit_chunk_locked(Slot &s)
{
    const unsigned idx = (unsigned)(&s - slots_);
    const unsigned pages = s.zero_copy
        ? s.zc_pages
        : (unsigned)((s.nblks * block_size_ + kPageSize - 1) / kPageSize);
    // cid = slot index (kSlotBits) | generation (remaining bits): a late completion of an abandoned slot
    // can never be misattributed to a reused slot.
    const uint16_t cid = (uint16_t)(((s.gen & kGenMask) << kSlotBits) | (idx & kSlotMask));
    SQE c = {};
    c.cdw0 = (s.is_write ? 0x01u : 0x02u) | ((uint32_t)cid << 16);
    c.nsid = 1;
    if (s.zero_copy && zc_prp_) {
        const uint64_t *prp_src = &zc_prp_[idx * kMaxPrpPages];
        c.prp1 = prp_src[0];
        if (pages == 2) {
            c.prp2 = prp_src[1];
        } else if (pages > 2) {
            uint64_t *prp = static_cast<uint64_t *>(s.prp.va);
            for (unsigned i = 1; i < pages; i++) {
                prp[i - 1] = prp_src[i];
            }
            IOFlushProcessorCache(kernel_task, (IOVirtualAddress)s.prp.va, (pages - 1) * sizeof(uint64_t));
            __builtin_arm_dsb(0xf);
            c.prp2 = s.prp.pa;
        }
    } else {
        c.prp1 = s.bounce.pa;
        if (pages == 2) {
            c.prp2 = s.bounce.pa + kPageSize;
        } else if (pages > 2) {
            uint64_t *prp = static_cast<uint64_t *>(s.prp.va);
            for (unsigned i = 1; i < pages; i++) {
                prp[i - 1] = s.bounce.pa + (uint64_t)i * kPageSize;
            }
            IOFlushProcessorCache(kernel_task, (IOVirtualAddress)s.prp.va, (pages - 1) * sizeof(uint64_t));
            __builtin_arm_dsb(0xf);
            c.prp2 = s.prp.pa;
        }
    }
    c.cdw10 = (uint32_t)s.lba;
    c.cdw11 = (uint32_t)(s.lba >> 32);
    c.cdw12 = s.nblks - 1;

    SQE *sq = sq_mem(io_);
    sq[io_.tail] = c;
    if (!q_is_uncached(io_)) {
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)&sq[io_.tail], sizeof(SQE));
    }
    __builtin_arm_dsb(0xf);
    io_.tail = (io_.tail + 1) % io_.entries;
    bar_.w32(doorbell(io_.qid, false), io_.tail);
}

void
X1ENVMeBlock::start_async_threads()
{
    // The completer thread MUST run even with the async engine compiled off (X1E_NVME_ASYNC=0):
    // the synchronous path in doAsyncReadWrite (and every completion-context fallback) delivers
    // IOStorage::complete indirectly via finish_ctx() -> done_list_, and completerLoop() is the
    // only consumer of that list. v7 hung exactly here: with the thread compiled out, the first
    // partition-scan read (lba=0) succeeded internally but its completion was never delivered,
    // so the client waited forever and no further I/O ever arrived (klog: exactly one rw# entry).
    retain();
    thread_t t2 = nullptr;
    if (kernel_thread_start(&X1ENVMeBlock::completerMain, this, &t2) == KERN_SUCCESS) {
        thread_deallocate(t2);
    } else {
        release();
        return;
    }
#if X1E_NVME_ASYNC
    if (!slots_ok_) {
        return;
    }
    thread_t t1 = nullptr;
    retain();
    if (kernel_thread_start(&X1ENVMeBlock::pollerMain, this, &t1) == KERN_SUCCESS) {
        thread_deallocate(t1);
    } else {
        release();
        return;
    }
    async_active_ = true;
#endif // X1E_NVME_ASYNC
}

void
X1ENVMeBlock::pollerMain(void *arg, wait_result_t)
{
    auto *self = static_cast<X1ENVMeBlock *>(arg);
    self->poller_th_ = current_thread();
    self->pollerLoop();
    self->release();
    thread_terminate(current_thread());
}

void
X1ENVMeBlock::completerMain(void *arg, wait_result_t)
{
    auto *self = static_cast<X1ENVMeBlock *>(arg);
    self->completer_th_ = current_thread();
    self->completerLoop();
    self->release();
    thread_terminate(current_thread());
}

void
X1ENVMeBlock::pollerLoop()
{
    uint64_t next_watchdog = uptime_add_ms(100);
    for (;;) {
        int32_t outstanding = __atomic_load_n(&outstanding_, __ATOMIC_ACQUIRE);
        if (!outstanding) {
            IOLockLock(poller_lock_);
            outstanding = __atomic_load_n(&outstanding_, __ATOMIC_ACQUIRE);
            if (!outstanding) {
                // Deadline re-sleep: robust against a wakeup landing between check and sleep.
                IOLockSleepDeadline(poller_lock_, this, uptime_add_ms(1000), THREAD_UNINT);
            }
            IOLockUnlock(poller_lock_);
            continue;
        }

        bool csts_fatal = false;
        bool cq_dirty = false;
        unsigned harvested = 0;
        for (;;) {
            outstanding = __atomic_load_n(&outstanding_, __ATOMIC_ACQUIRE);
            if (!outstanding) {
                break;
            }
            cq_touch(io_);
            volatile CQE *cq = cq_mem(io_);
            const uint32_t dw3 = *reinterpret_cast<volatile const uint32_t *>(&cq[io_.head].cid);
            const uint16_t st = static_cast<uint16_t>(dw3 >> 16);
            if ((st & 1u) != io_.phase) {
                const uint32_t csts = bar_.r32(kCSTS);
                if (csts == 0xffffffffu || (csts & kCSTS_CFS)) {
                    IOLog("[x1e-nvme] controller fatal in poller (CSTS=0x%08x)\n", csts);
                    csts_fatal = true;
                }
                break;
            }
            __builtin_arm_dmb(0x9); // ishld: ensure DMA bounce data is observed after phase flip
            if (__atomic_sub_fetch(&outstanding_, 1, __ATOMIC_RELEASE) < 0) {
                __atomic_store_n(&outstanding_, 0, __ATOMIC_RELEASE);
            }
            const uint16_t nvme_st = (st >> 1) & 0x7fff;
            const uint16_t cid = static_cast<uint16_t>(dw3 & 0xffffu);
            io_.head = (io_.head + 1) % io_.entries;
            if (io_.head == 0) {
                io_.phase ^= 1;
            }
            cq_dirty = true;
            // CQ doorbell is batched once after the inner harvest loop to reduce MMIO writes at high QD.

            const unsigned idx = cid & kSlotMask;
            const uint32_t gen = (uint32_t)(cid >> kSlotBits) & kGenMask;
            Slot &s = slots_[idx];
            CmdCtx *ctx = nullptr;
            IOByteCount bytes = 0;
            bool slot_ok = false;
            uint32_t s_gen_snap = 0;
            bool s_in_use_snap = false, s_aband_snap = false;
            IOLockLock(slot_lock_);
            s_gen_snap = s.gen;
            s_in_use_snap = s.in_use;
            s_aband_snap = s.abandoned;
            if ((s.gen & kGenMask) == gen && s.in_use && !s.abandoned && s.ctx != nullptr) {
                ctx = s.ctx;
                bytes = (IOByteCount)s.nblks * block_size_;
                slot_ok = true;
            }
            IOLockUnlock(slot_lock_);
            if (!slot_ok) {
                IOLog("[x1e-nvme] stale CQE cid=0x%x idx=%u c_gen=%u s_gen=%u in_use=%d aband=%d head=%u tail=%u phase=%u\n",
                    cid, idx, gen, s_gen_snap, (int)s_in_use_snap, (int)s_aband_snap, io_.head, io_.tail, io_.phase);
                continue;
            }
            const int32_t stx = nvme_st ? kIOReturnIOError : kIOReturnSuccess;
            if (!stx && !s.is_write) {
                if (s.zero_copy) {
                    read_ops_++;
                    ctx->done_bytes += bytes;
                } else {
                    IOFlushProcessorCache(kernel_task, (IOVirtualAddress)s.bounce.va, bytes);
                    __builtin_arm_dsb(0xf);
                    if (ctx->md->writeBytes(s.offset, s.bounce.va, bytes) == bytes) {
                        read_ops_++;
                        ctx->done_bytes += bytes;
                    } else if (__atomic_load_n(&ctx->err, __ATOMIC_ACQUIRE) == kIOReturnSuccess) {
                        __atomic_store_n(&ctx->err, kIOReturnIOError, __ATOMIC_RELEASE);
                    }
                }
            } else if (!stx) {
                write_ops_++;
                ctx->done_bytes += bytes;
            } else if (__atomic_load_n(&ctx->err, __ATOMIC_ACQUIRE) == kIOReturnSuccess) {
                __atomic_store_n(&ctx->err, kIOReturnIOError, __ATOMIC_RELEASE);
            }
            const int32_t rem_pending = __atomic_sub_fetch(&ctx->pending, 1, __ATOMIC_ACQ_REL);
            {
                IOLockLock(slot_lock_);
                s.ctx = nullptr;
                s.zero_copy = false;
                s.zc_pages = 0;
                s.in_use = false;
                s.abandoned = false;
                s.gen = (s.gen + 1u) & kGenMask;
                IOLockWakeup(slot_lock_, &slots_[0].in_use, false);
                IOLockUnlock(slot_lock_);
            }
            if (rem_pending == 0) {
                finish_ctx(ctx);
            }
            harvested++;
        }

        if (cq_dirty) {
            bar_.w32(doorbell(io_.qid, true), io_.head);
        }

        if (csts_fatal) {
            IOLockLock(slot_lock_);
            for (unsigned i = 0; i < kAsyncSlots; i++) {
                abandon_slot_locked(i, kIOReturnIOError);
            }
            IOLockUnlock(slot_lock_);
            __atomic_store_n(&outstanding_, 0, __ATOMIC_RELEASE);
        } else if (uptime_past(next_watchdog)) {
            // Watchdog: rate-limited to 100ms so we never hammer slot_lock_ in the 2us poll loop.
            next_watchdog = uptime_add_ms(100);
            bool abandoned_any = false;
            IOLockLock(slot_lock_);
            for (unsigned i = 0; i < kAsyncSlots; i++) {
                Slot &s = slots_[i];
                if (s.in_use && !s.abandoned && s.deadline && uptime_past(s.deadline)) {
                    IOLog("[x1e-nvme] async command qid1 idx=%u gen=%u lba=%llu nblks=%u timed out (head=%u tail=%u phase=%u out=%d csts=0x%x cq_st=0x%x cq_cid=0x%x)\n",
                        i, s.gen, s.lba, s.nblks, io_.head, io_.tail, io_.phase,
                        __atomic_load_n(&outstanding_, __ATOMIC_RELAXED),
                        bar_.r32(kCSTS), (unsigned)(*reinterpret_cast<volatile const uint32_t *>(&cq_mem(io_)[io_.head].cid) >> 16), (unsigned)(*reinterpret_cast<volatile const uint32_t *>(&cq_mem(io_)[io_.head].cid) & 0xffffu));
                    abandon_slot_locked(i, kIOReturnIOError);
                    abandoned_any = true;
                }
            }
            IOLockUnlock(slot_lock_);
            if (abandoned_any && __atomic_load_n(&outstanding_, __ATOMIC_ACQUIRE) == 0) {
                __atomic_store_n(&outstanding_, 0, __ATOMIC_RELEASE);
            }
        }

        if (__atomic_load_n(&outstanding_, __ATOMIC_ACQUIRE) == 0) {
            IOLockLock(poller_lock_);
            IOLockWakeup(poller_lock_, this, true);
            IOLockUnlock(poller_lock_);
        } else if (!harvested) {
            IODelay(2);
        }
    }
}

void
X1ENVMeBlock::completerLoop()
{
    for (;;) {
        CmdCtx *batch = nullptr;
        IOLockLock(done_lock_);
        batch = done_list_;
        if (!batch) {
            // V9 FIX: sleep on the SAME event finish_ctx wakes (IOLockWakeup(done_lock_, &done_list_)).
            // Sleeping on `this` made every wakeup a no-op, so each completion was only observed at
            // the deadline — 1 IOPS crawl (v9 trace: 1.5ms reads delivered at 1.000s intervals).
            IOLockSleepDeadline(done_lock_, &done_list_, uptime_add_ms(100), THREAD_UNINT);
            batch = done_list_;
        }
        if (batch) {
            done_list_ = nullptr;
            done_tail_ = nullptr;
        }
        IOLockUnlock(done_lock_);
        while (batch) {
            CmdCtx *ctx = batch;
            batch = ctx->next;
            ctx->next = nullptr;
            const IOReturn status = (IOReturn)__atomic_load_n(&ctx->err, __ATOMIC_ACQUIRE);
            const UInt64 bytes = ctx->done_bytes;
            ctx->md->complete();
            IOStorage::complete(&ctx->completion, status, bytes);
            IOFreeData(ctx, sizeof(CmdCtx));
        }
    }
}

static bool nvme_trace_enabled()
{
    static int cached = -1;
    if (__builtin_expect(cached < 0, 0)) {
        uint32_t v = 0;
        cached = (PE_parse_boot_argn("x1e-nvme-trace", &v, sizeof(v)) && v != 0) ? 1 : 0;
    }
    return cached != 0;
}

// Runtime toggle for the read-only zero-copy fast path: enabled by default, pass x1e-nvme-zc=0
// to force all reads through bounce_ for A/B consistency and fio benchmarking on the same kernel.
static bool nvme_zc_enabled()
{
    static int cached = -1;
    if (__builtin_expect(cached < 0, 0)) {
        uint32_t v = 1;
        if (PE_parse_boot_argn("x1e-nvme-zc", &v, sizeof(v))) {
            cached = (v != 0) ? 1 : 0;
        } else {
            cached = 1;
        }
    }
    return cached != 0;
}

// Runtime toggle for the write zero-copy fast path: enabled by default, pass x1e-nvme-zcw=0
// to force all writes through bounce_ for A/B consistency and fio benchmarking on the same kernel.
static bool nvme_zcw_enabled()
{
    static int cached = -1;
    if (__builtin_expect(cached < 0, 0)) {
        uint32_t v = 1;
        if (PE_parse_boot_argn("x1e-nvme-zcw", &v, sizeof(v))) {
            cached = (v != 0) ? 1 : 0;
        } else {
            cached = 1;
        }
    }
    return cached != 0;
}

// Validate strict 4 KiB alignment on every physical segment of a chunk (<= 64 pages / 256 KiB).
// Returns false on any violation so the caller immediately falls back to bounce_.
static bool build_zc_prps(IOMemoryDescriptor *md, IOByteCount off, IOByteCount bytes,
                          uint64_t *prp_out, uint32_t &pages_out)
{
    if ((off & 0xfffu) != 0 || (bytes & 0xfffu) != 0 || bytes < kPageSize || bytes > kBounceBytes) {
        return false;
    }
    IOByteCount rem = bytes;
    IOByteCount cur_off = off;
    uint32_t count = 0;
    while (rem > 0) {
        IOByteCount seg_len = 0;
        const addr64_t seg_pa = md->getPhysicalSegment(cur_off, &seg_len, kIOMemoryMapperNone);
        if (seg_pa == 0ULL || seg_len == 0 || (seg_pa & 0xFFFF000000000000ULL) != 0ULL) {
            return false;
        }
        if ((seg_pa & 0xfffULL) != 0ULL) {
            return false;
        }
        const IOByteCount take = (seg_len < rem) ? seg_len : rem;
        if ((take & 0xfffULL) != 0ULL) {
            return false;
        }
        addr64_t pa = seg_pa;
        IOByteCount left = take;
        while (left > 0) {
            if (count >= kMaxPrpPages) {
                return false;
            }
            prp_out[count++] = (uint64_t)pa;
            pa += kPageSize;
            left -= kPageSize;
        }
        cur_off += take;
        rem -= take;
    }
    pages_out = count;
    return (count >= 1 && count <= kMaxPrpPages);
}

IOReturn
X1ENVMeBlock::doSynchronize(UInt64, UInt64, IOStorageSynchronizeOptions)
{
    if (!write_enabled_) {
        return kIOReturnSuccess;
    }
    // Drain the async queue so the Flush covers everything already submitted.
    if (async_active_) {
        while (__atomic_load_n(&outstanding_, __ATOMIC_ACQUIRE) > 0) {
            IOLockLock(poller_lock_);
            if (__atomic_load_n(&outstanding_, __ATOMIC_ACQUIRE) > 0) {
                IOLockSleepDeadline(poller_lock_, this, uptime_add_ms(1000), THREAD_UNINT);
            }
            IOLockUnlock(poller_lock_);
        }
    }
    IOLockLock(io_lock_);
    const uint64_t flush_idx = __atomic_add_fetch(&io_flush_total_, 1, __ATOMIC_RELAXED);
    uint64_t tfs = 0, tfe = 0;
    clock_get_uptime(&tfs);
    SQE c = {};
    c.cdw0 = 0x00;   // NVMe Flush
    c.nsid = 1;
    int st = submit(sync_, c, nullptr);
    clock_get_uptime(&tfe);
    if (nvme_trace_enabled() || st != 0) {
        IOLog("[x1e-nvme] v10 flush#%llu st=%d dt=%llu\n",
            (unsigned long long)flush_idx, st, (unsigned long long)(tfe - tfs));
    }
    IOLockUnlock(io_lock_);
    return (st == 0) ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn
X1ENVMeBlock::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
                               IOStorageAttributes * /*attributes*/, IOStorageCompletion *completion)
{
    if (!buffer || nblks == 0 || block >= blocks_ || nblks > blocks_ - block) {
        IOStorage::complete(completion, kIOReturnBadArgument, 0);
        return kIOReturnSuccess;
    }

    const bool write = (buffer->getDirection() == kIODirectionOut);
    // V9 diagnostics: full-I/O trace. Verbatim for the first 256 requests, then 1-in-64 sampled;
    // writes are always logged. Errors and blocked writes are logged on every occurrence, so no
    // request can silently vanish after the first 8 ops (the V7 blind spot).
    const unsigned trace_idx = __atomic_add_fetch(&dbg_rw_count_, 1, __ATOMIC_RELAXED);
    uint64_t t0 = 0;
    clock_get_uptime(&t0);
    const bool trace_this = nvme_trace_enabled() && (trace_idx <= 256 || write || (trace_idx & 0x3Fu) == 1);
    if (trace_this) {
        IOLog("[x1e-nvme] v10 io#%u t=%llu %s lba=%llu n=%llu\n",
            trace_idx, (unsigned long long)t0, write ? "W" : "R",
            (unsigned long long)block, (unsigned long long)nblks);
    }
    const UInt64 max_chunk_blks = kBounceBytes / block_size_;
    if (write) {
        // Whitelist the whole request up front: every chunk must be inside an Apple partition.
        UInt64 cur = block, rem = nblks;
        while (rem > 0) {
            const UInt64 chunk = rem < max_chunk_blks ? rem : max_chunk_blks;
            if (!is_write_allowed(cur, chunk)) {
                __atomic_add_fetch(&io_blocked_total_, 1, __ATOMIC_RELAXED);
                IOLog("[x1e-nvme] v10 BLOCKED write chunk lba=%llu n=%llu (req#%u lba=%llu n=%llu total=%llu)\n",
                    (unsigned long long)cur, (unsigned long long)chunk, trace_idx,
                    (unsigned long long)block, (unsigned long long)nblks,
                    (unsigned long long)__atomic_load_n(&io_blocked_total_, __ATOMIC_RELAXED));
                IOStorage::complete(completion, kIOReturnNotWritable, 0);
                return kIOReturnSuccess;
            }
            cur += chunk;
            rem -= chunk;
        }
    }

    if (buffer->prepare() != kIOReturnSuccess) {
        IOStorage::complete(completion, kIOReturnIOError, 0);
        return kIOReturnSuccess;
    }

    CmdCtx *ctx = (CmdCtx *)IOMallocData(sizeof(CmdCtx));
    if (!ctx) {
        buffer->complete();
        IOStorage::complete(completion, kIOReturnNoMemory, 0);
        return kIOReturnSuccess;
    }
    bzero(ctx, sizeof(CmdCtx));
    ctx->md = buffer;
    ctx->completion = *completion;
    ctx->is_write = write;
    for (UInt64 rem = nblks; rem > 0;) {
        const unsigned chunk = (unsigned)(rem < max_chunk_blks ? rem : max_chunk_blks);
        ctx->pending++;
        rem -= chunk;
    }

    // Enqueue chunks. Completion-context threads never sleep: they use the sync fallback instead.
    bool failed = false;
    UInt64 cur_lba = block;
    IOByteCount off = 0;
    for (UInt64 rem = nblks; rem > 0 && !failed;) {
        const unsigned chunk = (unsigned)(rem < max_chunk_blks ? rem : max_chunk_blks);
        const IOByteCount bytes = (IOByteCount)chunk * block_size_;

        if (!async_active_ || in_completion_ctx()) {
            // Legacy synchronous path (sync queue + shared bounce), also used by completion-context
            // threads to avoid sleeping while holding completion ownership.
            if (async_active_ && __atomic_add_fetch(&async_fallbacks_, 1, __ATOMIC_RELAXED) == 1) {
                IOLog("[x1e-nvme] async fallback to sync path (completion context)\n");
            }
            uint64_t tsub = 0, tdone = 0;
            clock_get_uptime(&tsub);
            const int st = sync_rw_md(buffer, off, write, cur_lba, chunk);
            clock_get_uptime(&tdone);
            if (st != 0) {
                __atomic_add_fetch(&io_err_total_, 1, __ATOMIC_RELAXED);
            }
            if (trace_this || st != 0) {
                IOLog("[x1e-nvme] v10 io#%u chunk st=%d lba=%llu n=%u dt=%llu\n",
                    trace_idx, st, (unsigned long long)cur_lba, chunk,
                    (unsigned long long)(tdone - tsub));
            }
            if (st != 0) {
                if (__atomic_load_n(&ctx->err, __ATOMIC_ACQUIRE) == kIOReturnSuccess) {
                    __atomic_store_n(&ctx->err, (st == -2) ? kIOReturnNotWritable : kIOReturnIOError, __ATOMIC_RELEASE);
                }
            } else {
                ctx->done_bytes += bytes;
                if (write) {
                    write_ops_++;
                } else {
                    read_ops_++;
                }
            }
            if (__atomic_sub_fetch(&ctx->pending, 1, __ATOMIC_ACQ_REL) == 0) {
                finish_ctx(ctx);
            }
            cur_lba += chunk;
            off += bytes;
            rem -= chunk;
            continue;
        }

        // Acquire a free slot (sleeps until the poller frees one if the pool is exhausted).
        Slot *s = nullptr;
        IOLockLock(slot_lock_);
        while (!s) {
            for (unsigned i = 0; i < kAsyncSlots; i++) {
                if (!slots_[i].in_use) {
                    slots_[i].in_use = true;
                    s = &slots_[i];
                    break;
                }
            }
            if (!s) {
                IOLockSleepDeadline(slot_lock_, &slots_[0].in_use, uptime_add_ms(1000), THREAD_UNINT);
            }
        }
        s->ctx = ctx;
        s->offset = off;
        s->nblks = chunk;
        s->lba = cur_lba;
        s->is_write = write;
        s->zero_copy = false;
        s->zc_pages = 0;
        s->abandoned = false;
        s->deadline = uptime_add_ms(kAsyncTimeoutMs);
        IOLockUnlock(slot_lock_);
        bool ok = true;
        if (write) {
            bool used_zcw = false;
            if (nvme_zcw_enabled() && zc_prp_) {
                const unsigned sidx = (unsigned)(s - slots_);
                if (build_zc_prps(buffer, off, bytes, &zc_prp_[sidx * kMaxPrpPages], s->zc_pages)) {
                    s->zero_copy = true;
                    used_zcw = true;
                    __atomic_add_fetch(&zc_write_hits_, 1, __ATOMIC_RELAXED);
                    if (__atomic_load_n(&zcw_logged_, __ATOMIC_ACQUIRE) == 0) {
                        __atomic_store_n(&zcw_logged_, 1, __ATOMIC_RELEASE);
                        IOLog("[x1e-nvme] write zero-copy fast path active\n");
                    }
                } else {
                    __atomic_add_fetch(&zc_write_fallbacks_, 1, __ATOMIC_RELAXED);
                }
            }
            if (!used_zcw) {
                if (buffer->readBytes(off, s->bounce.va, bytes) != bytes) {
                    ok = false;
                } else {
                    IOFlushProcessorCache(kernel_task, (IOVirtualAddress)s->bounce.va, bytes);
                    __builtin_arm_dsb(0xf);
                }
            }
        } else if (nvme_zc_enabled() && zc_prp_) {
            const unsigned sidx = (unsigned)(s - slots_);
            if (build_zc_prps(buffer, off, bytes, &zc_prp_[sidx * kMaxPrpPages], s->zc_pages)) {
                s->zero_copy = true;
                __atomic_add_fetch(&zc_read_hits_, 1, __ATOMIC_RELAXED);
                if (__atomic_load_n(&zc_logged_, __ATOMIC_ACQUIRE) == 0) {
                    __atomic_store_n(&zc_logged_, 1, __ATOMIC_RELEASE);
                    IOLog("[x1e-nvme] read zero-copy fast path active\n");
                }
            } else {
                __atomic_add_fetch(&zc_read_fallbacks_, 1, __ATOMIC_RELAXED);
            }
        }
        if (ok) {
            IOLockLock(sub_lock_);
            const int32_t prev_out = __atomic_fetch_add(&outstanding_, 1, __ATOMIC_RELEASE);
            submit_chunk_locked(*s);
            IOLockUnlock(sub_lock_);
            if (prev_out == 0) {
                IOLockLock(poller_lock_);
                IOLockWakeup(poller_lock_, this, false);
                IOLockUnlock(poller_lock_);
            }
            if (__atomic_load_n(&async_logged_, __ATOMIC_ACQUIRE) == 0) {
                __atomic_store_n(&async_logged_, 1, __ATOMIC_RELEASE);
                IOLog("[x1e-nvme] async path active\n");
            }
        } else {
            IOLockLock(slot_lock_);
            abandon_slot_locked((unsigned)(s - slots_), kIOReturnIOError);
            IOLockUnlock(slot_lock_);
        }

        cur_lba += chunk;
        off += bytes;
        rem -= chunk;
        if (!ok) {
            // Fail the request: cancel the remaining, not-yet-enqueued chunks.
            UInt64 r = rem;
            int32_t cancel = 0;
            while (r > 0) {
                const unsigned c2 = (unsigned)(r < max_chunk_blks ? r : max_chunk_blks);
                cancel++;
                r -= c2;
            }
            if (cancel && __atomic_sub_fetch(&ctx->pending, cancel, __ATOMIC_ACQ_REL) == 0) {
                finish_ctx(ctx);
            }
            failed = true;
        }
    }

    (void)failed;
    // All completions (success or error) are delivered via the completer thread exactly once.
    return kIOReturnSuccess;
}

void
X1ENVMeBlock::publishAfterBSD(void *arg, wait_result_t)
{
    auto *self = static_cast<X1ENVMeBlock *>(arg);
    self->start_async_threads();
    OSDictionary *match = IOService::resourceMatching("IOBSD");
    IOService *bsd = match ? IOService::waitForMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    OSSafeReleaseNULL(bsd);
    self->registerService();
    IOLog("[x1e-nvme] X1ENVMeBlock published to IOStorageFamily after IOBSD\n");
    self->release();

    uint32_t grow = 0;
    if (PE_parse_boot_argn("x1e-apfs-grow", &grow, sizeof(grow)) && grow != 0) {
        IOSleep(25000);
        IOService *target = nullptr;
        for (int attempt = 0; attempt < 20 && !target; attempt++) {
            OSDictionary *m = IOService::serviceMatching("AppleAPFSContainer");
            OSIterator *it = m ? IOService::getMatchingServices(m) : nullptr;
            OSSafeReleaseNULL(m);
            if (it) {
                while (OSObject *o = it->getNextObject()) {
                    IOService *svc = OSDynamicCast(IOService, o);
                    OSString *uuid = svc ? OSDynamicCast(OSString, svc->getProperty("UUID")) : nullptr;
                    if (uuid && uuid->isEqualTo(X1E_APFS_CONTAINER_UUID)) {
                        svc->retain();
                        target = svc;
                        break;
                    }
                }
                it->release();
            }
            if (!target) {
                IOSleep(1000);
            }
        }
        if (!target) {
            IOLog("[x1e-nvme] apfs-grow: main AppleAPFSContainer not found\n");
        } else {
            OSNumber *cur_num = OSDynamicCast(OSNumber, target->getProperty("Size"));
            uint64_t cur_sz = cur_num ? cur_num->unsigned64BitValue() : 0;
            if (cur_sz >= 800000000000ULL) {
                IOLog("[x1e-nvme] apfs-grow: container already %llu B, skipping\n", cur_sz);
            } else {
                IOUserClient *uc = nullptr;
                IOReturn kr = target->newUserClient(kernel_task, (void *)kernel_task, 0, nullptr, &uc);
                if (kr != kIOReturnSuccess || !uc) {
                    IOLog("[x1e-nvme] apfs-grow: newUserClient failed kr=0x%x\n", kr);
                } else {
                    uint64_t in_size = 0;
                    uint8_t out_buf[16] = {};
                    IOExternalMethodArguments args = {};
                    args.version = kIOExternalMethodArgumentsCurrentVersion;
                    args.selector = 2;
                    args.structureInput = &in_size;
                    args.structureInputSize = sizeof(in_size);
                    args.structureOutput = out_buf;
                    args.structureOutputSize = sizeof(out_buf);

                    IOReturn mkr;
                    if (auto *uc22 = OSDynamicCast(IOUserClient2022, uc)) {
                        mkr = uc22->externalMethod(2, reinterpret_cast<IOExternalMethodArgumentsOpaque *>(&args));
                    } else {
                        mkr = uc->externalMethod(2, &args);
                    }
                    int32_t apfs_err = *reinterpret_cast<int32_t *>(out_buf);
                    uint64_t new_sz = OSReadLittleInt64(out_buf, 8);
                    IOLog("[x1e-nvme] apfs-grow: resize(0) mkr=0x%x apfs_err=%d (0x%x) old=%llu new=%llu\n",
                        mkr, apfs_err, (uint32_t)apfs_err, cur_sz, new_sz);
                    uc->clientClose();
                    uc->release();
                }
            }
            target->release();
        }
        x1e_klog_flush_now();
    }

    thread_terminate(current_thread());
}

bool
X1ENVMeBlock::start(IOService *provider)
{
    if (!IOBlockStorageDevice::start(provider)) {
        return false;
    }
    io_lock_ = IOLockAlloc();
    slot_lock_ = IOLockAlloc();
    sub_lock_ = IOLockAlloc();
    poller_lock_ = IOLockAlloc();
    done_lock_ = IOLockAlloc();
    q2_lock_ = IOLockAlloc();
    if (!io_lock_ || !slot_lock_ || !sub_lock_ || !poller_lock_ || !done_lock_ || !q2_lock_ ||
        !adopt_controller()) {
        return false;
    }
    setup_klog_ring();

    OSDictionary *protocol = OSDictionary::withCapacity(2);
    OSDictionary *device = OSDictionary::withCapacity(2);
    if (protocol && device) {
        OSString *bus = OSString::withCString(kIOPropertyPhysicalInterconnectTypeVirtual);
        OSString *loc = OSString::withCString(kIOPropertyInternalKey);
        OSString *prod = OSString::withCString(product_);
        OSString *vend = OSString::withCString(vendor_);
        protocol->setObject(kIOPropertyPhysicalInterconnectTypeKey, bus);
        protocol->setObject(kIOPropertyPhysicalInterconnectLocationKey, loc);
        device->setObject(kIOPropertyProductNameKey, prod);
        device->setObject(kIOPropertyVendorNameKey, vend);
        setProperty(kIOPropertyProtocolCharacteristicsKey, protocol);
        setProperty(kIOPropertyDeviceCharacteristicsKey, device);
        OSSafeReleaseNULL(bus);
        OSSafeReleaseNULL(loc);
        OSSafeReleaseNULL(prod);
        OSSafeReleaseNULL(vend);
    }
    OSSafeReleaseNULL(protocol);
    OSSafeReleaseNULL(device);

    thread_t thread;
    retain();
    if (kernel_thread_start(&X1ENVMeBlock::publishAfterBSD, this, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        release();
        registerService();
    }
    return true;
}

void
X1ENVMeBlock::free()
{
    bounce_.release();
    prp_list_.release();
    sync_.release();
    io_.release();
    admin_.release();
    bar_.release();
    for (unsigned i = 0; i < kAsyncSlots; i++) {
        slots_[i].bounce.release();
        slots_[i].prp.release();
    }
    if (zc_prp_) {
        IOFreeData(zc_prp_, sizeof(uint64_t) * kAsyncSlots * kMaxPrpPages);
        zc_prp_ = nullptr;
    }
    if (io_lock_) { IOLockFree(io_lock_); io_lock_ = nullptr; }
    if (slot_lock_) { IOLockFree(slot_lock_); slot_lock_ = nullptr; }
    if (sub_lock_) { IOLockFree(sub_lock_); sub_lock_ = nullptr; }
    if (poller_lock_) { IOLockFree(poller_lock_); poller_lock_ = nullptr; }
    if (done_lock_) { IOLockFree(done_lock_); done_lock_ = nullptr; }
    if (q2_lock_) { IOLockFree(q2_lock_); q2_lock_ = nullptr; }
    IOBlockStorageDevice::free();
}

extern "C" {
kern_return_t x1e_nvme_block_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t x1e_nvme_block_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
