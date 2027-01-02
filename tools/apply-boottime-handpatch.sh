#!/usr/bin/env bash
# 2027-01-01 (v2, 会话二修订): boot-time fix + deep-sleep context fixes, fully idempotent.
# Run AFTER tools/stage1-kernel/prepare-tree.sh, BEFORE building.
# v2 additions (from the 2027-01-01 08:xx session):
#   - ArmDTPlatform: clock.h include + getGMTTimeOfDay decl/impl (the ArmDTPlatform-x1e-boottime
#     patch only applies its 4th hunk on the current baseline; the first 3 hunks are done here)
#   - ArmCpu: 16cpus hunk4 mpidr/affinity mask 0xffff -> 0xffffff (wfe context, no parkCore)
# xnu series baseline correction: DVM out/k27/xnu must be checked out at 2681bf7 (k27 branch,
# 0026 content already applied as patch), NOT 5fbc13b (its virt_psci block collides with 0048).
set -euo pipefail
B="$(cd "$(dirname "$0")/.." && pwd)/build/xnu-x1e/platform"

python3 - "$B/ArmDTPlatform/ArmDTPlatform.cpp" <<'PY'
import sys
p = sys.argv[1]
s = open(p).read()
if "getGMTTimeOfDay" in s:
    print("ArmDTPlatform: already hand-patched"); raise SystemExit
a1 = "#include <IOKit/IOLib.h>"
assert s.count(a1) == 1
s = s.replace(a1, a1 + "\n#include <kern/clock.h>", 1)
a2 = "  const char *excludeList (void) override;\nprivate:"
assert s.count(a2) == 1
s = s.replace(a2, "  const char *excludeList (void) override;\n  long getGMTTimeOfDay (void) override;\nprivate:\n  long fBootEpoch = 0;\n  uint64_t fBootRaw = 0;", 1)
a3 = "OSDefineMetaClassAndStructors (ArmDTPlatform, IODTPlatformExpert)\n"
assert s.count(a3) == 1
impl = """
long ArmDTPlatform::getGMTTimeOfDay (void)
{
  if (fBootEpoch > 1577836800L) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds (mach_absolute_time (), &ns);
    return fBootEpoch + (long) (ns / 1000000000ULL);
  }
  return IODTPlatformExpert::getGMTTimeOfDay ();
}
"""
s = s.replace(a3, a3 + impl, 1)
open(p, "w").write(s)
print("ArmDTPlatform: hand-patch applied (include + decl + impl)")
PY

python3 - "$B/ArmCpu/ArmCpu.cpp" <<'PY'
import sys
p = sys.argv[1]
s = open(p).read()
if "x1e_sys_suspend_entry = 0;" in s and "restoreGic" in s.split("x1e_sys_suspend_entry = 0;")[0][-2000:]:
    print("ArmCpu: already hand-patched"); raise SystemExit
edits = [
("    ml_install_interrupt_handler (this, static_cast<int> (logicalId), this, reinterpret_cast<IOInterruptHandler> (&ArmCpu::dispatch), nullptr);\n",
 "    if (boot) {\n      ml_install_interrupt_handler (this, static_cast<int> (logicalId), this, reinterpret_cast<IOInterruptHandler> (&ArmCpu::dispatch), nullptr);\n    }\n"),
("    enableCPUTimeBase (true);\n    setCPUState (kIOCPUStateRunning);\n    armcpu_smp_step[logicalId] = 7;\n",
 "    enableCPUTimeBase (true);\n    setCPUState (kIOCPUStateRunning);\n    gSpiCpuAffinity[logicalId] = affinity & 0xff00ffffffULL;\n    __atomic_store_n (&gSpiCpuReady[logicalId], 1, __ATOMIC_RELEASE);\n    armcpu_smp_step[logicalId] = 7;\n"),
("    if (gSelfIpi) { signalCPU (this); }\n    return;\n  }\n  if (!boot) { panic (\"ArmCpu: secondary/resume CPU startup is unsupported\"); }\n",
 "    if (gSelfIpi || gSpiIpi) { signalCPU (this); }\n    return;\n  }\n  if (!boot) {\n    if (__atomic_load_n (&gSysSuspendArmed, __ATOMIC_ACQUIRE) == 0) {\n      panic (\"ArmCpu: secondary/resume CPU startup is unsupported\");\n    }\n    x1e_pd_fb_step (6U, 0xFFFF2222U);\n    x1e_sys_suspend_entry = 0;\n    uint32_t kept = 0, ctlrFound = 0;\n    (void)restoreGic (&kept, &ctlrFound);\n    gLastGicKept = kept;\n    gLastGicCtlr = ctlrFound;\n    (void)wakeRedistributor (true);\n    enableGic ();\n    if (gSpiIpi) { spiIpiConfigure (gDist, logicalId, affinity); }\n    enableCPUTimeBase (true);\n    setCPUState (kIOCPUStateRunning);\n    gSpiCpuAffinity[logicalId] = affinity & 0xff00ffffffULL;\n    __atomic_store_n (&gSpiCpuReady[logicalId], 1, __ATOMIC_RELEASE);\n    if (gSelfIpi || gSpiIpi) { signalCPU (this); }\n    x1e_pd_fb_step (7U, 0xFF00FF44U);\n    return;\n  }\n"),
("      armcpu_core_timer[logicalId & 7] = armcpu_core_timer[logicalId & 7] + 1;\n",
 "      if (logicalId < ARMCPU_SMP_SLOTS) { armcpu_core_timer[logicalId] = armcpu_core_timer[logicalId] + 1; }\n"),
("      armcpu_ipi_interrupts = armcpu_ipi_interrupts + 1;\n      armcpu_core_sgi[logicalId & 7] = armcpu_core_sgi[logicalId & 7] + 1;\n      armcpu_irq_phase=4;\n",
 "      armcpu_ipi_interrupts = armcpu_ipi_interrupts + 1;\n      if (logicalId < ARMCPU_SMP_SLOTS) { armcpu_core_sgi[logicalId] = armcpu_core_sgi[logicalId] + 1; }\n      armcpu_irq_phase=4;\n"),
("    } else if (gSpiIpi && (id & 0xffffff) >= kIpiSpiBase && (id & 0xffffff) < kIpiSpiBase + ARMCPU_SMP_SLOTS) {\n      armcpu_ipi_interrupts = armcpu_ipi_interrupts + 1;\n      armcpu_core_sgi[logicalId & 7] = armcpu_core_sgi[logicalId & 7] + 1;\n",
 "    } else if (gSpiIpi && (id & 0xffffff) >= kIpiSpiBase && (id & 0xffffff) < kIpiSpiBase + ARMCPU_SMP_SLOTS) {\n      const uint32_t spiId = static_cast<uint32_t> (id & 0xffffff);\n      if (gDist != 0) {\n        write32 (gDist, 0x280 + (spiId / 32) * 4, 1U << (spiId % 32));\n        __asm__ volatile (\"dsb sy\" ::: \"memory\");\n      }\n      armcpu_ipi_interrupts = armcpu_ipi_interrupts + 1;\n      if (logicalId < ARMCPU_SMP_SLOTS) { armcpu_core_sgi[logicalId] = armcpu_core_sgi[logicalId] + 1; }\n"),
("    if ((mpidr & 0xffff) != (affinity & 0xffff)) { armcpu_smp_fail[logicalId] = 1; for (;;) { __asm__ volatile (\"wfe\"); } }",
 "    if ((mpidr & 0xffffff) != (affinity & 0xffffff)) { armcpu_smp_fail[logicalId] = 1; for (;;) { __asm__ volatile (\"wfe\"); } }"),
]
for old, new in edits:
    if old not in s:
        print("skip (context absent):", old[:50])
        continue
    assert s.count(old) == 1, "context count != 1: " + old[:60]
    s = s.replace(old, new, 1)
open(p, "w").write(s)
print("ArmCpu: hand edits applied")
PY
echo "handpatch v2 done"
