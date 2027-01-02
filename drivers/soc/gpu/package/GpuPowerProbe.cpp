// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "BootLatencyTrace.h"
#include "MuyuGpuSuspend.h"
#include "MuyuGpuRscc.h"
#include "MuyuGpuTurnipBridge.h"
// Default-off, staged read-only observation of the Adreno power and clock state. `sheng-gpu-power=<n>`:
//   1  read GCC GPU branches, GPUCC gdscr/branches, GPU SMMU global space 0 and RBBM_STATUS, each only when the previous stage
//      showed its prerequisite on (GpuPowerBoard.h); no register is written
//   2  as 1, plus the one write Linux's gcc-sm8550 probe makes: enable gcc_gpu_cfg_ahb_clk if its enable bit is clear
//   3  as 2, plus, if GPUCC shows the CX power domain off: the gdsc.c enable sequence for gpu_cc_cx_gdsc and the gpu_cc_ahb_clk and
//      gpu_cc_hlos1_vote_gpu_smmu_clk enables, so the SMMU global space can be read; GX and the SMMU are never programmed
//   4  as 3, then, if the SMMU global space read cleanly with CX on and the vote clock running and no SMR valid: map the
//      whole adreno SMMU window and build the GMU's own context through NativeAdreno (NativeAdrenoGmuContextBringup):
//      fixed a6xx_gmu.c payload addresses, native4K TTBR0 tables, context bank 1 / ASID 1, SMR+S2CR slot 2 for the GMU
//      stream 5 (iommus of gmu@3d6a000 at the pinned tree). Bank, ASID and slot are this probe's own choice: Linux gives
//      bank 0 to the GPU and takes the first free SMR. The GMU itself is not booted, so no transaction uses the context.
//      Rows 5 and 7 then show that result instead of the clock words and SMMU IDs mode 3 already recorded (int-005).
//   5  as 4, then, only if the GMU context reached Ready, read-only GMU cold-start prerequisites: the GMU clock tree
//      (gpb_read_gmu_clocks) in row 6; the AOP command DB (reserved-memory aop-cmd-db-region@81c60000, also reserved in
//      the sheng UEFI memory map, so outside the DarwinBoot window) copied with aligned reads, parsed by
//      ShengGmuCommandDbInputs and turned into the HFI vote table by ShengGmuBuildStartup (ACD and IFPC off), plus the
//      GMU reset/retention/RSC/HFI words when gpu_cc_cx_gmu_clk already runs, in row 7. Nothing is written. The version
//      passed to the parser is the word just read, so a pass shows the layout, not a qualified version.
//   6  as 5, then, between the clock snapshot and the GMU state read, the GMU clock bring-up of gpb_gmu_clocks_on (GPLL0
//      GPU votes, gpucc PLL0/PLL1 configuration, PLL1 enable, hub 200 MHz / gmu 220 MHz, the GMU branches). Row 5 shows its
//      result, row 6 the clock tree after it. The GMU itself stays in reset; no GMU or GPU register is written.
//   7  as 6, then, only if the clocks came up (s7 f0), the command DB gave a startup table (p0 s0) and the GMU reads
//      in reset and idle (1/0/0/0): the GMU cold start. a6xx_gmu_resume's interrupt clear/mask, a write-combine CPU view
//      of the five context payloads (the GMU maps them Normal non-cacheable), then ShengGmuColdStart with the embedded
//      gmu_gen70200.bin (hash-checked in full before any write) and the command-DB startup table: RSC/PDC setup,
//      firmware load and readback, CM3 release, FW and HFI ready, then the HFI startup messages with their ACKs. Row 6
//      shows the HFI protocol result, row 7 the load result, row 4 the GMU state before and after.
//   8  as 7, then, only after a complete cold start, the first GPU steps of a6xx_gmu_resume / hw_init: GMU2HOST interrupt
//      clear and mask, the HFI GX_BW_PERF_VOTE (a6xx_hfi_set_freq; perf index 1 = 220 MHz and bandwidth index 1, the
//      lowest real levels of the command-DB tables, where Linux starts at the top one) and the OOB GPU_SET request
//      (set bit 30, ack bit 31) that makes the GMU power GX. Row 5 shows the GX state before/after, and RBBM_STATUS /
//      GBIF_HALT only when GX reports on. Nothing in the GPU register space is written.
//   9  as 8, then, only when GX reports on, the rest of a6xx hw_init up to a7xx_cp_init, in Linux order: the GPU's own
//      native-4K SMMU context (bank 0, SIDs 0/1 on SMR 0/1, as arm-smmu-qcom gives the GPU bank 0) with the SQE, ring,
//      memptrs, power-up list and scratch buffers; the SQE copy (a740_sqe.fw minus its first dword); GBIF halt release,
//      SECVID TSB, hwcg (a740_hwcg), QoS, UCHE, AHB, hang detect, CP protect (a730_protect), APRIV, interrupt mask; SQE
//      base, ring, rptr shadows, SQE start; the power-up list; CP_THREAD_CONTROL + CP_ME_INIT with a timestamp fence;
//      then one CP_MEM_WRITE to the scratch page with a second fence. UBWC and the zap shader / secure-mode exit are
//      not done yet (sheng uses a zap shader, so RBBM_SECVID_TRUST_CNTL is never written). Row 6 shows the GPU
//      context, row 7 the CP result. From mode 8 on, row 4 becomes a heartbeat every two seconds once the run ends.
//      hw_init also programs UBWC (a6xx_set_ubwc_config with the sm8550 qcom_ubwc_cfg_data). After the scratch write:
//      the zap shader (zap_shader_load_mdt / qcom_mdt_load: PAS 13 init_image with the ELF header + hash segment,
//      mem_setup over gpu_micro_code_mem 0x9b09a000, segment copy, auth_and_reset, all as SIP SMC calls) and, only if TZ
//      accepted it, CP_SET_SECURE_MODE 0 with a fence (row 2); then the GPU interrupt line SPI 300 in the GIC
//      distributor before and after RBBM_INT_CLEAR_CMD, and the CP always-on counter rate (row 3).
// The result is drawn in diagnostic extension rows 4-7 (the GPU slots) so one photo carries the whole chain. It runs in a thread
// about ten seconds after the desktop is up so the page already exists if a read faults. Nothing here is validated on the device
// until a boot has shown it.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSSharedPtr.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
#include <string.h>
#define SM8750_SCM_LOCK_KERNEL
#include <Sm8750ScmLock.h>
extern "C" {
#include "GpuPowerBoard.h"
void muyu_gpu_turnip_lose(void);
}

#include "NativeAdrenoGmuContext.h"
#include "NativeAdrenoGpuContext.h"
#include "ShengGpuSmmuSource.h"
extern "C" void NativeAdrenoGpuContextSetChip(uint32_t);
#include "NativeAdrenoRing.h"
#include "NativeAdrenoMemory.h"
#include "NativeAdrenoVm.h"
#include "NativeAdrenoUserClient.h"
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include "NativeAdrenoCpInit.h"
#include "MuyuGpuDcvsPolicy.h"
#include "MuyuGpuGxClock.h"
#include "../MuyuGpuFrameTrace.h"
#include "MuyuGpuIfpc.h"
#include "MuyuGpuLlcc.h"
#include "NativeAdrenoPwrup.h"
#include "NativeAdrenoA740HwInit.h"
#include "NativeGpuPerfCounters.h"
extern "C" bool native_adreno_preempt_stats(uint32_t *) __attribute__((weak_import));
extern "C" bool native_adreno_fences(uint32_t *submitted, uint32_t *retired) __attribute__((weak_import));
#include "AdrenoPM4.h"
// Weak: an image that does not link NativeAdreno reports "nolink" instead of failing to link.
extern "C" IOReturn NativeAdrenoGmuContextBringup(volatile uint8_t *smmu, size_t bytes, unsigned bank, unsigned asid,
    unsigned slot, unsigned sid, void (*progress)(uint32_t), NativeAdrenoGmuContextReport *report) __attribute__((weak));
#include "ShengGmuCommandDb.h"
#include "ShengGmu.h"
#include <libkern/crypto/sha2.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
extern "C" ShengGmuStatus ShengGmuColdStart(ShengGmuDevice *, const ShengGmuConfig *, const AdrenoHfiStartupConfig *,
    const ShengGmuStartupLimits *, ShengGmuStartupResult *) __attribute__((weak));
extern "C" ShengGmuStatus ShengGmuBindMmio(ShengGmuMmio *, ShengGmuIo *) __attribute__((weak));
extern "C" IOReturn NativeAdrenoGmuContextPayloads(NativeAdrenoGmuPayload out[5]) __attribute__((weak));
extern "C" IOReturn NativeAdrenoGmuContextReprogramAfterCollapse(NativeAdrenoSmmuCollapseDiag *diag) __attribute__((weak));
extern "C" IOReturn NativeAdrenoGpuContextBringup(volatile uint8_t *, size_t, unsigned, unsigned, unsigned, unsigned, unsigned,
    unsigned, void (*)(uint32_t), NativeAdrenoGmuContextReport *) __attribute__((weak));
extern "C" IOReturn NativeAdrenoGpuContextBuffers(NativeAdrenoGpuBuffer out[GpuBufferCount]) __attribute__((weak));
extern "C" NativeAdrenoVm *NativeAdrenoGpuContextVm() __attribute__((weak));
extern "C" unsigned NativeAdrenoGpuContextInputBits() __attribute__((weak));
extern "C" volatile uint32_t native_adreno_diag;   // NativeAdrenoSubmit.cpp
extern "C" IOReturn native_adreno_publish(NativeAdrenoVm *, NativeAdrenoSubmit *, NativeAdrenoRing *, const NativeAdrenoRingClock *,
    const NativeAdrenoTimer *, const NativeAdrenoAbiDeviceInfo *, uint32_t, uint32_t) __attribute__((weak));
extern "C" uint32_t native_adreno_publish_stats(uint32_t *) __attribute__((weak));
extern "C" void native_adreno_set_restart(NativeAdrenoRestart, void *) __attribute__((weak));
extern "C" void native_adreno_set_irq_wait(const volatile uint32_t *, int (*)(uint32_t)) __attribute__((weak));
#if !defined(TARGET_OS_OSX) || !TARGET_OS_OSX
// The staged AGXAccelerator (drivers/Adreno740/NativeAdrenoAccelerator.cpp): its static initializer runs only after the
// original IOGPUFamily kext has loaded, because the parent metaclass does not exist before that.
extern "C" void native_adreno_accelerator_static_init(void) __asm__("__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp") __attribute__((weak));
extern "C" IOService *native_adreno_accelerator_allocate(void) __attribute__((weak));
extern "C" unsigned native_adreno_accelerator_instance_size(void) __attribute__((weak));
extern "C" kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" volatile int native_gpu_addon_stage, native_gpu_addon_status, native_gpu_addon2_stage, native_gpu_addon2_status;
struct NativeAdrenoMetalDiagView {
    uint32_t opens, busy, bad, closes, reports, property_reads, foreign_opens, foreign_type, name_reads, calls, last_selector, last_status, ext_entries, ext_selector, ext_status, ext_in, ext_out, tunnel_calls, probes, sel_bits[8], mb_maps, mb_calls, marks_total, marks[16], chk_macf, chk_res, chk_type, type_pass_lo, type_pass_hi, attach_status, inflight, inflight_since_calls, forced_unmaps;
    char opener[3][17];
    char reader[3][17];
    char name_reader[17];
    char starter[3][17];
    char report[64];
    char report2[64];
};
extern "C" NativeAdrenoMetalDiagView native_adreno_metal_diag;
struct NativeAdrenoOpenRecordView {char name[20]; uint32_t type, macf, res, attach, foreign;};
extern "C" NativeAdrenoOpenRecordView native_adreno_open_log[8];
extern "C" volatile uint32_t native_adreno_trace_stage;
extern "C" volatile uint32_t native_adreno_open_log_count;
extern "C" int proc_iterate(unsigned flags, int (*callout)(void *, void *), void *arg, int (*filter)(void *, void *), void *filterarg);
extern "C" const char *proc_name_address(void *p);
#endif
extern "C" volatile uint64_t armcpu_ipi_interrupts;
extern "C" volatile uint64_t armcpu_ipi_sent;
extern "C" volatile uint64_t armcpu_ipi_selftest_sent __attribute__((weak));
extern "C" void armcpu_ipi_selftest(uint64_t aff);
extern "C" void armcpu_gic_diag(uint64_t aff, uint32_t *out) __attribute__((weak));
extern "C" volatile uint32_t armcpu_gic_diag_stage __attribute__((weak));
extern "C" void armcpu_sgi_selfprobe(uint64_t *out);
extern "C" volatile uint32_t armcpu_core_timer[8], armcpu_core_sgi[8], armcpu_gic_boot[8];
extern "C" IOService *native_adreno_published_service() __attribute__((weak));
extern "C" volatile uint32_t native_adreno_wc_enabled, native_adreno_owned_coherent;
extern "C" volatile uint64_t native_adreno_fence_phys;
extern "C" const uint8_t native_adreno_sqe_firmware_image[] __attribute__((weak));
extern "C" const uint64_t native_adreno_sqe_firmware_image_size __attribute__((weak));
extern "C" const uint8_t native_adreno_zap_image[] __attribute__((weak));
extern "C" const uint64_t native_adreno_zap_image_size __attribute__((weak));
extern "C" const uint8_t native_adreno_firmware_image[] __attribute__((weak));
extern "C" const uint64_t native_adreno_firmware_image_size __attribute__((weak));
extern "C" ShengGmuDbStatus ShengGmuCommandDbInputs(const uint8_t *, size_t, uint32_t, ShengGmuVoteInputs *) __attribute__((weak));
extern "C" AdrenoHfiStartupStatus ShengGmuBuildStartup(const ShengGmuVoteInputs *, AdrenoHfiStartupConfig *) __attribute__((weak));
extern "C" unsigned ShengGmuPerfVote(unsigned, unsigned *) __attribute__((weak));
extern "C" unsigned ShengGmuResolveAcdMode(unsigned) __attribute__((weak));
extern "C" uint32_t ShengGmuAcdWordForLevel(unsigned, unsigned) __attribute__((weak));
extern "C" uint32_t ShengGmuOppMhz(unsigned) __attribute__((weak));

extern "C" {
extern char boot_progress_ext[8][48];
extern char boot_progress_ext_wide[2][112];
struct gpb_result native_gpu_power_result;
struct NativeAdrenoGmuContextReport native_gpu_gmu_context;
volatile uint32_t native_gpu_power_stage;
}

namespace {
unsigned mode() {
    static unsigned cached = ~0u;
    if (cached == ~0u) {unsigned m = 9; PE_parse_boot_argn("sheng-gpu-power", &m, sizeof m); cached = m > 9 ? 9 : m;}
    return cached;
}
void delayUs(void *, unsigned us) {IODelay(us);}
constexpr uint64_t kPhys[5] = {GPB_GCC_GPU_PAGE, GPB_GCC_VOTE_PAGE, GPB_GPUCC_BASE, GPB_SMMU_BASE, GPB_GPU_BASE};
constexpr uint64_t kLen[5] = {0x1000, 0x1000, GPB_GPUCC_SIZE, GPB_SMMU_GR0_SIZE, GPB_GPU_WINDOW};
OSSharedPtr<IOMemoryMap> gMaps[5];
uintptr_t gVa[5];

int rd(void *, unsigned w, uint32_t off, uint32_t *out) {
    if (w > 4 || !gVa[w] || off >= kLen[w] || (off & 3)) return -1;
    *out = *reinterpret_cast<volatile uint32_t *>(gVa[w] + off);
    return 0;
}
bool clockWrite(unsigned w, uint32_t off) {
    // Mode 6 only: the registers gpb_gmu_clocks_on names (GCC GPU votes/branches, gpucc PLL0/PLL1, the two RCGs, branches).
    if (w == GPB_WIN_GCC_VOTE) return off == GPB_GCC_PLL_VOTE;
    if (w == GPB_WIN_GCC_GPU) return off == GPB_GCC_DDRSS_GPU_AXI || off == GPB_GCC_GPU_MEMNOC_GFX || off == GPB_GCC_GPU_SNOC_DVM_GFX;
    if (w != GPB_WIN_GPUCC) return false;
    return off < GPB_CC_PLL1 + 0x40 || off == GPB_CC_GMU_RCGR || off == GPB_CC_GMU_RCGR + 4 || off == GPB_CC_HUB_RCGR ||
           off == GPB_CC_HUB_RCGR + 4 || off == GPB_CC_CX_GMU_CLK ||
           off == GPB_CC_CXO_CLK || off == GPB_CC_HUB_CX_INT_CLK;
}
int wr(void *, unsigned w, uint32_t off, uint32_t value) {
    // Writes: the GCC cfg AHB enable (mode 2), the GPUCC CX gdsc / clock enables (mode 3), the GMU clocks (mode 6).
    const bool gcc = w == GPB_WIN_GCC_GPU && off == GPB_GCC_GPU_CFG_AHB;
    const bool cc = w == GPB_WIN_GPUCC && (off == GPB_CC_CX_GDSCR || off == GPB_CC_AHB_CLK || off == GPB_CC_SMMU_VOTE_CLK);
    if (w > 4 || !gVa[w] || off >= kLen[w] || (off & 3)) return -1;
    if (!((gcc && mode() >= 2) || (cc && mode() >= 3) || (mode() >= 6 && clockWrite(w, off)))) return -1;
    *reinterpret_cast<volatile uint32_t *>(gVa[w] + off) = value;
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}
void setRow(unsigned slot, const char *text) {
    unsigned i = 0;
    for (; i < 47 && text[i]; ++i) boot_progress_ext[slot][i] = text[i];
    for (; i < 47; ++i) boot_progress_ext[slot][i] = ' ';
    boot_progress_ext[slot][47] = 0;
}
void publish(const gpb_result &r) {
    char row[64];
    snprintf(row, sizeof row, "GPU m%u gcc=%s cc=%s sm=%s gp=%s io=%d pw%u%u", r.mode, gpb_state_text(r.gcc), gpb_state_text(r.cc),
             gpb_state_text(r.smmu), gpb_state_text(r.gpu), r.io_error, r.powered_cx, r.powered_clocks);
    setRow(4, row);
    snprintf(row, sizeof row, "ahb=%08x>%08x mem=%08x dvm=%08x", r.cfg_ahb, r.cfg_ahb_after, r.memnoc, r.dvm);
    setRow(5, row);
    snprintf(row, sizeof row, "cx=%08x>%08x gx=%08x sv=%08x", r.cx_before, r.cx_gdscr, r.gx_gdscr, r.cc_smmu);
    setRow(6, row);
    snprintf(row, sizeof row, "SM %08x %08x %08x v%u R%08x", r.scr0, r.id0, r.id1, r.smr_valid, r.rbbm_status);
    setRow(7, row);
}
constexpr unsigned kGmuBank = 1, kGmuAsid = 1, kGmuSlot = 2, kGmuSid = 5;
constexpr uint64_t kSmmuWindow = 0x40000;   // adreno_smmu reg size at the pinned tree; ID1 says 32 x 4 KiB pages x 2
OSSharedPtr<IOMemoryMap> gSmmuMap;
void gmuProgress(uint32_t step) {
    // Before each step, so a hang or abort leaves the step on screen.
    char row[64];
    snprintf(row, sizeof row, "GMUCTX step %u running", step);
    setRow(5, row);
    native_gpu_power_stage = 0x40 + step;
}
void gmuContext(const gpb_result &r) {
    char row[64];
    const bool ready = r.smmu == GPB_DONE && !r.io_error && gpb_gdsc_on(r.cx_gdscr) && !r.smr_valid;
    if (!ready || !NativeAdrenoGmuContextBringup) {
        snprintf(row, sizeof row, "GMUCTX %s", !NativeAdrenoGmuContextBringup ? "nolink" : "skip prereq");
        setRow(5, row);
        return;
    }
    IODeviceMemory *memory = IODeviceMemory::withRange(GPB_SMMU_BASE, kSmmuWindow);
    if (memory) {
        gSmmuMap = OSSharedPtr<IOMemoryMap>(memory->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
        memory->release();
    }
    if (!gSmmuMap) {setRow(5, "GMUCTX nomap"); return;}
    NativeAdrenoGmuContextReport &g = native_gpu_gmu_context;
    const IOReturn status = NativeAdrenoGmuContextBringup(reinterpret_cast<volatile uint8_t *>(gSmmuMap->getVirtualAddress()),
        kSmmuWindow, kGmuBank, kGmuAsid, kGmuSlot, kGmuSid, gmuProgress, &g);
    // B s<step> st<IOReturn> k<kit program status>/<kit attach status> i<ID2> p<phase>w<writes>r<readback>e<enabled>
    //   r<route phase>w<writes>v<verified>; spans are always 5 on success and left out for room
    snprintf(row, sizeof row, "B s%u st%x k%u/%u i%x p%uw%ur%ue%u r%uw%uv%u", g.step, static_cast<unsigned>(status),
             g.program_status, g.route_status, g.id2, g.program_phase, g.program_writes, g.program_readback_valid,
             g.program_enabled, g.route_phase, g.route_writes, g.routes_verified);
    setRow(5, row);
    if (g.step == 3 && g.program_phase >= 3) {
        // Program refused after its readback (int-007: kit status 7 with TTBR0 stored): show which context fields
        // differ (mask, NativeAdrenoGmuContextReport) and the read-back values; TTBR0 is in GPU4 of int-007.
        const ArmSmmu4KContextImage &v = g.image;
        snprintf(row, sizeof row, "M%03x a2%x m%x/%x T1%llx", g.mismatch, v.cba2r, v.mair0, v.mair1,
                 static_cast<unsigned long long>(v.ttbr1));
        setRow(6, row);
        snprintf(row, sizeof row, "cb%08x tc%08x t2%08x s%x", v.cbar, v.tcr, v.tcr2, v.sctlr);
        setRow(7, row);
    } else {
        snprintf(row, sizeof row, "T%016llx S%08x C%08x R%08x", static_cast<unsigned long long>(g.ttbr0), g.sctlr,
                 g.s2cr, g.smr);
        setRow(7, row);
    }
    native_gpu_power_stage = status ? 0x4f : 0x47;
}

// Mode 5 (read-only). Physical blocks from the pinned DT: gmu reg 0x3d6a000 size 0x37000, rscc 0x3d50000, cx_misc
// 0x3d9e000 (gpu reg-names "cx_mem"); register dword offsets from a6xx_gmu.xml / a6xx.xml. The gmu block starts at dword
// 0x1a800 of the GPU register space (SHENG_GMU_CORE_GPU_DELTA 0x68000 bytes), so CM3_SYSRESET 0x1f800 is byte 0x14000.
constexpr uint64_t kCmdDbBase = 0x81c60000, kCmdDbBytes = 0x20000;
constexpr uint64_t kGmuPhys[3] = {0x03d68000, 0x03d50000, 0x03d9e000};
constexpr uint64_t kGmuLen[3] = {0x37000, 0x10000, 0x1000};
constexpr uint32_t kGmuSysReset = 0x1f800 * 4 - 0x68000, kGmuHfiStatus = 0x1f980 * 4 - 0x68000;
constexpr uint32_t kRsccSeqBusy = 0x101 * 4, kCxMiscTcmRet = 0x39 * 4;
// The command DB snapshot. gVoteInputs keeps pointers into it, so it lives for the rest of the boot; it is allocated at its first
// use rather than being a static array, which would sit in the kernel's __DATA.
uint8_t *gCmdDb;
ShengGmuVoteInputs gVoteInputs;
volatile uint32_t gGpuAcdMode = SHENG_GMU_ACD_STOCK;
AdrenoHfiStartupConfig gStartup;
OSSharedPtr<IOMemoryMap> gCmdDbMap, gGmuMaps[3];

extern "C" {
struct gpb_gmu_clocks native_gpu_gmu_clocks;
struct gpb_gmu_clock_on native_gpu_gmu_clock_on;
uint32_t native_gpu_gmu_state[4];   // SYSRESET, TCM_RET_CNTL, RSCC SEQ_BUSY_DRV0, HFI_CTRL_STATUS
}

volatile uint32_t *mapWords(uint64_t phys, uint64_t len, OSSharedPtr<IOMemoryMap> &keep) {
    IODeviceMemory *memory = IODeviceMemory::withRange(phys, len);
    if (!memory) return nullptr;
    keep = OSSharedPtr<IOMemoryMap>(memory->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly), OSNoRetain);
    memory->release();
    return keep ? reinterpret_cast<volatile uint32_t *>(keep->getVirtualAddress()) : nullptr;
}
// Mode 7. Windows in ShengGmu order (core, rscc, pdc, gpu, cx_misc): the pinned DT gmu reg-names gmu/rscc/gmu_pdc, gpu
// reg 0x3d00000 size 0x40000 and its cx_mem 0x3d9e000; ShengGmuBindMmio refuses any other address or size.
constexpr uint64_t kColdPhys[5] = {0x03d68000, 0x03d50000, 0x0b280000, 0x03d00000, 0x03d9e000};
constexpr uint64_t kColdLen[5] = {0x37000, 0x10000, 0x10000, 0x40000, 0x1000};
constexpr uint32_t kAoIrqClr = 0x23b04 * 4 - 0x68000, kAoIrqMask = 0x23b06 * 4 - 0x68000;   // a6xx_gmu.xml
constexpr uint32_t kAoFatal = (1u << 0) | (1u << 3) | (1u << 5);   // A6XX_GMU_IRQ_MASK: WDOG_BITE, FENCE_ERR, AHB_BUS_ERROR
OSSharedPtr<IOMemoryMap> gColdMaps[5], gPayloadMaps[5];
ShengGmuMmio gColdMmio;
ShengGmuDevice gColdDevice;
ShengGmuConfig gColdConfig;
ShengGmuStartupResult gColdResult;
extern "C" {
ShengGmuStartupResult *native_gpu_gmu_cold = &gColdResult;
}
int coldSha256(void *, const void *data, size_t bytes, uint8_t digest[32]) {
    if (!data || !bytes || !digest) return 1;
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, data, bytes);
    SHA256_Final(digest, &ctx);
    return 0;
}
int coldNow(void *, uint64_t *us) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    *us = ns / 1000;
    return 0;
}
int coldWait(void *, unsigned us) {IODelay(us); return 0;}
void readGmuState(uint32_t out[4]) {
    // The same four words gmuPrerequisites reads, through the cold-start windows.
    volatile uint8_t *core = gColdMmio.windows[0].cpu, *rscc = gColdMmio.windows[1].cpu, *misc = gColdMmio.windows[4].cpu;
    out[0] = *reinterpret_cast<volatile uint32_t *>(core + kGmuSysReset);
    out[1] = *reinterpret_cast<volatile uint32_t *>(misc + kCxMiscTcmRet);
    out[2] = *reinterpret_cast<volatile uint32_t *>(rscc + kRsccSeqBusy);
    out[3] = *reinterpret_cast<volatile uint32_t *>(core + kGmuHfiStatus);
}
// Mode 8. GMU dword offsets from a6xx_gmu.xml; GPU dword offsets from a6xx.xml (A6XX-A7XX variants).
constexpr uint32_t kGmuReg(uint32_t dword) {return dword * 4 - 0x68000;}
constexpr uint32_t kG2hClr = kGmuReg(0x1f991), kG2hInfo = kGmuReg(0x1f992), kG2hMask = kGmuReg(0x1f993);
constexpr uint32_t kH2gSet = kGmuReg(0x1f994), kGxStatus = kGmuReg(0x1f8d0);   // GMU_SPTPRAC_PWR_CLK_STATUS (A7XX)
constexpr uint32_t kRbbmStatus = 0x0210 * 4, kGbifHalt = 0x3c45 * 4;
extern "C" {
uint32_t native_gpu_perf_vote[2];   // OPP and bandwidth index of the initial HFI vote
uint32_t native_gpu_gx[8];   // vote status, fw error, oob ack polls, gx before, gx after, gx gdscr, RBBM_STATUS, GBIF_HALT
}
static uint32_t gHfiWaitIter = 0u;
int hfiWait(void *) {
    const uint32_t step = gHfiWaitIter++;
    if (step < 10u) IODelay(5);
    else if (step < 30u) IODelay(20);
    else IOSleep(1);
    return 0;
}
// Strict leaf lock serializing ALL AdrenoHfiExchange calls on gColdDevice.hfi.
// Lock order: gPmLock -> gIfpcOobLock / gDcvsLock / g.lock -> gHfiLock.
constexpr unsigned kGpuHfiBootBudget = 130u; // ~100 ms (cold boot / recovery / slumber)
constexpr unsigned kGpuHfiDvfsBudget = kGpuHfiBootBudget; // ~100 ms (async HFI worker never stalls svc/submit; avoids false HFI poison)
IOLock *gHfiLock = nullptr;
AdrenoHfiStatus lockedHfiExchange(unsigned id, const uint32_t *input, size_t words,
                                  unsigned budget, uint32_t *output, size_t capacity,
                                  size_t *count, uint32_t *error) {
    if (gHfiLock) IOLockLock(gHfiLock);
    gHfiWaitIter = 0u;
    // Stepped wait: 10x5us + 20x20us + up to 100x1ms (~100 ms max cap, no 100 us floor).
    const unsigned steppedBudget = budget > kGpuHfiBootBudget ? kGpuHfiBootBudget : budget;
    const AdrenoHfiStatus st = AdrenoHfiExchange(&gColdDevice.hfi, id, input, words,
                                                 steppedBudget, hfiWait, output, capacity, count, error);
    if (gHfiLock) IOLockUnlock(gHfiLock);
    return st;
}
// Mode 9. GPU register access through the cold-start GPU window (dword offsets), and the GMU core window.
uint32_t gpuRd(uint32_t reg) {
    uint32_t v = 0xdeadbeef;
    gColdDevice.io.read32(gColdDevice.io.cookie, ShengGmuGpu, size_t(reg) * 4, &v);
    return v;
}
void gpuWr(uint32_t reg, uint32_t value) {
    gColdDevice.io.write32(gColdDevice.io.cookie, ShengGmuGpu, size_t(reg) * 4, value);
}
void gpuWr64(uint32_t reg, uint64_t value) {gpuWr(reg, uint32_t(value)); gpuWr(reg + 1, uint32_t(value >> 32));}
void gmuWr(uint32_t dword, uint32_t value) {gColdDevice.io.write32(gColdDevice.io.cookie, ShengGmuCore, kGmuReg(dword), value);}
bool gxOn() {
    uint32_t v = 3;
    gColdDevice.io.read32(gColdDevice.io.cookie, ShengGmuCore, kGxStatus, &v);
    return !(v & 3);
}
bool gIfpcWanted = false;
bool gIfpcInterframe = false;   // opt-in muyu-gpu-ifpc-interframe=1 (default 0)
volatile uint32_t gIfpcActive = 0;
IOLock *gIfpcOobLock = nullptr;
muyu_gpu_ifpc::BoardOobState gBoardOobState{};
volatile uint32_t gIfpcDrainBlocked = 0u;
volatile uint32_t gIfpcOobTransitions = 0;
volatile bool gDcvsRunning = false;
volatile uint32_t gIfpcGxReaders = 0;
muyu_gpu_ifpc::KeepaliveRef gIfpcKeepaliveRef{};
volatile uint32_t gIrqDeferredPaused = 0;
volatile uint32_t gPmKeepOobHeld = 0;
bool gPmCxCollapsed = false;
extern "C" boolean_t ml_set_interrupts_enabled(boolean_t enable);
namespace {
struct ScopedIrqDisable {
    boolean_t prev;
    ScopedIrqDisable() : prev(ml_set_interrupts_enabled(FALSE)) {}
    ~ScopedIrqDisable() { (void)ml_set_interrupts_enabled(prev); }
};
}
int ifpcReadGmu(void *, uint32_t dword, uint32_t *out) {
    return gColdDevice.io.read32(gColdDevice.io.cookie, ShengGmuCore, kGmuReg(dword), out);
}
int ifpcWriteGmu(void *, uint32_t dword, uint32_t val) {
    return gColdDevice.io.write32(gColdDevice.io.cookie, ShengGmuCore, kGmuReg(dword), val);
}
void ifpcBarrier(void *) { __asm__ volatile("dsb sy" ::: "memory"); }
void ifpcDelayUs(void *, uint32_t us) { IODelay(us); }
const muyu_gpu_ifpc::Ops kIfpcOps = {ifpcReadGmu, ifpcWriteGmu, ifpcBarrier, ifpcDelayUs};
bool gmuSetOob(uint32_t setBit, uint32_t ackBit) {
    ShengGmuIo &io = gColdDevice.io;
    io.write32(io.cookie, ShengGmuCore, kH2gSet, 1u << setBit);
    io.barrier(io.cookie);
    bool ack = false;
    for (unsigned i = 0; i < 100; ++i) {
        uint32_t info = 0;
        if (!io.read32(io.cookie, ShengGmuCore, kG2hInfo, &info) && (info & (1u << ackBit))) {
            ack = true;
            break;
        }
        IODelay(100);
    }
    io.write32(io.cookie, ShengGmuCore, kG2hClr, 1u << ackBit);
    io.barrier(io.cookie);
    if (!ack) {
        if (setBit < 31u) {
            io.write32(io.cookie, ShengGmuCore, kH2gSet, 1u << (setBit + 1u));
            io.barrier(io.cookie);
        }
        return false;
    }
    return gxOn();
}
bool gmuSetOobGpuSet() { return gmuSetOob(30u, 31u); }
void gmuClearOobGpuSet() {
    ShengGmuIo &io = gColdDevice.io;
    io.write32(io.cookie, ShengGmuCore, kH2gSet, 1u << 31);
    io.barrier(io.cookie);
}
bool gmuSetOobPerf() { return gmuSetOob(28u, 30u); }
void gmuClearOobPerf() {
    ShengGmuIo &io = gColdDevice.io;
    io.write32(io.cookie, ShengGmuCore, kH2gSet, 1u << 29);
    io.barrier(io.cookie);
}
bool gmuSetOobGpuSetCb(void *) { return gmuSetOobGpuSet(); }
void gmuClearOobGpuSetCb(void *) { gmuClearOobGpuSet(); }
bool gmuSetOobPerfCb(void *) { return gmuSetOobPerf(); }
void gmuClearOobPerfCb(void *) { gmuClearOobPerf(); }
const muyu_gpu_ifpc::BoardOobOps kBoardOobOps = {
    gmuSetOobGpuSetCb, gmuClearOobGpuSetCb, gmuSetOobPerfCb, gmuClearOobPerfCb, ifpcDelayUs
};
static void applySm8635GbifScacheIfReady();
void ifpcHoldGx(bool force = false) {
    if (!gIfpcWanted) return;
    if (!force && !muyu_gpu_ifpc::shouldHoldOobPerf(gIfpcWanted, gIfpcInterframe)) return;
    if (gIfpcOobLock) IOLockLock(gIfpcOobLock);
    uint32_t transitions = 0u;
    const bool keepOobHeld = __atomic_load_n(&gPmKeepOobHeld, __ATOMIC_ACQUIRE) != 0u;
    const bool held = gBoardOobState.holdPerf(kBoardOobOps, nullptr, &gIfpcActive, keepOobHeld, &transitions);
    if (transitions) __atomic_add_fetch(&gIfpcOobTransitions, transitions, __ATOMIC_RELAXED);
    if (held)
        applySm8635GbifScacheIfReady();
    if (gIfpcOobLock) IOLockUnlock(gIfpcOobLock);
}
void ifpcAllowCollapse() {
    if (!gIfpcWanted) return;
    if (gIfpcOobLock) IOLockLock(gIfpcOobLock);
    uint32_t transitions = 0u;
    const bool drainBlocked = __atomic_load_n(&gIfpcDrainBlocked, __ATOMIC_ACQUIRE) != 0u;
    const bool keepOobHeld = __atomic_load_n(&gPmKeepOobHeld, __ATOMIC_ACQUIRE) != 0u;
    (void)gBoardOobState.allowCollapse(kBoardOobOps, nullptr, &gIfpcGxReaders, &gIfpcActive,
                                       drainBlocked, keepOobHeld,
                                       muyu_gpu_ifpc::kIfpcCollapseDrainUs, &transitions);
    if (transitions) __atomic_add_fetch(&gIfpcOobTransitions, transitions, __ATOMIC_RELAXED);
    if (gIfpcOobLock) IOLockUnlock(gIfpcOobLock);
}
// Adopt a real refcounted boot/cold-restart hold matching hardware OOB_GPU_SET already asserted
// by mode 8 (gpuOn) or pmColdRestart() before wiring boardOobAcquire/boardOobRelease hooks.
void boardOobAdoptBootHold() {
    if (!gIfpcWanted) return;
    if (gIfpcOobLock) IOLockLock(gIfpcOobLock);
    gBoardOobState.adoptBootHold(&gIfpcActive);
    if (gIfpcOobLock) IOLockUnlock(gIfpcOobLock);
}
// Refcounted board OOB_GPU_SET hooks (UniXNU/Adreno740 PR #44) keeping GX awake across preemption
// trigger/residency, SMMU CB0 TTBR0/TLBSYNC/fault accesses, and IFPC-collapsed GX register reads.
// Lock order: gPmLock -> g.lock -> gIfpcOobLock (strict leaf lock).
bool boardOobAcquire(void *) {
    if (!gIfpcWanted) return true;
    if (__atomic_load_n(&gPmCxCollapsed, __ATOMIC_SEQ_CST)) return false;
    if (gIfpcOobLock) IOLockLock(gIfpcOobLock);
    if (__atomic_load_n(&gPmCxCollapsed, __ATOMIC_SEQ_CST)) {
        if (gIfpcOobLock) IOLockUnlock(gIfpcOobLock);
        return false;
    }
    uint32_t transitions = 0u;
    const bool ok = gBoardOobState.acquire(kBoardOobOps, nullptr, &gIfpcActive, &transitions);
    if (transitions) __atomic_add_fetch(&gIfpcOobTransitions, transitions, __ATOMIC_RELAXED);
    if (gIfpcOobLock) IOLockUnlock(gIfpcOobLock);
    return ok;
}
void boardOobRelease(void *) {
    if (!gIfpcWanted) return;
    if (gIfpcOobLock) IOLockLock(gIfpcOobLock);
    uint32_t transitions = 0u;
    const bool keepOobHeld = __atomic_load_n(&gPmKeepOobHeld, __ATOMIC_ACQUIRE) != 0u;
    if (gBoardOobState.refCount == 1u && !gBoardOobState.perfHeld &&
        !gBoardOobState.recovering && !keepOobHeld) {
        ScopedIrqDisable irqGuard;
        (void)gBoardOobState.release(kBoardOobOps, nullptr, &gIfpcGxReaders, &gIfpcActive,
                                     keepOobHeld, muyu_gpu_ifpc::kIfpcCollapseDrainUs, &transitions);
    } else {
        (void)gBoardOobState.release(kBoardOobOps, nullptr, &gIfpcGxReaders, &gIfpcActive,
                                     keepOobHeld, muyu_gpu_ifpc::kIfpcCollapseDrainUs, &transitions);
    }
    if (transitions) __atomic_add_fetch(&gIfpcOobTransitions, transitions, __ATOMIC_RELAXED);
    if (gIfpcOobLock) IOLockUnlock(gIfpcOobLock);
}
int ringWrite(void *, uint32_t reg, uint32_t value) {
    if (__atomic_load_n(&gIfpcActive, __ATOMIC_ACQUIRE) && reg != 0x0807u && !gxOn()) return 1;
    return gColdDevice.io.write32(gColdDevice.io.cookie, ShengGmuGpu, size_t(reg) * 4, value);
}
int ringRead(void *, uint32_t reg, uint32_t *value) {
    if (__atomic_load_n(&gIfpcActive, __ATOMIC_ACQUIRE) && !gxOn()) {
        if (!gIfpcWanted || ml_at_interrupt_context() ||
            __atomic_load_n(&gPmCxCollapsed, __ATOMIC_SEQ_CST))
            return 1;
        if (!boardOobAcquire(nullptr)) return 1;
        const int rc = gColdDevice.io.read32(gColdDevice.io.cookie, ShengGmuGpu, size_t(reg) * 4, value);
        boardOobRelease(nullptr);
        return rc;
    }
    return gColdDevice.io.read32(gColdDevice.io.cookie, ShengGmuGpu, size_t(reg) * 4, value);
}
int ringBarrier(void *) {__asm__ volatile("dsb sy" ::: "memory"); return 0;}
// The GMU's window for the preemption keepalive vote: the same window gmuWr writes, addressed by the register's dword offset (the one
// a6xx_gmu.xml gives, as NativeAdrenoPreempt passes it). Dividing it by four again put the write below the window and the switch never
// started (i-run 2eae28775: 1092 triggers refused).
int gmuWrAt(void *, uint32_t dword, uint32_t value) {
    return gColdDevice.io.write32(gColdDevice.io.cookie, ShengGmuCore, size_t(kGmuReg(dword)), value);
}
int gmuRdAt(void *, uint32_t dword, uint32_t *value) {
    return gColdDevice.io.read32(gColdDevice.io.cookie, ShengGmuCore, size_t(kGmuReg(dword)), value);
}
// AHB fence bit 1 reports dropped context-switch register writes. The keepalive
// vote is already held; write GX directly and retry for at most 2 ms while GX wakes from IFPC.
int preemptWrite(void *, uint32_t reg, uint32_t value) {
    for (unsigned attempt = 0; attempt < 200; ++attempt) {
        if (gColdDevice.io.write32(gColdDevice.io.cookie, ShengGmuGpu, size_t(reg) * 4, value)) return 1;
        ringBarrier(nullptr);
        uint32_t status = 0;
        if (gColdDevice.io.read32(gColdDevice.io.cookie, ShengGmuCore, kGmuReg(0x23b13), &status)) return 1;
        if (!(status & 2)) return 0;
        (void)gColdDevice.io.write32(gColdDevice.io.cookie, ShengGmuCore, kGmuReg(0x23b14), 0x7u);
        ringBarrier(nullptr);
        IODelay(10);
    }
    return 1;
}
// GMU_AHB_FENCE_STATUS (0x23b13) / CLR (0x23b14) for NativeAdrenoRing::writeWptr(): bit 0 flags a dropped
// CP_RB_WPTR write while GX wakes. Clearing and delaying 10 us per retry gives GX up to 2 ms to wake from IFPC.
int gmuFenceStatus(void *, int clear, uint32_t *status) {
    if (clear) {
        const int rc = gColdDevice.io.write32(gColdDevice.io.cookie, ShengGmuCore, kGmuReg(0x23b14), 0x7u);
        ringBarrier(nullptr);
        IODelay(10);
        return rc;
    }
    return gColdDevice.io.read32(gColdDevice.io.cookie, ShengGmuCore, kGmuReg(0x23b13), status);
}
// The CP's preemption, as the board sees it: [0] set up (0 yes), [1] CP_SW interrupts seen, [2] the last such RBBM_INT_0_STATUS word.
extern "C" {volatile uint32_t native_gpu_preempt[8];}
extern "C" bool native_adreno_preempt_irq() __attribute__((weak));   // NativeAdrenoPublish.cpp
extern "C" void native_adreno_fence_page_refresh(void) __attribute__((weak));   // NativeAdrenoPublish.cpp
extern "C" void native_adreno_fence_page_after_recovery(bool ok) __attribute__((weak));   // NativeAdrenoPublish.cpp
extern "C" void native_adreno_gpu_interrupt(uint32_t status) __attribute__((weak));        // NativeAdrenoPublish.cpp
extern "C" void native_adreno_irq_retire_kick(void) __attribute__((weak));      // NativeAdrenoPublish.cpp
// The ring, memptrs and lists are Normal non-cacheable on both sides (GPU PTE MAIR 0, CPU write-combine): no cache
// maintenance, only ordering.
int ringPublish(void *, const volatile uint32_t *, size_t) {__asm__ volatile("dsb sy" ::: "memory"); return 0;}
int ringAcquire(void *, volatile uint32_t *, size_t) {__asm__ volatile("dsb sy" ::: "memory"); return 0;}
uint64_t ringNow(void *) {uint64_t us = 0; coldNow(nullptr, &us); return us;}
// The fence waits' pause. Once the GPU line is attached (irqAndTimer) a waiter that may block sleeps until the next GPU interrupt or
// `sheng-gpu-pause-us=<us>` (default 1000), whichever is first; before that, or where it may not block, it spins 20 us. int-143's
// waiters spun through every frame's GPU time (35 ms a commit) on CPUs that were already the bottleneck. Every fence is a
// CACHE_FLUSH_TS with its interrupt bit (unmasked in RBBM_INT_0_MASK), so the interrupt ends the sleep; i566's 100 us cap woke the
// waiters 274105 times in 318 s, a context switch each, on cores that could otherwise idle.
volatile bool gIrqAttached;
volatile uint32_t gIrqCount;
unsigned gPauseUs = 8000;
extern "C" {volatile uint64_t native_gpu_idle_sleeps, native_gpu_idle_spins, native_gpu_idle_timeouts;}
extern "C" int get_preemption_level(void);
extern "C" kern_return_t clear_wait(thread_t thread, wait_result_t result);
int waitIrqChange(uint32_t seenSeq) {
    if (gIrqAttached && ml_get_interrupts_enabled() && !ml_at_interrupt_context() && get_preemption_level() == 0) {
        if (__atomic_load_n(&gIrqCount, __ATOMIC_ACQUIRE) != seenSeq) return 0;
        if (assert_wait_timeout(event_t(&gIrqCount), THREAD_UNINT, gPauseUs, NSEC_PER_USEC) == THREAD_WAITING) {
            if (__atomic_load_n(&gIrqCount, __ATOMIC_ACQUIRE) != seenSeq) {
                clear_wait(current_thread(), THREAD_AWAKENED);
                return 0;
            }
            if (thread_block(THREAD_CONTINUE_NULL) == THREAD_TIMED_OUT) native_gpu_idle_timeouts = native_gpu_idle_timeouts + 1;
            native_gpu_idle_sleeps = native_gpu_idle_sleeps + 1;
        }
        return 0;
    }
    IODelay(20);
    native_gpu_idle_spins = native_gpu_idle_spins + 1;
    return 0;
}
int ringIdle(void *) {
    return waitIrqChange(__atomic_load_n(&gIrqCount, __ATOMIC_ACQUIRE));
}
OSSharedPtr<IOMemoryMap> gGpuMaps[GpuBufferCount];
volatile uint8_t *gGpuCpu[GpuBufferCount];
NativeAdrenoGpuBuffer gGpuBuffers[GpuBufferCount];
NativeAdrenoRing gRing;
NativeAdrenoRing gRing1;   // the second ring of the CP's preemption (sheng-gpu-preempt=1)
bool gTimelineWanted = false;
bool gPreemptWanted;
unsigned gPreemptMode = 1;   // sheng-gpu-preempt=1: only the low and disabled queues take the second ring; =2: the normal ones too
NativeAdrenoCpInit gCpInit;
extern "C" {
NativeAdrenoGmuContextReport native_gpu_context;
// stage, copy, cp init status, fence1 result, fence1 seen, mem-write status, fence2 result, scratch word
uint32_t native_gpu_cp[8];
}
void gpuCtxProgress(uint32_t step) {
    char row[64];
    snprintf(row, sizeof row, "Q step %u running", step);
    setRow(6, row);
    native_gpu_power_stage = 0x90 + step;
}
// Context bank 0 ACTLR (MMU-500: bit 0 CMTLB, bit 1 CPRE, bits 9:8 prefetch depth) and sACR. The bootloader leaves ACTLR 0x3 (CPRE on,
// depth 0). Linux clears CPRE in every bank (arm_mmu500_reset, MMU-500 errata 841119/826419: the next-page prefetcher can keep stale
// translations after a TLB invalidation), and the Linux reference session on this tablet read the Adreno bank as 0x301 (CMTLB |
// PREFETCH_DEEP, CPRE off) with Linux's own driver running. The GPU bank is set to that value before any GPU buffer is mapped, then
// uke overrides the sheng policy with its OEM DT/mainline gen7_11_0 ACTLR 0x32b;
// its TLB is invalidated (TLBIALL +0x618, TLBSYNC +0x7f0, TLBSTATUS +0x7f4). gActlr keeps the value found, gActlrSet the readback.
uint32_t gActlr = 0xdead, gActlrSet = 0xdead, gSacr = 0xdead;
void gpuSetActlr() {
    const uint32_t id1 = native_gpu_context.id1;
    if (!gSmmuMap || !id1) return;
    const size_t page = (id1 >> 31) ? 0x10000 : 0x1000, bank0 = page << (((id1 >> 28) & 7) + 1);
    if (bank0 + 0x800 > kSmmuWindow) return;
    volatile uint32_t *base = reinterpret_cast<volatile uint32_t *>(gSmmuMap->getVirtualAddress());
    gActlr = base[(bank0 + 0x4) / 4];
    gSacr = base[0x10 / 4];
    base[(bank0 + 0x4) / 4] = SHENG_GPU_SMMU_ACTLR;
    __asm__ volatile("dsb sy" ::: "memory");
    base[(bank0 + 0x618) / 4] = 0;
    base[(bank0 + 0x7f0) / 4] = 0;
    for (unsigned i = 0; i < 1000 && (base[(bank0 + 0x7f4) / 4] & 1); ++i) IODelay(1);
    gActlrSet = base[(bank0 + 0x4) / 4];
}
// Reads one 64-bit word of physical memory through a fresh uncached mapping (page tables and buffer contents as DRAM holds them).
// A throwaway uncached kernel mapping (io_map with VM_WIMG_IO). Not IOMemoryDescriptor::map: its kernel path (IOMapPages) sets the page's
// own cache attribute to the requested mode, which changed every mapping of the page, a client's view of its BO included (int-098).
extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern "C" void ml_io_unmap(vm_offset_t addr, vm_size_t size);
// macOS: io_map maps whole kernel pages (16 KiB) and returns the address of phys_addr inside them, but ml_io_unmap
// does not round (pmap_remove panics "invalid address range" on a 4 KiB range): unmap the whole pages it mapped.
static void ioUnmap(vm_offset_t va, vm_size_t size) {
    const vm_offset_t base = va & ~vm_offset_t(page_size - 1);
    ml_io_unmap(base, (va - base + size + page_size - 1) & ~vm_size_t(page_size - 1));
}
bool physRead64(uint64_t pa, uint64_t *out) {
    const vm_offset_t va = ml_io_map_unmappable(vm_offset_t(pa & ~uint64_t(0xfff)), 0x1000, 0x7 /* VM_WIMG_IO */);
    if (!va) return false;
    *out = *reinterpret_cast<volatile uint64_t *>(va + (pa & 0xff8));
    ioUnmap(va, 0x1000);
    return true;
}
// NativeAdrenoVm::sampleWord's cached reader: one aligned word through the kernel's cacheable physical aperture, so a line a client's
// cacheable view left dirty is seen whatever the cache mode of the BO's own mappings.
extern "C" vm_offset_t phystokv(uint64_t pa);
extern "C" boolean_t pmap_valid_address(uint64_t physical);
int cachedRead32(uint64_t pa, uint32_t *value) {
    if ((pa & 3) || !pmap_valid_address(pa)) return 1;
    const vm_offset_t va = phystokv(pa);
    if (!va) return 1;
    *value = *reinterpret_cast<volatile uint32_t *>(va);
    // Drop the line this read brought in: a stale clean copy would later differ from DRAM and look like a dirty one.
    __asm__ volatile("dsb sy\n\tdc civac, %0\n\tdsb sy" :: "r"(va) : "memory");
    return 0;
}
// NativeAdrenoVm::auditRange's line comparer (int-100): whole lines of one page as the cacheable aperture and DRAM (a fresh uncached
// mapping) read them. A differing line is cleaned and invalidated, then DRAM is read again: holding the cached copy now, the line was
// dirty; unchanged, it was a stale clean copy (now dropped). int-099's single-word check wrote its line back before reading DRAM.
// The time spent and the attribute XNU keeps for the first page that held a dirty line go to the banner (GPUW).
extern "C" unsigned int pmap_cache_attributes(unsigned int pn);
extern "C" {volatile uint64_t native_adreno_audit_ticks; volatile uint32_t native_adreno_audit_attr;}
int lineAudit(uint64_t pa, size_t bytes, uint32_t *dirty, uint32_t *stale) {
    if (!bytes || ((pa | bytes) & 63) || (pa & 0xfff) + bytes > 0x1000 || !pmap_valid_address(pa)) return 1;
    const uint64_t began = mach_absolute_time();
    const vm_offset_t page = ml_io_map_unmappable(vm_offset_t(pa & ~uint64_t(0xfff)), 0x1000, 0x7 /* VM_WIMG_IO */);
    const vm_offset_t cached = phystokv(pa);
    if (!page || !cached) {if (page) ioUnmap(page, 0x1000); return 1;}
    const vm_offset_t dram = page + vm_offset_t(pa & 0xfff);
    for (size_t at = 0; at < bytes; at += 64) {
        const volatile uint64_t *c = reinterpret_cast<const volatile uint64_t *>(cached + at);
        const volatile uint64_t *d = reinterpret_cast<const volatile uint64_t *>(dram + at);
        uint64_t copy[8];
        bool differs = false;
        for (unsigned i = 0; i < 8; ++i) {copy[i] = c[i]; if (copy[i] != d[i]) differs = true;}
        if (!differs) continue;
        __asm__ volatile("dsb sy\n\tdc civac, %0\n\tdsb sy" :: "r"(cached + at) : "memory");
        bool written = true;
        for (unsigned i = 0; i < 8; ++i) if (d[i] != copy[i]) written = false;
        if (written) {
            if (!*dirty && !native_adreno_audit_attr) native_adreno_audit_attr = 0x100 | (pmap_cache_attributes(unsigned(pa / NativeAdrenoCpuPageBytes())) & 0xff);
            ++*dirty;
        } else {
            ++*stale;
        }
    }
    ioUnmap(page, 0x1000);
    native_adreno_audit_ticks += mach_absolute_time() - began;
    return 0;
}
// NativeAdrenoVm::sampleWord's DRAM reader (int-070): one aligned word through a fresh uncached mapping.
int dramRead32(uint64_t pa, uint32_t *value) {
    uint64_t w = 0;
    if (!physRead64(pa & ~uint64_t(7), &w)) return 1;
    *value = uint32_t(w >> ((pa & 4) * 8));
    return 0;
}
// Software walk of the GPU context's TTBR0 table (bank 0 TTBR0 +0x20, TCR +0x30: T0SZ bits 5:0, 4 KiB granule) for one GPU address.
// The SMMU here has no address translation operations (IDR0.ATOSNS), so this shows what the table says, not what the TLB holds.
// Returns the leaf descriptor (0 when absent) and the physical address it maps the address to.
[[maybe_unused]] uint64_t gpuWalk(uint64_t va, uint64_t *pa) {
    *pa = 0;
    const uint32_t id1 = native_gpu_context.id1;
    if (!gSmmuMap || !id1) return 0;
    const size_t page = (id1 >> 31) ? 0x10000 : 0x1000, bank0 = page << (((id1 >> 28) & 7) + 1);
    const volatile uint32_t *base = reinterpret_cast<const volatile uint32_t *>(gSmmuMap->getVirtualAddress());
    const uint64_t ttbr = (uint64_t(base[(bank0 + 0x24) / 4]) << 32) | base[(bank0 + 0x20) / 4];
    const unsigned bits = 64 - (base[(bank0 + 0x30) / 4] & 0x3f);
    if (bits < 25 || bits > 48) return 0;
    int level = 4 - int((bits - 12 + 8) / 9);
    uint64_t table = ttbr & 0x0000fffffffff000ull, desc = 0;
    for (; level <= 3; ++level) {
        const unsigned shift = 12 + 9 * unsigned(3 - level);
        if (!physRead64(table + ((va >> shift) & 0x1ff) * 8, &desc) || !(desc & 1)) return 0;
        if (level == 3 || !(desc & 2)) {*pa = (desc & 0x0000fffffffff000ull & ~((uint64_t(1) << shift) - 1)) | (va & ((uint64_t(1) << shift) - 1)); return desc;}
        table = desc & 0x0000fffffffff000ull;
    }
    return 0;
}
uint32_t gpuFsr() {
    // Context bank 0 FSR (ARM SMMUv2: banks follow 2^(NUMPAGENDXB+1) global pages; FSR at +0x58).
    const uint32_t id1 = native_gpu_context.id1;
    if (!gSmmuMap || !id1) return 0xdead;
    const size_t page = (id1 >> 31) ? 0x10000 : 0x1000, bank0 = page << (((id1 >> 28) & 7) + 1);
    if (bank0 + 0x60 > kSmmuWindow) return 0xdead;
    return *reinterpret_cast<volatile uint32_t *>(gSmmuMap->getVirtualAddress() + bank0 + 0x58);
}
void cpRow(const char *what) {
    // C<stage><what> R<RBBM_STATUS> I<INT_0_STATUS> F<CP_HW_FAULT> r<RPTR>/<WPTR> m<shadow rptr>/<fence> s<CB0 FSR>
    char row[64];
    const volatile uint32_t *mem = reinterpret_cast<const volatile uint32_t *>(gGpuCpu[2]);
    snprintf(row, sizeof row, "C%u%s R%x I%x F%x r%x/%x m%x/%x s%x", native_gpu_cp[0], what, gpuRd(A740_RBBM_STATUS),
             gpuRd(A740_RBBM_INT_0_STATUS), gpuRd(A740_CP_HW_FAULT), gpuRd(A740_CP_RB_RPTR), gpuRd(A740_CP_RB_WPTR),
             mem ? mem[0] : 0, mem ? mem[1] : 0, gpuFsr());
    setRow(7, row);
}
// Kernel-wide secure-call lock + WFI latency hold shared with ADSP, Video, and SEP via sm8750_scm_owner.
SM8750_SCM_KERNEL_LOCK(gGpuScmLock, Sm8750ScmTagA830, "MuyuGpu");
struct GpuScmLockGuard {
    GpuScmLockGuard() { sm8750_scm_kernel_take(&gGpuScmLock); }
    ~GpuScmLockGuard() { sm8750_scm_kernel_give(&gGpuScmLock); }
};
// SIP SMC (qcom_scm-smc.c): x0 function, x1 arginfo, x2.. arguments. QCOM_SCM_INTERRUPTED (1) resumes with x0 = 1 and
// the returned x6 (ARM_SMCCC_QUIRK_QCOM_A6); QCOM_SCM_V2_EBUSY (-12) retries after 30 ms, at most 20 times. WAITQ_SLEEP
// (2) needs the SCM wait-queue interrupt, which is not wired here, so it is returned to the caller as is.
struct ScmRes {int64_t a0; uint64_t a1; uint32_t ms, resumes;};
ScmRes scmCall(uint64_t fn, uint64_t arginfo, uint64_t p0, uint64_t p1, uint64_t p2, uint64_t p3 = 0) {
    GpuScmLockGuard scmGuard;
    uint64_t first = fn, a6 = 0;
    const uint64_t start = ringNow(nullptr);
    auto done = [&](int64_t a0, uint64_t a1, unsigned resumes) {
        return ScmRes{a0, a1, uint32_t((ringNow(nullptr) - start) / 1000), resumes};
    };
    for (unsigned resume = 0, busy = 0; resume < 10000;) {
        register uint64_t x0 asm("x0") = first, x1 asm("x1") = arginfo, x2 asm("x2") = p0, x3 asm("x3") = p1;
        register uint64_t x4 asm("x4") = p2, x5 asm("x5") = p3, x6 asm("x6") = a6, x7 asm("x7") = 0;
        asm volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                     :: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
        if (x0 == 1) {first = 1; a6 = x6; ++resume; continue;}
        if (int64_t(x0) == -12 && busy++ < 20) {first = fn; a6 = 0; IOSleep(30); continue;}
        return done(int64_t(x0), x1, resume);
    }
    return done(-1000, 0, 10000);
}
// ARM_SMCCC_CALL_VAL(STD, SMC_64, OWNER_SIP, svc << 8 | cmd).
constexpr uint64_t kScmPil(uint32_t cmd) {return 0x42000000u | (0x02u << 8) | cmd;}
constexpr uint32_t kGpuPasId = 13;                                     // a6xx_gpu.h GPU_PAS_ID
constexpr uint64_t kZapPhys = 0x9899a000, kZapBytes = 0x2000;          // sm8550.dtsi gpu_micro_code_mem
NativeAdrenoMemory gZapMetadata;
extern "C" {
// stage, init a0/result, mem_setup a0/result, auth a0/result, secure-mode fence result
int32_t native_gpu_zap[8];
// per SMC (init, mem_setup, auth): milliseconds and INTERRUPTED resumes; free pages before the zap and 2 s after its last step
uint32_t native_gpu_zap_cost[6], native_gpu_zap_free[2];
extern unsigned int vm_page_free_count;
}
uint32_t rd32le(const uint8_t *p) {return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;}
uint16_t rd16le(const uint8_t *p) {return uint16_t(p[0] | p[1] << 8);}
unsigned zapLimit() {
    // sheng-gpu-zap: 0 off, 1 through init_image, 2 through mem_setup and the segment copy, 3 through auth_and_reset,
    // 4 (default) also CP_SET_SECURE_MODE 0. int-019 (0) reached the desktop and int-017 (4) did not.
    unsigned zap = 4;
    PE_parse_boot_argn("sheng-gpu-zap", &zap, sizeof zap);
    return zap;
}
void zapRow() {
    // Z<stage>/<limit> i<init a0>.<ms>.<resumes> m<mem_setup ...> a<auth ...> s<secure fence> f<free pages delta>
    char row[64];
    const int32_t *z = native_gpu_zap;
    const uint32_t *c = native_gpu_zap_cost;
    snprintf(row, sizeof row, "Z%d/%u i%d.%u.%u m%d.%u.%u a%d.%u.%u s%d f%d", z[0], zapLimit(), z[1], c[0] & 0xffff,
             c[0] >> 16, z[3], c[1] & 0xffff, c[1] >> 16, z[5], c[2] & 0xffff, c[2] >> 16, z[7],
             int32_t(native_gpu_zap_free[1] - native_gpu_zap_free[0]));
    setRow(2, row);
}
void zapEnd() {
    native_gpu_zap_free[1] = vm_page_free_count;
    zapRow();
}
void zapAndSecure() {
    int32_t *z = native_gpu_zap;
    native_gpu_zap_free[0] = native_gpu_zap_free[1] = vm_page_free_count;
    z[0] = 1; zapRow();
    const uint8_t *fw = &native_adreno_zap_image_size ? native_adreno_zap_image : nullptr;
    const uint64_t size = fw ? native_adreno_zap_image_size : 0;
    // mdt_header_valid: ELF32 magic, 32-byte program headers inside the file; qcom_mdt_read_metadata: >= 2 headers, the
    // first not PT_LOAD, a hash segment (p_flags type 2 in bits 24..26).
    if (size < 52 || fw[0] != 0x7f || fw[1] != 'E' || fw[2] != 'L' || fw[3] != 'F' || fw[4] != 1) {z[0] = -1; zapRow(); return;}
    const uint32_t phoff = rd32le(fw + 28);
    const unsigned phent = rd16le(fw + 42), phnum = rd16le(fw + 44);
    if (phent != 32 || phnum < 2 || phnum > 16 || phoff + uint64_t(phnum) * 32 > size) {z[0] = -2; zapRow(); return;}
    auto ph = [&](unsigned i, unsigned field) {return rd32le(fw + phoff + i * 32 + field * 4);};   // type off va pa filesz memsz flags
    if (ph(0, 0) == 1) {z[0] = -3; zapRow(); return;}
    unsigned hash = 0;
    for (unsigned i = 1; i < phnum && !hash; ++i) if (((ph(i, 6) >> 24) & 7) == 2) hash = i;
    if (!hash) {z[0] = -4; zapRow(); return;}
    uint64_t lo = ~0ull, hi = 0;
    bool relocate = false;
    for (unsigned i = 0; i < phnum; ++i) {
        if (ph(i, 0) != 1 || ((ph(i, 6) >> 24) & 7) == 2 || !ph(i, 5)) continue;   // mdt_phdr_loadable
        if (ph(i, 6) & (1u << 27)) relocate = true;
        lo = lo < ph(i, 3) ? lo : ph(i, 3);
        const uint64_t end = (uint64_t(ph(i, 3)) + ph(i, 5) + 0xfff) & ~0xfffull;
        hi = hi > end ? hi : end;
    }
    if (lo >= hi || hi - lo > kZapBytes) {z[0] = -5; zapRow(); return;}
    const uint64_t ehdr = ph(0, 4), hashBytes = ph(hash, 4), hashOff = ph(hash, 1);
    if (ehdr > size || hashOff + hashBytes > size || ehdr + hashBytes > 0x4000) {z[0] = -6; zapRow(); return;}
    // Metadata: physically contiguous, 4K aligned, pushed to the point of coherency (Linux: dma_alloc_coherent).
    z[0] = 2; zapRow();
    const size_t metaBytes = size_t((ehdr + hashBytes + 0xfff) & ~0xfffull);
    if (gZapMetadata.allocate(metaBytes, 40, true, metaBytes) || gZapMetadata.spanCount() != 1) {z[0] = -7; zapRow(); return;}
    uint8_t *meta = static_cast<uint8_t *>(gZapMetadata.mapping());
    for (uint64_t i = 0; i < ehdr; ++i) meta[i] = fw[i];
    for (uint64_t i = 0; i < hashBytes; ++i) meta[ehdr + i] = fw[hashOff + i];
    if (gZapMetadata.publishForDevice(0, metaBytes, true)) {z[0] = -8; zapRow(); return;}
    {
        GpuScmLockGuard pasGuard;
        // qcom_scm_pas_init_image: ARGS(2, VAL, RW).
        z[0] = 3; zapRow();
        ScmRes r = scmCall(kScmPil(0x01), 2 | (2u << 6), kGpuPasId, gZapMetadata.spans()[0].physical, 0);
        z[1] = int32_t(r.a0 ? r.a0 : int64_t(r.a1)); native_gpu_zap_cost[0] = (r.ms & 0xffff) | (r.resumes << 16);
        if (r.a0 || r.a1 || zapLimit() < 2) {zapEnd(); return;}
        if (!relocate) z[3] = -99;   // m-99: no relocatable segment, so mem_setup was not called
        if (relocate) {
            // qcom_scm_pas_mem_setup: ARGS(3).
            z[0] = 4; zapRow();
            r = scmCall(kScmPil(0x02), 3, kGpuPasId, kZapPhys, hi - lo);
            z[3] = int32_t(r.a0 ? r.a0 : int64_t(r.a1)); native_gpu_zap_cost[1] = (r.ms & 0xffff) | (r.resumes << 16);
            if (r.a0 || r.a1) {zapEnd(); return;}
        }
        // qcom_mdt_load_no_init into the reserved region (relocatable: offsets from the lowest segment address).
        z[0] = 5; zapRow();
        {
            IODeviceMemory *m = IODeviceMemory::withRange(kZapPhys, kZapBytes);
            OSSharedPtr<IOMemoryMap> map;
            if (m) {map = OSSharedPtr<IOMemoryMap>(m->map(kIOMapAnywhere | kIOMapWriteCombineCache), OSNoRetain); m->release();}
            if (!map) {z[0] = -9; zapRow(); return;}
            volatile uint8_t *region = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
            const uint64_t base = relocate ? lo : kZapPhys;
            for (unsigned i = 0; i < phnum; ++i) {
                if (ph(i, 0) != 1 || ((ph(i, 6) >> 24) & 7) == 2 || !ph(i, 5)) continue;
                const uint64_t at = uint64_t(ph(i, 3)) - base, file = ph(i, 4), mem = ph(i, 5), off = ph(i, 1);
                if (ph(i, 3) < base || at + mem > kZapBytes || file > mem || off + file > size) {z[0] = -10; zapRow(); return;}
                for (uint64_t b = 0; b < file; ++b) region[at + b] = fw[off + b];
                for (uint64_t b = file; b < mem; ++b) region[at + b] = 0;
            }
            __asm__ volatile("dsb sy" ::: "memory");
        }   // the CPU view is gone before TZ takes the region
        if (zapLimit() < 3) {zapEnd(); return;}
        // qcom_scm_pas_auth_and_reset: ARGS(1).
        z[0] = 6; zapRow();
        r = scmCall(kScmPil(0x05), 1, kGpuPasId, 0, 0);
        z[5] = int32_t(r.a0 ? r.a0 : int64_t(r.a1)); native_gpu_zap_cost[2] = (r.ms & 0xffff) | (r.resumes << 16);
        if (r.a0 || r.a1 || zapLimit() < 4) {zapEnd(); return;}
    }
    // hw_init after a successful zap load: CP_SET_SECURE_MODE (0x66) 0, then idle.
    z[0] = 7; zapRow();
    uint32_t words[2] = {};
    uint32_t fence = 0, seen = 0;
    if (AdrenoPM4Type7(0x66, 1, &words[0]) != AdrenoPM4Success || gRing.submit(words, 2, &fence)) {z[0] = -11; zapRow(); return;}
    const NativeAdrenoRingClock clock{nullptr, ringNow, ringIdle, &gIrqCount, waitIrqChange};
    z[7] = int32_t(gRing.wait(fence, &clock, 200000, &seen));
    z[0] = z[7] ? 8 : 9;   // 9: TZ authenticated the zap shader and the CP left secure mode
    zapEnd();
}
extern "C" {
// GPU interrupt (row 3): attach status, GICD readback, handled interrupts, OR of the INT_0_STATUS words they cleared
uint32_t native_gpu_irq[6];
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context, uint32_t *readback,
                           uint64_t *router);
IOReturn armcpu_spi_set_enabled(uint32_t intid, bool enabled);
extern volatile uint64_t armcpu_spi_unhandled;
}
constexpr uint32_t kGpuIrq = 332u;  // SPI 300 (sm8550.dtsi gpu interrupts, IRQ_TYPE_LEVEL_HIGH) = INTID 332
volatile uint32_t gIrqLast, gIrqSeen, gIrqEmpty;
static thread_call_t gPreemptCall = nullptr;
static thread_call_t gFaultLogCall = nullptr;
static bool gFaultIrqEnabled = true;
static muyu_gpu_ifpc::FaultIrqLatch gFaultLatch{};
extern "C" {
volatile uint32_t native_gpu_fault_irq[8];
volatile uint32_t native_gpu_ifpc_irq_timeouts;
}
static void finishPreemption(thread_call_param_t, thread_call_param_t) {
    if (muyu_gpu_turnip_enabled()) muyu_gpu_turnip_preempt_irq();
    else if (&native_adreno_preempt_irq) (void)native_adreno_preempt_irq();
}
static void logFaultIrq(thread_call_param_t, thread_call_param_t);
// Synchronizes gpuIrq() against gpuRestart()'s GX reset window (only set AFTER RBBM_INT_0_MASK = 0 and
// RBBM_INT_CLEAR_CMD = ~0u, and cleared BEFORE gpuHwInit() re-enables RBBM_INT_0_MASK, so level-triggered SPI 332
// never storms and CP_ME_INIT's fence IRQ is never dropped).
volatile uint32_t gGpuIrqResetting;
volatile uint32_t gGpuIrqActive;
void gpuIrq(void *) {
    if (__atomic_load_n(&gGpuIrqResetting, __ATOMIC_SEQ_CST)) return;
    __atomic_fetch_add(&gGpuIrqActive, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&gGpuIrqResetting, __ATOMIC_SEQ_CST)) {
        __atomic_fetch_sub(&gGpuIrqActive, 1u, __ATOMIC_RELEASE);
        return;
    }
    muyu_gpu_ifpc::GxReaderGuard gxGuard;
    const bool gxGuardOk = gxGuard.enter(&gIfpcGxReaders, &gIfpcActive, &gIfpcKeepaliveRef, &kIfpcOps, nullptr);
    const bool ifpc = gxGuardOk && gxGuard.keepaliveHeld;
    bool canTouchGx = gxGuardOk;
    if (!gxGuardOk) {
        __atomic_add_fetch(&native_gpu_ifpc_irq_timeouts, 1u, __ATOMIC_RELAXED);
        // Do not skip clearing a level-triggered interrupt or advancing gIrqCount when keepalive
        // enter fails; only touch GX MMIO if GX is actually powered and the AHB fence is open.
        canTouchGx = muyu_gpu_ifpc::irqFallbackCanTouchGx(gxOn(), &kIfpcOps, nullptr);
    }
    uint32_t status = 0;
    if (canTouchGx) {
        // a6xx_irq: read RBBM_INT_0_STATUS and clear it through RBBM_INT_CLEAR_CMD before anything else, so the level line drops
        // before the EOI. A storm (a line with no source to clear) masks the GPU interrupts instead of hanging the boot CPU; the
        // fence interrupts of a running desktop are not one (the waiters then fall back to their 100 us timeout).
        status = gpuRd(A740_RBBM_INT_0_STATUS);
        if (status) {
            gpuWr(A740_RBBM_INT_CLEAR_CMD, status);
            // Posted AHB readback barrier: guarantee RBBM_INT_CLEAR_CMD retires and drops level-high SPI 332 before GIC EOI.
            (void)gpuRd(A740_RBBM_INT_0_STATUS);
        }
        gIrqLast = status;
        gIrqSeen = gIrqSeen | status;
        gIrqEmpty = status ? 0 : gIrqEmpty + 1;
        if (gIrqEmpty > 100000) gpuWr(A740_RBBM_INT_0_MASK, 0);
        if (gFaultIrqEnabled && gxGuardOk) {
            uint32_t newMask = 0;
            if (gFaultLatch.record(status, &newMask)) {
                uint32_t gx = 0xdeadbeefu, ao = 0xdeadbeefu, ahb = 0xdeadbeefu;
                (void)gColdDevice.io.read32(gColdDevice.io.cookie, ShengGmuCore, kGxStatus, &gx);
                (void)ifpcReadGmu(nullptr, muyu_gpu_ifpc::kGmuRegAoBusyStatus, &ao);
                (void)ifpcReadGmu(nullptr, muyu_gpu_ifpc::kGmuRegAhbFenceStatus, &ahb);
                const volatile uint32_t *m0 = reinterpret_cast<const volatile uint32_t *>(gGpuCpu[2]);
                native_gpu_fault_irq[0] = gFaultLatch.count;
                native_gpu_fault_irq[1] = status;
                native_gpu_fault_irq[2] = gFaultLatch.seenMask;
                native_gpu_fault_irq[3] = gx;
                native_gpu_fault_irq[4] = ao;
                native_gpu_fault_irq[5] = ahb;
                native_gpu_fault_irq[6] = m0 ? m0[0] : 0u;
                native_gpu_fault_irq[7] = m0 ? m0[1] : 0u;
                __asm__ volatile("dsb sy" ::: "memory");
                if (newMask != 0u) gpuWr(A740_RBBM_INT_0_MASK, newMask);
                if (gFaultLogCall && !__atomic_load_n(&gIrqDeferredPaused, __ATOMIC_ACQUIRE))
                    thread_call_enter(gFaultLogCall);
            }
        }
        // The CP finished a context switch (RBBM_INT_0_MASK bit 8, CP_SW): defer completion out of hardirq
        // because even IOLockUnlock() waking a waiter in hardirq corrupts the interrupted thread's turnstile state.
        if (status & (1u << 8)) {
            native_gpu_preempt[1] = native_gpu_preempt[1] + 1;   // CP_SW interrupts seen, whether or not a switch was in flight
            native_gpu_preempt[2] = status;
            if (gPreemptCall && !__atomic_load_n(&gIrqDeferredPaused, __ATOMIC_ACQUIRE))
                thread_call_enter(gPreemptCall);
        }
    }
    if (gxGuardOk) gxGuard.exit();
    if (MUYU_GPU_TRACE_ON()) {
        const volatile uint32_t *m0 = reinterpret_cast<const volatile uint32_t *>(gGpuCpu[2]);
        const uint32_t memFence = m0 ? m0[1] : 0u;
        const uint32_t irqFlags = (ifpc ? 1u : 0u) | ((!ifpc && status != 0u) ? 2u : 0u);
        erhaiTraceSlow(&gMuyuGpuTrace, kErhaiTraceGpuIrq, status, memFence, irqFlags);
    }
    if (&native_adreno_fence_page_refresh) native_adreno_fence_page_refresh();
    if (&native_adreno_gpu_interrupt && canTouchGx) native_adreno_gpu_interrupt(status);
    else if (&native_adreno_irq_retire_kick) native_adreno_irq_retire_kick();
    muyu_gpu_turnip_irq();
    __atomic_fetch_add(&gIrqCount, 1u, __ATOMIC_RELEASE);
    thread_wakeup(event_t(&gIrqCount));
    __atomic_fetch_sub(&gGpuIrqActive, 1u, __ATOMIC_RELEASE);
}
bool cpFence(const uint32_t *words, size_t count) {
    uint32_t fence = 0, seen = 0;
    if (gRing.submit(words, count, &fence)) return false;
    const NativeAdrenoRingClock clock{nullptr, ringNow, ringIdle, &gIrqCount, waitIrqChange};
    return !gRing.wait(fence, &clock, 200000, &seen);
}
void irqAndTimer() {
    // int-017..022 qualified the always-on counter (19.2 MHz against CNTVCT) and found SPI 300 disabled in GICD: ArmCpu's
    // distributor init disables every SPI. Now the line is attached for real.
    char row[64];
    uint32_t *q = native_gpu_irq;
    // GPU bulk copy: CP_MEMCPY (0x75: dwords, src lo/hi, dst lo/hi) of 1023 dwords of the SQE buffer to scratch+4, then
    // CP_WAIT_MEM_WRITES (0x12) and the fence; the CPU compares every dword. M<matching dwords> or M-1 when the fence failed.
    uint32_t words[8] = {};
    const uint64_t src = gGpuBuffers[0].iova, dst = gGpuBuffers[4].iova + 4;
    volatile uint32_t *scratch = reinterpret_cast<volatile uint32_t *>(gGpuCpu[4]);
    for (unsigned i = 1; i < 1024; ++i) scratch[i] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    int matched = -100;
    if (AdrenoPM4Type7(0x75, 5, &words[0]) == AdrenoPM4Success && AdrenoPM4Type7(0x12, 0, &words[6]) == AdrenoPM4Success) {
        words[1] = 1023; words[2] = uint32_t(src); words[3] = uint32_t(src >> 32); words[4] = uint32_t(dst);
        words[5] = uint32_t(dst >> 32);
        if (!cpFence(words, 7)) matched = -1;
        else {
            const volatile uint32_t *sqe = reinterpret_cast<const volatile uint32_t *>(gGpuCpu[0]);
            matched = 0;
            for (unsigned i = 0; i < 1023; ++i) matched += scratch[1 + i] == sqe[i];
        }
    }
    // SPI 300 (sm8550.dtsi gpu interrupts, IRQ_TYPE_LEVEL_HIGH) = INTID 332. The memcpy fence left CP_CACHE_FLUSH_TS (bit 20)
    // set, so a working line fires as soon as it is enabled; one more fence (CP_NOP) must fire it again.
    uint32_t readback = 0;
    uint64_t router = ~0ull;
    if ((&native_adreno_preempt_irq || muyu_gpu_turnip_preempt_enabled()) && !gPreemptCall)
        gPreemptCall = thread_call_allocate_with_options(finishPreemption, nullptr,
            THREAD_CALL_PRIORITY_HIGH, THREAD_CALL_OPTIONS_ONCE);
    if (!gFaultLogCall)
        gFaultLogCall = thread_call_allocate_with_options(logFaultIrq, nullptr,
            THREAD_CALL_PRIORITY_HIGH, THREAD_CALL_OPTIONS_ONCE);
    {
        unsigned faultIrq = 1;
        PE_parse_boot_argn("gpu-fault-irq", &faultIrq, sizeof faultIrq);
        gFaultIrqEnabled = (faultIrq != 0);
    }
    q[0] = uint32_t(armcpu_spi_attach(kGpuIrq, false, gpuIrq, nullptr, &readback, &router));
    gIrqAttached = q[0] == 0;
    q[1] = readback;
    IOSleep(20);
    q[2] = gIrqCount;
    uint32_t nop = 0;
    const bool fenced = AdrenoPM4Type7(0x10, 0, &nop) == AdrenoPM4Success && cpFence(&nop, 1);
    IOSleep(20);
    q[3] = gIrqCount;
    q[4] = gIrqSeen;
    q[5] = gpuRd(A740_RBBM_INT_0_STATUS);
    // I a<attach IOReturn> b<group|enabled<<1|edge<<2|prio<<8> r<IROUTER> n<after attach>/<after a fence><fence ok>
    //   l<seen status> s<status now> M<copied dwords>
    snprintf(row, sizeof row, "I a%x b%x r%llx n%u/%u%c l%x s%x M%d", q[0], q[1], (unsigned long long)router, q[2], q[3],
             fenced ? '+' : '-', q[4], q[5], matched);
    setRow(3, row);
}

NativeAdrenoSubmit gSubmit;
NativeAdrenoUserClient gClient;
extern "C" {
// open, query, then per round: alloc/map status, submit, wait, verified words (of 4), cpu map/unmap, frees, GFSR
uint32_t native_gpu_uc[16];
}
volatile uint32_t gUcCalls, gWCalls;
IOReturn ucCall(uint32_t method, const void *in, void *out) {
    // Position marker before each call, so a stall leaves the call on screen: U m<method> n<call number>
    char mark[64];
    gUcCalls = gUcCalls + 1;
    snprintf(mark, sizeof mark, "U run m%u n%u", method, gUcCalls);
    setRow(6, mark);
    const NativeAdrenoRingClock clock{nullptr, ringNow, ringIdle, &gIrqCount, waitIrqChange};
    const size_t os = NativeAdrenoUserClient::outputSize(method);
    return gClient.dispatch(method, in, NativeAdrenoUserClient::inputSize(method), os ? out : nullptr, os, &clock);
}
// One round through the user-client dispatch only: two buffer objects (an indirect buffer, a target), mapped at fresh GPU
// addresses, the IB writing three known dwords into the target with CP_MEM_WRITE, submitted, waited on by the CP timestamp
// fence, read back by the CPU, cpu-mapped/unmapped, then unmapped and freed (live SMMU unmap + TLB invalidate).
// Returns the matching dwords (of 4: three written, one untouched) or -1.
int ucRound(unsigned round, uint64_t ibIova, uint64_t tgtIova, uint32_t pattern, IOReturn &err, int &errAt, int &ok, int &n) {
    auto step = [&](IOReturn s) {
        const int idx = n++;
        if (!s) ++ok;
        else if (!err) {err = s; errAt = idx;}
        return !s;
    };
    NativeAdrenoAbiBoAlloc alloc{4096, 12, 0};
    NativeAdrenoAbiBoAllocReply ib{}, tgt{};
    if (!step(ucCall(NativeAdrenoMethodBoAlloc, &alloc, &ib)) || !step(ucCall(NativeAdrenoMethodBoAlloc, &alloc, &tgt))) return -1;
    NativeAdrenoAbiBoMap mapIb{ib.handle, ibIova, 1, 0, 2, 0}, mapTgt{tgt.handle, tgtIova, 3, 0, 2, 0};
    NativeAdrenoAbiBoMapReply r1{}, r2{};
    if (!step(ucCall(NativeAdrenoMethodBoMap, &mapIb, &r1)) || !step(ucCall(NativeAdrenoMethodBoMap, &mapTgt, &r2))) return -1;
    NativeAdrenoMemory *ibMem = gClient.memoryOf(ib.handle), *tgtMem = gClient.memoryOf(tgt.handle);
    if (!ibMem || !tgtMem) {step(kIOReturnNotFound); return -1;}
    volatile uint32_t *iw = static_cast<volatile uint32_t *>(ibMem->mapping()), *tw = static_cast<volatile uint32_t *>(tgtMem->mapping());
    for (unsigned i = 0; i < 1024; ++i) tw[i] = 0xdeadbeef;
    const uint32_t values[3] = {pattern, ~pattern, 0x600d0000u | round};
    uint32_t words[12];
    for (unsigned i = 0; i < 3; ++i) {
        if (AdrenoPM4Type7(0x3d, 3, &words[i * 4]) != AdrenoPM4Success) {step(kIOReturnInternalError); return -1;}
        words[i * 4 + 1] = uint32_t(tgtIova + i * 4); words[i * 4 + 2] = uint32_t(tgtIova >> 32); words[i * 4 + 3] = values[i];
    }
    for (unsigned i = 0; i < 12; ++i) iw[i] = words[i];
    if (!step(ibMem->publishForDevice(0, 4096, false)) || !step(tgtMem->publishForDevice(0, 4096, true))) return -1;
    static NativeAdrenoAbiSubmit submit;
    submit = {};
    submit.buffer_count = 1;
    submit.buffers[0] = {ib.handle, ibIova, sizeof words};
    NativeAdrenoAbiSubmitReply sr{};
    int matched = -1;
    if (step(ucCall(NativeAdrenoMethodSubmit, &submit, &sr))) {
        NativeAdrenoAbiWaitFence wait{sr.fence, 200000000ull};
        if (step(ucCall(NativeAdrenoMethodWaitFence, &wait, nullptr)) && step(tgtMem->acquireDeviceWrites(0, 4096))) {
            matched = (tw[0] == values[0]) + (tw[1] == values[1]) + (tw[2] == values[2]) + (tw[3] == 0xdeadbeef);
        }
    }
    NativeAdrenoAbiBoCpuMap cm{tgt.handle};
    NativeAdrenoAbiBoCpuMapReply cr{};
    if (step(ucCall(NativeAdrenoMethodBoCpuMap, &cm, &cr))) {
        NativeAdrenoAbiBoCpuUnmap cu{tgt.handle, cr.token, 0};
        step(ucCall(NativeAdrenoMethodBoCpuUnmap, &cu, nullptr));
    }
    NativeAdrenoAbiBoFree f1{ib.handle}, f2{tgt.handle};
    step(ucCall(NativeAdrenoMethodBoFree, &f1, nullptr));
    step(ucCall(NativeAdrenoMethodBoFree, &f2, nullptr));
    return matched;
}
// Limits and paths the Vulkan driver depends on, driven through the same dispatch entry: many live objects (the table was 64),
// one big buffer spread over many physical spans, a burst of submissions with no waits (the kernel has eight job slots and
// must retire finished ones itself; the userspace backend waits on the oldest fence when it sees Busy), and a wait on a fence
// whose job was already retired. Row 7 (48 bytes): "K a<mapped of 200> f<freed> L<large alloc status> s<spans of the 16 MiB BO>
// v<big words ok of 2> J<jobs of 20> y<busy retries> m<burst result matches> r<retired-fence wait status> t<big map ms>".
void ucStress() {
    char row[64];
    constexpr unsigned kMany = 200;
    static uint64_t handles[kMany];
    unsigned mapped = 0, freed = 0;
    NativeAdrenoAbiBoAlloc alloc{4096, 12, 0};
    for (unsigned i = 0; i < kMany; ++i) {
        NativeAdrenoAbiBoAllocReply reply{};
        if (ucCall(NativeAdrenoMethodBoAlloc, &alloc, &reply) || !reply.handle) break;
        handles[i] = reply.handle;
        NativeAdrenoAbiBoMap map{reply.handle, 0x30000000ull + uint64_t(i) * 0x2000, 3, 0, 2, 0};
        NativeAdrenoAbiBoMapReply mr{};
        if (ucCall(NativeAdrenoMethodBoMap, &map, &mr)) {
            NativeAdrenoAbiBoFree f{reply.handle};
            ucCall(NativeAdrenoMethodBoFree, &f, nullptr);
            break;
        }
        ++mapped;
    }
    for (unsigned i = 0; i < mapped; ++i) {
        NativeAdrenoAbiBoFree f{handles[i]};
        if (!ucCall(NativeAdrenoMethodBoFree, &f, nullptr)) ++freed;
    }
    // One 16 MiB buffer: IB writes the first and last dword through the GPU's own translation of a many-span mapping.
    NativeAdrenoAbiBoAlloc bigAlloc{16ull << 20, 12, 0}, small{4096, 12, 0};
    NativeAdrenoAbiBoAllocReply big{}, ib{};
    IOReturn bigStatus = ucCall(NativeAdrenoMethodBoAlloc, &bigAlloc, &big);
    unsigned spans = 0, mapMs = 0;
    int bigWords = -1;
    constexpr uint64_t kBigIova = 0x40000000ull, kIbIova = 0x10010000ull;
    if (!bigStatus && !ucCall(NativeAdrenoMethodBoAlloc, &small, &ib)) {
        NativeAdrenoAbiBoMap mb{big.handle, kBigIova, 3, 0, 2, 0}, mi{ib.handle, kIbIova, 1, 0, 2, 0};
        NativeAdrenoAbiBoMapReply r{};
        NativeAdrenoMemory *bm = gClient.memoryOf(big.handle), *im = gClient.memoryOf(ib.handle);
        if (bm) spans = unsigned(bm->spanCount());
        const uint64_t mapStart = ringNow(nullptr);
        const IOReturn bigMap = bm && im ? ucCall(NativeAdrenoMethodBoMap, &mb, &r) : kIOReturnNotReady;
        mapMs = unsigned((ringNow(nullptr) - mapStart) / 1000);
        if (bm && im && !bigMap && !ucCall(NativeAdrenoMethodBoMap, &mi, &r)) {
            volatile uint32_t *bw = static_cast<volatile uint32_t *>(bm->mapping());
            volatile uint32_t *iw = static_cast<volatile uint32_t *>(im->mapping());
            const size_t last = ((16u << 20) / 4) - 1;
            bw[0] = 0xdeadbeef;
            bw[last] = 0xdeadbeef;
            const uint64_t addrs[2] = {kBigIova, kBigIova + (16ull << 20) - 4};
            const uint32_t vals[2] = {0x11112222u, 0x33334444u};
            uint32_t words[8];
            bool built = true;
            for (unsigned i = 0; i < 2; ++i) {
                built = built && AdrenoPM4Type7(0x3d, 3, &words[i * 4]) == AdrenoPM4Success;
                words[i * 4 + 1] = uint32_t(addrs[i]); words[i * 4 + 2] = uint32_t(addrs[i] >> 32); words[i * 4 + 3] = vals[i];
            }
            for (unsigned i = 0; i < 8; ++i) iw[i] = words[i];
            if (built && !im->publishForDevice(0, 4096, false) && !bm->publishForDevice(0, 16u << 20, true)) {
                static NativeAdrenoAbiSubmit submit;
                submit = {};
                submit.buffer_count = 1;
                submit.buffers[0] = {ib.handle, kIbIova, sizeof words};
                NativeAdrenoAbiSubmitReply sr{};
                if (!ucCall(NativeAdrenoMethodSubmit, &submit, &sr)) {
                    NativeAdrenoAbiWaitFence wait{sr.fence, 200000000ull};
                    if (!ucCall(NativeAdrenoMethodWaitFence, &wait, nullptr) && !bm->acquireDeviceWrites(0, 16u << 20))
                        bigWords = (bw[0] == vals[0]) + (bw[last] == vals[1]);
                }
            }
        }
    }
    // Burst: n submissions of the same IB with no wait calls in between.
    constexpr unsigned kJobs = 20;
    unsigned submitted = 0, busy = 0;
    int burstMatch = -1;
    IOReturn retiredWait = kIOReturnNotReady;
    NativeAdrenoAbiBoAllocReply tgt{};
    if (!ucCall(NativeAdrenoMethodBoAlloc, &small, &tgt)) {
        constexpr uint64_t kTgtIova = 0x10020000ull;
        NativeAdrenoAbiBoMap mt{tgt.handle, kTgtIova, 3, 0, 2, 0};
        NativeAdrenoAbiBoMapReply r{};
        NativeAdrenoMemory *tm = gClient.memoryOf(tgt.handle), *im = gClient.memoryOf(ib.handle);
        if (tm && im && !ucCall(NativeAdrenoMethodBoMap, &mt, &r)) {
            volatile uint32_t *tw = static_cast<volatile uint32_t *>(tm->mapping());
            volatile uint32_t *iw = static_cast<volatile uint32_t *>(im->mapping());
            tw[0] = 0;
            // the IB (still mapped at kIbIova) now writes 0xb0057000 to the burst target; its content is rewritten once
            uint32_t words[4];
            if (AdrenoPM4Type7(0x3d, 3, &words[0]) == AdrenoPM4Success) {
                words[1] = uint32_t(kTgtIova); words[2] = uint32_t(kTgtIova >> 32); words[3] = 0xb0057000u;
                for (unsigned i = 0; i < 4; ++i) iw[i] = words[i];
                if (!im->publishForDevice(0, 4096, false) && !tm->publishForDevice(0, 4096, true)) {
                    static NativeAdrenoAbiSubmit submit;
                    submit = {};
                    submit.buffer_count = 1;
                    submit.buffers[0] = {ib.handle, kIbIova, sizeof words};
                    uint64_t fences[kJobs] = {};
                    for (unsigned j = 0; j < kJobs; ++j) {
                        NativeAdrenoAbiSubmitReply sr{};
                        IOReturn st = ucCall(NativeAdrenoMethodSubmit, &submit, &sr);
                        for (unsigned tries = 0; st == kIOReturnBusy && tries < 64; ++tries) {
                            ++busy;
                            // the userspace backend's answer to Busy: wait for the oldest fence it still knows
                            NativeAdrenoAbiWaitFence w{fences[j > 8 ? j - 8 : 0], 200000000ull};
                            ucCall(NativeAdrenoMethodWaitFence, &w, nullptr);
                            st = ucCall(NativeAdrenoMethodSubmit, &submit, &sr);
                        }
                        if (st) break;
                        fences[j] = sr.fence;
                        ++submitted;
                    }
                    if (submitted) {
                        NativeAdrenoAbiWaitFence last{fences[submitted - 1], 200000000ull};
                        if (!ucCall(NativeAdrenoMethodWaitFence, &last, nullptr) && !tm->acquireDeviceWrites(0, 4096))
                            burstMatch = tw[0] == 0xb0057000u;
                        // an early fence whose job the kernel retired long ago must still read as complete
                        NativeAdrenoAbiWaitFence early{fences[0], 0};
                        retiredWait = ucCall(NativeAdrenoMethodWaitFence, &early, nullptr);
                    }
                }
            }
        }
    }
    // Drain and free what the stress made (the caller closes the client afterwards).
    const NativeAdrenoRingClock clock{nullptr, ringNow, ringIdle, &gIrqCount, waitIrqChange};
    gSubmit.waitAll(&clock, 200000);
    const uint64_t leftovers[3] = {big.handle, ib.handle, tgt.handle};
    for (const uint64_t h : leftovers) {
        if (!h) continue;
        NativeAdrenoAbiBoFree f{h};
        ucCall(NativeAdrenoMethodBoFree, &f, nullptr);
    }
    snprintf(row, sizeof row, "K a%u f%u L%x s%u v%d J%u y%u m%d r%x t%u", mapped, freed, unsigned(bigStatus) & 0xfff, spans,
             bigWords, submitted, busy, burstMatch, unsigned(retiredWait) & 0xfff, mapMs);
    setRow(7, row);
}
void userClientTest() {
    uint32_t *u = native_gpu_uc;
    char row[64];
    NativeAdrenoVm *vm = NativeAdrenoGpuContextVm ? NativeAdrenoGpuContextVm() : nullptr;
    if (!vm) {setRow(6, "U novm"); return;}
    IOReturn err = 0;
    int errAt = -1, ok = 0, n = 0;
    const IOReturn attached = gSubmit.attach(vm, &gRing);
    // input_bits 32: the 4 GiB TTBR0 aperture; output_bits 40 for the BO allocations
    const IOReturn opened = attached ? attached : gClient.open(NativeAdrenoAbiVersion, vm, &gSubmit, &gRing, 32, 40);
    u[0] = uint32_t(attached);
    u[1] = uint32_t(opened);
    if (opened) {snprintf(row, sizeof row, "U open a%x o%x", u[0], u[1]); setRow(6, row); return;}
    NativeAdrenoAbiParams params{};
    if (!ucCall(NativeAdrenoMethodQuery, nullptr, &params)) ok += params.input_bits == 32 && params.output_bits == 40;
    ++n;
    const uint32_t irq0 = gIrqCount;
    // Round 2 reuses the IB address with a new object (a stale TLB entry would run the old IB, which writes to the now
    // unmapped round-1 target and faults) and maps its target at a fresh address, so a stale entry cannot write freed memory.
    const int v1 = ucRound(1, 0x10000000, 0x10001000, 0x5e9a7400u, err, errAt, ok, n);
    const int v2 = ucRound(2, 0x10000000, 0x10002000, 0xa740b0b0u, err, errAt, ok, n);
    u[2] = uint32_t(v1);
    u[3] = uint32_t(v2);
    u[4] = uint32_t(err);
    u[5] = uint32_t(errAt);
    u[6] = gIrqCount - irq0;
    u[7] = gSmmuMap ? *reinterpret_cast<volatile uint32_t *>(gSmmuMap->getVirtualAddress() + 0x48) : 0xdead;
    setRow(6, "U ok.. (stress running)");
    ucStress();
    const IOReturn closed = gClient.close();
    u[8] = uint32_t(closed);
    u[9] = uint32_t(gSubmit.stats().completed);
    // U ok<steps ok>/<steps> e<first error>@<step> v<round1>/<round2 dwords of 4> q<GPU irqs> c<close> s<CB0 FSR> G<GFSR>
    snprintf(row, sizeof row, "U ok%d/%d e%x@%d v%d/%d q%u c%x s%x G%x", ok, n, unsigned(err), errAt, v1, v2, u[6],
             unsigned(closed), gpuFsr(), u[7]);
    setRow(6, row);
}
NativeAdrenoTimer gTimer;
// Constant facts for the Vulkan driver, each from a pinned source: chip id and gmem from a6xx_catalog.c (a740, "C510v2"),
// UBWC 4.0 / swizzle levels 2+3 / bank bit 16 / macrotile from ubwc_config.c sm8550_data, the GMEM window and trap base from the
// values hw_init programs above. The VA window is msm's per-process one: from ADRENO_VM_START (4 GiB, clear of the kernel buffers
// below 0x302000+ and the GMEM window 0x1000000..0x12fffff) to the end of the bank's aperture (adreno_private_vm_size: BIT(ias) -
// ADRENO_VM_START), set at publication from the GPU context's ias.
NativeAdrenoAbiDeviceInfo gDeviceInfo = {0x43030b00u, 0x180000u, 0x1000000ull, 0x1fffffffff000ull, GpuClientVaStart,
                                         0, 16, 6, 1, 4, NativeAdrenoDeviceClientIova, 0};
// Timer, heartbeat, DCVS and Turnip readers share exclusion with both
// ordinary GPU resets and the whole sleep/restore transaction.
using muyu_gpu_suspend::AuxGate;
AuxGate gGpuAux;
int timerReadGmu(void *, uint32_t byteOffset, uint32_t *value) {
    if (!gColdDevice.io.read32) return -1;
    return muyu_gpu_suspend::readGmuTimerGuarded(
        gGpuAux, byteOffset, value,
        [](uint32_t off, uint32_t *out) {
            return gColdDevice.io.read32(gColdDevice.io.cookie, ShengGmuCore, off, out);
        });
}
const NativeAdrenoTimeIo gTimerGmuIo{nullptr, timerReadGmu};
IOReturn wcall(IOUserClient *uc, uint32_t method, const void *in, void *out) {
    char mark[64];
    gWCalls = gWCalls + 1;
    snprintf(mark, sizeof mark, "P run m%u n%u", method, gWCalls);
    setRow(5, mark);
    IOExternalMethodArguments a{};
    a.version = kIOExternalMethodArgumentsCurrentVersion;
    a.selector = method;
    const size_t is = NativeAdrenoUserClient::inputSize(method), os = NativeAdrenoUserClient::outputSize(method);
    a.structureInput = is ? in : nullptr;
    a.structureInputSize = uint32_t(is);
    a.structureOutput = os ? out : nullptr;
    a.structureOutputSize = uint32_t(os);
    return uc->externalMethod(method, &a, nullptr, nullptr, nullptr);
}
// Exactly the path a userspace client takes, minus the Mach trap: newUserClient, the external-method table and its lock,
// BoCpuMap -> clientMemoryForType -> a write-combined mapping (the GPU's PTEs are non-cacheable, so no cache maintenance),
// the IB written and the result read through that mapping only, then clientClose (drain, unmap, free) and a second
// connection to prove the slot recycles. Returns the matching dwords (of 4) or -1.
int wrapperRound(IOService *svc, int &ok, int &n, IOReturn &err, int &errAt, uint32_t &memStatus) {
    auto step = [&](IOReturn s) {
        const int idx = n++;
        if (!s) ++ok;
        else if (!err) {err = s; errAt = idx;}
        return !s;
    };
    IOUserClient *uc = nullptr;
    if (!step(svc->newUserClient(kernel_task, nullptr, 0, nullptr, &uc)) || !uc) return -1;
    IOUserClient *second = nullptr;
    step(svc->newUserClient(kernel_task, nullptr, 0, nullptr, &second) == kIOReturnBusy ? 0 : kIOReturnError);
    if (second) second->release();
    NativeAdrenoAbiParams params{};
    step(wcall(uc, NativeAdrenoMethodQuery, nullptr, &params));
    NativeAdrenoAbiDeviceInfo info{};
    step(wcall(uc, NativeAdrenoMethodGetDeviceInfo, nullptr, &info));
    step(info.chip_id == 0x43030b00u && info.gmem_bytes == (0x180000u) ? 0 : kIOReturnError);
    NativeAdrenoAbiBoAlloc alloc{4096, 12, 0};
    NativeAdrenoAbiBoAllocReply ib{}, tgt{};
    int matched = -1;
    IOMemoryDescriptor *desc[2] = {};
    IOMemoryMap *maps[2] = {};
    if (step(wcall(uc, NativeAdrenoMethodBoAlloc, &alloc, &ib)) && step(wcall(uc, NativeAdrenoMethodBoAlloc, &alloc, &tgt))) {
        const uint64_t ibIova = 0x10004000, tgtIova = 0x10005000;
        NativeAdrenoAbiBoMap mapIb{ib.handle, ibIova, 1, 0, 2, 0}, mapTgt{tgt.handle, tgtIova, 3, 0, 2, 0};
        NativeAdrenoAbiBoMapReply r{};
        NativeAdrenoAbiBoCpuMap cmIb{ib.handle}, cmTgt{tgt.handle};
        NativeAdrenoAbiBoCpuMapReply crIb{}, crTgt{};
        if (step(wcall(uc, NativeAdrenoMethodBoMap, &mapIb, &r)) && step(wcall(uc, NativeAdrenoMethodBoMap, &mapTgt, &r)) &&
            step(wcall(uc, NativeAdrenoMethodBoCpuMap, &cmIb, &crIb)) && step(wcall(uc, NativeAdrenoMethodBoCpuMap, &cmTgt, &crTgt))) {
            IOOptionBits opt[2] = {};
            const uint32_t tokens[2] = {crIb.token, crTgt.token};
            bool mapped = true;
            for (int i = 0; i < 2; ++i) {
                const IOReturn s = uc->clientMemoryForType(tokens[i], &opt[i], &desc[i]);
                if (!memStatus) memStatus = uint32_t(s);
                if (s || !desc[i]) {mapped = false; continue;}
                maps[i] = desc[i]->createMappingInTask(kernel_task, 0, opt[i]);
                if (!maps[i]) {mapped = false; if (!memStatus) memStatus = 0xbad;}
            }
            // type 0 and a stale token must be refused
            IOMemoryDescriptor *none = nullptr;
            IOOptionBits o = 0;
            step(uc->clientMemoryForType(0, &o, &none) != kIOReturnSuccess && !none ? 0 : kIOReturnError);
            step(mapped ? 0 : kIOReturnNoMemory);
            if (mapped) {
                volatile uint32_t *iw = reinterpret_cast<volatile uint32_t *>(maps[0]->getVirtualAddress());
                volatile uint32_t *tw = reinterpret_cast<volatile uint32_t *>(maps[1]->getVirtualAddress());
                for (unsigned i = 0; i < 1024; ++i) tw[i] = 0xdeadbeef;
                const uint32_t values[3] = {0x0badc0deu, 0xfeed0001u, 0x600d0003u};
                uint32_t words[12];
                bool built = true;
                for (unsigned i = 0; i < 3; ++i) {
                    built = built && AdrenoPM4Type7(0x3d, 3, &words[i * 4]) == AdrenoPM4Success;
                    words[i * 4 + 1] = uint32_t(tgtIova + i * 4); words[i * 4 + 2] = uint32_t(tgtIova >> 32);
                    words[i * 4 + 3] = values[i];
                }
                for (unsigned i = 0; i < 12; ++i) iw[i] = words[i];
                __asm__ volatile("dsb sy" ::: "memory");
                static NativeAdrenoAbiSubmit submit;
                submit = {};
                submit.buffer_count = 1;
                submit.buffers[0] = {ib.handle, ibIova, sizeof words};
                NativeAdrenoAbiSubmitReply sr{};
                if (step(built ? 0 : kIOReturnInternalError) && step(wcall(uc, NativeAdrenoMethodSubmit, &submit, &sr))) {
                    NativeAdrenoAbiWaitFence wait{sr.fence, 200000000ull};
                    if (step(wcall(uc, NativeAdrenoMethodWaitFence, &wait, nullptr))) {
                        __asm__ volatile("dsb sy" ::: "memory");
                        matched = (tw[0] == values[0]) + (tw[1] == values[1]) + (tw[2] == values[2]) + (tw[3] == 0xdeadbeef);
                    }
                }
                NativeAdrenoAbiTimestamp ts{};
                step(wcall(uc, NativeAdrenoMethodGetTimestamp, nullptr, &ts));
            }
        }
    }
    for (auto *m : maps) if (m) m->release();
    for (auto *d : desc) if (d) d->release();
    // clientClose drains the CP, unmaps and frees everything (including the leases still held), then terminates.
    step(uc->clientClose());
    uc->release();
    return matched;
}
// IO coherence (sheng-gpu-coherent, default 1), before any client: the A740 is ADRENO_QUIRK_HAS_CACHED_COHERENT behind the
// dma-coherent GPU SMMU (a6xx_catalog.c, sm8550.dtsi), and Linux maps its cached BOs with IOMMU_CACHE (write-back, inner shareable).
// A page of kernel memory is imported and mapped that way, and both directions are proved against DRAM:
//   read:  the CPU stores new values over lines DRAM still holds old (counted dirty through an uncached mapping), the GPU copies the
//          page, and the copy DRAM holds must be the new values, which only the CPU's caches had;
//   write: the CPU keeps clean lines of a page it read, the GPU copies other values over it, and plain cached loads (no
//          invalidate) must return the GPU's values.
// Only both proofs turn native_adreno_io_coherent on; imported user memory is then mapped write-back inner-shareable and no longer
// cleaned and invalidated around every submission (int-143: about 12 ms each, every imported IOSurface page every time).
// Row: H d<dirty lines of 64> r<GPU read new>/<old> w<CPU saw GPU>/<DRAM> s<status> -> on/off/skip
extern "C" volatile uint32_t native_adreno_io_coherent __attribute__((weak));
extern "C" {char native_gpu_coherence_row[120]; uint32_t native_gpu_coherence[8];}
bool dramPage(uint64_t pa, uint32_t *out) {
    const vm_offset_t page = ml_io_map_unmappable(vm_offset_t(pa), 0x1000, 0x7 /* VM_WIMG_IO */);
    if (!page) return false;
    for (unsigned i = 0; i < 1024; ++i) out[i] = reinterpret_cast<const volatile uint32_t *>(page)[i];
    ioUnmap(page, 0x1000);
    return true;
}
bool gpuCopyPage(uint64_t src, uint64_t dst) {
    uint32_t words[8] = {};
    if (AdrenoPM4Type7(0x75, 5, &words[0]) != AdrenoPM4Success || AdrenoPM4Type7(0x12, 0, &words[6]) != AdrenoPM4Success) return false;
    words[1] = 1024; words[2] = uint32_t(src); words[3] = uint32_t(src >> 32); words[4] = uint32_t(dst); words[5] = uint32_t(dst >> 32);
    return cpFence(words, 7);
}
unsigned gCoherenceAttempts;
// Table walk coherence, after the data proofs: a page is mapped while table pages are published by ordering alone (no clean), the new
// leaf descriptor must still be dirty in a CPU cache (DRAM holding an invalid descriptor), and the GPU copies through the mapping; the copy
// is right only if the SMMU's walk read the descriptor from the CPU's cache. Only then do later maps clean no table line
// (native_adreno_walk_coherent). A wrong walk faults the context: the fault is cleared and every table page is cleaned as before.
// Row: W d<attempt with a dirty descriptor> c<words copied right> f<FSR seen> -> on/off
extern "C" volatile uint32_t native_adreno_walk_coherent[3];
extern "C" {char native_gpu_walk_row[80];}
static bool walkProbe(NativeAdrenoVm *vm) {
    constexpr uint64_t kBase = 0x18100000;
    constexpr size_t kBytes = 2 * 4096;
    uint8_t *buf = static_cast<uint8_t *>(IOMallocAligned(kBytes, 4096));
    if (!buf) {snprintf(native_gpu_walk_row, sizeof native_gpu_walk_row, "W nomem -> off"); return false;}
    volatile uint32_t *A = reinterpret_cast<volatile uint32_t *>(buf), *B = A + 1024;
    for (unsigned i = 0; i < 1024; ++i) {A[i] = 0x66660000u | i; B[i] = 0;}
    (void)NativeAdrenoMaintainOwnedPages(buf, kBytes, NativeAdrenoCleanInvalidate);
    NativeAdrenoMemory mem;
    IOReturn st = mem.importTask(kernel_task, uint64_t(uintptr_t(buf)), kBytes, 40, kBytes);
    uint64_t phys[2] = {};
    for (size_t j = 0; !st && j < mem.spanCount(); ++j)
        for (size_t at = 0; at < mem.spans()[j].bytes; at += 4096) phys[(mem.spans()[j].offset + at) / 4096] = mem.spans()[j].physical + at;
    static uint32_t words[1024];
    unsigned dirtyAt = 0, copied = 0;
    uint32_t fault[4] = {};
    bool pass = false;
    for (unsigned attempt = 0; attempt < 8 && !st && phys[0] && phys[1] && !dirtyAt; ++attempt) {
        uint64_t handle = 0, pte = 0;
        native_adreno_walk_coherent[0] = 1;   // this map's table pages: ordering only
        st = vm->map(&mem, 0, kBase + attempt * 0x200000ull, 3, 1, 3, &handle);
        native_adreno_walk_coherent[0] = 0;
        if (st) break;
        // the descriptor of page A must still differ in DRAM from what the CPU stored
        if (vm->leafPhysical(phys[0], &pte) && dramPage(pte & ~0xfffull, words)) {
            const uint64_t inDram = uint64_t(words[(pte & 0xfff) / 4]) | uint64_t(words[(pte & 0xfff) / 4 + 1]) << 32;
            if ((inDram & 0x0000fffffffff000ull) != phys[0]) {
                dirtyAt = attempt + 1;
                const uint64_t iova = kBase + attempt * 0x200000ull;
                if (gpuCopyPage(iova, iova + 4096) && dramPage(phys[1], words))
                    for (unsigned i = 0; i < 1024; ++i) copied += words[i] == (0x66660000u | i);
                (void)vm->faultState(fault);
            }
        }
        (void)vm->unmap(handle);
    }
    // CB_FSR bits 9..10 are FORMAT (0x400 = AArch64), not a fault; mask with ArmSmmu4KProgram.c's FSR_FAULT.
    constexpr uint32_t kFsrFaultMask = 0xc00001feU;
    const uint32_t fsrFault = fault[0] & kFsrFaultMask;
    if (fsrFault) {
        uint32_t far[3] = {};
        if (NativeAdrenoGpuContext *context = NativeAdrenoGpuContextObject()) (void)context->clearFault(fsrFault, far);
    }
    pass = !st && dirtyAt && copied == 1024 && !fsrFault;
    (void)NativeAdrenoMaintainOwnedPages(buf, kBytes, NativeAdrenoCleanInvalidate);
    (void)mem.release();
    IOFreeAligned(buf, kBytes);
    snprintf(native_gpu_walk_row, sizeof native_gpu_walk_row, "W d%u c%u f%x s%x -> %s", dirtyAt, copied, fault[0], uint32_t(st),
             pass ? "on" : "off");
    return pass;
}
bool gCoherenceReadUnproven;
void coherenceProbe(NativeAdrenoVm *vm) {
    uint32_t *k = native_gpu_coherence;
    unsigned wanted = 1;
    PE_parse_boot_argn("sheng-gpu-coherent", &wanted, sizeof wanted);
    if (!wanted || !vm || !&native_adreno_io_coherent) {
        snprintf(native_gpu_coherence_row, sizeof native_gpu_coherence_row, "H skip (arg %u vm %d)", wanted, vm != nullptr);
        return;
    }
    constexpr uint64_t kIova = 0x18000000;
    constexpr size_t kBytes = 4 * 4096;
    uint8_t *buf = static_cast<uint8_t *>(IOMallocAligned(kBytes, 4096));
    NativeAdrenoMemory mem;
    uint64_t handle = 0;
    IOReturn st = buf ? mem.importTask(kernel_task, uint64_t(uintptr_t(buf)), kBytes, 40, kBytes) : kIOReturnNoMemory;
    k[0] = 1;
    if (!st) {k[0] = 2; st = vm->map(&mem, 0, kIova, 3, 1, 3, &handle);}
    uint64_t phys[4] = {};
    for (size_t j = 0; !st && j < mem.spanCount(); ++j)
        for (size_t at = 0; at < mem.spans()[j].bytes; at += 4096) phys[(mem.spans()[j].offset + at) / 4096] = mem.spans()[j].physical + at;
    static uint32_t words[1024];
    bool pass = false;
    if (!st && phys[0] && phys[1] && phys[2] && phys[3]) {
        k[0] = 3;
        volatile uint32_t *S = reinterpret_cast<volatile uint32_t *>(buf), *D = S + 1024, *R = S + 2048, *T = S + 3072;
        // read direction. The proof needs S's new words still dirty in a CPU cache (DRAM still holding the old ones, k[1] >= 48 of 64
        // lines) when the GPU copies S. int-150 found every line already written back once (d0/64) while both directions were right
        // (r1024/0 w1024/1024): the precondition, not the snoop, had failed, and the whole boot ran with per-submission maintenance.
        // So the setup repeats until the lines are seen dirty, up to eight times (attempts in the row), and only then does the GPU copy.
        // uke: up to 32 attempts, then the copy runs anyway (iPadOS kernel 46): the precondition is a measurement, coherence a property of
        // the SoC (M30 proved both directions, M2z never saw a dirty line in 8 attempts and ran the whole boot with per-submission
        // maintenance of every cached BO).
        bool dirty = false;
        for (unsigned attempt = 0; attempt < 32 && !st && !dirty; ++attempt) {
            gCoherenceAttempts = attempt + 1;
            for (unsigned i = 0; i < 1024; ++i) {S[i] = 0x11110000u | i; D[i] = 0; R[i] = 0x33330000u | i; T[i] = 0x44440000u | i;}
            st = NativeAdrenoMaintainOwnedPages(buf, kBytes, NativeAdrenoCleanInvalidate);
            for (unsigned i = 0; i < 1024; ++i) S[i] = 0x22220000u | i;
            __asm__ volatile("dsb sy" ::: "memory");
            k[1] = 0;
            if (!st && dramPage(phys[0], words)) for (unsigned i = 0; i < 1024; i += 16) k[1] += words[i] == (0x11110000u | i);
            dirty = k[1] >= 48;
        }
        if (!st) {
            k[0] = 4;
            if (gpuCopyPage(kIova, kIova + 4096) && dramPage(phys[1], words)) {
                k[0] = 5;
                for (unsigned i = 0; i < 1024; ++i) {k[2] += words[i] == (0x22220000u | i); k[3] += words[i] == (0x11110000u | i);}
            }
        }
        // write direction: T written back and kept (clean, resident), then read so its lines are present when the GPU writes
        if (!st && k[0] == 5) st = NativeAdrenoMaintainOwnedPages(const_cast<uint32_t *>(T), 4096, NativeAdrenoClean);
        uint32_t touch = 0;
        for (unsigned i = 0; i < 1024; ++i) touch += T[i];
        __asm__ volatile("dsb sy" ::: "memory");
        if (!st && k[0] == 5 && gpuCopyPage(kIova + 8192, kIova + 12288)) {
            k[0] = 6;
            for (unsigned i = 0; i < 1024; ++i) k[4] += T[i] == (0x33330000u | i);
            if (dramPage(phys[3], words)) for (unsigned i = 0; i < 1024; ++i) k[5] += words[i] == (0x33330000u | i);
        }
        (void)touch;   /* the loads are volatile; the sum only keeps them one expression */
        // Without the dirty precondition the read copy proves nothing about snooping (DRAM already held the words), so the decision then
        // rests on the write direction, as iPadOS kernel 46 did ("on (read unproven)").
        pass = k[0] == 6 && k[2] == 1024 && k[4] == 1024 && k[5] == 1024;
        gCoherenceReadUnproven = pass && k[1] < 48;
    }
    k[6] = uint32_t(st);
    if (handle) (void)vm->unmap(handle);
    // Whatever the result, no line of these pages stays in a CPU cache (a stale clean copy would outlive the free).
    if (buf) (void)NativeAdrenoMaintainOwnedPages(buf, kBytes, NativeAdrenoCleanInvalidate);
    (void)mem.release();
    if (buf) IOFreeAligned(buf, kBytes);
    k[7] = pass;
    native_adreno_io_coherent = pass ? 1 : 0;
    // The walk proof needs the data path proved (it reads the copy through it); sheng-gpu-walk=0 keeps every table page cleaned.
    unsigned walk = 1;
    PE_parse_boot_argn("sheng-gpu-walk", &walk, sizeof walk);
    native_adreno_walk_coherent[0] = pass && walk && walkProbe(vm) ? 1 : 0;
    snprintf(native_gpu_coherence_row, sizeof native_gpu_coherence_row, "H d%u/64 a%u r%u/%u w%u/%u s%x k%u -> %s", k[1], gCoherenceAttempts,
             k[2], k[3], k[4], k[5], k[6], k[0], pass ? (gCoherenceReadUnproven ? "on (read unproven)" : "on") : "off");
    IOLog("MuyuGpu: %s | %s (io_coherent=%u walk=%u)\n", native_gpu_coherence_row, native_gpu_walk_row,
          unsigned(native_adreno_io_coherent), unsigned(native_adreno_walk_coherent[0]));
}
// qcom_scm_set_gpu_smmu_aperture(0): the secure world opens the CP's aperture to the GPU's context bank 0, so CP_SMMU_TABLE_UPDATE in
// the ring can switch the bank's page table (per-process GPU address spaces, NativeAdrenoSubmit table mode 2). Asked first whether the
// call exists (QCOM_SCM_INFO_IS_CALL_AVAIL). native_adreno_cp_aperture: [0] availability (x1, or 0x80000000|x0 on error), [1] the call's x0.
extern "C" volatile uint32_t native_adreno_cp_aperture[4];
void openCpAperture() {
    // ARM_SMCCC_CALL_VAL(STD, SMC_64, OWNER_SIP, svc << 8 | cmd): SVC_INFO 0x06 / IS_CALL_AVAIL 0x01, SVC_MP 0x0c / CP_SMMU_APERTURE_ID 0x1b.
    const ScmRes avail = scmCall(0x42000601u, 1, 0x02000000u | (0x0cu << 8) | 0x1bu, 0, 0);
    native_adreno_cp_aperture[0] = avail.a0 ? 0x80000000u | uint32_t(avail.a0) : uint32_t(avail.a1);
    if (avail.a0 || !avail.a1) {native_adreno_cp_aperture[1] = 0xffffffffu; return;}
    // args[0] = 0xffff0000 | QCOM_SCM_CP_APERTURE_REG (0) << 8 | context bank; the other three 0xffffffff. ARGS(4), all values.
    const ScmRes r = scmCall(0x42000c1bu, 4, 0xffff0000u | (0u << 8) | 0u, 0xffffffffu, 0xffffffffu, 0xffffffffu);
    native_adreno_cp_aperture[1] = uint32_t(r.a0);
}
void publishAndWrapperTest(bool rounds) {
    char row[64];
    if (!native_adreno_publish || !native_adreno_published_service || !native_adreno_publish_stats) {setRow(5, "P nolink"); return;}
    NativeAdrenoVm *vm = NativeAdrenoGpuContextVm ? NativeAdrenoGpuContextVm() : nullptr;
    const NativeAdrenoRingClock clock{nullptr, ringNow, ringIdle, &gIrqCount, waitIrqChange};
    // userClientTest attaches the submit object; with the self-tests skipped it still has to be attached before a client opens.
    if (vm) gSubmit.attach(vm, &gRing);
    // The CP's switch between the two rings, when the board asked for it: the trigger registers through the GPU's window and the GMU's
    // keepalive vote, each ring's record and SMMU info page (their GPU addresses and CPU mappings), and the clock the switches are
    // timed with.
    if (vm && gPreemptWanted) {
        if (gIfpcWanted && !gIfpcOobLock) gIfpcOobLock = IOLockAlloc();
        NativeAdrenoSubmit::PreemptSetup setup{};
        setup.io = NativeAdrenoPreemptIo{
            nullptr, preemptWrite, ringRead, ringBarrier, nullptr, gmuWrAt, gmuRdAt,
            nullptr, gIfpcWanted ? boardOobAcquire : nullptr, gIfpcWanted ? boardOobRelease : nullptr
        };
        setup.pages.record[0] = gGpuBuffers[5].iova; setup.pages.record[1] = gGpuBuffers[6].iova;
        setup.pages.smmu_info[0] = gGpuBuffers[7].iova; setup.pages.smmu_info[1] = gGpuBuffers[8].iova;
        setup.pages.record_cpu[0] = const_cast<uint8_t *>(gGpuCpu[5]); setup.pages.record_cpu[1] = const_cast<uint8_t *>(gGpuCpu[6]);
        setup.pages.smmu_cpu[0] = const_cast<uint8_t *>(gGpuCpu[7]); setup.pages.smmu_cpu[1] = const_cast<uint8_t *>(gGpuCpu[8]);
        setup.now = ringNow; setup.clock = nullptr; setup.mode = gPreemptMode;
        const IOReturn on = gSubmit.setPreemption(&gRing, &gRing1, setup, true);
        native_gpu_preempt[0] = uint32_t(on);
    }
    native_adreno_dram_read32 = dramRead32;
    native_adreno_cached_read32 = cachedRead32;
    native_adreno_line_audit = lineAudit;
    coherenceProbe(vm);
    const IOReturn timer = gTimer.attach(&gTimerGmuIo, NativeAdrenoTimeGmu);
    {unsigned wc = 1; PE_parse_boot_argn("sheng-gpu-wc", &wc, sizeof wc); native_adreno_wc_enabled = wc ? 1 : 0;}
    openCpAperture();
    const unsigned ias = NativeAdrenoGpuContextInputBits ? NativeAdrenoGpuContextInputBits() : 0;
    gDeviceInfo.va_size = ias > 32 ? (1ull << ias) - GpuClientVaStart : 0;
    const IOReturn published = native_adreno_publish(vm, &gSubmit, &gRing, &clock, timer ? nullptr : &gTimer, &gDeviceInfo, ias, 40);
    IOService *svc = published ? nullptr : native_adreno_published_service();
    int ok = 0, n = 0, errAt = -1, v1 = -1, v2 = -1;
    IOReturn err = 0;
    uint32_t memStatus = 0;
    if (svc && rounds) {
        v1 = wrapperRound(svc, ok, n, err, errAt, memStatus);
        v2 = wrapperRound(svc, ok, n, err, errAt, memStatus);   // the slot must recycle; the IOVAs were unmapped by the close
    }
    uint32_t closed = 0;
    const uint32_t opened = native_adreno_publish_stats(&closed);
    // P s<publish IOReturn> w<steps ok>/<steps> e<first error>@<step> v<r1>/<r2 dwords of 4> m<clientMemoryForType> o<opened>/<closed>
    snprintf(row, sizeof row, "P s%x w%d/%d e%x@%d v%d/%d m%x o%u/%u s%x", unsigned(published), ok, n, unsigned(err), errAt, v1, v2,
             memStatus, opened, closed, gpuFsr());
    setRow(5, rounds ? row : "P published (rounds skipped)");
    uint64_t pubNs = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &pubNs);
    IOLog("MuyuGpu: publish=%#x at %llu ms (ttbr_mode=%u aperture=%#x/%#x/%#x flags=%#x)\n",
          unsigned(published), (unsigned long long)(pubNs / 1000000ull),
          unsigned(native_adreno_cp_aperture[3]), unsigned(native_adreno_cp_aperture[0]),
          unsigned(native_adreno_cp_aperture[1]), unsigned(native_adreno_cp_aperture[2]),
          unsigned(gDeviceInfo.flags));
}
// sheng-gpu-metal=1 publishes the Adreno accelerator for the original Metal discovery (the plugin bundle itself arrives through the
// boot-time addon mount, sheng-gpu-addon=1, and the trust cache). sheng-gpu-selftest=1 runs the kernel-driven user-client tests that
// int-024..031 already qualified, which frees the diagnostic rows for the plugin's own result.
unsigned bootArg(const char *name, unsigned fallback) {
    unsigned value = fallback;
    PE_parse_boot_argn(name, &value, sizeof value);
    return value;
}
#if !defined(TARGET_OS_OSX) || !TARGET_OS_OSX
volatile uint32_t gMetalStage = 0, gMetalRegistered = 0;
volatile int gMetalKext = -99, gMetalStatus = 0;
// Stages: 1 kext load attempted, 2 parent metaclass found, 3 own class registered, 4 object created and initialised, 5 published.
void publishMetal() {
    gMetalStage = 1;
    if (!native_adreno_accelerator_static_init || !native_adreno_accelerator_allocate || !native_adreno_accelerator_instance_size) {
        gMetalStatus = kIOReturnUnsupported;
        return;
    }
    gMetalKext = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily");
    if (gMetalKext) {gMetalStatus = gMetalKext; return;}
    const OSSymbol *name = OSSymbol::withCString("IOAcceleratorES");
    const OSMetaClass *parent = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    OSSafeReleaseNULL(name);
    if (!parent || parent->getClassSize() != 136) {gMetalStatus = kIOReturnNotFound; return;}
    gMetalStage = 2;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {gMetalStatus = kIOReturnNoResources; return;}
    native_adreno_accelerator_static_init();
    gMetalStatus = OSMetaClass::postModLoad(handle);
    if (gMetalStatus) return;
    if (native_adreno_accelerator_instance_size() != 136) {gMetalStatus = kIOReturnInvalid; return;}
    gMetalStage = 3;
    IOService *accelerator = native_adreno_accelerator_allocate();
    if (!accelerator) {gMetalStatus = kIOReturnNoMemory; return;}
    if (!accelerator->init()) {accelerator->release(); gMetalStatus = kIOReturnError; return;}
    // The two keys the original _MTLRegisterDevices helper reads. The plugin name is ours: the bundle exists only through the
    // addon mount, and no Apple device identity (gpu,t8011 and the like) is claimed.
    accelerator->setProperty("MetalPluginName", "NativeAdrenoMetal");
    // Every process that opens this accelerator gets it in place of the sandbox verdict ("*", patches/xnu/zzw-native-adreno-sandbox-grant.patch):
    // the original profiles name no class of this driver, and any Metal client (the wallpaper's poster extensions, widgets, icons) runs the plugin.
    accelerator->setProperty("NativeSandboxGrantProcess", "*");
    accelerator->setProperty("MetalPluginClassName", "NativeAdrenoMetalDevice");
    gMetalStage = 4;
    if (!accelerator->attach(IOService::getPlatform())) {accelerator->release(); gMetalStatus = kIOReturnNotAttached; return;}
    accelerator->registerService();
    gMetalRegistered = 1;
    gMetalStage = 5;
}
// Rows refreshed by the heartbeat thread: 6 = the stage chain, 7 = who reached the driver, 5 = the plugin's own report.
// M a<addon stage>.<status> k<kext load> s<publish stage>/<status> r<registered>
// D o<opened>/<busy>/<closed> p<property reads> <latest reader>><latest opener>   R<plugin report>
// Is the launchd job's process alive? proc_iterate over every process, looking for the daemon by name (12 characters, "adrenoprobed").
volatile uint32_t gProcTotal, gDaemonSeen, gDaemonAlive, gDaemonPid;
int scanProcess(void *proc, void *) {
    gProcTotal = gProcTotal + 1;
    const char *name = proc_name_address(proc);
    if (name && !strncmp(name, "adrenoprobed", 12)) {gDaemonAlive = 1; gDaemonSeen = 1; gDaemonPid = gDaemonPid + 1;}   // pid not read: the header's proc_pid prototype differs
    return 0;   // PROC_RETURNED: keep iterating
}
void metalRows() {
    if (!gMetalStage && !native_gpu_addon_stage) return;
    char row[64];
    const NativeAdrenoMetalDiagView &d = native_adreno_metal_diag;
    gProcTotal = 0;
    gDaemonAlive = 0;
    proc_iterate(1 /* PROC_ALLPROCLIST */, scanProcess, nullptr, nullptr, nullptr);
    // Row 6: both overlay mounts (stage.status; 5 = mounted and our own file visible), IOGPUFamily load, publication stage, plugin opens
    // granted/refused/closed, MetalPluginName reads, and the daemon process: d<ever seen><alive now>:<pid> of <process count>.
    snprintf(row, sizeof row, "M a%d.%x/%d.%x k%x s%u/%x r%u o%u/%u/%u n%u d%u%u:%u/%u", native_gpu_addon_stage,
             unsigned(native_gpu_addon_status), native_gpu_addon2_stage, unsigned(native_gpu_addon2_status), unsigned(gMetalKext),
             gMetalStage, unsigned(gMetalStatus), gMetalRegistered, d.opens, d.busy, d.closes, d.name_reads, gDaemonSeen, gDaemonAlive,
             gDaemonPid, gProcTotal);
    setRow(6, row);
    // Row 7: the plugin's progress markers (open types 0x4147xxxx), oldest first: 1 started, 2 symbols, 3 opened, 1xxx probe
    // (xxx admitted selectors), 2000/2001 mailbox failed/ok, 3xxx step xxx done, 4xxx step failed (xxx = status), 5xxx reported;
    // after 4F01 the two halves of the failed open's kern_return_t.
    char tail[48] = {};
    const unsigned total = d.marks_total, shown = total < 7 ? total : 7;
    size_t at = 0;
    for (unsigned i = 0; i < shown && at < sizeof tail - 6; ++i)
        at += snprintf(tail + at, sizeof tail - at, " %x", d.marks[(total - shown + i) & 15]);
    snprintf(row, sizeof row, "K%u%s", total, tail);
    setRow(7, row);
    // GPU7/GPU8 (wide): the raw test's report line and the Turnip phase's line (T result or W watchdog sample).
    if (d.report[0]) snprintf(boot_progress_ext_wide[0], sizeof boot_progress_ext_wide[0], "R %.63s", d.report);
    if (d.report2[0]) snprintf(boot_progress_ext_wide[1], sizeof boot_progress_ext_wide[1], "%.63s", d.report2);
    {
        // Row 5: the newest four IOServiceOpen attempts as <process><P plugin type|F other type><MACF result of the sandbox>; 0 = admitted.
        char list[48] = {};
        const unsigned count = native_adreno_open_log_count, show = count < 1 ? count : 1;   // one, so the call counters fit the 47 columns
        size_t used = 0;
        for (unsigned i = 0; i < show && used < sizeof list - 12; ++i) {
            const NativeAdrenoOpenRecordView &r = native_adreno_open_log[(count - 1 - i) & 7];
            used += snprintf(list + used, sizeof list - used, " %.6s%c%x", r.name, r.foreign ? 'F' : 'P', r.macf);
        }
        // ... a<attach> x<selectors that reached the driver> c<calls done> f<method running now + 1, 0 = none> l<last method>/<its status>
        // ... c<calls done> f<method running now + 1> l<last method>/<status> g<stage reached in the free/unmap path: 1-4 freeBo, 10-14 VM unmap, 30-34 release>
        snprintf(row, sizeof row, "S%s x%u c%u f%u l%u/%x g%u u%u", list, d.ext_entries, d.calls, d.inflight, d.last_selector,
                 d.last_status & 0xfff, native_adreno_trace_stage, d.forced_unmaps);
        setRow(5, row);
    }
}
#endif
// Exec observer: every successful exec is announced to kauth fileop listeners after the image was activated (code signature accepted).
// This shows whether launchd ever started the owner job /private/var/ngpu/bin/adrenoprobed, and the last few programs it started.
extern "C" void *kauth_listen_scope(const char *identifier,
    int (*callback)(void *cred, void *idata, unsigned action, uintptr_t arg0, uintptr_t arg1, uintptr_t arg2, uintptr_t arg3), void *idata);
extern "C" const char *vnode_getname(void *vp);
extern "C" void vnode_putname(const char *name);
volatile uint32_t gExecTotal, gExecDaemon;
char gExecNames[6][9];
volatile void *gExecListener;
int execObserver(void *, void *, unsigned action, uintptr_t vnode, uintptr_t, uintptr_t, uintptr_t) {
    if (action != 6 /* KAUTH_FILEOP_EXEC */ || !vnode) return 3;   // KAUTH_RESULT_DEFER
    const char *name = vnode_getname(reinterpret_cast<void *>(vnode));
    const uint32_t idx = __atomic_fetch_add(&gExecTotal, 1u, __ATOMIC_RELAXED);
    if (name) {
        if (!strncmp(name, "adrenoprobed", 12)) __atomic_add_fetch(&gExecDaemon, 1u, __ATOMIC_RELAXED);
        const uint32_t slot = idx % 6;
        strlcpy(gExecNames[slot], name, sizeof gExecNames[slot]);
        vnode_putname(name);
    }
    return 3;
}
// Vnode authorization observer, from the first moment of the probe thread: names the files the boot chain touches before any process can report.
// e: execute authorizations of adrenoprobed (an exec attempt, before the code signature check), p: any access to our job plist / the shadowed bluetoothd /
// iomfb_fdr_loader plists (did launchd read them), b: accesses to the plugin binary NativeAdrenoMetal / the original AGXMetalA10 binary, with the
// name of the last process that touched the plugin binary.
extern "C" void proc_selfname(char *buf, int size);
volatile uint32_t gVnE, gVnAny, gVnPlist[3], gVnPlugin, gVnOriginal, gVnBundle;
char gVnPluginProc[17], gVnPlistProc[17];
volatile void *gVnodeListener;
int vnodeObserver(void *, void *, unsigned action, uintptr_t, uintptr_t vnode, uintptr_t, uintptr_t) {
    if (!vnode) return 3;
    const char *name = vnode_getname(reinterpret_cast<void *>(vnode));
    if (!name) return 3;
    switch (name[0]) {
    case 'a':
        if (!strcmp(name, "adrenoprobed")) {
            __atomic_add_fetch(&gVnAny, 1u, __ATOMIC_RELAXED);
            if (action & 4 /* KAUTH_VNODE_EXECUTE */) __atomic_add_fetch(&gVnE, 1u, __ATOMIC_RELAXED);
        } else if (!strcmp(name, "AGXMetalA10")) __atomic_add_fetch(&gVnOriginal, 1u, __ATOMIC_RELAXED);
        break;
    case 'A':
        if (!strcmp(name, "AGXMetalA10")) __atomic_add_fetch(&gVnOriginal, 1u, __ATOMIC_RELAXED);
        break;
    case 'o':
        if (!strcmp(name, "org.blu-sharky.adrenoprobed.plist")) {__atomic_add_fetch(&gVnPlist[0], 1u, __ATOMIC_RELAXED); proc_selfname(gVnPlistProc, sizeof gVnPlistProc - 1);}
        break;
    case 'c':
        if (!strcmp(name, "com.apple.bluetoothd.plist")) {__atomic_add_fetch(&gVnPlist[1], 1u, __ATOMIC_RELAXED); proc_selfname(gVnPlistProc, sizeof gVnPlistProc - 1);}
        else if (!strcmp(name, "com.apple.iomfb_fdr_loader.plist")) {__atomic_add_fetch(&gVnPlist[2], 1u, __ATOMIC_RELAXED); proc_selfname(gVnPlistProc, sizeof gVnPlistProc - 1);}
        break;
    case 'N':
        if (!strcmp(name, "NativeAdrenoMetal")) {
            __atomic_add_fetch(&gVnPlugin, 1u, __ATOMIC_RELAXED);
            proc_selfname(gVnPluginProc, sizeof gVnPluginProc - 1);
        } else if (!strcmp(name, "NativeAdrenoMetal.bundle")) __atomic_add_fetch(&gVnBundle, 1u, __ATOMIC_RELAXED);
        break;
    default:
        break;
    }
    vnode_putname(name);
    return 3;
}
void registerExecObserver() {
    if (!bootArg("sheng-gpu-diag", 0)) return;
    if (!gExecListener) gExecListener = kauth_listen_scope("com.apple.kauth.fileop", execObserver, nullptr);
    if (!gVnodeListener) gVnodeListener = kauth_listen_scope("com.apple.kauth.vnode", vnodeObserver, nullptr);
}
// Does the interrupt controller deliver SGI 0 between cores? The kernel sends IPIs through ArmCpu::signalCPU, but every boot page has shown
// ipi=0 received, and the restartable-ranges panic (a thread waiting for an IPI acknowledgement) says delivery may be broken. This sends
// one SGI from this core to each other core with the same ICC_SGI1R_EL1 encoding signalCPU uses and counts what arrives. Row 2:
// IPI k<sent by the kernel> t<self-test sent> r<received in total> m<cores that answered, bit = core index>
extern "C" unsigned int processor_avail_count;
extern "C" volatile uint32_t armcpu_smp_running;
volatile unsigned gIpiRuns;
// Self-SGI probe (system registers only): row 2 ends with s<cores that ran a probe> p<INTIDs 0..15 that became pending as Group 1>/<as Group 0>,
// accumulated over every IPI test run. Row 3 is the boot core's GIC readback after enabling: g<IGROUPR0> e<ISENABLER0> c<GICD_CTLR> t<GICD_TYPER>
// m<IGRPMODR0> and the ICC registers of the last probing core P<PMR> I<IGRPEN1> S<SRE> C<CTLR> R<RPR>.
unsigned gSelfTried, gSelfPend1, gSelfPend0;
uint64_t gSelfLast[10];
void selfProbe() {
    for (unsigned i = 0; i < 8; ++i) {
        uint64_t out[10] = {};
        armcpu_sgi_selfprobe(out);
        gSelfTried |= 1u << unsigned((out[0] >> 8) & 7);
        gSelfPend1 |= unsigned(out[1]); gSelfPend0 |= unsigned(out[2]);
        for (unsigned k = 0; k < 10; ++k) gSelfLast[k] = out[k];
        IOSleep(25);
    }
}
void gicRow() {
    char row[64];
    // L e<execute authorizations>/<any access of adrenoprobed> p<our plist>/<bluetoothd plist>/<fdr plist reads> b<plugin binary>/<original AGXMetalA10> B<bundle dir> <last plugin toucher>
    snprintf(row, sizeof row, "L e%u/%u p%u/%u/%u %.6s b%u/%u B%u %.6s", gVnE, gVnAny, gVnPlist[0], gVnPlist[1], gVnPlist[2], gVnPlistProc,
             gVnPlugin, gVnOriginal, gVnBundle, gVnPluginProc);
    setRow(3, row);
}
void ipiSelfTest() {
    unsigned mask = 0;
    for (unsigned cpu = 0; cpu < 8; ++cpu) {
        const uint64_t received = armcpu_ipi_interrupts;
        armcpu_ipi_selftest(uint64_t(cpu) << 8);
        for (unsigned wait = 0; wait < 20 && armcpu_ipi_interrupts == received; ++wait) IOSleep(1);
        if (armcpu_ipi_interrupts != received) mask |= 1u << cpu;
    }
    char row[64];
    gIpiRuns = gIpiRuns + 1;
    // Row 2: IPI r<received> m<cores that answered> #<round> X<execs> a<adrenoprobed execs> s<tried> p<pending G1>/<pending G0>
    snprintf(row, sizeof row, "IPI k%llu r%llu m%x #%u X%u a%u", (unsigned long long)armcpu_ipi_sent, (unsigned long long)armcpu_ipi_interrupts, mask,
             gIpiRuns, gExecTotal, gExecDaemon);
    setRow(2, row);
    selfProbe();
    snprintf(row, sizeof row, "IPI k%llu r%llu m%x #%u X%u a%u p%x/%x", (unsigned long long)armcpu_ipi_sent, (unsigned long long)armcpu_ipi_interrupts,
             mask, gIpiRuns, gExecTotal, gExecDaemon, gSelfPend1, gSelfPend0);
    setRow(2, row);
    gicRow();
}
void startHeartbeatThread();
void startGpuDcvs();
static uint32_t gFixedPerformance; // nonzero only after mode 9 bring-up without DCVS

// SM8635 (cliffs / muyu) LLCC controller (`qcom,llcc-v50`), wired through freestanding MuyuGpuLlcc.h.
static volatile uint32_t gSm8635GpuLlccActive = 0;
static volatile uint32_t gSm8635GpuHtwLlccActive = 0;
static volatile uint32_t gSm8635ScacheApplied = 0;
static bool gSm8635LlccProbedOnce = false;
static bool gSm8635LlccDone = false;
static muyu_gpu_llcc::Telemetry gSm8635LlccTel{};
extern "C" { volatile uint32_t native_gpu_llcc[16]; }

struct Sm8635LlccIoCtx {
    volatile uint32_t *bank0Regs = nullptr;
    volatile uint32_t *bcastRegs = nullptr;
};

static int llccReadBank0(void *cookie, uint32_t off, uint32_t *out) {
    auto *c = static_cast<Sm8635LlccIoCtx *>(cookie);
    if (!c || !c->bank0Regs || !out || (off & 3u) || off >= muyu_gpu_llcc::kBank0CommonSize) return -1;
    *out = c->bank0Regs[off >> 2];
    return 0;
}
static int llccReadBcast(void *cookie, uint32_t off, uint32_t *out) {
    auto *c = static_cast<Sm8635LlccIoCtx *>(cookie);
    if (!c || !c->bcastRegs || (off & 3u) || off >= muyu_gpu_llcc::kBroadcastSize || !out) return -1;
    *out = c->bcastRegs[off >> 2];
    return 0;
}
static int llccWriteBcast(void *cookie, uint32_t off, uint32_t val) {
    auto *c = static_cast<Sm8635LlccIoCtx *>(cookie);
    if (!c || !c->bcastRegs || (off & 3u) || off >= muyu_gpu_llcc::kBroadcastSize) return -1;
    c->bcastRegs[off >> 2] = val;
    return 0;
}
static int llccReadGpu(void *, uint32_t reg, uint32_t *out) {
    return gColdDevice.io.read32(gColdDevice.io.cookie, ShengGmuGpu, size_t(reg) * 4, out);
}
static int llccWriteGpu(void *, uint32_t reg, uint32_t val) {
    return gColdDevice.io.write32(gColdDevice.io.cookie, ShengGmuGpu, size_t(reg) * 4, val);
}
static void llccBarrier(void *) { __asm__ volatile("dsb sy" ::: "memory"); }
static void llccDelayUs(void *, uint32_t us) { IODelay(us); }

// The progress thread only samples into a private snapshot. It cannot publish
// completion, change activation state, or overwrite the GBIF readback.
static void runSm8635Llcc(bool readonly) {
    unsigned rawMode = 3u;
    PE_parse_boot_argn("muyu-gpu-llcc", &rawMode, sizeof rawMode);
    unsigned mode = muyu_gpu_dcvs::resolveLlccBootMode(rawMode);
    if (readonly) {
        if (!mode || __atomic_load_n(&gSm8635LlccDone, __ATOMIC_ACQUIRE)) return;
        mode = 2u;
    }
    if (mode == 0u) {
        if (!readonly && !gSm8635LlccProbedOnce) {
            gSm8635LlccProbedOnce = true;
            gSm8635LlccTel = muyu_gpu_llcc::Telemetry{};
            muyu_gpu_llcc::exportTelemetryWords(gSm8635LlccTel, native_gpu_llcc);
            IOLog("MuyuGpu: SM8635 LLCC disabled via muyu-gpu-llcc=%u\n", rawMode);
        }
        __atomic_store_n(&gSm8635GpuHtwLlccActive, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gSm8635GpuLlccActive, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gSm8635LlccDone, true, __ATOMIC_RELEASE);
        return;
    }
    if (__atomic_load_n(&gSm8635LlccDone, __ATOMIC_ACQUIRE)) return;

    const vm_offset_t bank0Va = ml_io_map_unmappable(muyu_gpu_llcc::kBank0CommonPhys, muyu_gpu_llcc::kBank0CommonSize, 0x7 /* VM_WIMG_IO */);
    const vm_offset_t bcastVa = ml_io_map_unmappable(muyu_gpu_llcc::kBroadcastPhys, muyu_gpu_llcc::kBroadcastSize, 0x7 /* VM_WIMG_IO */);
    if (!bank0Va || !bcastVa) {
        if (!readonly && !gSm8635LlccProbedOnce) {
            gSm8635LlccProbedOnce = true;
            IOLog("MuyuGpu: SM8635 LLCC map failed (bank0=%p bcast=%p)\n", (void *)bank0Va, (void *)bcastVa);
        }
        if (bcastVa) ioUnmap(bcastVa, muyu_gpu_llcc::kBroadcastSize);
        if (bank0Va) ioUnmap(bank0Va, muyu_gpu_llcc::kBank0CommonSize);
        return;
    }

    Sm8635LlccIoCtx ctx{
        reinterpret_cast<volatile uint32_t *>(bank0Va),
        reinterpret_cast<volatile uint32_t *>(bcastVa),
    };
    const muyu_gpu_llcc::Ops ops{llccReadBank0, llccReadBcast, llccWriteBcast, nullptr, nullptr, llccBarrier, llccDelayUs};
    muyu_gpu_llcc::Telemetry tel{};
    const bool ok = muyu_gpu_llcc::initAndActivate(mode, &ops, &ctx, &tel);
    if (readonly) {
        IOLog("MuyuGpu: LLCC read-only snapshot mode=%u ok=%u\n", tel.mode, unsigned(ok));
        ioUnmap(bcastVa, muyu_gpu_llcc::kBroadcastSize);
        ioUnmap(bank0Va, muyu_gpu_llcc::kBank0CommonSize);
        return;
    }
    gSm8635LlccTel = tel;
    muyu_gpu_llcc::exportTelemetryWords(gSm8635LlccTel, native_gpu_llcc);

    if (!readonly && !gSm8635LlccProbedOnce) {
        gSm8635LlccProbedOnce = true;
        IOLog("MuyuGpu: SM8635 LLCC %s (arg=%u mode=%u hwinfo=%#x status0=%#x banks=%u dis_cap=%#x wr=%#x/%#x)\n",
              mode == 3u ? "v50-init" : (mode == 2u ? "ro-probe" : "activate"),
              rawMode, mode, tel.hwInfo, tel.status0, tel.numBanks, tel.disCap, tel.wrBefore, tel.wrCacheBefore);
        if (mode == 3u) {
            if (tel.numBanks < 1u || tel.numBanks > 4u) {
                IOLog("MuyuGpu: SM8635 LLCC v50-init refused (invalid banks=%u)\n", tel.numBanks);
            } else {
                IOLog("MuyuGpu: SM8635 LLCC v50 activate (banks=%u): scid1=%s(%#x->%#x) scid9=%s(%#x->%#x) scid11=%s(%#x->%#x) scid18=%s(%#x->%#x) scid31=%s(%#x->%#x) scid12(a0=%#x a1=%#x a2=%#x) wr=%#x/%#x verify=%u/%u\n",
                      tel.numBanks,
                      tel.scid1Ok ? "ok" : "fail", tel.scidBefore[0], tel.scidAfter[0],
                      tel.scid9Ok ? "ok" : "fail", tel.scidBefore[1], tel.scidAfter[1],
                      tel.scid11Ok ? "ok" : "fail", tel.scidBefore[2], tel.scidAfter[2],
                      tel.scid18Ok ? "ok" : "fail", tel.scidBefore[4], tel.scidAfter[4],
                      tel.scid31Ok ? "ok" : "fail", tel.scidBefore[5], tel.scidAfter[5],
                      tel.scid12Attr[0], tel.scid12Attr[1], tel.scid12Attr[2],
                      tel.wrAfter, tel.wrCacheAfter,
                      tel.attrReadbackOk ? 1u : 0u, tel.wrReadbackOk ? 1u : 0u);
            }
        }
    }
    const bool enableGpu = ok && (mode == 3u);
    __atomic_store_n(&gSm8635GpuHtwLlccActive, (enableGpu && tel.scid11Ok) ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gSm8635GpuLlccActive, (enableGpu && tel.scid9Ok) ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gSm8635LlccDone, true, __ATOMIC_RELEASE);

    ioUnmap(bcastVa, muyu_gpu_llcc::kBroadcastSize);
    ioUnmap(bank0Va, muyu_gpu_llcc::kBank0CommonSize);
}

static void probeAndActivateSm8635Llcc() {
    runSm8635Llcc(false);
}

// Re-check SM8635 LLCC v50 6-slice activation (SCIDs 1, 9, 11, 18, 31 + ISLAND1=12 attrs) after s2idle
// (`llcc-off` collapse confirmed by live SM8635 FDT `cap-based-alloc-and-pwr-collapse`).
// Zero MMIO writes when slices stayed intact; idempotently re-activates via verified v50 regs if cleared.
static void reverifySm8635LlccAfterColdRestart() {
    unsigned rawMode = 3u;
    PE_parse_boot_argn("muyu-gpu-llcc", &rawMode, sizeof rawMode);
    const unsigned mode = muyu_gpu_dcvs::resolveLlccBootMode(rawMode);
    if (mode != 3u) return;

    const vm_offset_t bank0Va = ml_io_map_unmappable(muyu_gpu_llcc::kBank0CommonPhys, muyu_gpu_llcc::kBank0CommonSize, 0x7 /* VM_WIMG_IO */);
    const vm_offset_t bcastVa = ml_io_map_unmappable(muyu_gpu_llcc::kBroadcastPhys, muyu_gpu_llcc::kBroadcastSize, 0x7 /* VM_WIMG_IO */);
    if (!bank0Va || !bcastVa) {
        if (bcastVa) ioUnmap(bcastVa, muyu_gpu_llcc::kBroadcastSize);
        if (bank0Va) ioUnmap(bank0Va, muyu_gpu_llcc::kBank0CommonSize);
        return;
    }

    Sm8635LlccIoCtx ctx{
        reinterpret_cast<volatile uint32_t *>(bank0Va),
        reinterpret_cast<volatile uint32_t *>(bcastVa),
    };
    const muyu_gpu_llcc::Ops ops{llccReadBank0, llccReadBcast, llccWriteBcast, nullptr, nullptr, llccBarrier, llccDelayUs};
    muyu_gpu_llcc::Telemetry tel{};
    bool reactivated = false;
    const bool ok = muyu_gpu_llcc::reverifyAndReactivate(mode, &ops, &ctx, &tel, &reactivated);
    gSm8635LlccTel = tel;
    muyu_gpu_llcc::exportTelemetryWords(gSm8635LlccTel, native_gpu_llcc);
    __atomic_store_n(&gSm8635GpuHtwLlccActive, (ok && tel.scid11Ok) ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gSm8635GpuLlccActive, (ok && tel.scid9Ok) ? 1u : 0u, __ATOMIC_RELEASE);
    if (reactivated || !ok) {
        IOLog("MuyuGpu: pm cold-restart LLCC v50 %s (arg=%u mode=%u ok=%u scid1=%#x->%#x scid9=%#x->%#x scid11=%#x->%#x scid18=%#x->%#x scid31=%#x->%#x)\n",
              ok ? "reactivated" : "reverify-failed", rawMode, mode, unsigned(ok),
              tel.scidBefore[0], tel.scidAfter[0],
              tel.scidBefore[1], tel.scidAfter[1],
              tel.scidBefore[2], tel.scidAfter[2],
              tel.scidBefore[4], tel.scidAfter[4],
              tel.scidBefore[5], tel.scidAfter[5]);
    }
    ioUnmap(bcastVa, muyu_gpu_llcc::kBroadcastSize);
    ioUnmap(bank0Va, muyu_gpu_llcc::kBank0CommonSize);
}

static void applySm8635GbifScacheIfReady() {
    if (!__atomic_load_n(&gSm8635GpuLlccActive, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&gSm8635ScacheApplied, __ATOMIC_ACQUIRE))
        return;
    const muyu_gpu_llcc::Ops ops{nullptr, nullptr, nullptr, llccReadGpu, llccWriteGpu, llccBarrier, llccDelayUs};
    const bool ok = muyu_gpu_llcc::applyGbifScache(&ops, nullptr, &gSm8635LlccTel);
    muyu_gpu_llcc::exportTelemetryWords(gSm8635LlccTel, native_gpu_llcc);
    __atomic_store_n(&gSm8635ScacheApplied, 1u, __ATOMIC_RELEASE);
    IOLog("MuyuGpu: GBIF_SCACHE %s cntl0=%#x(rb=%#x) cntl1=%#x(rb=%#x) (htw=%u actlr=%#x)\n",
          ok ? "enabled" : "mismatch",
          muyu_gpu_llcc::kGbifScacheCntl0Gpu, gSm8635LlccTel.gbifCntl0Rb,
          muyu_gpu_llcc::kGbifScacheCntl1Gpu, gSm8635LlccTel.gbifCntl1Rb,
          __atomic_load_n(&gSm8635GpuHtwLlccActive, __ATOMIC_ACQUIRE) ? 1u : 0u, gActlrSet);
}

static unsigned resolveGpuActiveFloorFromBootArgs(unsigned top, uint32_t *holdMsOut) {
    unsigned perfMode = 0u;
    PE_parse_boot_argn("muyu-thermal-performance", &perfMode, sizeof perfMode);
    unsigned floorArg = 0u;
    const bool hasFloorArg = PE_parse_boot_argn("muyu-gpu-active-floor", &floorArg, sizeof floorArg);
    unsigned holdMs = kMuyuGpuDefaultActiveHoldMs;
    PE_parse_boot_argn("muyu-gpu-active-hold-ms", &holdMs, sizeof holdMs);
    if (holdMs < 16u) holdMs = 16u;
    if (holdMs > 1000u) holdMs = 1000u;
    if (holdMsOut) *holdMsOut = holdMs;
    return muyuGpuResolveActiveFloorLevel(perfMode != 0u, hasFloorArg, floorArg, top);
}

void probeSm8635LlccReadonly() {
    runSm8635Llcc(true);
}

// hw_init (a6xx_gpu.c), A740 branches only, up to CP_SQE_INSTR_BASE; OOB GPU_SET is already held (mode 8). The restart after a hang runs
// it again, as a6xx_recover's msm_gpu_hw_init does.
volatile uint32_t gPmKeepIrqMasked = 0;
void gpuHwInit() {
    __atomic_store_n(&gSm8635ScacheApplied, 0u, __ATOMIC_RELEASE);
    NativeAdrenoTimer::setGmuBaseDelta(0x68000);
    gpuWr(A740_GBIF_HALT, 0); (void)gpuRd(A740_GBIF_HALT);
    gpuWr(A740_RBBM_GBIF_HALT, 0); (void)gpuRd(A740_RBBM_GBIF_HALT);
    gpuWr(A740_RBBM_SECVID_TSB_CNTL, 0);
    gpuWr64(A740_RBBM_SECVID_TSB_TRUSTED_BASE, 0);
    gpuWr(A740_RBBM_SECVID_TSB_TRUSTED_SIZE, 0);
    // a6xx_set_hwcg(true): gmu_cgc_mode 0x00020202, cgc delay 0x10111, hyst 0x5555, then the table unless already on.
    gmuWr(A740_GPU_GMU_AO_GMU_CGC_MODE_CNTL, 0x00020202);
    gmuWr(A740_GPU_GMU_AO_GMU_CGC_DELAY_CNTL, 0x10111);
    gmuWr(A740_GPU_GMU_AO_GMU_CGC_HYST_CNTL, 0x5555);
    if (gpuRd(A740_RBBM_CLOCK_CNTL) != 0x8aa8aa82) {
        for (unsigned i = 0; i < NATIVE_ADRENO_A740_HWCG_COUNT; ++i) gpuWr(NativeAdrenoA740Hwcg[i][0], NativeAdrenoA740Hwcg[i][1]);
        gpuWr(A740_RBBM_CLOCK_CNTL, 0x8aa8aa82);
    }
    // gen7_2_0_gbif_regs (verified from stock msm_kgsl.ko gen7_start for gen7_11_0 / Adreno 735).
    gpuWr(A740_GBIF_QSB_SIDE0, 0x00071620);
    gpuWr(A740_GBIF_QSB_SIDE1, 0x00071620);
    gpuWr(A740_GBIF_QSB_SIDE2, 0x00071620);
    gpuWr(A740_GBIF_QSB_SIDE3, 0x00071620);
    applySm8635GbifScacheIfReady();
    gpuWr(A740_RBBM_GBIF_CLIENT_QOS_CNTL, 0x02120212);
    gmuWr(A740_GMUCX_MRC_GBIF_QOS_CTRL, 0x00000033);
    gpuWr(A740_UCHE_GBIF_GX_CONFIG, 0x10240e0);
    gpuWr(A740_RBBM_PERFCTR_GPU_BUSY_MASKED, 0xffffffff);
    gpuWr64(A740_UCHE_TRAP_BASE, 0x1fffffffff000ull);
    gpuWr64(A740_UCHE_WRITE_THRU_BASE, 0x1fffffffff000ull);
    gpuWr64(A740_UCHE_GMEM_RANGE_MIN, 0x1000000);                    // a740 family: SZ_16M
    gpuWr64(A740_UCHE_GMEM_RANGE_MAX, 0x1000000 + 0x180000 - 1);  // gmem 1.5 MiB (Adreno 735)
    gpuWr(A740_UCHE_CACHE_WAYS, 0x0u);   // aligned with upstream FD735 / PR #91
    gpuWr(A740_CP_AHB_CNTL, 0x1);
    gpuWr(A740_RBBM_PERFCTR_CNTL, 0x1);
    gpuWr(muyu_gpu_gx_clock::kRegCpPerfctrSel13, muyu_gpu_gx_clock::kValCpAlwaysCount);
    gpuWr(A740_RBBM_INTERFACE_HANG_INT_CNTL, (1u << 30) | 0xcfffff);
    gpuWr(A740_UCHE_CLIENT_PF, (1u << 7) | 0x1);
    // a6xx_set_cp_protect: ACCESS_PROT_EN | ACCESS_FAULT_ON_VIOL_EN | LAST_SPAN_INF_RANGE, then a730_protect.
    gpuWr(A740_CP_PROTECT_CNTL, (1u << 0) | (1u << 1) | (1u << 3));
    for (unsigned i = 0; i < NATIVE_ADRENO_A740_PROTECT_COUNT; ++i)
        gpuWr(A740_CP_PROTECT + NativeAdrenoA740Protect[i][0], NativeAdrenoA740Protect[i][1]);
    gpuWr(A740_UCHE_CMDQ_CONFIG, (6u << 16) | (6u << 12) | (9u << 8) | (1u << 3) | (1u << 2) | 2u);
    // hw_apriv: A7XX_BR_APRIVMASK (ICACHE|RBFETCH|RBPRIVLEVEL|RBRPWB|CDREAD|CDWRITE) and A7XX_APRIV_MASK.
    gpuWr(A740_CP_APRIV_CNTL, 0x6f);
    gpuWr(A740_CP_BV_APRIV_CNTL, 0x0f);
    gpuWr(A740_CP_LPAC_APRIV_CNTL, 0x0f);
    // gen7_11_0 (Adreno 735) CP chicken debug bits (verified from stock msm_kgsl.ko gen7_start @ 0x7417c..0x741c8).
    gpuWr(A740_CP_CHICKEN_DBG, 1);
    gpuWr(A740_CP_BV_CHICKEN_DBG, 1);
    gpuWr(A740_CP_LPAC_CHICKEN_DBG, 1);
    gpuWr(A740_RB_CONTEXT_SWITCH_GMEM_SAVE_RESTORE_ENABLE, 1);
    gpuWr(A740_RB_CMP_DBG_ECO_CNTL, gpuRd(A740_RB_CMP_DBG_ECO_CNTL) | (1u << 11));
    // a6xx_set_ubwc_config, sm8550_data: UBWC 4.0 encoder, swizzle levels 2+3, highest bank bit 16 (hbb_lo 3, hbb_hi 0),
    // AMSBC on (>= 3.0), rgb565 predicator on (>= 4.0), min_acc_len_64b off, ubwc_mode off, uavflagprd_inv 2,
    // macrotile mode on.
    gpuWr(A740_RB_NC_MODE_CNTL, (1u << 11) | (1u << 4) | (3u << 1));
    gpuWr(A740_TPL1_NC_MODE_CNTL, 3u << 1);
    gpuWr(A740_SP_NC_MODE_CNTL, (2u << 4) | (3u << 1));
    for (uint32_t pipe = 1; pipe <= 2; ++pipe) {   // PIPE_BR, PIPE_BV
        gpuWr(A740_CP_APERTURE_CNTL_HOST, pipe << 12);
        (void)gpuRd(A740_CP_APERTURE_CNTL_HOST);
        __asm__ volatile("dsb sy" ::: "memory");
        gpuWr(A740_GRAS_NC_MODE_CNTL, 3u << 5);
    }
    gpuWr(A740_CP_APERTURE_CNTL_HOST, 0);           // PIPE_NONE
    (void)gpuRd(A740_CP_APERTURE_CNTL_HOST);
    __asm__ volatile("dsb sy" ::: "memory");
    gpuWr(A740_UCHE_MODE_CNTL, 3u << 21);
    gpuWr(A740_RBBM_NC_MODE_CNTL, 1);
    // A7XX_INT_MASK: bits 1,6,7,8,9,15,17,20,22,23,24,25,28,29.
    // When gPmKeepIrqMasked == 1 (PM cold-restart while GIC SPI 332 & gGpuIrqResetting are gated),
    // keep RBBM_INT_0_MASK == 0 and clear latched status until Machine::resume()/pmSetIrqEnabled(true)
    // restores RBBM_INT_0_MASK and re-enables SPI 332. Otherwise release gGpuIrqResetting right before
    // unmasking so CP_ME_INIT's fence interrupt is serviced normally immediately after gpuHwInit().
    const bool keepIrqMasked = (__atomic_load_n(&gPmKeepIrqMasked, __ATOMIC_ACQUIRE) != 0u);
    if (!keepIrqMasked)
        __atomic_store_n(&gGpuIrqResetting, 0u, __ATOMIC_RELEASE);
    const uint32_t rbbmMask = muyu_gpu_suspend::hwInitRbbmIntMask(keepIrqMasked);
    if (rbbmMask == 0u) {
        gpuWr(A740_RBBM_INT_0_MASK, 0u);
        gpuWr(A740_RBBM_INT_CLEAR_CMD, ~0u);
        (void)gpuRd(A740_RBBM_INT_0_MASK);
        __asm__ volatile("dsb sy" ::: "memory");
    } else {
        gpuWr(A740_RBBM_INT_0_MASK, rbbmMask);
    }
    gpuWr64(A740_CP_SQE_INSTR_BASE, gGpuBuffers[0].iova);
}
// The GPU restart after a hang (NativeAdrenoSubmit::recover, under the publish lock): a6xx_recover's reset for a GPU whose GMU it does
// not power-cycle (the adreno_has_gmu_wrapper branch: GBIF drained including its GX side, RBBM_SW_RESET_CMD asserted for at least
// 100 us, then released) followed by msm_gpu_hw_init's hw_init on the same ring: registers, ring, SQE start, a7xx_cp_init waited
// with a6xx_idle, and CP_SET_SECURE_MODE 0 again when the zap shader was loaded (a6xx_zap_shader_init returns 0 once loaded). The
// GMU keeps running and keeps the OOB GPU_SET vote; its power-collapse cycle needs a GMU stop and warm-boot path the GMU kit does
// not have. [0] restarts, [1] the step a failed one stopped at, [2] its status, [3] RBBM_STATUS after the reset.
extern "C" {uint32_t native_gpu_restart[4];}
volatile uint32_t gGpuPerfConfigured;
volatile uint32_t gGpuRestartEpoch;
IOLock *gDcvsLock;
uint32_t gDcvsWake;
volatile uint32_t gDcvsAtTop;
uint32_t gDeadlineFence;
uint64_t gDeadlineAbs;
volatile uint32_t gDeadlineEventCount = 0;
volatile uint32_t gDcvsPaused = 0;
volatile uint32_t gDcvsInTick = 0;
volatile uint32_t gHeartbeatPaused = 0;
volatile uint32_t gHeartbeatInTick = 0;
volatile uint32_t gGpuStartComplete = 0;
struct GpuAuxReadGuard {
    bool active = gGpuAux.enter();
    ~GpuAuxReadGuard() { if (active) gGpuAux.leave(); }
};
// Boot-persistent last fault-irq snapshot exposed via machdep.muyu_gpu_last_cp_fault so rare
// transient CP faults (e.g. cpi=0x2001 = BIT(0) A6XX_CP_OPCODE_ERROR | BIT(13) A7xx BV replica,
// observed 1x across 5,055 preempts on Z53 with 101 ms clean recovery and 0 SMMU faults; verified
// unrelated to Z53 KMD cache/TLBI changes) remain inspectable after gpuRestart() / dmesg rollover.
static MuyuGpuLastFaultStore gLastFaultStore;

extern "C" void muyu_gpu_last_cp_fault(MuyuGpuLastFaultSnapshot *out) {
    gLastFaultStore.read(out);
}

extern "C" int muyu_gpu_last_cp_fault_string(char *buf, size_t size) {
    if (!buf || !size) return -1;
    MuyuGpuLastFaultSnapshot snap{};
    gLastFaultStore.read(&snap);
    return static_cast<int>(muyuGpuFormatLastFault(snap, buf, size));
}

static void logFaultIrq(thread_call_param_t, thread_call_param_t) {
    const uint32_t cnt = native_gpu_fault_irq[0];
    const uint32_t st = native_gpu_fault_irq[1];
    const uint32_t gx = native_gpu_fault_irq[3];
    const uint32_t ao = native_gpu_fault_irq[4];
    const uint32_t ahb = native_gpu_fault_irq[5];
    const uint32_t rp = native_gpu_fault_irq[6];
    const uint32_t fn = native_gpu_fault_irq[7];
    uint32_t rbbm = 0xdeadbeefu, cpInt = 0xdeadbeefu, cpFault = 0xdeadbeefu, cpProt = 0xdeadbeefu;
    uint32_t hwRptr = 0xdeadbeefu, hwWptr = 0xdeadbeefu, swCntl = 0xdeadbeefu;
    uint32_t uchePf = 0u;
    bool haveUchePf = false;
    GpuAuxReadGuard aux;
    if (aux.active) {
        // Mask local interrupts while holding KeepaliveRef so gpuIrq() can never preempt
        // logFaultIrq() on the same CPU while kBusyBit is held (prevents SPI 332 livelock/storm).
        ScopedIrqDisable irqGuard;
        muyu_gpu_ifpc::GxReaderGuard gxGuard;
        if (gxGuard.enter(&gIfpcGxReaders, &gIfpcActive, &gIfpcKeepaliveRef, &kIfpcOps, nullptr) &&
            gxOn() && muyu_gpu_ifpc::ahbFenceClean(&kIfpcOps, nullptr)) {
            rbbm = gpuRd(A740_RBBM_STATUS);
            cpInt = gpuRd(0x0823);
            cpFault = gpuRd(A740_CP_HW_FAULT);
            cpProt = gpuRd(0x0824);
            hwRptr = gpuRd(A740_CP_RB_RPTR);
            hwWptr = gpuRd(A740_CP_RB_WPTR);
            swCntl = gpuRd(0x08a0);
            uchePf = gpuRd(A740_UCHE_CLIENT_PF) & 0x7fu;
            haveUchePf = true;
        }
        gxGuard.exit();
    }
    MuyuGpuLastFaultSnapshot snap{};
    snap.irq_status = st;
    snap.cpi = cpInt;
    snap.cpf = cpFault;
    snap.prot = cpProt;
    snap.rbbm = rbbm;
    snap.swc = swCntl;
    snap.uche_client_pf = uchePf;
    snap.uche_pf_valid = haveUchePf ? 1u : 0u;
    if (muyu_gpu_turnip_enabled()) {
        MuyuGpuTurnipFaultDiag td{};
        muyu_gpu_turnip_fault_diag(&td);
        snap.ring = td.ring;
        snap.in_flight = td.in_flight;
        snap.preempt_sw = td.preempt_sw;
        snap.preempt_ok = td.preempt_ok;
        snap.preempt_to = td.preempt_to;
        gLastFaultStore.record(snap);
        IOLog("MuyuGpu: fault-irq #%u st=%x gx=%x ao=%x ahb=%x r0=%x/%x f=%x R=%x cpi=%x cpf=%x prot=%x "
              "uche_pf=%s%#x hw=%x/%x swc=%x ring=%u/%u preempt_sw=%u/%u/%u ctx=%u r1=%x/%x f1=%x ttbr0=%#llx\n",
              cnt, st, gx, ao, ahb, rp, gRing.writePointer(), fn, rbbm, cpInt, cpFault, cpProt,
              haveUchePf ? "" : "off/", haveUchePf ? uchePf : 0u,
              hwRptr, hwWptr, swCntl, td.ring, td.in_flight,
              td.preempt_sw, td.preempt_ok, td.preempt_to,
              td.ctx, td.r1_rptr, td.r1_wptr, td.r1_fence,
              static_cast<unsigned long long>(td.ttbr0));
    } else {
        gLastFaultStore.record(snap);
        IOLog("MuyuGpu: fault-irq #%u st=%x gx=%x ao=%x ahb=%x r0=%x/%x f=%x R=%x cpi=%x cpf=%x prot=%x uche_pf=%s%#x\n",
              cnt, st, gx, ao, ahb, rp, gRing.writePointer(), fn, rbbm, cpInt, cpFault, cpProt,
              haveUchePf ? "" : "off/", haveUchePf ? uchePf : 0u);
    }
}
// The caller owns the auxiliary gate until the reset is complete.
static IOReturn gpuRestartQuiesced(NativeAdrenoRing *ring, uint32_t completed) {
    struct GmuOobRestartGuard {
        GmuOobRestartGuard() {
            if (gIfpcWanted) {
                if (gIfpcOobLock) IOLockLock(gIfpcOobLock);
                gBoardOobState.recovering = true;
                if (!gBoardOobState.hwOobGpuHeld) {
                    if (gmuSetOobGpuSet()) {
                        gBoardOobState.hwOobGpuHeld = true;
                        __atomic_store_n(&gIfpcActive, 0u, __ATOMIC_RELEASE);
                    }
                } else {
                    __atomic_store_n(&gIfpcActive, 0u, __ATOMIC_RELEASE);
                }
                if (gIfpcOobLock) IOLockUnlock(gIfpcOobLock);
            }
        }
        ~GmuOobRestartGuard() {
            if (gIfpcWanted) {
                if (gIfpcOobLock) IOLockLock(gIfpcOobLock);
                const bool callerHoldsOob = __atomic_load_n(&gPmKeepOobHeld, __ATOMIC_ACQUIRE) != 0u;
                gBoardOobState.recovering = false;
                uint32_t transitions = 0u;
                if (!callerHoldsOob) {
                    if (!gBoardOobState.perfHeld && __atomic_load_n(&gDcvsRunning, __ATOMIC_ACQUIRE) &&
                        muyu_gpu_ifpc::shouldHoldOobPerf(gIfpcWanted, gIfpcInterframe)) {
                        if (gmuSetOobPerf()) {
                            gBoardOobState.perfHeld = true;
                            transitions += 1u;
                        }
                    }
                    if (!gBoardOobState.perfHeld && gBoardOobState.refCount == 0u) {
                        ScopedIrqDisable irqGuard;
                        (void)gIfpcKeepaliveRef.reset(&kIfpcOps, nullptr);
                        // Fail-closed: waitGxReadersIdle() flips gIfpcActive=1 and drains readers
                        // before dropping OOB_GPU_SET; on timeout gIfpcActive=0 & hwOobGpuHeld=true.
                        (void)gBoardOobState.tryClearOobGpuSet(kBoardOobOps, nullptr,
                                                               &gIfpcGxReaders, &gIfpcActive, false,
                                                               muyu_gpu_ifpc::kIfpcCollapseDrainUs,
                                                               &transitions);
                    } else {
                        __atomic_store_n(&gIfpcActive, 0u, __ATOMIC_RELEASE);
                        if (gBoardOobState.perfHeld && gBoardOobState.refCount == 0u) {
                            (void)gBoardOobState.tryClearOobGpuSet(kBoardOobOps, nullptr,
                                                                   &gIfpcGxReaders, &gIfpcActive, false,
                                                                   muyu_gpu_ifpc::kIfpcCollapseDrainUs,
                                                                   &transitions);
                        }
                    }
                } else {
                    // Caller (pmColdRestart) owns OOB_GPU_SET until resetAfterColdRestart() finishes.
                    __atomic_store_n(&gIfpcActive, 0u, __ATOMIC_RELEASE);
                }
                if (transitions) __atomic_add_fetch(&gIfpcOobTransitions, transitions, __ATOMIC_RELAXED);
                if (gIfpcOobLock) IOLockUnlock(gIfpcOobLock);
            }
        }
    } oobGuard;
    uint32_t *r = native_gpu_restart;
    r[0] = r[0] + 1;
    auto fail = [&](uint32_t step, IOReturn status) {r[1] = step; r[2] = uint32_t(status); return status ? status : kIOReturnIOError;};
    if (!ring) return fail(1, kIOReturnBadArgument);
    struct IrqResetGuard {
        ~IrqResetGuard() {
            if (!__atomic_load_n(&gPmKeepIrqMasked, __ATOMIC_ACQUIRE))
                __atomic_store_n(&gGpuIrqResetting, 0u, __ATOMIC_RELEASE);
        }
    } irqResetGuard;
    if (gxOn()) {
        // Mask and clear GPU interrupts FIRST so the level-triggered SPI 332 line drops before gating gpuIrq(),
        // then wait for any already-dispatched gpuIrq() on another CPU to finish touching GX MMIO before
        // halting GBIF or asserting RBBM_SW_RESET_CMD.
        gpuWr(A740_RBBM_INT_0_MASK, 0);
        gpuWr(A740_RBBM_INT_CLEAR_CMD, ~0u);
        (void)gpuRd(A740_RBBM_INT_0_MASK);
        __asm__ volatile("dsb sy" ::: "memory");
        __atomic_store_n(&gGpuIrqResetting, 1u, __ATOMIC_SEQ_CST);
        for (unsigned w = 0; w < 5000 && __atomic_load_n(&gGpuIrqActive, __ATOMIC_SEQ_CST) != 0; ++w) IODelay(1);
        gpuWr(A740_CP_SQE_CNTL, 3);
    } else {
        __atomic_store_n(&gGpuIrqResetting, 1u, __ATOMIC_SEQ_CST);
        for (unsigned w = 0; w < 5000 && __atomic_load_n(&gGpuIrqActive, __ATOMIC_SEQ_CST) != 0; ++w) IODelay(1);
        // Never touch GBIF / RBBM_SW_RESET_CMD / gpuHwInit() while GX is powered off (would bus-hang / SError).
        return fail(1, kIOReturnNotReady);
    }
    // spin_until is bounded by ADRENO_IDLE_TIMEOUT (1 s); a GBIF register read is well under a microsecond, so 1000000 reads stay inside it.
    IOReturn status = ring->busHalt(true, 1000000);
    if (status) return fail(2, status);
    gpuWr(A740_RBBM_SW_RESET_CMD, 1); (void)gpuRd(A740_RBBM_SW_RESET_CMD); IODelay(1);
    IODelay(100);
    gpuWr(A740_RBBM_SW_RESET_CMD, 0); (void)gpuRd(A740_RBBM_SW_RESET_CMD); IODelay(1);
    __atomic_store_n(&gGpuPerfConfigured, 0u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&gGpuRestartEpoch, 1u, __ATOMIC_RELEASE);
    gIrqEmpty = 0;
    gFaultLatch = {};
    r[3] = gpuRd(A740_RBBM_STATUS);
    gpuHwInit();
    status = ring->restart(completed);
    if (status) return fail(3, status);
    gpuWr64(A740_CP_BV_RB_RPTR_ADDR, gGpuBuffers[2].iova + 8);
    gpuWr(A740_CP_SQE_CNTL, 1);
    // The power-up list stays as a7xx_patch_pwrup_reglist wrote it at bring-up (pwrup_reglist_emitted).
    const NativeAdrenoRingIo rio{nullptr, ringWrite, ringRead, ringBarrier, nullptr, gIfpcWanted ? gmuFenceStatus : nullptr};
    const NativeAdrenoCpInitConfig config{gGpuBuffers[0].iova, gGpuBuffers[3].iova, 1};
    const NativeAdrenoRingClock clock{nullptr, ringNow, nullptr};
    NativeAdrenoCpInit init;
    uint32_t fence = 0;
    status = init.run(&rio, ring, &config, &fence, false);
    if (status) return fail(4, status);
    status = ring->idle(&clock, 1000000);
    if (status) return fail(5, status);
    if (native_gpu_zap[0] == 9) {
        uint32_t words[2] = {};
        if (AdrenoPM4Type7(0x66, 1, &words[0]) != AdrenoPM4Success) return fail(6, kIOReturnInternalError);
        status = ring->submitUnfenced(words, 2);
        if (!status) status = ring->idle(&clock, 1000000);
        if (status) return fail(6, status);
    }
    r[1] = 0; r[2] = 0;
    return kIOReturnSuccess;
}
IOReturn gpuRestart(void *, NativeAdrenoRing *ring, uint32_t completed) {
    unsigned remaining = 5000;
    if (!gGpuAux.close(AuxGate::Reset, [&]() {
            if (!remaining) return false;
            --remaining;
            IODelay(1);
            return true;
        })) return kIOReturnBusy;
    const IOReturn result = gpuRestartQuiesced(ring, completed);
    gGpuAux.open(AuxGate::Reset);
    return result;
}
extern "C" {
extern uint64_t gPhysSize;
// Exported by ARMPlatformStandIn (drivers/common/smmu/Sm8750SmmuLock.cpp) and imported via MuyuGpu.json.
extern volatile uint32_t sm8750_gcc_vote_owner;
bool muyu_gpu_turnip_cx_on(void *);
}
void armGmuBusyCounter();
uint64_t gpuBusyTicks();
bool gpuVote(unsigned level, uint32_t busyPermille = 1000u, unsigned budget = kGpuHfiBootBudget);
static void probeGmuAbVote();
static bool gAbVoteSupported = false;
static bool gAbVoteProbed = false;

namespace {
bool turnipIrqAttached(void *) { return gIrqAttached; }
bool turnipGpuCopyPage(void *, uint64_t src, uint64_t dst) { return gpuCopyPage(src, dst); }
bool turnipDramPage(void *, uint64_t pa, uint32_t *out) { return dramPage(pa, out); }
void turnipArmBusyCounter(void *) { armGmuBusyCounter(); }
uint64_t turnipReadBusyTicks(void *) { return gpuBusyTicks(); }
bool turnipVoteLevel(void *, unsigned level, uint32_t busyPermille) { return gpuVote(level, busyPermille, kGpuHfiDvfsBudget); }
unsigned turnipCurrentLevel(void *) { return native_gpu_perf_vote[0]; }
void turnipIfpcHoldGx(void *) { ifpcHoldGx(); }
void turnipIfpcAllowCollapse(void *) { ifpcAllowCollapse(); }
bool turnipIfpcEnabled(void *) { return gIfpcWanted; }
IOReturn turnipRestartGpu(void *, uint32_t completed) { return gpuRestart(nullptr, &gRing, completed); }
void turnipSetActlr(void *) { gpuSetActlr(); }
uint64_t turnipRamBytes(void *) { return gPhysSize; }
bool turnipGxOn(void *) { return gxOn(); }
bool turnipReadRbbmStatus(void *, uint32_t *out) {
    if (!out || !gxOn()) return false;
    *out = gpuRd(A740_RBBM_STATUS);
    return true;
}
bool turnipReadUcheClientPf(void *, uint32_t *out) {
    if (!out || !gxOn() || !muyu_gpu_ifpc::ahbFenceClean(&kIfpcOps, nullptr)) return false;
    *out = gpuRd(A740_UCHE_CLIENT_PF) & 0x7fu;
    return true;
}
bool turnipHfiPoisoned(void *) {
    return __atomic_load_n(&gColdDevice.hfi.poisoned, __ATOMIC_ACQUIRE) != 0u;
}
bool turnipAuxEnter(void *) { return gGpuAux.enter(); }
void turnipAuxExit(void *) { gGpuAux.leave(); }
}  // namespace

void gpuStart() {
    char row[64];
    uint32_t *c = native_gpu_cp;
    const bool turnipMode = muyu_gpu_turnip_enabled();
    if (!gSmmuMap) {setRow(6, "Q nolink"); return;}
    NativeAdrenoGmuContextReport &q = native_gpu_context;
    if (turnipMode) {
        const IOReturn ctx = muyu_gpu_turnip_prepare_context(
            reinterpret_cast<volatile uint8_t *>(gSmmuMap->getVirtualAddress()),
            kSmmuWindow, gGpuBuffers, gGpuCpu, &q);
        snprintf(row, sizeof row, "QT s%u st%x k%u/%u p%ue%u r%uv%u n%u", q.step, unsigned(ctx), q.program_status, q.route_status,
                 q.program_phase, q.program_enabled, q.route_phase, q.routes_verified, q.spans);
        setRow(6, row);
        if (ctx) return;
        gpuSetActlr();
        c[0] = 1;
    } else {
        if (!NativeAdrenoGpuContextBringup || !NativeAdrenoGpuContextBuffers) {setRow(6, "Q nolink"); return;}
        // 1. Board GPU context and buffers: bank 0, uke nonsecure DT user SID 0 only.
        // Ring count and process VM switching remain independent of the route count.
        // Before the bring-up: owned BOs use the IO-coherent WB-IS path by default when io_coherent=1 (sheng-gpu-owned-coherent=0 forces WC).
        {unsigned owned = 1; PE_parse_boot_argn("sheng-gpu-owned-coherent", &owned, sizeof owned); native_adreno_owned_coherent = owned ? 1 : 0;}
        const IOReturn ctx = NativeAdrenoGpuContextBringup(reinterpret_cast<volatile uint8_t *>(gSmmuMap->getVirtualAddress()),
            kSmmuWindow, 0, 2, 0, 0, 1, UINT16_MAX, gpuCtxProgress, &q);
        // Q s<step> st<IOReturn> k<program>/<attach kit status> p<phase>e<enabled> r<route phase>v<verified> n<spans>
        snprintf(row, sizeof row, "Q s%u st%x k%u/%u p%ue%u r%uv%u n%u", q.step, unsigned(ctx), q.program_status, q.route_status,
                 q.program_phase, q.program_enabled, q.route_phase, q.routes_verified, q.spans);
        setRow(6, row);
        if (ctx) return;
        gpuSetActlr();
        c[0] = 1;
        if (NativeAdrenoGpuContextBuffers(gGpuBuffers)) {setRow(7, "C1 buffers refused"); return;}
        for (unsigned i = 0; i < GpuBufferCount; ++i) {
            IODeviceMemory *m = IODeviceMemory::withRange(gGpuBuffers[i].physical, gGpuBuffers[i].bytes);
            if (m) {
                gGpuMaps[i] = OSSharedPtr<IOMemoryMap>(m->map(kIOMapAnywhere | kIOMapWriteCombineCache), OSNoRetain);
                m->release();
            }
            if (!gGpuMaps[i]) {setRow(7, "C1 nomap buffer"); return;}
            gGpuCpu[i] = reinterpret_cast<volatile uint8_t *>(gGpuMaps[i]->getVirtualAddress());
        }
    }
    // 2. SQE: adreno_fw_create_bo copies the firmware without its first dword.
    c[0] = 2;
    const uint64_t sqe = &native_adreno_sqe_firmware_image_size ? native_adreno_sqe_firmware_image_size : 0;
    if (sqe < 8 || sqe - 4 > gGpuBuffers[0].bytes) {setRow(7, "C2 no sqe image"); return;}
    for (uint64_t i = 4; i < sqe; ++i) gGpuCpu[0][i - 4] = native_adreno_sqe_firmware_image[i];
    __asm__ volatile("dsb sy" ::: "memory");
    for (uint64_t i = 4; i < sqe; ++i) if (gGpuCpu[0][i - 4] != native_adreno_sqe_firmware_image[i]) {c[1] = uint32_t(i); break;}
    if (c[1]) {snprintf(row, sizeof row, "C2 sqe readback differs at %x", c[1]); setRow(7, row); return;}
    // 3. hw_init (a6xx_gpu.c), A740 branches only. OOB GPU_SET is already held (mode 8).
    c[0] = 3;
    probeAndActivateSm8635Llcc();
    gpuHwInit();
    // 4. Ring 0 (MSM_GPU_RB_CNTL_DEFAULT: 32 KiB, block 32; hw_apriv uses the hardware rptr shadow at memptrs+0).
    c[0] = 4;
    const NativeAdrenoRingIo rio{nullptr, ringWrite, ringRead, ringBarrier, nullptr, gIfpcWanted ? gmuFenceStatus : nullptr};
    const NativeAdrenoRingCache cache{nullptr, ringPublish, ringAcquire};
    native_adreno_fence_phys = gGpuBuffers[2].physical;   // the page the CP writes its timestamps to, for the UFS log
    const IOReturn attached = gRing.attach(&rio, &cache, const_cast<uint8_t *>(gGpuCpu[1]), gGpuBuffers[1].bytes,
        gGpuBuffers[1].iova, const_cast<uint8_t *>(gGpuCpu[2]), gGpuBuffers[2].bytes, gGpuBuffers[2].iova);
    if (attached) {snprintf(row, sizeof row, "C4 ring attach %x", unsigned(attached)); setRow(7, row); return;}
    gRing.setRptrShadowOnly(gIfpcWanted);
    // The CP counter stamps around each job's buffers default OFF for daily use (avoids 2 extra CP_REG_TO_MEM
    // packets per submission on both rings); pass sheng-gpu-timeline=1 explicitly when profiling.
    {unsigned timeline = 0, diag = 0, spinUs = 0; PE_parse_boot_argn("sheng-diag", &diag, sizeof diag); native_adreno_diag = diag == 1;
     PE_parse_boot_argn("sheng-gpu-timeline", &timeline, sizeof timeline);
     PE_parse_boot_argn("sheng-gpu-ring-spin-us", &spinUs, sizeof spinUs);
     gRing.setTimeline(timeline != 0); gTimelineWanted = timeline != 0;
     gRing.setSpinUs(spinUs);}
    gpuWr64(A740_CP_BV_RB_RPTR_ADDR, gGpuBuffers[2].iova + 8);   // rbmemptr(bv_rptr)
    // Foreground interactive apps and WindowServer share Ring 0 by default (mode 1) to avoid dual-ring preempt stall;
    // low/background work uses Ring 1. In Turnip mode, dual-ring preemption is opt-in (muyu-gpu-turnip-preempt=1, safe default 0).
    if (turnipMode) {
        gPreemptWanted = muyu_gpu_turnip_preempt_enabled();
        gPreemptMode = gPreemptWanted ? 1u : 0u;
    } else {
        unsigned preempt = 1; PE_parse_boot_argn("sheng-gpu-preempt", &preempt, sizeof preempt); gPreemptWanted = preempt == 1 || preempt == 2; gPreemptMode = preempt == 2 ? 2 : 1;
    }
    if (gPreemptWanted) {
        const IOReturn second = gRing1.attachSecondary(&rio, &cache, const_cast<uint8_t *>(gGpuCpu[9]), gGpuBuffers[9].bytes,
            gGpuBuffers[9].iova, const_cast<uint8_t *>(gGpuCpu[10]), gGpuBuffers[10].bytes, gGpuBuffers[10].iova);
        if (second) {snprintf(row, sizeof row, "C4 ring1 attach %x", unsigned(second)); setRow(7, row); return;}
        gRing1.setTimeline(gTimelineWanted);   // the second ring's jobs are stamped too: their GPU time says what runs there
        gRing1.setSpinUs(gRing.spinUs());
        const IOReturn p0 = gRing.setPreempt(gGpuBuffers[5].iova, gGpuBuffers[7].iova, gGpuBuffers[2].iova + 8);
        const IOReturn p1 = gRing1.setPreempt(gGpuBuffers[6].iova, gGpuBuffers[8].iova, gGpuBuffers[10].iova + 8);
        if (p0 || p1) {snprintf(row, sizeof row, "C4 preempt %x/%x", unsigned(p0), unsigned(p1)); setRow(7, row); return;}
        gpuWr64(A740_CP_BV_RB_RPTR_ADDR, gGpuBuffers[2].iova + 8);
    }
    gpuWr(A740_CP_SQE_CNTL, 1);
    // 5. a7xx_patch_pwrup_reglist: whenever gPreemptWanted || gIfpcWanted, ALWAYS emit
    // dynamic {PIPE_BR, 0x8602} and {PIPE_BV, 0x8602} triplets with aperture posting barriers.
    c[0] = 5;
    size_t written = 0;
    const IOReturn list = gIfpcWanted
        ? NativeAdrenoPwrupList::buildA7xxIfpc(ringRead, ringWrite, nullptr, const_cast<uint8_t *>(gGpuCpu[3]),
            gGpuBuffers[3].bytes, &written)
        : (gPreemptWanted
            ? NativeAdrenoPwrupList::buildA7xxPreempt(ringRead, ringWrite, nullptr, const_cast<uint8_t *>(gGpuCpu[3]),
                gGpuBuffers[3].bytes, &written)
            : NativeAdrenoPwrupList::buildA740(ringRead, nullptr, const_cast<uint8_t *>(gGpuCpu[3]),
                gGpuBuffers[3].bytes, &written));
    if (list) {snprintf(row, sizeof row, "C5 pwrup list %x", unsigned(list)); setRow(7, row); return;}
    __asm__ volatile("dsb sy" ::: "memory");
    const NativeAdrenoCpInitConfig config{gGpuBuffers[0].iova, gGpuBuffers[3].iova, 1};   // base written above, before SQE_CNTL
    uint32_t fence = 0;
    c[2] = uint32_t(gCpInit.run(&rio, &gRing, &config, &fence));
    if (c[2]) {cpRow("ref"); return;}
    c[0] = 6;
    cpRow("sent");
    const NativeAdrenoRingClock clock{nullptr, ringNow, ringIdle, &gIrqCount, waitIrqChange};
    c[3] = gRing.wait(fence, &clock, 200000, &c[4]);
    if (c[3]) {cpRow(c[3] == NativeAdrenoRingFenceTimeout ? "to" : "flt"); return;}
    // 6. First real command: CP_MEM_WRITE (opcode 0x3d: address lo/hi, data) into the scratch page, then its fence.
    c[0] = 7;
    volatile uint32_t *scratch = reinterpret_cast<volatile uint32_t *>(gGpuCpu[4]);
    scratch[0] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t words[4] = {};
    if (AdrenoPM4Type7(0x3d, 3, &words[0]) != AdrenoPM4Success) {cpRow("pm4"); return;}
    words[1] = uint32_t(gGpuBuffers[4].iova); words[2] = uint32_t(gGpuBuffers[4].iova >> 32); words[3] = 0x5e9a740;
    c[5] = uint32_t(gRing.submit(words, 4, &fence));
    if (c[5]) {cpRow("wref"); return;}
    c[6] = gRing.wait(fence, &clock, 200000, &c[4]);
    c[7] = scratch[0];
    c[0] = c[6] ? 8 : (c[7] == 0x5e9a740 ? 10 : 9);
    // C10 = the GPU wrote the scratch word through its own 4K context and signalled the fence.
    cpRow(c[0] == 10 ? "ok" : c[6] ? "wto" : "wmiss");
    // sheng-gpu-zap=0 skips the zap/secure-mode step (int-019 bisect: int-017 stalled userspace at the logo, int-018 with
    // the probe off reached the desktop). The CP then stays in secure mode, as in int-016.
    if (c[0] == 10) {
        if (gIfpcWanted) {
            if (!gIfpcOobLock) gIfpcOobLock = IOLockAlloc();
            // Adopt mode-8's already-asserted hardware OOB_GPU_SET as a real refcounted boot hold
            // BEFORE wiring boardOobAcquire/boardOobRelease hooks or publishing services, so mid-boot
            // preempt_.attach() / coherenceProbe() cannot drop OOB_GPU_SET prematurely and post-publish
            // release serializes safely against live clients and GX MMIO readers.
            boardOobAdoptBootHold();
        }
        setRow(6, "S zap");
        if (zapLimit()) zapAndSecure();
        else setRow(2, "Z off");
        startHeartbeatThread();
        setRow(6, "S irq");
        irqAndTimer();
        if (turnipMode) {
            setRow(5, "PT start");
            probeGmuAbVote();
            unsigned turnipTop = bootArg("sheng-gpu-dcvs-max", 11u);
            if (turnipTop < 1u) turnipTop = 1u;
            if (turnipTop > 11u) turnipTop = 11u;
            uint32_t activeHoldMs = kMuyuGpuDefaultActiveHoldMs;
            const unsigned activeFloor = resolveGpuActiveFloorFromBootArgs(turnipTop, &activeHoldMs);
            MuyuGpuTurnipDcvs::setRuntimeActiveFloor(uint8_t(activeFloor), activeHoldMs);
            IOLog("MuyuGpu[turnip]: active-burst floor=%u(%uMHz) hold=%ums\n",
                  activeFloor, MuyuGpuTurnipDcvs::khzOf(uint8_t(activeFloor)) / 1000u, activeHoldMs);
            const NativeAdrenoPreemptIo turnipPreemptIo{
                nullptr, preemptWrite, ringRead, ringBarrier, nullptr, gmuWrAt, gmuRdAt,
                nullptr, gIfpcWanted ? boardOobAcquire : nullptr, gIfpcWanted ? boardOobRelease : nullptr
            };
            const MuyuGpuTurnipHwOps hwOps = {
                nullptr, &gRing, turnipIrqAttached, turnipGpuCopyPage, turnipDramPage,
                turnipArmBusyCounter, turnipReadBusyTicks, turnipVoteLevel, turnipCurrentLevel,
                turnipIfpcHoldGx, turnipIfpcAllowCollapse, turnipIfpcEnabled, turnipRestartGpu,
                turnipSetActlr, turnipRamBytes, turnipAuxEnter, turnipAuxExit,
                gPreemptWanted ? &gRing1 : nullptr, turnipPreemptIo, ringNow,
                muyu_gpu_turnip_cx_on, turnipGxOn, turnipReadRbbmStatus, turnipHfiPoisoned,
                turnipReadUcheClientPf
            };
            const IOReturn pub = muyu_gpu_turnip_start(&hwOps);
            snprintf(row, sizeof row, "PT s%x fsr%x", unsigned(pub), gpuFsr());
            setRow(5, row);
            if (!pub && gIfpcWanted) {
                if (bootArg("sheng-gpu-dcvs", 1) != 0) ifpcHoldGx();
                boardOobRelease(nullptr);
                IOLog("MuyuGpu[turnip]: IFPC enabled (hyst=0x1680 pwrup=%zuB perf_oob=%u interframe=%u)\n",
                      written, gBoardOobState.perfHeld ? 1u : 0u, gIfpcInterframe ? 1u : 0u);
            }
            if (!pub) __atomic_store_n(&gGpuStartComplete, 1u, __ATOMIC_RELEASE);
            return;
        }
        const bool selftest = bootArg("sheng-gpu-selftest", 0) != 0;
        if (selftest) userClientTest();
        setRow(5, "P start");
        if (gIfpcWanted) NativeAdrenoGpuContextSetOobHooks(boardOobAcquire, boardOobRelease, nullptr);
        if (native_adreno_set_restart) native_adreno_set_restart(gpuRestart, nullptr);
        if (native_adreno_set_irq_wait) native_adreno_set_irq_wait(&gIrqCount, waitIrqChange);
        publishAndWrapperTest(selftest);
#if !defined(TARGET_OS_OSX) || !TARGET_OS_OSX
        if (bootArg("sheng-gpu-metal", 0) == 1) publishMetal();
#endif
        const bool dcvsWanted = bootArg("sheng-gpu-dcvs", 1) != 0;
        if (gIfpcWanted) {
            if (dcvsWanted) ifpcHoldGx();
            boardOobRelease(nullptr);
            IOLog("MuyuGpu: IFPC enabled (hyst=0x1680 pwrup=%zuB perf_oob=%u interframe=%u)\n",
                  written, gBoardOobState.perfHeld ? 1u : 0u, gIfpcInterframe ? 1u : 0u);
        }
        if (dcvsWanted) startGpuDcvs();
        else __atomic_store_n(&gFixedPerformance, native_gpu_perf_vote[0], __ATOMIC_RELEASE);
        __atomic_store_n(&gGpuStartComplete, 1u, __ATOMIC_RELEASE);
    }
}
// GPU frequency governor (`sheng-gpu-dcvs=1`, after the Metal service is published): the GMU's XO power counter 0 counts 19.2 MHz
// ticks while the GPU is busy (a6xx_gpu.c hw_init: GPU_GMU_AO_GPU_CX_BUSY_MASK 0xff000000, countable 5 on counter 0, enable). Every
// 16 ms it takes the frequency that would have kept that window 50 % busy (msm_gpu_devfreq's upthreshold 50) and goes up at once to
// the lowest level at or above 1.1 x of it, to the top after a window over 85 % busy or 50 ms busy without a break; it goes down one
// level after 4 windows in a row (5 right after a step up) that would have needed at most 0.8 x the next lower level, and back to the
// floor after 80 ms without work. `sheng-gpu-dcvs-min` is the floor level (default 3, 348 MHz). Each change is the same HFI
// GX_BW_PERF_VOTE as the boot vote, with that level's bandwidth. OPP MHz in sheng-gmu's table order.
// Two boosts, because the first frames of an animation are the ones a window-based governor serves at the floor (i560: the frames of an
// app launch took 30-36 ms to finish at 348 MHz, the 10 s windows around them 348 MHz 94-100 % of the time): work after the idle drop
// starts at the lowest level at or above max(2 x now, 578 MHz) for 50 ms, and a touch report holds the drag tier until
// `sheng-gpu-dcvs-boost-ms` (default 600, 0 = off) after the last one. [13] counts the touch boosts started.
//   - Deep idle (idle >= 1.0s at floor with no active boost): 250 ms poll; shallow idle: 100 ms; active: 16 ms.
//   - Touch boost discriminates taps (<3 reports -> L6 736 MHz for <=350 ms) from drags (>=3 reports -> L8 900 MHz, L11 >=55% busy).
constexpr unsigned kGpuTop = 11;
extern "C" {
// [0] 1 running, [1] level now, [2] changes, [3] failed votes, [4] busy % over the last 10 s, [5..12] % of those 10 s at levels 1..8,
// [13] touch boosts, [14] wake boosts, [15..17] residency % at levels 9..11
volatile uint32_t native_gpu_dcvs[18];
// Every level change, the newest 256: [0] time (us since boot), [1] from << 56 | to << 48 | reason << 40 | window busy % << 32 | the MHz the window
// would have needed (32 bits). Reasons: 1 busy over 85 % or 50 ms without a break, 2 more frequency needed, 3 one step down, 4 idle for 80 ms,
// 5 touch boost, 6 wake boost, 7 raised to the floor, 8 the vote failed, 9 deadline boost.
volatile uint64_t native_gpu_dcvs_log[256][2];
volatile uint32_t native_gpu_dcvs_log_count;
extern volatile uint32_t native_hid_input_events[8] __attribute__((weak_import));
extern volatile uint32_t muyu_gpu_thermal_cap_level __attribute__((weak));
extern volatile uint32_t muyu_gpu_cpu_thermal_stage __attribute__((weak));
}
static inline uint64_t gpuMachNs(uint64_t absTicks) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(absTicks, &ns);
    return ns;
}
uint64_t gpuBusyTicks() {
    ShengGmuIo &io = gColdDevice.io;
    uint32_t hi = 0, lo = 0, hi2 = 0;
    io.read32(io.cookie, ShengGmuCore, kGmuReg(0x1f845), &hi);
    io.read32(io.cookie, ShengGmuCore, kGmuReg(0x1f844), &lo);
    io.read32(io.cookie, ShengGmuCore, kGmuReg(0x1f845), &hi2);
    if (hi2 != hi) io.read32(io.cookie, ShengGmuCore, kGmuReg(0x1f844), &lo);
    return (uint64_t)hi2 << 32 | lo;
}
// Matching ShengGmuVotesSource.h (SHENG_GPU_BANDWIDTHS = 7u): valid HFI BW indices are 1..6 (2136718..16500000 KB/s); 0 = off.
constexpr unsigned kGpuMaxBwIndex = 6u;
static volatile uint32_t gGpuIdleMode = 0u; // default 0 = legacy/IFPC-only; 1..2 = opt-in GMU idle/slumber policy knob (erhai PR #81)
static volatile uint32_t gGpuIdleDdrLevel = 0u; // default 0 = unset/follow DCVS min; 1..6 = min HFI BW index when idle_mode >= 1
extern "C" uint32_t muyu_gpu_idle_mode(void) {
    return __atomic_load_n(&gGpuIdleMode, __ATOMIC_RELAXED);
}
extern "C" void muyu_gpu_set_idle_mode(uint32_t mode) {
    if (mode > 2u) mode = 2u;
    __atomic_store_n(&gGpuIdleMode, mode, __ATOMIC_RELEASE);
}
extern "C" uint32_t muyu_gpu_idle_ddr_level(void) {
    return __atomic_load_n(&gGpuIdleDdrLevel, __ATOMIC_RELAXED);
}
extern "C" void muyu_gpu_set_idle_ddr_level(uint32_t level) {
    if (level > kGpuMaxBwIndex) level = kGpuMaxBwIndex;
    __atomic_store_n(&gGpuIdleDdrLevel, level, __ATOMIC_RELEASE);
}
extern "C" uint32_t muyu_gpu_llcc_mode(void) {
    return __atomic_load_n(&native_gpu_llcc[0], __ATOMIC_ACQUIRE);
}
extern "C" bool muyu_gpu_llcc_scid9_ok(void) {
    return __atomic_load_n(&gSm8635GpuLlccActive, __ATOMIC_ACQUIRE) != 0u &&
           (__atomic_load_n(&native_gpu_llcc[12], __ATOMIC_ACQUIRE) & 8u) != 0u;
}
extern "C" int muyu_gpu_llcc_status_string(char *buf, size_t size) {
    if (!buf || !size) return -1;
    uint32_t words[16] = {};
    for (unsigned i = 0; i < 16u; ++i)
        words[i] = __atomic_load_n(&native_gpu_llcc[i], __ATOMIC_ACQUIRE);
    MuyuGpuLlccStatusSnapshot snap{};
    muyuGpuLlccSnapshotFromWords(words, muyu_gpu_turnip_wc_llcc_active(), &snap);
    return static_cast<int>(muyuGpuFormatLlccStatus(snap, buf, size));
}
static void probeGmuAbVote() {
    if (gAbVoteProbed) return;
    gAbVoteProbed = true;
    /* Safe opt-in default 0: AdrenoHfiExchange() poisons gColdDevice.hfi on timeout and expects
     * error in packet[2] (whereas HFI v5 GET_VALUE returns value in packet[2]). Only enable
     * quantized AB bus votes via explicit boot-arg muyu-gpu-ab-vote=1 until live-qualified. */
    unsigned mode = 0u;
    const bool hasMode = PE_parse_boot_argn("muyu-gpu-ab-vote", &mode, sizeof mode);
    gAbVoteSupported = muyuGpuTurnipDefaultAbVote(hasMode, mode);
    IOLog("MuyuGpu: HFI AB vote %s (arg=%u)\n", gAbVoteSupported ? "enabled" : "off", mode);
}

bool gpuVote(unsigned level, uint32_t busyPermille, unsigned budget) {
    unsigned bw = 1;
    level = ShengGmuPerfVote ? ShengGmuPerfVote(level, &bw) : level;
    const unsigned idleMode = __atomic_load_n(&gGpuIdleMode, __ATOMIC_RELAXED);
    const unsigned idleDdr = __atomic_load_n(&gGpuIdleDdrLevel, __ATOMIC_RELAXED);
    if (idleMode >= 1u && idleDdr >= 1u && bw < idleDdr) bw = idleDdr;
    if (bw > kGpuMaxBwIndex) bw = kGpuMaxBwIndex;
    const uint32_t bwWord = muyuGpuHfiBwWord(bw, gAbVoteSupported, busyPermille,
                                             MuyuGpuTurnipDcvs::kBwKbps, MuyuGpuTurnipDcvs::kBwLevels);
    const uint32_t vote[3] = {1, level, bwWord};
    uint32_t out[16], error = 0;
    size_t count = 0;
    if (lockedHfiExchange(30, vote, 3, budget, out, 16, &count, &error) || error) return false;
    native_gpu_perf_vote[0] = level; native_gpu_perf_vote[1] = bw;
    return true;
}
// Single writer in MuyuGpu's bridge thread. Never issue HFI from the thermal worker.
extern "C" void muyu_gpu_limit_fixed_performance(unsigned cap) {
    if (__atomic_load_n(&gDcvsPaused, __ATOMIC_SEQ_CST)) return;
    __atomic_fetch_add(&gDcvsInTick, 1u, __ATOMIC_SEQ_CST);
    struct ThermalTickGuard {
        ~ThermalTickGuard() { __atomic_fetch_sub(&gDcvsInTick, 1u, __ATOMIC_RELEASE); }
    } thermalTickGuard;
    if (__atomic_load_n(&gDcvsPaused, __ATOMIC_SEQ_CST)) return;
    const unsigned fixed = __atomic_load_n(&gFixedPerformance, __ATOMIC_ACQUIRE);
    if (!fixed) return;
    const unsigned target = muyu_gpu_dcvs::thermalLimit(fixed, cap);
    if (target == native_gpu_perf_vote[0]) return;
    GpuAuxReadGuard aux;
    if (!aux.active || __atomic_load_n(&gDcvsPaused, __ATOMIC_SEQ_CST)) return;
    if (gpuVote(target)) {
        IOLog("MuyuGpu: fixed performance %u thermal limit %u -> %u\n", fixed, cap, target);
    } else {
        static unsigned failures;
        if (++failures <= 3u) IOLog("MuyuGpu: fixed thermal vote %u failed, retrying\n", target);
    }
}

void gpuPerfTick(uint64_t busyTicks) {
 static NativeGpuPerfCounters counters;
 static uint64_t sample=0,lastBusy=0;
 if(!boot_latency_enabled())return;
 if(!__atomic_load_n(&gGpuPerfConfigured,__ATOMIC_ACQUIRE)) {
  counters.configure([](uint32_t reg,uint32_t value){gpuWr(reg,value);});
  __asm__ volatile("dsb sy" ::: "memory");
  __atomic_store_n(&gGpuPerfConfigured,1u,__ATOMIC_RELEASE);
  for(unsigned i=0;i<NativeGpuPerfCount;++i) {
   const auto &c=NativeGpuPerfPlan[i];boot_latency_record(16,i,c.select,c.value,c.low,7,gpuRd(c.select));
  }
 }
 uint32_t before[26]={},after[26]={};
 const bool preempt=bootArg("sheng-gpu-preempt",1)!=0;
 const bool gotBefore=!preempt || (&native_adreno_preempt_stats && native_adreno_preempt_stats(before));
 uint64_t began=0;absolutetime_to_nanoseconds(mach_absolute_time(),&began);
 const auto values=counters.capture([](uint32_t reg){return gpuRd(reg);});
 uint64_t ended=0;absolutetime_to_nanoseconds(mach_absolute_time(),&ended);
 const bool gotAfter=!preempt || (&native_adreno_preempt_stats && native_adreno_preempt_stats(after));
 uint32_t flags=values.first?1u:0u;
 if(before[0]!=after[0] || before[1]!=after[1])flags|=2;
 if(before[8] || after[8])flags|=4;
 if(!gotBefore || !gotAfter)flags|=8;
 if(values.reset)flags|=16;if(values.mismatch)flags|=32;if(values.unstable)flags|=64;
 const uint64_t id=++sample;
 for(unsigned first=0;first<NativeGpuPerfCount;first+=4) {
  uint64_t v[4]={};for(unsigned n=0;n<4 && first+n<NativeGpuPerfCount;++n)v[n]=values.values[first+n];
  boot_latency_record(17,id,first,v[0],v[1],v[2],v[3]);
 }
 boot_latency_record(18,id,began/1000,ended/1000,busyTicks-lastBusy,flags,(uint64_t)after[0]<<32|after[1]);
 boot_latency_record(19,id,values.mismatch,values.unstable,values.reset,(uint64_t)before[0]<<32|before[1],(uint64_t)after[0]<<32|after[1]);
 lastBusy=busyTicks;
}
void armGmuBusyCounter() {
    ShengGmuIo &io = gColdDevice.io;
    io.write32(io.cookie, ShengGmuCore, kGmuReg(0x23b0e), 0xff000000u);
    uint32_t sel = 0;
    io.read32(io.cookie, ShengGmuCore, kGmuReg(0x1f841), &sel);
    io.write32(io.cookie, ShengGmuCore, kGmuReg(0x1f841), (sel & ~0xffu) | 1u << 5);
    io.write32(io.cookie, ShengGmuCore, kGmuReg(0x1f840), 1);
    io.barrier(io.cookie);
}
static volatile uint32_t gGpuTurboBusyPct = 55u; // runtime default (tuned W35-A to avoid L11 pegs on light drags); 30..95 via machdep.muyu_gpu_turbo_busy_pct
extern "C" uint32_t muyu_gpu_turbo_busy_pct(void) {
    return __atomic_load_n(&gGpuTurboBusyPct, __ATOMIC_RELAXED);
}
extern "C" void muyu_gpu_set_turbo_busy_pct(uint32_t pct) {
    if (pct < 30u) pct = 30u;
    if (pct > 95u) pct = 95u;
    __atomic_store_n(&gGpuTurboBusyPct, pct, __ATOMIC_RELEASE);
}
static volatile uint32_t gGpuFrameDcvsEnabled = 1u; // V1 gpu-frame-dcvs: default ON (promoted W34-C) via machdep.muyu_gpu_frame_dcvs
static volatile uint64_t gGpuFrameDcvsHits = 0ull;
static volatile uint32_t gGpuWiSeq = 0u; // single-writer seqlock (progressLoggerThread writes, gpuDcvsThread reads)
static volatile uint64_t gGpuWiRemainingNs = 0ull;
static volatile uint64_t gGpuWiWorkEstNs = 0ull;
static volatile uint32_t gGpuWiValid = 0u;
extern "C" uint32_t muyu_gpu_frame_dcvs(void) {
    return __atomic_load_n(&gGpuFrameDcvsEnabled, __ATOMIC_RELAXED);
}
extern "C" void muyu_gpu_set_frame_dcvs(uint32_t enabled) {
    __atomic_store_n(&gGpuFrameDcvsEnabled, enabled ? 1u : 0u, __ATOMIC_RELEASE);
}
extern "C" uint64_t muyu_gpu_frame_dcvs_hits(void) {
    return __atomic_load_n(&gGpuFrameDcvsHits, __ATOMIC_RELAXED);
}
extern "C" void muyu_gpu_set_deadline_hint(uint64_t remNs, uint64_t workEstNs, uint32_t valid) {
    const uint32_t seq = __atomic_load_n(&gGpuWiSeq, __ATOMIC_RELAXED);
    __atomic_store_n(&gGpuWiSeq, seq + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&gGpuWiRemainingNs, remNs, __ATOMIC_RELAXED);
    __atomic_store_n(&gGpuWiWorkEstNs, workEstNs, __ATOMIC_RELAXED);
    __atomic_store_n(&gGpuWiValid, valid ? 1u : 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&gGpuWiSeq, seq + 2u, __ATOMIC_RELEASE);
}
static volatile uint32_t gGpuCeilingSlots[muyu_gpu_dcvs::kCeilingSlotCount] = {};
extern "C" void muyu_gpu_set_ceiling_slot(unsigned slot, unsigned maxLevel) {
    if (slot >= muyu_gpu_dcvs::kCeilingSlotCount) return;
    __atomic_store_n(&gGpuCeilingSlots[slot], maxLevel, __ATOMIC_RELEASE);
    if (muyu_gpu_turnip_enabled())
        muyu_gpu_turnip_set_ceiling_slot(slot, maxLevel);
    IOLock *lk = __atomic_load_n(&gDcvsLock, __ATOMIC_ACQUIRE);
    if (lk) {
        IOLockLock(lk);
        IOLockWakeup(lk, &gDcvsWake, true);
        IOLockUnlock(lk);
    }
}
void gpuDcvsThread(void *, wait_result_t) {
    unsigned top = bootArg("sheng-gpu-dcvs-max", kGpuTop);
    if (top < 1) top = 1;
    if (top > 11) top = 11;
    unsigned floor = bootArg("sheng-gpu-dcvs-min", 1);
    if (floor < 1) floor = 1;
    if (floor > top) floor = top;
    unsigned dispWakeMode = bootArg("sheng-gpu-disp-wake", muyu_gpu_dcvs::kDisplayWakeDesktop);
    if (dispWakeMode > muyu_gpu_dcvs::kDisplayWakeAlways) dispWakeMode = muyu_gpu_dcvs::kDisplayWakeDesktop;
    unsigned frameHoldLvl = bootArg("sheng-gpu-frame-hold", muyu_gpu_dcvs::kFrameHoldLevel);
    if (frameHoldLvl < 1u) frameHoldLvl = 1u;
    if (frameHoldLvl > top) frameHoldLvl = top;
    const unsigned initPowerCap = bootArg("sheng-gpu-power-cap", 0);
    if (initPowerCap) __atomic_store_n(&gGpuCeilingSlots[muyu_gpu_dcvs::kCeilingSlotPowerMode], initPowerCap, __ATOMIC_RELEASE);
    uint32_t activeHoldMs = kMuyuGpuDefaultActiveHoldMs;
    const unsigned activeFloor = resolveGpuActiveFloorFromBootArgs(top, &activeHoldMs);
    const uint64_t activeHoldNs = uint64_t(activeHoldMs) * 1000000ull;
    const unsigned nomTop = (muyu_gpu_dcvs::kNominalTop < top) ? muyu_gpu_dcvs::kNominalTop : top;
    armGmuBusyCounter();
    IOLock *dcvsLock = IOLockAlloc();
    __atomic_store_n(&gDcvsLock, dcvsLock, __ATOMIC_RELEASE);

    muyu_gpu_dcvs::GpuDcvsState dcvs{};
    dcvs.cur = native_gpu_perf_vote[0] ? native_gpu_perf_vote[0] : top;
    if (dcvs.cur < 1) dcvs.cur = 1;
    if (dcvs.cur > 11) dcvs.cur = 11;
    native_gpu_dcvs[0] = 1;
    native_gpu_dcvs[1] = dcvs.cur;
    __atomic_store_n(&gDcvsAtTop, dcvs.cur >= top ? 1u : 0u, __ATOMIC_RELEASE);

    uint32_t restartEpoch = __atomic_load_n(&gGpuRestartEpoch, __ATOMIC_ACQUIRE);
    bool needResync = false;
    bool lastDeepIdle = false;
    uint64_t lastBusy = gpuBusyTicks(), lastT = mach_absolute_time();
    uint32_t lastDlEvents = __atomic_load_n(&gDeadlineEventCount, __ATOMIC_ACQUIRE);
    dcvs.resetTiming(gpuMachNs(lastT),
                     &native_hid_input_events ? __atomic_load_n(&native_hid_input_events[6], __ATOMIC_ACQUIRE) : 0u);
    uint64_t winBusy = 0, winNs = 0, winIfpcNs = 0, atLevel[12] = {};
    const uint64_t dragHoldNs = (uint64_t)bootArg("sheng-gpu-dcvs-boost-ms", 600) * 1000000ull;
    const bool tracePerf = bootArg("sheng-gpu-perf", 0) == 1;
    IOLog("MuyuGpu: DCVS armed (min=%u max=%u boost=%ums turbo=250ms nom=%u fhl=%u uwin=12ms fhold=250ms dwake=%u pcap=%u afloor=%u ahold=%ums)\n",
          floor, top, (unsigned)(dragHoldNs / 1000000ull), nomTop, frameHoldLvl, dispWakeMode, initPowerCap,
          activeFloor, activeHoldMs);
    uint64_t tickAbs = 0, idleTickAbs = 0, deepTickAbs = 0, leadAbs = 0, minSleepAbs = 0, staleAbs = 0;
    nanoseconds_to_absolutetime(16000000ull, &tickAbs);
    nanoseconds_to_absolutetime(100000000ull, &idleTickAbs);
    nanoseconds_to_absolutetime(250000000ull, &deepTickAbs);
    nanoseconds_to_absolutetime(4500000ull, &leadAbs);
    nanoseconds_to_absolutetime(1000000ull, &minSleepAbs);
    nanoseconds_to_absolutetime(32000000ull, &staleAbs);
    unsigned perfTick = 0;
    const bool metalStats = bootArg("ca-metal-stats", 0) != 0;
    uint32_t prevVotes = 0, prevOob = 0;
    unsigned prevTcap = 0, prevPcap = 0, prevEcap = 0;
    unsigned lastSeenTcap = 0;
    bool prevCapsInit = false, prevDlBoost = false;
    __atomic_store_n(&gDcvsRunning, true, __ATOMIC_RELEASE);
    for (;;) {
        uint32_t dlFence = 0;
        uint64_t dlAbs = 0;
        if (dcvsLock) {
            IOLockLock(dcvsLock);
            const uint64_t nowSleep = mach_absolute_time();
            const uint64_t nowSleepNs = gpuMachNs(nowSleep);
            const bool shallowIdle = dcvs.idle && dcvs.cur == floor && !gDeadlineFence &&
                                     nowSleepNs >= dcvs.tapEndNs && nowSleepNs >= dcvs.dragEndNs &&
                                     nowSleepNs >= dcvs.dragTurboEndNs && nowSleepNs >= dcvs.wakeEndNs &&
                                     nowSleepNs >= dcvs.activeFloorEndNs &&
                                     nowSleepNs >= dcvs.frameHoldEndNs;
            const unsigned pollMs = muyu_gpu_dcvs::pollIntervalMs(!shallowIdle, shallowIdle, lastDeepIdle, tracePerf);
            const uint64_t periodAbs = (pollMs >= 250u) ? deepTickAbs : ((pollMs >= 100u) ? idleTickAbs : tickAbs);
            uint64_t wakeAt = nowSleep + periodAbs;
            if (gDeadlineFence && dcvs.cur < top) {
                if (gDeadlineAbs > leadAbs) {
                    const uint64_t leadAt = gDeadlineAbs - leadAbs;
                    if (leadAt <= nowSleep) wakeAt = nowSleep + minSleepAbs;
                    else if (leadAt < wakeAt) wakeAt = leadAt;
                } else {
                    wakeAt = nowSleep + minSleepAbs;
                }
            }
            const bool touchPending = dragHoldNs && &native_hid_input_events &&
                __atomic_load_n(&native_hid_input_events[6], __ATOMIC_ACQUIRE) != dcvs.lastTouchCount &&
                (dcvs.cur < top || __atomic_load_n(&gIfpcActive, __ATOMIC_ACQUIRE));
            const bool dlEventPending =
                (__atomic_load_n(&gDeadlineEventCount, __ATOMIC_ACQUIRE) != lastDlEvents) &&
                (dcvs.cur < top || __atomic_load_n(&gIfpcActive, __ATOMIC_ACQUIRE));
            const unsigned pendingTcap = (&muyu_gpu_thermal_cap_level)
                ? __atomic_load_n(&muyu_gpu_thermal_cap_level, __ATOMIC_ACQUIRE) : 0u;
            const bool thermalCapPending =
                !__atomic_load_n(&gDcvsPaused, __ATOMIC_ACQUIRE) && !needResync &&
                (pendingTcap != lastSeenTcap) && (pendingTcap >= 1u && dcvs.cur > pendingTcap);
            if (!touchPending && !dlEventPending && !thermalCapPending)
                IOLockSleepDeadline(dcvsLock, &gDcvsWake, wakeAt, THREAD_UNINT);
            dlFence = gDeadlineFence;
            dlAbs = gDeadlineAbs;
            IOLockUnlock(dcvsLock);
        } else {
            IOSleep(16);
        }
        if (__atomic_load_n(&gDcvsPaused, __ATOMIC_SEQ_CST)) { needResync = true; continue; }
        struct DcvsTickGuard {
            bool active = false;
            DcvsTickGuard() {
                __atomic_fetch_add(&gDcvsInTick, 1u, __ATOMIC_SEQ_CST);
                if (__atomic_load_n(&gDcvsPaused, __ATOMIC_SEQ_CST)) {
                    __atomic_fetch_sub(&gDcvsInTick, 1u, __ATOMIC_RELEASE);
                    return;
                }
                active = true;
            }
            ~DcvsTickGuard() {
                if (active) __atomic_fetch_sub(&gDcvsInTick, 1u, __ATOMIC_RELEASE);
            }
        } dcvsTickGuard;
        if (!dcvsTickGuard.active) { needResync = true; continue; }
        GpuAuxReadGuard aux;
        if (!aux.active) { needResync = true; continue; }
        const uint32_t curEpoch = __atomic_load_n(&gGpuRestartEpoch, __ATOMIC_ACQUIRE);
        if (needResync || curEpoch != restartEpoch) {
            armGmuBusyCounter();
            restartEpoch = curEpoch;
            needResync = false;
            lastBusy = gpuBusyTicks();
            lastT = mach_absolute_time();
            lastDlEvents = __atomic_load_n(&gDeadlineEventCount, __ATOMIC_ACQUIRE);
            dcvs.resetTiming(gpuMachNs(lastT),
                             &native_hid_input_events ? __atomic_load_n(&native_hid_input_events[6], __ATOMIC_ACQUIRE) : 0u);
            continue;
        }
        const uint64_t busy = gpuBusyTicks(), t = mach_absolute_time();
        const bool gx = gxOn();
        if (tracePerf && !__atomic_load_n(&gIfpcActive, __ATOMIC_ACQUIRE) && gx &&
            muyu_gpu_ifpc::ahbFenceClean(&kIfpcOps, nullptr) && !(++perfTick & 1))
            gpuPerfTick(busy);
        const uint64_t ns = gpuMachNs(t - lastT);
        const uint64_t nowNs = gpuMachNs(t);
        uint64_t busyNs = busy >= lastBusy ? (busy - lastBusy) * 625 / 12 : 0;   // 52.083 ns per XO tick
        if (busyNs > ns) busyNs = ns;
        lastBusy = busy; lastT = t;
        if (!ns) continue;
        winBusy += busyNs; winNs += ns; atLevel[dcvs.cur] += ns;
        if (!gx) winIfpcNs += ns;
        uint32_t dSub = 0, dRet = 0;
        const bool ringBusy = (&native_adreno_fences && native_adreno_fences(&dSub, &dRet)) ? (dSub != dRet) : false;

        bool deadlineBoost = false;
        if (dlFence) {
            uint32_t sub = 0, ret = 0;
            const bool known = &native_adreno_fences && native_adreno_fences(&sub, &ret);
            const bool retired = known && static_cast<int32_t>(ret - dlFence) >= 0;
            const bool stale = t > dlAbs && (t - dlAbs) >= staleAbs;
            if (retired || stale) {
                if (prevDlBoost) {
                    MUYU_GPU_TRACE(kErhaiTraceGpuDeadline, dlFence,
                                   dcvs.cur <= 11u ? muyu_gpu_dcvs::kGpuMHz[dcvs.cur] : 0u,
                                   2u | (uint32_t(dcvs.cur) << 8) | (uint32_t(dcvs.cur) << 16));
                    prevDlBoost = false;
                }
                if (dcvsLock) {
                    IOLockLock(dcvsLock);
                    if (gDeadlineFence == dlFence) { gDeadlineFence = 0; gDeadlineAbs = 0; }
                    IOLockUnlock(dcvsLock);
                }
            } else if (t + leadAbs >= dlAbs) {
                deadlineBoost = true;
            }
        }

        const uint32_t curDlEvents = __atomic_load_n(&gDeadlineEventCount, __ATOMIC_ACQUIRE);
        const bool frameActivity = (curDlEvents != lastDlEvents);
        lastDlEvents = curDlEvents;
        const uint32_t curTouches = &native_hid_input_events
            ? __atomic_load_n(&native_hid_input_events[6], __ATOMIC_ACQUIRE) : dcvs.lastTouchCount;
        const unsigned tcap = (&muyu_gpu_thermal_cap_level)
            ? __atomic_load_n(&muyu_gpu_thermal_cap_level, __ATOMIC_ACQUIRE) : 0u;
        lastSeenTcap = tcap;
        const uint32_t cpuStage = (&muyu_gpu_cpu_thermal_stage)
            ? __atomic_load_n(&muyu_gpu_cpu_thermal_stage, __ATOMIC_ACQUIRE) : 0u;
        __atomic_store_n(&gGpuCeilingSlots[muyu_gpu_dcvs::kCeilingSlotThermal], tcap, __ATOMIC_RELEASE);
        const unsigned pcap = __atomic_load_n(&gGpuCeilingSlots[muyu_gpu_dcvs::kCeilingSlotPowerMode], __ATOMIC_ACQUIRE);
        const unsigned ecap = __atomic_load_n(&gGpuCeilingSlots[muyu_gpu_dcvs::kCeilingSlotExternal], __ATOMIC_ACQUIRE);
        const bool frameDcvsOn = __atomic_load_n(&gGpuFrameDcvsEnabled, __ATOMIC_ACQUIRE) != 0u;
        const uint32_t queueDepth = (dSub >= dRet) ? (dSub - dRet) : 0u;
        bool hasDlHint = false;
        uint64_t wiRemNs = 0ull, wiWorkNs = 0ull;
        if (frameDcvsOn) {
            uint64_t snapRem = 0ull, snapWork = 0ull;
            uint32_t snapValid = 0u;
            bool snapStable = false;
            for (unsigned attempt = 0; attempt < 4u; ++attempt) {
                const uint32_t s1 = __atomic_load_n(&gGpuWiSeq, __ATOMIC_ACQUIRE);
                if (s1 & 1u) continue;
                snapRem = __atomic_load_n(&gGpuWiRemainingNs, __ATOMIC_RELAXED);
                snapWork = __atomic_load_n(&gGpuWiWorkEstNs, __ATOMIC_RELAXED);
                snapValid = __atomic_load_n(&gGpuWiValid, __ATOMIC_RELAXED);
                __atomic_thread_fence(__ATOMIC_ACQUIRE);
                const uint32_t s2 = __atomic_load_n(&gGpuWiSeq, __ATOMIC_RELAXED);
                if (s1 == s2) { snapStable = true; break; }
            }
            if (snapStable && snapValid != 0u) {
                wiRemNs = snapRem;
                wiWorkNs = snapWork;
                hasDlHint = (wiWorkNs > 0ull);
            } else if (dlFence && dlAbs > 0ull) {
                wiRemNs = (dlAbs > t) ? gpuMachNs(dlAbs - t) : 0ull;
                wiWorkNs = busyNs;
                hasDlHint = (wiWorkNs > 0ull);
            }
        }
        const auto dec = dcvs.step(muyu_gpu_dcvs::GpuDcvsSample{
            nowNs, ns, busyNs, ringBusy, curTouches, deadlineBoost, floor, top, tcap, dragHoldNs, frameActivity,
            pcap, ecap, dispWakeMode, false, frameHoldLvl,
            __atomic_load_n(&gGpuTurboBusyPct, __ATOMIC_RELAXED),
            frameDcvsOn, wiRemNs, wiWorkNs, queueDepth, hasDlHint, activeFloor, activeHoldNs, cpuStage});
        if (dec.frameDcvsHit)
            __atomic_fetch_add(&gGpuFrameDcvsHits, 1ull, __ATOMIC_RELAXED);
        lastDeepIdle = dec.deepIdle;
        if (dec.tapBoostStarted) native_gpu_dcvs[13] = native_gpu_dcvs[13] + 1;
        if (dec.wakeBoostStarted) native_gpu_dcvs[14] = native_gpu_dcvs[14] + 1;
        if (gIfpcWanted) {
            const bool wantGxAwake = !dcvs.idle || ringBusy || (!dec.displayWakeSuppressed && deadlineBoost) ||
                                     nowNs < dcvs.tapEndNs || nowNs < dcvs.dragEndNs ||
                                     nowNs < dcvs.dragTurboEndNs || nowNs < dcvs.wakeEndNs ||
                                     nowNs < dcvs.activeFloorEndNs ||
                                     nowNs < dcvs.frameHoldEndNs;
            if (wantGxAwake) ifpcHoldGx();
            else ifpcAllowCollapse();
        }

        if (dec.voteChanged) {
            const unsigned prevCur = dcvs.cur;
            const uint32_t busyPermille = ns ? uint32_t(busyNs * 1000ull / ns) : 0u;
            const bool voted = gpuVote(dec.wantLevel, busyPermille);
            const uint32_t slot = native_gpu_dcvs_log_count & 255;
            native_gpu_dcvs_log[slot][0] = nowNs / 1000;
            native_gpu_dcvs_log[slot][1] = (uint64_t)prevCur << 56 | (uint64_t)dec.wantLevel << 48 |
                                           (uint64_t)(voted ? dec.reason : 8) << 40 |
                                           (uint64_t)(busyNs * 100 / ns) << 32 | (uint32_t)dec.needMhz;
            boot_latency_record(4, prevCur, dec.wantLevel, voted ? dec.reason : 8, busyNs * 100 / ns,
                                dec.needMhz, voted ? dec.wantLevel : prevCur);
            native_gpu_dcvs_log_count = native_gpu_dcvs_log_count + 1;
            dcvs.commitVote(dec.wantLevel, voted);
            if (voted) {
                native_gpu_dcvs[1] = dcvs.cur;
                native_gpu_dcvs[2] = native_gpu_dcvs[2] + 1;
            } else {
                native_gpu_dcvs[3] = native_gpu_dcvs[3] + 1;
            }
            __atomic_store_n(&gDcvsAtTop, dcvs.cur >= top ? 1u : 0u, __ATOMIC_RELEASE);
            if (MUYU_GPU_TRACE_ON()) {
                const uint32_t curMhz = dcvs.cur <= 11u ? muyu_gpu_dcvs::kGpuMHz[dcvs.cur] : 0u;
                const uint32_t wantMhz = dec.wantLevel <= 11u ? muyu_gpu_dcvs::kGpuMHz[dec.wantLevel] : 0u;
                const uint32_t busLvl = native_gpu_perf_vote[1] & 0xffu;
                if (voted)
                    erhaiTraceSlow(&gMuyuGpuTrace, kErhaiTraceGpuFreq, curMhz, 0u,
                                   (uint32_t(dcvs.cur) & 0xffu) | (busLvl << 8) | (1u << 16));
                erhaiTraceSlow(&gMuyuGpuTrace, kErhaiTraceGpuCap,
                               (uint32_t(tcap) & 0xffu) | ((uint32_t(pcap) & 0xffu) << 8) |
                                   ((uint32_t(ecap) & 0xffu) << 16) | ((uint32_t(dec.reason) & 0xffu) << 24),
                               curMhz,
                               (uint32_t(dec.wantLevel) & 0xffu) | ((uint32_t(dcvs.cur) & 0xffu) << 8) |
                                   (voted ? (1u << 16) : 0u) |
                                   (__atomic_load_n(&gIfpcActive, __ATOMIC_RELAXED) ? (1u << 17) : 0u));
                if (deadlineBoost && voted && dec.wantLevel > prevCur) {
                    erhaiTraceSlow(&gMuyuGpuTrace, kErhaiTraceGpuDeadline, dlFence, wantMhz,
                                   1u | ((uint32_t(prevCur) & 0xffu) << 8) |
                                       ((uint32_t(dec.wantLevel) & 0xffu) << 16) | (busLvl << 24));
                    prevDlBoost = true;
                } else if (prevDlBoost && !deadlineBoost && voted) {
                    erhaiTraceSlow(&gMuyuGpuTrace, kErhaiTraceGpuDeadline, dlFence, curMhz,
                                   2u | ((uint32_t(prevCur) & 0xffu) << 8) |
                                       ((uint32_t(dcvs.cur) & 0xffu) << 16));
                    prevDlBoost = false;
                }
            }
        } else if (MUYU_GPU_TRACE_ON() && (!prevCapsInit || tcap != prevTcap || pcap != prevPcap || ecap != prevEcap)) {
            const uint32_t curMhz = dcvs.cur <= 11u ? muyu_gpu_dcvs::kGpuMHz[dcvs.cur] : 0u;
            erhaiTraceSlow(&gMuyuGpuTrace, kErhaiTraceGpuCap,
                           (uint32_t(tcap) & 0xffu) | ((uint32_t(pcap) & 0xffu) << 8) |
                               ((uint32_t(ecap) & 0xffu) << 16) | ((uint32_t(dec.reason) & 0xffu) << 24),
                           curMhz,
                           (uint32_t(dec.wantLevel) & 0xffu) | ((uint32_t(dcvs.cur) & 0xffu) << 8) |
                               (__atomic_load_n(&gIfpcActive, __ATOMIC_RELAXED) ? (1u << 17) : 0u));
        }
        if (MUYU_GPU_TRACE_ON()) {
            const uint64_t permille = (busyNs * 1000ull) / ns;
            const uint32_t curMhz = dcvs.cur <= 11u ? muyu_gpu_dcvs::kGpuMHz[dcvs.cur] : 0u;
            erhaiTraceSlow(&gMuyuGpuTrace, kErhaiTraceGpuFreq, curMhz,
                           permille > 1000ull ? 1000u : uint32_t(permille),
                           (uint32_t(dcvs.cur) & 0xffu) | ((native_gpu_perf_vote[1] & 0xffu) << 8));
            prevTcap = tcap; prevPcap = pcap; prevEcap = ecap; prevCapsInit = true;
        }
        if (winNs >= 10000000000ull) {
            const uint32_t busyPct = (uint32_t)(winBusy * 100 / winNs);
            const uint64_t topNs = atLevel[top];
            uint64_t mhzWeighted = 0;
            native_gpu_dcvs[4] = busyPct;
            for (unsigned l = 1; l <= top; ++l) {
                mhzWeighted += (atLevel[l] / 1000ull) * (uint64_t)muyu_gpu_dcvs::kGpuMHz[l];
                native_gpu_dcvs[(l <= 8 ? 4 : 6) + l] = (uint32_t)(atLevel[l] * 100 / winNs);
                atLevel[l] = 0;
            }
            if (metalStats && (winNs / 1000ull) > 0) {
                const uint32_t avgMhz = (uint32_t)(mhzWeighted / (winNs / 1000ull));
                const uint32_t topPct = (uint32_t)(topNs * 100 / winNs);
                const uint32_t ifpcPct = (uint32_t)(winIfpcNs * 100 / winNs);
                const uint32_t curVotes = native_gpu_dcvs[2];
                const uint32_t dVotes = curVotes - prevVotes;
                prevVotes = curVotes;
                const uint32_t curOob = __atomic_load_n(&gIfpcOobTransitions, __ATOMIC_RELAXED);
                const uint32_t dOob = curOob - prevOob;
                prevOob = curOob;
                IOLog("MuyuGpu: DCVS 10s: busy=%u%% ifpc=%u%% avg=%uMHz top%u=%u%% cur=%u(%uMHz) tcap=%u pcap=%u ecap=%u votes=%u oob=%u\n",
                      busyPct, ifpcPct, avgMhz, top, topPct, dcvs.cur, muyu_gpu_dcvs::kGpuMHz[dcvs.cur],
                      tcap, pcap, ecap, dVotes, dOob);
            }
            winBusy = winNs = winIfpcNs = 0;
        }
    }
}
void startGpuDcvs() {
    thread_t thread = nullptr;
    if (kernel_thread_start(gpuDcvsThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
void heartbeat();
volatile bool gHeartbeatThread;
void heartbeatThread(void *, wait_result_t) {heartbeat();}
// The heartbeat runs on its own thread from the end of the zap, so the GPU rows keep refreshing even if a self-test below
// stalls (int-027's first BoAlloc never returned and froze rows 4..7).
void startHeartbeatThread() {
    thread_t thread = nullptr;
    if (kernel_thread_start(heartbeatThread, nullptr, &thread) == KERN_SUCCESS) {thread_deallocate(thread); gHeartbeatThread = true;}
}
void heartbeat() {
    // Row 4 from now on: seconds since the run ended, GX state, and (only with GX on) the GPU status words, so a photo
    // tells a live kernel from a hung one and shows whether the GPU stays idle.
    const bool diag = bootArg("sheng-gpu-diag", 0) != 0;
    bool prevActive = false;
    uint32_t prevRptr = 0;
    char row[64];
    for (unsigned t = 0;; t += 2) {
        if (__atomic_load_n(&gHeartbeatPaused, __ATOMIC_SEQ_CST)) { prevActive = false; IOSleep(200); continue; }
        {
            struct HbTickGuard {
                bool active = false;
                HbTickGuard() {
                    __atomic_fetch_add(&gHeartbeatInTick, 1u, __ATOMIC_SEQ_CST);
                    if (__atomic_load_n(&gHeartbeatPaused, __ATOMIC_SEQ_CST)) {
                        __atomic_fetch_sub(&gHeartbeatInTick, 1u, __ATOMIC_RELEASE);
                        return;
                    }
                    active = true;
                }
                ~HbTickGuard() {
                    if (active) __atomic_fetch_sub(&gHeartbeatInTick, 1u, __ATOMIC_RELEASE);
                }
            } hbTickGuard;
            if (!hbTickGuard.active) { prevActive = false; IOSleep(200); continue; }
            uint32_t info = 0;
            bool auxInactive = false;
            {
                GpuAuxReadGuard aux;
                if (!aux.active) { prevActive = false; auxInactive = true; }
                else {
                    struct HeartbeatOobLock {
                bool locked = false;
                HeartbeatOobLock() {
                    if (gIfpcWanted && gIfpcOobLock) {
                        IOLockLock(gIfpcOobLock);
                        locked = true;
                    }
                }
                ~HeartbeatOobLock() {
                    if (locked) IOLockUnlock(gIfpcOobLock);
                }
            } oobLock;
            gColdDevice.io.read32(gColdDevice.io.cookie, ShengGmuCore, kG2hInfo, &info);
            const bool gx = !__atomic_load_n(&gIfpcActive, __ATOMIC_ACQUIRE) && gxOn() &&
                            muyu_gpu_ifpc::ahbFenceClean(&kIfpcOps, nullptr);
            const uint32_t rptr = gx ? gpuRd(A740_CP_RB_RPTR) : 0;
            const uint32_t wptr = gx ? gpuRd(A740_CP_RB_WPTR) : 0;
            const bool activeRing = gx && rptr != wptr;
            // Only treat the ring as stalled (and only then touch CP_SQE_STAT_ADDR debug index registers) when
            // RPTR failed to advance across two consecutive 2-second ticks; never write GX debug index registers
            // during normal active rendering.
            const bool stalled = activeRing && prevActive && rptr == prevRptr;
            prevActive = activeRing;
            prevRptr = rptr;
            if (stalled) {
                snprintf(row, sizeof row, "H%u R%x r%x/%x b%x i%x/%x j%x v%x/%x", t, gpuRd(A740_RBBM_STATUS), rptr,
                         wptr, gpuRd(0x0a66), gpuRd(0x0928) & 0xffffff, gpuRd(0x092a), gpuRd(0x092d),
                         gpuRd(0x0a6d) & 0xffffff, gpuRd(0x0a70));
                char stall[64];
                snprintf(stall, sizeof stall, "S%x/%x/%x I%x P%x/%x f%x a%x/%x c%x", gpuRd(0x0211), gpuRd(0x0212),
                         gpuRd(0x0213), gpuRd(0x0823), gpuRd(0x0824), gpuRd(0x0a61), gpuFsr(), gActlr, gActlrSet, gSacr);
                setRow(3, stall);
                uint32_t sqe[4];
                gpuWr(0x0908, 0); sqe[0] = gpuRd(0x0909); sqe[1] = gpuRd(0x0909);
                gpuWr(0x0a87, 0); sqe[2] = gpuRd(0x0a88); sqe[3] = gpuRd(0x0a88);
                snprintf(stall, sizeof stall, "Q br %x %08x bv %x %08x", sqe[0], sqe[1], sqe[2], sqe[3]);
                setRow(2, stall);
            } else if (gx) {
                if (native_adreno_coherence[0]) {
                    char sample[64];
                    const unsigned at = native_adreno_coherence[4] ? 5 : 1;
                    snprintf(sample, sizeof sample, "C%u m%u c%x u%x v%x",
                             native_adreno_coherence[0], native_adreno_coherence[4],
                             native_adreno_coherence[at], native_adreno_coherence[at + 1], native_adreno_coherence[at + 2]);
                    setRow(2, sample);
                    const uint32_t wcHits = __atomic_load_n(&native_adreno_wc_reassert_hits[0], __ATOMIC_RELAXED);
                    const uint32_t wcPages = __atomic_load_n(&native_adreno_wc_reassert_hits[1], __ATOMIC_RELAXED);
                    const uint32_t wcDistrusted = native_adreno_wc_distrusted;
                    static uint32_t lastWcHits = 0u, lastWcPages = 0u, lastWcDistrusted = 0u;
                    if (wcHits != lastWcHits || wcPages != lastWcPages || wcDistrusted != lastWcDistrusted) {
                        lastWcHits = wcHits;
                        lastWcPages = wcPages;
                        lastWcDistrusted = wcDistrusted;
                        IOLog("MuyuGpu: wc reassert hits=%u pages=%u distrusted=%u\n", wcHits, wcPages, wcDistrusted);
                    }
                }
                const volatile uint32_t *mem = reinterpret_cast<const volatile uint32_t *>(gGpuCpu[2]);
                const uint32_t gfsr = gSmmuMap ? *reinterpret_cast<volatile uint32_t *>(gSmmuMap->getVirtualAddress() + 0x48) : 0xdead;
                snprintf(row, sizeof row, "H%u R%x I%x F%x r%x/%x f%x g%x s%x G%x q%u u%llu", t, gpuRd(A740_RBBM_STATUS),
                         gpuRd(A740_RBBM_INT_0_STATUS), gpuRd(A740_CP_HW_FAULT), rptr, wptr,
                         mem ? mem[1] : 0, info, gpuFsr(), gfsr, gIrqCount,
                         (unsigned long long)armcpu_spi_unhandled);
            } else {
                snprintf(row, sizeof row, "H%u gx-off g%x", t, info);
            }
            setRow(4, row);
                    if (diag && !stalled) gicRow();
                }
            }
            if (auxInactive) {
                // Leave hbTickGuard scope before sleeping 2 s so suspend stopTimers never times out.
            } else {
#if !defined(TARGET_OS_OSX) || !TARGET_OS_OSX
                metalRows();
#endif
                if (diag) {
                    registerExecObserver();
                    if (t == 4 || t == 40 || t == 120) ipiSelfTest();
                }
            }
        }
        IOSleep(2000);
    }
}

void gpuOn() {
    NativeAdrenoGpuContextSetChip(0x43030b00);
    char row[64];
    ShengGmuIo &io = gColdDevice.io;
    uint32_t *g = native_gpu_gx;
    auto rd = [&](unsigned w, uint32_t at) {uint32_t v = 0xdeadbeef; io.read32(io.cookie, w, at, &v); return v;};
    native_gpu_power_stage = 0x81;
    // a6xx_gmu_resume, after a successful a6xx_hfi_start: clear GMU2HOST and unmask only CM3_FAULT (A6XX_HFI_IRQ_MASK).
    io.write32(io.cookie, ShengGmuCore, kG2hClr, ~0u);
    io.write32(io.cookie, ShengGmuCore, kG2hMask, ~(1u << 23));
    io.barrier(io.cookie);
    g[3] = rd(ShengGmuCore, kGxStatus);
    // a6xx_gmu_set_initial_freq -> a6xx_hfi_set_freq: {ack_type 1 (blocking), freq index, bw index}. `sheng-gpu-perf=<n>` picks the
    // GPU OPP (1 = 220 MHz ... 8 = 680 MHz, default 1) and the bandwidth level that OPP's opp-peak-kBps names; the bandwidth vote is
    // also the DDR floor while the GPU is on (no GPU DCVS changes either afterwards).
    unsigned perf = 1, bw = 1;
    PE_parse_boot_argn("sheng-gpu-perf", &perf, sizeof(perf));
    perf = ShengGmuPerfVote ? ShengGmuPerfVote(perf, &bw) : 1;
    if (!ShengGmuPerfVote) bw = 1;
    native_gpu_perf_vote[0] = perf; native_gpu_perf_vote[1] = bw;
    const uint32_t vote[3] = {1, perf, bw};
    uint32_t out[16], error = 0;
    size_t count = 0;
    g[0] = lockedHfiExchange(30, vote, 3, 1000, out, 16, &count, &error);
    g[1] = error;
    native_gpu_power_stage = 0x82;
    if (!g[0]) {
        // hw_init: a6xx_gmu_set_oob(GMU_OOB_GPU_SET), non-legacy bits: request 30, ack 31, 10 ms at 100 us.
        io.write32(io.cookie, ShengGmuCore, kH2gSet, 1u << 30);
        io.barrier(io.cookie);
        for (g[2] = 1; g[2] <= 100; ++g[2]) {
            if (rd(ShengGmuCore, kG2hInfo) & (1u << 31)) break;
            IODelay(100);
        }
        io.write32(io.cookie, ShengGmuCore, kG2hClr, 1u << 31);
        io.barrier(io.cookie);
    }
    g[4] = rd(ShengGmuCore, kGxStatus);
    uint32_t gdscr = 0;
    if (gVa[GPB_WIN_GPUCC]) gdscr = *reinterpret_cast<volatile uint32_t *>(gVa[GPB_WIN_GPUCC] + GPB_CC_GX_GDSCR);
    g[5] = gdscr;
    native_gpu_power_stage = 0x83;
    // GX on per a7xx_gmu_gx_is_on: GX_HM_GDSC_POWER_OFF (bit 0) and GX_HM_CLK_OFF (bit 1) both clear.
    const bool gx = g[2] <= 100 && !(g[4] & 3);
    if (gx) {
        g[6] = rd(ShengGmuGpu, kRbbmStatus);
        g[7] = rd(ShengGmuGpu, kGbifHalt);
    }
    // X v<vote status>/<fw error> o<ack polls, 101 = none> x<gx before>><after> c<GX GDSCR> R<RBBM_STATUS> H<GBIF_HALT>
    if (gx) snprintf(row, sizeof row, "X v%u/%x o%u x%x>%x c%08x R%08x H%x P%u/%u", g[0], g[1], g[2], g[3], g[4], g[5], g[6], g[7],
                      native_gpu_perf_vote[0], native_gpu_perf_vote[1]);
    else snprintf(row, sizeof row, "X v%u/%x o%u x%x>%x c%08x gx-off P%u/%u", g[0], g[1], g[2], g[3], g[4], g[5],
                   native_gpu_perf_vote[0], native_gpu_perf_vote[1]);
    setRow(5, row);
    native_gpu_power_stage = gx ? 0x87 : 0x8f;
    if (gx && mode() >= 9) gpuStart();
    if (gHeartbeatThread) for (;;) IOSleep(60000);
    heartbeat();
}
void gmuColdStart(const gpb_result &r) {
    char row[64];
    native_gpu_power_stage = 0x71;
    if (!ShengGmuColdStart || !ShengGmuBindMmio || !NativeAdrenoGmuContextPayloads || !native_adreno_firmware_image ||
        !&native_adreno_firmware_image_size || native_adreno_firmware_image_size < 4) {
        setRow(7, "S nolink");
        return;
    }
    for (unsigned w = 0; w < 5; ++w) {
        IODeviceMemory *memory = IODeviceMemory::withRange(kColdPhys[w], kColdLen[w]);
        if (memory) {
            gColdMaps[w] = OSSharedPtr<IOMemoryMap>(memory->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
            memory->release();
        }
        if (!gColdMaps[w]) {setRow(7, "S nomap window"); return;}
        gColdMmio.windows[w] = {reinterpret_cast<volatile unsigned char *>(gColdMaps[w]->getVirtualAddress()), kColdPhys[w],
                                kColdLen[w]};
    }
    NativeAdrenoGmuPayload payloads[5];
    const IOReturn got = NativeAdrenoGmuContextPayloads(payloads);
    if (got) {snprintf(row, sizeof row, "S payloads %x", static_cast<unsigned>(got)); setRow(7, row); return;}
    ShengGmuMemory *memory[5] = {&gColdConfig.icache, &gColdConfig.dummy, &gColdConfig.debug, &gColdConfig.log, &gColdConfig.hfi};
    for (unsigned i = 0; i < 5; ++i) {
        IODeviceMemory *m = IODeviceMemory::withRange(payloads[i].physical, payloads[i].bytes);
        if (m) {
            gPayloadMaps[i] = OSSharedPtr<IOMemoryMap>(m->map(kIOMapAnywhere | kIOMapWriteCombineCache), OSNoRetain);
            m->release();
        }
        if (!gPayloadMaps[i]) {setRow(7, "S nomap payload"); return;}
        *memory[i] = {reinterpret_cast<volatile uint32_t *>(gPayloadMaps[i]->getVirtualAddress()), payloads[i].bytes,
                      payloads[i].iova};
    }
    ShengGmuDevice &d = gColdDevice;
    d = {};
    if (ShengGmuBindMmio(&gColdMmio, &d.io)) {setRow(7, "S bind refused"); return;}
    d.services = {nullptr, coldSha256, coldNow, coldWait};
    gColdConfig.chip_id = 0x43030b00;
    gColdConfig.firmware = native_adreno_firmware_image;
    gColdConfig.firmware_bytes = static_cast<size_t>(native_adreno_firmware_image_size);
    gColdConfig.poll_budget = 200;   // ShengGmu also stops each poll at 10 ms, as gmu_poll_timeout(.., 100, 10000)
    // a6xx_gmu_resume, before a6xx_gmu_fw_start: clear every AO interrupt and unmask only the fatal ones.
    d.io.write32(d.io.cookie, ShengGmuCore, kAoIrqClr, ~0u);
    d.io.write32(d.io.cookie, ShengGmuCore, kAoIrqMask, ~kAoFatal);
    // Clear any latched GMU2HOST CM3_FAULT (bit 23) and AHB fence before ShengGmuColdStart():
    // ShengGmu.c:110 check_faults() fails immediately with ShengGmuFault if bit 23 remained set.
    d.io.write32(d.io.cookie, ShengGmuCore, kG2hClr, ~0u);
    d.io.write32(d.io.cookie, ShengGmuCore,
                 muyu_gpu_suspend::gmuRegByte(muyu_gpu_suspend::kGmuRegAoAhbFenceCtrl), 0u);
    d.io.barrier(d.io.cookie);
    uint32_t before[4], after[4];
    readGmuState(before);
    const ShengGmuStartupLimits limits = {1000, 100, 50000, 2000000};
    setRow(7, "S running");
    native_gpu_power_stage = 0x72;
    const ShengGmuStatus status = ShengGmuColdStart(&d, &gColdConfig, &gStartup, &limits, &gColdResult);
    native_gpu_power_stage = status ? 0x7f : 0x77;
    readGmuState(after);
    const ShengGmuResult &l = gColdResult.load;
    const AdrenoHfiStartupResult &p = gColdResult.protocol;
    // GPU1: state before > after (SYSRESET/TCM_RET/RSC busy/HFI status); running firmware reads 0/1/0/1
    snprintf(row, sizeof row, "GPU m7 G%x/%x/%x/%x>G%x/%x/%x/%x", before[0], before[1], before[2], before[3], after[0],
             after[1], after[2], after[3]);
    setRow(4, row);
    // GPU3: P<protocol status> g<stage> k<acknowledged stage mask> e<firmware error> t<transport> n<published commands>
    //   <elapsed ms> s<skipped response packets> h<first skipped header> r<its return header> (int-013: P8 t6 on the
    //   first reply, which the old exact-header match rejected)
    const AdrenoHfi &q = gColdDevice.hfi;
    snprintf(row, sizeof row, "P%u g%u k%x e%x t%u n%u %llums s%u h%x r%x", gColdResult.protocol_status, p.stage,
             p.acknowledged_stages, p.firmware_error, p.transport_status, p.published_commands,
             static_cast<unsigned long long>(p.elapsed_us / 1000), q.skipped, q.skipped_header, q.skipped_ret);
    setRow(6, row);
    // GPU4: S<ShengGmuStatus> ph<load phase> h<hash ok> f<FW_INIT_RESULT> H<HFI status> r<FW ready>/<HFI ready>
    //   a<AO fault status> c<GMU2HOST info> v<reset verified>
    snprintf(row, sizeof row, "S%u ph%u h%u f%x H%x r%u%u a%x c%x v%u", status, l.phase, l.complete_hash_verified,
             l.firmware_init_result, l.hfi_status, l.firmware_ready_observed, l.hfi_ready_observed, l.ao_fault_status,
             l.cm3_fault_status, l.reset_verified);
    setRow(7, row);
    IOLog("MuyuGpu: HFI cold-start status=%u proto=%u stage=%u polls=%u cmd1_polls=%u elapsed=%lluus cmd1=%lluus "
          "budget=(polls=%u wait=%uus cmd=%lluus tot=%lluus) cmd1_q0=%u/%u->%u/%u cmd1_q1=%u/%u->%u/%u\n",
          unsigned(status), unsigned(gColdResult.protocol_status), unsigned(p.stage), p.poll_reads,
          p.first_cmd_poll_reads, static_cast<unsigned long long>(p.elapsed_us),
          static_cast<unsigned long long>(p.first_cmd_elapsed_us), limits.polls_per_command, limits.wait_interval_us,
          static_cast<unsigned long long>(limits.command_timeout_us),
          static_cast<unsigned long long>(limits.total_timeout_us), p.first_cmd_before_rw[0],
          p.first_cmd_before_rw[1], p.first_cmd_after_rw[0], p.first_cmd_after_rw[1], p.first_cmd_before_rw[2],
          p.first_cmd_before_rw[3], p.first_cmd_after_rw[2], p.first_cmd_after_rw[3]);
    if (mode() >= 8 && status == ShengGmuSuccess) gpuOn();
    (void)r;
}
void gmuPrerequisites(const gpb_result &r) {
    char row[64];
    gpb_io io{nullptr, rd, wr, delayUs};
    gpb_result scratch = r;   // gpb_rd records io_error into this copy, not into the published result
    gpb_gmu_clocks &k = native_gpu_gmu_clocks;
    native_gpu_power_stage = 0x51;
    gpb_read_gmu_clocks(&io, &scratch, &k);
    // K p<PLL1 MODE> o<OPMODE> l<L_VAL> g<gmu root off><cfg> h<hub root off><cfg>
    //   b<cx_gmu><cxo><hub_cx_int><demet><gcc axi><gcc memnoc> v<GPLL0 vote bits 15/16>
    if (!k.done) snprintf(row, sizeof row, "K skip");
    else snprintf(row, sizeof row, "p%08x o%x l%08x g%x%03x h%x%03x b%x%x%x%x%x%x v%x", k.pll1_mode, k.pll1_opmode,
                  k.pll1_l, k.gmu_cmd >> 31, k.gmu_cfg & 0x7ff, k.hub_cmd >> 31, k.hub_cfg & 0x7ff,
                  gpb_branch_digit(k.cx_gmu), gpb_branch_digit(k.cxo), gpb_branch_digit(k.hub_cx_int),
                  gpb_branch_digit(k.demet), gpb_branch_digit(k.axi), gpb_branch_digit(k.memnoc), (k.gpll0_vote >> 15) & 3);
    setRow(6, row);
    if (mode() >= 6 && k.done) {
        // C s<last step> f<0 ok, 1 timeout/refused, 2 I/O> l<lock polls> u<hub>/<gmu update polls> then PLL1 MODE/OPMODE
        //   and the hub/gmu CFG low bits after the switch (505 = GPLL0/3, 303 = PLL1/2)
        native_gpu_power_stage = 0x61;
        gpb_gmu_clock_on &o = native_gpu_gmu_clock_on;
        gpb_gmu_clocks_on_locked(&io, &scratch, &k, &o, &sm8750_gcc_vote_owner, GPB_GCC_VOTE_OWNER_GPU);
        snprintf(row, sizeof row, "C s%u f%u l%u u%u/%u p%08x o%x h%03x g%03x", o.step, o.failed, o.lock_polls, o.hub_polls,
                 o.gmu_polls, o.pll1_mode, o.pll1_opmode, o.hub_cfg & 0x7ff, o.gmu_cfg & 0x7ff);
        setRow(5, row);
        gpb_gmu_clocks after;
        gpb_read_gmu_clocks(&io, &scratch, &after);
        snprintf(row, sizeof row, "p%08x o%x l%08x g%x%03x h%x%03x b%x%x%x%x%x%x v%x", after.pll1_mode, after.pll1_opmode,
                 after.pll1_l, after.gmu_cmd >> 31, after.gmu_cfg & 0x7ff, after.hub_cmd >> 31, after.hub_cfg & 0x7ff,
                 gpb_branch_digit(after.cx_gmu), gpb_branch_digit(after.cxo), gpb_branch_digit(after.hub_cx_int),
                 gpb_branch_digit(after.demet), gpb_branch_digit(after.axi), gpb_branch_digit(after.memnoc),
                 (after.gpll0_vote >> 15) & 3);
        setRow(6, row);
        k.cx_gmu = after.cx_gmu;
    }
    // Command DB: copy with aligned 32-bit reads (the mapping is Device memory), then parse a stable snapshot.
    native_gpu_power_stage = 0x52;
    unsigned parse = 9, build = 9;
    uint32_t version = 0, magic = 0;
    if (!gCmdDb) gCmdDb = static_cast<uint8_t *>(IOMallocData(kCmdDbBytes));
    volatile uint32_t *db = gCmdDb ? mapWords(kCmdDbBase, kCmdDbBytes, gCmdDbMap) : nullptr;
    if (db) {
        for (uint64_t i = 0; i < kCmdDbBytes / 4; ++i) {
            const uint32_t w = db[i];
            memcpy(gCmdDb + 4 * i, &w, 4);
        }
        memcpy(&version, gCmdDb, 4);
        memcpy(&magic, gCmdDb + 4, 4);
        if (ShengGmuCommandDbInputs && ShengGmuBuildStartup) {
            gVoteInputs = {};
            gVoteInputs.chip_id = 0x43030b00;   // SM8635 Adreno 735 (gen7_11_0)
            const unsigned rawAcd = bootArg("sheng-gpu-acd", SHENG_GMU_ACD_STOCK);
            const unsigned acdMode = ShengGmuResolveAcdMode
                ? ShengGmuResolveAcdMode(rawAcd)
                : (rawAcd <= SHENG_GMU_ACD_MILD ? rawAcd : SHENG_GMU_ACD_STOCK);
            gVoteInputs.enable_acd = acdMode;
            __atomic_store_n(&gGpuAcdMode, acdMode, __ATOMIC_RELEASE);
            gIfpcWanted = bootArg("sheng-gpu-ifpc", muyuGpuTurnipDefaultIfpc(muyu_gpu_turnip_enabled())) != 0;
            gIfpcInterframe = gIfpcWanted && (bootArg("muyu-gpu-ifpc-interframe", 0) == 1u);
            gVoteInputs.enable_ifpc = gIfpcWanted ? 1u : 0u;
            parse = ShengGmuCommandDbInputs(gCmdDb, kCmdDbBytes, version, &gVoteInputs);
            if (parse == ShengGmuDbSuccess) build = ShengGmuBuildStartup(&gVoteInputs, &gStartup);
            const char *acdName = (acdMode == SHENG_GMU_ACD_OFF) ? "off"
                : ((acdMode == SHENG_GMU_ACD_MILD) ? "mild" : "stock");
            const uint32_t l9Acd = ShengGmuAcdWordForLevel ? ShengGmuAcdWordForLevel(acdMode, 9u) : 0u;
            const uint32_t l10Acd = ShengGmuAcdWordForLevel ? ShengGmuAcdWordForLevel(acdMode, 10u) : 0u;
            const uint32_t l11Acd = ShengGmuAcdWordForLevel ? ShengGmuAcdWordForLevel(acdMode, 11u) : 0u;
            IOLog("MuyuGpu: ACD mode=%u(%s) mask=%#x cnt=%u L9=%#x L10=%#x L11=%#x build=%u\n",
                  acdMode, acdName, gStartup.acd_enable_mask, gStartup.acd_count,
                  l9Acd, l10Acd, l11Acd, build);
        } else parse = 8;
    }
    // GMU state words, only with the GMU clock and the GPUCC AHB clock already running (nothing here enables them).
    native_gpu_power_stage = 0x53;
    bool gmu = gpb_gmu_regs_readable(&scratch, &k);
    if (gmu) {
        volatile uint32_t *core = mapWords(kGmuPhys[0], kGmuLen[0], gGmuMaps[0]);
        volatile uint32_t *rscc = mapWords(kGmuPhys[1], kGmuLen[1], gGmuMaps[1]);
        volatile uint32_t *misc = mapWords(kGmuPhys[2], kGmuLen[2], gGmuMaps[2]);
        gmu = core && rscc && misc;
        if (gmu) {
            native_gpu_gmu_state[0] = core[kGmuSysReset / 4];
            native_gpu_gmu_state[1] = misc[kCxMiscTcmRet / 4];
            native_gpu_gmu_state[2] = rscc[kRsccSeqBusy / 4];
            native_gpu_gmu_state[3] = core[kGmuHfiStatus / 4];
        }
    }
    // D v<version> m<magic> p<parse ShengGmuDbStatus> s<build AdrenoHfiStartupStatus> x<GMxC present> then
    //   G<sysreset>/<tcm ret>/<rsc busy>/<hfi status>, or G- when the GMU clock is off
    char gmuText[32];
    if (gmu) snprintf(gmuText, sizeof gmuText, "G%x/%x/%x/%x", native_gpu_gmu_state[0], native_gpu_gmu_state[1],
                      native_gpu_gmu_state[2], native_gpu_gmu_state[3]);
    else snprintf(gmuText, sizeof gmuText, "G-");
    // Row 4 keeps the mode and the power summary and carries the GMU state, so a command-DB diagnostic in row 7 never hides it.
    snprintf(row, sizeof row, "GPU m%u io=%d pw%u%u %s", r.mode, r.io_error, r.powered_cx, r.powered_clocks, gmuText);
    setRow(4, row);
    if (parse != ShengGmuDbSuccess && parse != 9) {
        // H<slv_id>:<cnt> of the slave table (cmd_db_header.header[i], 16 bytes from offset 8) up to the first zero id
        int at = snprintf(gmuText, sizeof gmuText, "H");
        for (unsigned i = 0; i < 8 && at < static_cast<int>(sizeof gmuText) - 8; ++i) {
            uint16_t id, cnt;
            memcpy(&id, gCmdDb + 8 + 16 * i, 2);
            memcpy(&cnt, gCmdDb + 8 + 16 * i + 6, 2);
            if (!id) break;
            at += snprintf(gmuText + at, sizeof gmuText - static_cast<size_t>(at), "%x:%x ", id, cnt);
        }
    }
    if (gmuText[0] == 'H') snprintf(row, sizeof row, "D p%u %s", parse, gmuText);   // int-011 read v1 m0c0330db already
    else snprintf(row, sizeof row, "D v%x m%08x p%u s%u x%u %s", version, magic, parse, build, gVoteInputs.gmxc_present,
                  gmuText);
    setRow(7, row);
    native_gpu_power_stage = 0x5f;
    if (mode() >= 7) {
        const gpb_gmu_clock_on &o = native_gpu_gmu_clock_on;
        const bool idle = gmu && native_gpu_gmu_state[0] == 1 && !native_gpu_gmu_state[1] && !native_gpu_gmu_state[2] &&
                          !native_gpu_gmu_state[3];
        if (o.step == 7 && !o.failed && parse == ShengGmuDbSuccess && build == AdrenoHfiStartupSuccess && idle)
            gmuColdStart(r);
        else {
            snprintf(row, sizeof row, "S skip c%u/%u p%u s%u i%u", o.step, o.failed, parse, build, idle);
            setRow(7, row);
        }
    }
}
void probeThread(void *, wait_result_t) {
    if (!gHfiLock) gHfiLock = IOLockAlloc();
    unsigned trace = 0;
    if (PE_parse_boot_argn("sheng-gpu-trace", &trace, sizeof trace) && trace) boot_latency_start();
    registerExecObserver();
    unsigned mode = 9;
    PE_parse_boot_argn("sheng-gpu-power", &mode, sizeof mode);
    {unsigned us = 0; if (PE_parse_boot_argn("sheng-gpu-pause-us", &us, sizeof us) && us >= 20 && us <= 100000) gPauseUs = us;}
    {unsigned idle = 0; if (PE_parse_boot_argn("muyu-gpu-idle", &idle, sizeof idle)) muyu_gpu_set_idle_mode(idle);}
    {unsigned iddr = 0; if (PE_parse_boot_argn("muyu-gpu-idle-ddr", &iddr, sizeof iddr)) muyu_gpu_set_idle_ddr_level(iddr);}
    if (mode > 9) mode = 9;
    unsigned delay = 1;
    PE_parse_boot_argn("sheng-gpu-delay", &delay, sizeof delay);
    if (delay) IOSleep(delay * 1000);
    // Do not race single-core early bsd_init against HFI startup even with sheng-gpu-delay=0.
    for (unsigned waited = 0; waited < 1500 && !__atomic_load_n(&armcpu_smp_running, __ATOMIC_ACQUIRE) &&
         processor_avail_count <= 1u; waited += 50) {
        IOSleep(50);
    }
    native_gpu_power_stage = 1;
    unsigned have = 0;
    for (unsigned w = 0; w < 5; ++w) {
        IODeviceMemory *memory = IODeviceMemory::withRange(kPhys[w], kLen[w]);
        if (!memory) continue;
        gMaps[w] = OSSharedPtr<IOMemoryMap>(memory->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
        memory->release();
        if (gMaps[w]) {gVa[w] = static_cast<uintptr_t>(gMaps[w]->getVirtualAddress()); have |= 1u << w;}
    }
    // Rows first show "mapped" so a fault in the sequence still leaves the stage on screen.
    char row[64];
    snprintf(row, sizeof row, "GPU m%u mapped=%02x running", mode, have);
    setRow(4, row);
    native_gpu_power_stage = 2;
    gpb_io io{nullptr, rd, wr, delayUs};
    gpb_run(&io, mode, have, &native_gpu_power_result);
    publish(native_gpu_power_result);
    native_gpu_power_stage = 3;
    if (mode >= 4) gmuContext(native_gpu_power_result);
    if (mode >= 5 && native_gpu_gmu_context.step == NativeAdrenoGmuContext::Ready && !native_gpu_gmu_context.status)
        gmuPrerequisites(native_gpu_power_result);
}
}

// The channel is static for the lifetime of MuyuGpu, including GPU recovery.
extern "C" volatile uint32_t *native_gpu_display_irq(void) {
    return gIrqAttached ? &gIrqCount : nullptr;
}

extern "C" void native_gpu_note_input_event(void) {
    if (&native_hid_input_events)
        __atomic_add_fetch(&native_hid_input_events[6], 1u, __ATOMIC_RELEASE);
    IOLock *lk = __atomic_load_n(&gDcvsLock, __ATOMIC_ACQUIRE);
    if (lk) {
        // Always wake a sleeping gpuDcvsThread on touch input (avoid suppressing first touch
        // on stale gDcvsAtTop and eliminating 100-250 ms idle ramp lag).
        IOLockLock(lk);
        IOLockWakeup(lk, &gDcvsWake, true);
        IOLockUnlock(lk);
    }
}

static constexpr uint32_t kNativeGpuDeadlineFenceOnly = 1u;

extern "C" uint32_t muyu_gpu_frame_events(void) {
    return __atomic_load_n(&gDeadlineEventCount, __ATOMIC_ACQUIRE);
}

extern "C" void native_gpu_note_fence_deadline(uint32_t fence, uint64_t deadlineAbs, uint32_t flags) {
    const bool fenceOnly = (flags & kNativeGpuDeadlineFenceOnly) != 0u;
    if (!deadlineAbs || (fenceOnly && !fence)) return;
    if (MUYU_GPU_TRACE_ON()) {
        const uint64_t nowAbs = mach_absolute_time();
        const uint64_t toDlUs = deadlineAbs > nowAbs ? gpuMachNs(deadlineAbs - nowAbs) / 1000ull : 0ull;
        const uint32_t toDlSat = toDlUs > UINT32_MAX ? UINT32_MAX : uint32_t(toDlUs);
        erhaiTraceSlow(&gMuyuGpuTrace, kErhaiTraceGpuDeadline, fence, toDlSat, 0u);
    }
    if (!fenceOnly)
        __atomic_add_fetch(&gDeadlineEventCount, 1u, __ATOMIC_RELEASE);
    IOLock *lk = __atomic_load_n(&gDcvsLock, __ATOMIC_ACQUIRE);
    if (!lk) return;
    IOLockLock(lk);
    if (fence) {
        const bool newer = !gDeadlineFence || static_cast<int32_t>(fence - gDeadlineFence) > 0 ||
                           (fence == gDeadlineFence && deadlineAbs < gDeadlineAbs);
        if (newer) {
            gDeadlineFence = fence;
            gDeadlineAbs = deadlineAbs;
        }
    }
    if (!__atomic_load_n(&gDcvsAtTop, __ATOMIC_ACQUIRE) || __atomic_load_n(&gIfpcActive, __ATOMIC_ACQUIRE))
        IOLockWakeup(lk, &gDcvsWake, true);
    IOLockUnlock(lk);
}

extern "C" void muyu_gpu_llcc_probe_readonly(void) {
    probeSm8635LlccReadonly();
}

// ---- IOPM suspend/resume (RSCC is separately opt-in) ----
extern "C" void native_adreno_suspend_set_paused(bool paused) __attribute__((weak));
extern "C" void native_adreno_suspend_set_failed(bool failed) __attribute__((weak));
extern "C" uint32_t native_adreno_suspend_pending_count(void) __attribute__((weak));
extern "C" void native_adreno_suspend_set_hangcheck_paused(bool paused) __attribute__((weak));
extern "C" bool native_adreno_suspend_wait_hangcheck_idle(uint32_t timeoutUs) __attribute__((weak));
extern "C" void native_adreno_suspend_set_timers_paused(bool paused) __attribute__((weak));
extern "C" bool native_adreno_suspend_wait_timers_idle(uint32_t timeoutUs) __attribute__((weak));
extern "C" int native_adreno_suspend_drain(uint32_t timeoutUs, bool *poisonedOut) __attribute__((weak));
extern "C" bool native_adreno_suspend_is_poisoned(void) __attribute__((weak));
extern "C" IOReturn native_adreno_suspend_reset_after_cold_restart(uint32_t completed) __attribute__((weak));

namespace {

muyu_gpu_suspend::Machine gPmMachine;
muyu_gpu_suspend::HfiDiag gPmLastHfiDiag{};
extern const muyu_gpu_suspend::Ops kPmOps;
void pmDelayUs(void *, uint32_t us);
muyu_gpu_suspend::RsccTransition gPmRscc;
bool gPmRsccEnabled = false;
IOLock *gPmLock = nullptr;
bool gPmEnabled = false;
const char *gPmDrainLabel = "ok";

uint32_t pmSlumberVoteMode() {
    unsigned v = 0u;
    PE_parse_boot_argn("muyu-gpu-slumber-vote", &v, sizeof v);
    return v > 1u ? 1u : v;
}

void pmReadHfiQueueRw(uint32_t *q0rw, uint32_t *q1rw) {
    *q0rw = 0u;
    *q1rw = 0u;
    const volatile uint32_t *shared = gColdDevice.hfi.shared;
    if (!shared || (reinterpret_cast<uintptr_t>(shared) & 4095u)) return;
    __asm__ volatile("dmb oshld" ::: "memory");
    const volatile uint32_t *q0 = shared + 6;
    const volatile uint32_t *q1 = shared + 6 + 12;
    *q0rw = ((q0[10] & 0xffffu) << 16) | (q0[11] & 0xffffu);
    *q1rw = ((q1[10] & 0xffffu) << 16) | (q1[11] & 0xffffu);
}

void pmSampleHfiDiag(muyu_gpu_suspend::HfiDiag *out) {
    if (!out) return;
    muyu_gpu_suspend::HfiDiag d = gPmLastHfiDiag;
    d.hfi_poisoned = gColdDevice.hfi.poisoned;
    d.hfi_pending = gColdDevice.hfi.pending_header;
    d.hfi_skipped = gColdDevice.hfi.skipped;
    d.hfi_skip_code = gColdDevice.hfi.skipped_code;
    pmReadHfiQueueRw(&d.hfi_q0_rw, &d.hfi_q1_rw);
    uint32_t v = 0u, ctrl = 0u, stat = 0u, rsccBusy = 0u;
    if (gColdMaps[0] && gColdDevice.io.read32) {
        if (gColdDevice.io.read32(gColdDevice.io.cookie, ShengGmuCore,
                                  muyu_gpu_suspend::gmuRegByte(muyu_gpu_suspend::kGmuRegHfiCtrlStatus), &v) == 0)
            d.hfi_ctrl = v;
        if (gColdDevice.io.read32(gColdDevice.io.cookie, ShengGmuCore,
                                  muyu_gpu_suspend::gmuRegByte(muyu_gpu_suspend::kGmuRegGmu2HostInfo), &v) == 0)
            d.g2h_info = v;
        if (gColdDevice.io.read32(gColdDevice.io.cookie, ShengGmuCore,
                                  muyu_gpu_suspend::gmuRegByte(muyu_gpu_suspend::kGmuRegAoBusyStatus), &v) == 0)
            d.ao_busy = v;
        if (gColdDevice.io.read32(gColdDevice.io.cookie, ShengGmuCore,
                                  muyu_gpu_suspend::gmuRegByte(muyu_gpu_suspend::kGmuRegSptpracPwrClkStatus), &v) == 0)
            d.gx_status = v;
        (void)gColdDevice.io.read32(gColdDevice.io.cookie, ShengGmuCore,
                                    muyu_gpu_suspend::gmuRegByte(muyu_gpu_suspend::kGmuRegAoAhbFenceCtrl), &ctrl);
        (void)gColdDevice.io.read32(gColdDevice.io.cookie, ShengGmuCore,
                                    muyu_gpu_suspend::gmuRegByte(muyu_gpu_suspend::kGmuRegAhbFenceStatus), &stat);
        d.ahb_fence = ((ctrl & 0xffffu) << 16) | (stat & 0xffffu);
    }
    if (gColdMaps[1] && gColdDevice.io.read32) {
        (void)gColdDevice.io.read32(gColdDevice.io.cookie, ShengGmuRscc,
                                    muyu_gpu_suspend::kRsccRegSeqBusyDrv0 * 4u, &rsccBusy);
    }
    d.oob_ifpc = (gIfpcWanted ? 1u : 0u) |
                 (gBoardOobState.perfHeld ? 2u : 0u) |
                 (__atomic_load_n(&gIfpcActive, __ATOMIC_ACQUIRE) ? 4u : 0u) |
                 (rsccBusy ? 8u : 0u) |
                 (pmSlumberVoteMode() ? 16u : 0u);
    *out = d;
}

void pmCaptureDiag(void *, muyu_gpu_suspend::HfiDiag *out) {
    pmSampleHfiDiag(out);
}

void pmSetSuspendFailed(void *, bool failed) {
    if (failed && muyu_gpu_turnip_enabled()) muyu_gpu_turnip_lose();
    if (native_adreno_suspend_set_failed) native_adreno_suspend_set_failed(failed);
}

uint32_t pmPendingSubmits(void *) {
    if (muyu_gpu_turnip_enabled()) return muyu_gpu_turnip_pm_pending_count();
    return native_adreno_suspend_pending_count ? native_adreno_suspend_pending_count() : 0u;
}

uint64_t pmNowUs(void *) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000ull;
}

bool pmIsReady(void *) {
    return gColdDevice.io.cookie != nullptr &&
           gColdMaps[0] && gColdMaps[1] && gColdMaps[3] && gColdMaps[4] &&
           gMaps[0] && gMaps[1] && gMaps[2] &&
           __atomic_load_n(&gGpuStartComplete, __ATOMIC_ACQUIRE) != 0u;
}

bool pmIsPoisoned(void *) {
    if (muyu_gpu_turnip_enabled()) return muyu_gpu_turnip_pm_is_poisoned();
    return native_adreno_suspend_is_poisoned && native_adreno_suspend_is_poisoned();
}

void pmPauseSubmits(void *, bool paused) {
    if (muyu_gpu_turnip_enabled()) { muyu_gpu_turnip_pm_set_paused(paused); return; }
    if (native_adreno_suspend_set_paused) native_adreno_suspend_set_paused(paused);
}

int pmDrainSubmits(void *, uint32_t timeoutUs) {
    bool poisoned = false;
    if (muyu_gpu_turnip_enabled()) {
        const int rc = muyu_gpu_turnip_pm_drain(timeoutUs, &poisoned);
        if (rc == 0) gPmDrainLabel = "ok";
        else if (rc == -1 || poisoned) gPmDrainLabel = "poisoned";
        else gPmDrainLabel = "timeout";
        return rc;
    }
    if (!native_adreno_suspend_drain) { gPmDrainLabel = "ok"; return 0; }
    const int rc = native_adreno_suspend_drain(timeoutUs, &poisoned);
    if (rc == 0) gPmDrainLabel = "ok";
    else if (rc == -1 || poisoned) gPmDrainLabel = "poisoned";
    else gPmDrainLabel = "timeout";
    return rc;
}

// Strict lock order: gPmLock -> gIfpcOobLock / gDcvsLock / g.lock.
// Never hold g.lock while waiting for *InTick == 0.
bool pmPauseTimersForDrain(void *, uint32_t timeoutUs) {
    // Serialize with any in-flight ifpcAllowCollapse() before pausing timers.
    if (gIfpcOobLock) IOLockLock(gIfpcOobLock);
    __atomic_store_n(&gIfpcDrainBlocked, 1u, __ATOMIC_RELEASE);
    if (gIfpcOobLock) IOLockUnlock(gIfpcOobLock);

    __atomic_store_n(&gDcvsPaused, 1u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gHeartbeatPaused, 1u, __ATOMIC_SEQ_CST);
    if (muyu_gpu_turnip_enabled()) muyu_gpu_turnip_pm_set_timers_paused(true);
    // Pause hangcheck only; keep IRQ, mailbox, and retirement alive for drain.
    if (native_adreno_suspend_set_hangcheck_paused) native_adreno_suspend_set_hangcheck_paused(true);
    if (IOLock *lk = __atomic_load_n(&gDcvsLock, __ATOMIC_ACQUIRE)) {
        IOLockLock(lk);
        IOLockWakeup(lk, &gDcvsWake, true);
        IOLockUnlock(lk);
    }
    const uint64_t start = pmNowUs(nullptr);
    while (__atomic_load_n(&gDcvsInTick, __ATOMIC_SEQ_CST) != 0u ||
           __atomic_load_n(&gHeartbeatInTick, __ATOMIC_SEQ_CST) != 0u) {
        if ((pmNowUs(nullptr) - start) >= timeoutUs) return false;
        IODelay(100);
    }
    if (muyu_gpu_turnip_enabled() && !muyu_gpu_turnip_pm_wait_timers_idle(timeoutUs))
        return false;
    if (native_adreno_suspend_wait_hangcheck_idle && !native_adreno_suspend_wait_hangcheck_idle(timeoutUs))
        return false;
    // Wake GX out of IFPC collapse for drain (only if not already poisoned) so pending submits retire.
    if (gIfpcWanted && !gBoardOobState.perfHeld && !pmIsPoisoned(nullptr)) {
        ifpcHoldGx(true);
    }
    return true;
}

void pmResumeTimersAfterDrain(void *) {
    __atomic_store_n(&gDcvsPaused, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gHeartbeatPaused, 0u, __ATOMIC_RELEASE);
    if (muyu_gpu_turnip_enabled()) muyu_gpu_turnip_pm_set_timers_paused(false);
    if (native_adreno_suspend_set_hangcheck_paused) native_adreno_suspend_set_hangcheck_paused(false);
    if (gIfpcOobLock) IOLockLock(gIfpcOobLock);
    __atomic_store_n(&gIfpcDrainBlocked, 0u, __ATOMIC_RELEASE);
    if (gIfpcOobLock) IOLockUnlock(gIfpcOobLock);
    if (IOLock *lk = __atomic_load_n(&gDcvsLock, __ATOMIC_ACQUIRE)) {
        IOLockLock(lk);
        IOLockWakeup(lk, &gDcvsWake, true);
        IOLockUnlock(lk);
    }
}

bool pmStopTimers(void *, uint32_t timeoutUs) {
    if (gIfpcOobLock) IOLockLock(gIfpcOobLock);
    __atomic_store_n(&gIfpcDrainBlocked, 1u, __ATOMIC_RELEASE);
    if (gIfpcOobLock) IOLockUnlock(gIfpcOobLock);

    __atomic_store_n(&gDcvsPaused, 1u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gHeartbeatPaused, 1u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gIrqDeferredPaused, 1u, __ATOMIC_SEQ_CST);
    if (muyu_gpu_turnip_enabled()) muyu_gpu_turnip_pm_set_timers_paused(true);
    if (native_adreno_suspend_set_timers_paused) native_adreno_suspend_set_timers_paused(true);
    if (IOLock *lk = __atomic_load_n(&gDcvsLock, __ATOMIC_ACQUIRE)) {
        IOLockLock(lk);
        IOLockWakeup(lk, &gDcvsWake, true);
        IOLockUnlock(lk);
    }
    const uint64_t start = pmNowUs(nullptr);
    while (__atomic_load_n(&gDcvsInTick, __ATOMIC_SEQ_CST) != 0u ||
           __atomic_load_n(&gHeartbeatInTick, __ATOMIC_SEQ_CST) != 0u) {
        if ((pmNowUs(nullptr) - start) >= timeoutUs) return false;
        IODelay(100);
    }
    if (muyu_gpu_turnip_enabled() && !muyu_gpu_turnip_pm_wait_timers_idle(timeoutUs))
        return false;
    if (gFaultLogCall) (void)thread_call_cancel_wait(gFaultLogCall);
    if (gPreemptCall) (void)thread_call_cancel_wait(gPreemptCall);
    if (native_adreno_suspend_wait_timers_idle && !native_adreno_suspend_wait_timers_idle(timeoutUs))
        return false;
    // Close before HFI slumber or clock changes. On timeout Machine aborts
    // suspend and restarts timers without touching the power domain.
    return gGpuAux.close(AuxGate::Sleep, [&]() {
        if (pmNowUs(nullptr) - start >= timeoutUs) return false;
        IODelay(10);
        return true;
    });
}

void pmStartTimers(void *) {
    gGpuAux.open(AuxGate::Sleep);
    __atomic_store_n(&gIrqDeferredPaused, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gDcvsPaused, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gHeartbeatPaused, 0u, __ATOMIC_RELEASE);
    if (muyu_gpu_turnip_enabled()) muyu_gpu_turnip_pm_set_timers_paused(false);
    if (gIfpcOobLock) IOLockLock(gIfpcOobLock);
    __atomic_store_n(&gIfpcDrainBlocked, 0u, __ATOMIC_RELEASE);
    if (gIfpcOobLock) IOLockUnlock(gIfpcOobLock);
    if (native_adreno_suspend_set_timers_paused) native_adreno_suspend_set_timers_paused(false);
    if (IOLock *lk = __atomic_load_n(&gDcvsLock, __ATOMIC_ACQUIRE)) {
        IOLockLock(lk);
        IOLockWakeup(lk, &gDcvsWake, true);
        IOLockUnlock(lk);
    }
}

bool pmAcquireGx(void *);
void pmReleaseGx(void *);

void pmSetIrqEnabled(void *, bool enabled) {
    if (!enabled) {
        __atomic_store_n(&gIrqDeferredPaused, 1u, __ATOMIC_RELEASE);
        // Disable level-triggered GIC SPI 332 BEFORE gating gGpuIrqResetting so gpuIrq()
        // can never be re-dispatched in a storm while returning early without clearing RBBM status.
        if (gIrqAttached)
            (void)armcpu_spi_set_enabled(kGpuIrq, false);
        __atomic_store_n(&gGpuIrqResetting, 1u, __ATOMIC_SEQ_CST);
        for (unsigned w = 0; w < 5000u && __atomic_load_n(&gGpuIrqActive, __ATOMIC_SEQ_CST) != 0u; ++w)
            IODelay(1);
        if (gFaultLogCall) (void)thread_call_cancel_wait(gFaultLogCall);
        if (gPreemptCall) (void)thread_call_cancel_wait(gPreemptCall);
    } else {
        // Clear any pending RBBM status and ensure RBBM_INT_0_MASK is unmasked while SPI 332
        // is still disabled, then clear gGpuIrqResetting strictly BEFORE re-enabling GIC SPI 332.
        if (pmAcquireGx(nullptr)) {
            if (gxOn() && muyu_gpu_ifpc::ahbFenceClean(&kIfpcOps, nullptr)) {
                gpuWr(A740_RBBM_INT_CLEAR_CMD, ~0u);
                if (gpuRd(A740_RBBM_INT_0_MASK) == 0u)
                    gpuWr(A740_RBBM_INT_0_MASK, muyu_gpu_suspend::kGpuRbbmInt0MaskDefault);
                (void)gpuRd(A740_RBBM_INT_0_MASK);
                __asm__ volatile("dsb sy" ::: "memory");
            }
            pmReleaseGx(nullptr);
        }
        gIrqEmpty = 0;
        __atomic_store_n(&gGpuIrqResetting, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gIrqDeferredPaused, 0u, __ATOMIC_RELEASE);
        __asm__ volatile("dsb sy" ::: "memory");
        if (gIrqAttached)
            (void)armcpu_spi_set_enabled(kGpuIrq, true);
    }
}

void pmReleaseOobVotes(void *) {
    if (gIfpcOobLock) IOLockLock(gIfpcOobLock);
    const bool hadPerf = gBoardOobState.perfHeld;
    gBoardOobState.reset();
    if (hadPerf) {
        __atomic_store_n(&gIfpcActive, 1u, __ATOMIC_RELEASE);
        gmuClearOobPerf();
    }
    gmuClearOobGpuSet();
    if (gIfpcOobLock) IOLockUnlock(gIfpcOobLock);
}

void pmRestoreOobVotes(void *) {
    if (gIfpcOobLock) IOLockLock(gIfpcOobLock);
    if (!gIfpcWanted) {
        (void)gmuSetOobGpuSet();
    } else if (__atomic_load_n(&gDcvsRunning, __ATOMIC_ACQUIRE) && !gBoardOobState.perfHeld &&
               muyu_gpu_ifpc::shouldHoldOobPerf(gIfpcWanted, gIfpcInterframe)) {
        if (gmuSetOobPerf()) {
            gBoardOobState.perfHeld = true;
            __atomic_store_n(&gIfpcActive, 0u, __ATOMIC_RELEASE);
        }
    }
    if (gIfpcOobLock) IOLockUnlock(gIfpcOobLock);
}

bool pmIsGxOn(void *) {
    return gxOn();
}

bool pmAcquireGx(void *) {
    if (gIfpcOobLock) IOLockLock(gIfpcOobLock);
    const bool needOob = muyu_gpu_suspend::shouldIssueOobGxOnAcquire(gIfpcWanted, gxOn());
    const bool ok = needOob ? (gmuSetOobGpuSet() && gxOn()) : true;
    if (!ok) {
        if (needOob) gmuClearOobGpuSet();
        if (gIfpcOobLock) IOLockUnlock(gIfpcOobLock);
        return false;
    }
    return true;
}

void pmReleaseGx(void *) {
    if (muyu_gpu_suspend::shouldDropOobGxOnRelease(gIfpcWanted) && !gBoardOobState.hwOobGpuHeld)
        gmuClearOobGpuSet();
    if (gIfpcOobLock) IOLockUnlock(gIfpcOobLock);
}

int pmReadReg(void *, muyu_gpu_suspend::RegWin win, uint32_t byteOff, uint32_t *out) {
    unsigned sw = ShengGmuCore;
    switch (win) {
    case muyu_gpu_suspend::WinGmu: sw = ShengGmuCore; break;
    case muyu_gpu_suspend::WinRscc: sw = ShengGmuRscc; break;
    case muyu_gpu_suspend::WinGpu: sw = ShengGmuGpu; break;
    case muyu_gpu_suspend::WinCxMisc: sw = ShengGmuCxMisc; break;
    }
    return gColdDevice.io.read32(gColdDevice.io.cookie, sw, byteOff, out);
}

int pmWriteReg(void *, muyu_gpu_suspend::RegWin win, uint32_t byteOff, uint32_t val) {
    unsigned sw = ShengGmuCore;
    switch (win) {
    case muyu_gpu_suspend::WinGmu: sw = ShengGmuCore; break;
    case muyu_gpu_suspend::WinRscc: sw = ShengGmuRscc; break;
    case muyu_gpu_suspend::WinGpu: sw = ShengGmuGpu; break;
    case muyu_gpu_suspend::WinCxMisc: sw = ShengGmuCxMisc; break;
    }
    return gColdDevice.io.write32(gColdDevice.io.cookie, sw, byteOff, val);
}

void pmBarrier(void *) {
    __asm__ volatile("dsb sy" ::: "memory");
}

int pmHfiPrepareSlumber(void *) {
    // SM8635 HFI_H2F_MSG_PREPARE_SLUMBER (33) (clean-room ref: erhai-full 190aa67f, MIT):
    //   muyu-gpu-slumber-vote=0 (default): {0, 0} (A830PowerState.cpp:369)
    //   muyu-gpu-slumber-vote=1:           {0xFFFF0000 | bw, freq} (A830Hfi.cpp:561)
    // Return -2 when nothing was published (HFI untouched/unpoisoned); return -1 when HFI
    // entered a poisoned/indeterminate state so rollback wakes or cold-restarts cleanly.
    gPmLastHfiDiag = {};
    // Bounded pre-wait for RSCC sequencer idle before issuing PREPARE_SLUMBER.
    for (unsigned i = 0; i < 100u; ++i) {
        uint32_t rsccBusy = 0u;
        if (gColdDevice.io.read32(gColdDevice.io.cookie, ShengGmuRscc,
                                  muyu_gpu_suspend::kRsccRegSeqBusyDrv0 * 4u, &rsccBusy) != 0 ||
            rsccBusy == 0u)
            break;
        IODelay(100);
    }
    // When IFPC is enabled, give the GMU up to 5 ms after releasing OOB votes to settle GX off.
    if (gIfpcWanted) {
        for (unsigned i = 0; i < 50u; ++i) {
            uint32_t pwrClk = 0u;
            if (gColdDevice.io.read32(gColdDevice.io.cookie, ShengGmuCore,
                                      muyu_gpu_suspend::gmuRegByte(muyu_gpu_suspend::kGmuRegSptpracPwrClkStatus),
                                      &pwrClk) != 0 ||
                (pwrClk & 3u) == 3u)
                break;
            IODelay(100);
        }
    }
    muyu_gpu_suspend::HfiDiag pre{};
    pmSampleHfiDiag(&pre);
    bool prePoisoned = false;
    if (gHfiLock) IOLockLock(gHfiLock);
    prePoisoned = gColdDevice.hfi.poisoned != 0u;
    if (gHfiLock) IOLockUnlock(gHfiLock);
    if (prePoisoned) {
        gPmLastHfiDiag.hfi_st = static_cast<int32_t>(AdrenoHfiPoisoned);
        IOLog("MuyuGpu: pm HFI PREPARE_SLUMBER(33) pre-poisoned q0=%#x q1=%#x hctrl=%#x g2h=%#x gxs=%#x oobi=%#x\n",
              pre.hfi_q0_rw, pre.hfi_q1_rw, pre.hfi_ctrl, pre.g2h_info, pre.gx_status, pre.oob_ifpc);
        return -1;
    }
    const uint32_t voteMode = pmSlumberVoteMode();
    const uint32_t bwIdx = 1u;
    const uint32_t freqIdx = 1u;
    const uint32_t payload[2] = {voteMode ? (0xffff0000u | bwIdx) : 0u,
                                 voteMode ? freqIdx : 0u};
    uint32_t out[16] = {}, error = 0u;
    size_t count = 0;
    const AdrenoHfiStatus st = lockedHfiExchange(
        muyu_gpu_suspend::kHfiMsgPrepareSlumber,
        payload, 2, 1000, out, 16, &count, &error);
    gPmLastHfiDiag.hfi_st = static_cast<int32_t>(st);
    gPmLastHfiDiag.hfi_err = error;
    muyu_gpu_suspend::HfiDiag post{};
    pmSampleHfiDiag(&post);
    if (st == AdrenoHfiInvalid || st == AdrenoHfiBusy || st == AdrenoHfiNoSpace) {
        IOLog("MuyuGpu: pm HFI PREPARE_SLUMBER(33) refused st=%u pay={%#x,%#x} pend=%#x q0=%#x q1=%#x hctrl=%#x g2h=%#x gxs=%#x oobi=%#x\n",
              unsigned(st), payload[0], payload[1], post.hfi_pending, post.hfi_q0_rw, post.hfi_q1_rw,
              post.hfi_ctrl, post.g2h_info, post.gx_status, post.oob_ifpc);
        return -2;
    }
    if (st != AdrenoHfiSuccess || error != 0u) {
        IOLog("MuyuGpu: pm HFI PREPARE_SLUMBER(33) failed st=%u err=%#x pois=%u pay={%#x,%#x} "
              "skip=%u(%#x/%#x/%#x) q0=%#x->%#x q1=%#x->%#x hctrl=%#x g2h=%#x aob=%#x gxs=%#x ahbf=%#x oobi=%#x\n",
              unsigned(st), error, gColdDevice.hfi.poisoned, payload[0], payload[1],
              gColdDevice.hfi.skipped, gColdDevice.hfi.skipped_header,
              gColdDevice.hfi.skipped_ret, gColdDevice.hfi.skipped_code,
              pre.hfi_q0_rw, post.hfi_q0_rw, pre.hfi_q1_rw, post.hfi_q1_rw,
              post.hfi_ctrl, post.g2h_info, post.ao_busy, post.gx_status, post.ahb_fence, post.oob_ifpc);
        return -1;
    }
    // Match erhai-full 190aa67f (MIT) A830PowerState.cpp:371-372: open AHB fence (ALLOW=0) and veto FALNEXT (1).
    (void)gColdDevice.io.write32(gColdDevice.io.cookie, ShengGmuCore,
                                 muyu_gpu_suspend::gmuRegByte(muyu_gpu_suspend::kGmuRegAoAhbFenceCtrl), 0u);
    (void)gColdDevice.io.write32(gColdDevice.io.cookie, ShengGmuCore,
                                 muyu_gpu_suspend::gmuRegByte(muyu_gpu_suspend::kGmuRegFalNextIntf), 1u);
    gColdDevice.io.barrier(gColdDevice.io.cookie);
    return 0;
}

int pmRsccSleep(void *ctx) {
    const bool ok = gPmRscc.sleep(kPmOps, ctx, pmDelayUs);
    IOLog("MuyuGpu: RSCC sleep ok=%u n=%u status=%#x busy=%#x idle=%#x general9=%#x pending=%u\n",
          unsigned(ok), gPmRscc.sleeps, gPmRscc.status, gPmRscc.busy, gPmRscc.idle,
          gPmRscc.general9, unsigned(gPmRscc.pending));
    return ok ? 0 : -1;
}

int pmGateClocksAndCollapseCx(void *, bool *cxCollapsedOut) {
    if (cxCollapsedOut) *cxCollapsedOut = false;
    gpb_io io{nullptr, rd, wr, delayUs};
    // Park GMU and Hub RCGs on XO (latch UPDATE, keep AON branches enabled per 2b03ccd0 mechanism).
    int rc = muyu_gpu_suspend::parkRcgOnXo(&io, GPB_CC_GMU_RCGR);
    if (rc) return rc;
    rc = muyu_gpu_suspend::parkRcgOnXo(&io, GPB_CC_HUB_RCGR);
    if (rc) return rc;
    // Request CX GDSC SW collapse using verified SM8635 GPB_CC_CX_GDSCR / GPB_CC_CX_GDS_HW_CTRL.
    // Other CX status consumers must also stay off the rail during transition.
    __atomic_store_n(&gPmCxCollapsed, true, __ATOMIC_RELEASE);
    bool collapsed = false;
    rc = muyu_gpu_suspend::collapseCxGdsc(&io, &collapsed);
    if (rc) {
        __atomic_store_n(&gPmCxCollapsed, false, __ATOMIC_RELEASE);
        return rc;
    }
    // Drop GCC GPLL0 votes only when CX actually collapsed (do not yank under another CX voter),
    // serialized via sm8750_gcc_vote_owner against concurrent peripheral RMWs on GPB_GCC_PLL_VOTE.
    if (collapsed) {
        (void)gpb_gcc_vote_update_locked(&io, &sm8750_gcc_vote_owner, GPB_GCC_VOTE_OWNER_GPU,
                                         GPB_GPLL0_VOTES, 0u, nullptr);
    }
    __atomic_store_n(&gPmCxCollapsed, collapsed, __ATOMIC_SEQ_CST);
    if (cxCollapsedOut) *cxCollapsedOut = collapsed;
    return 0;
}

int pmRestoreCxAndClocks(void *) {
    gpb_io io{nullptr, rd, wr, delayUs};
    // 1. Restore CX GDSC if collapsed.
    int rc = muyu_gpu_suspend::restoreCxGdsc(&io);
    if (rc) return rc;
    // 2. Assert GCC GPLL0 votes under sm8750_gcc_vote_owner before gpb_gmu_clocks_on(),
    // then bring up PLL0/PLL1, Hub/GMU RCGs, and branches.
    if (gpb_gcc_vote_update_locked(&io, &sm8750_gcc_vote_owner, GPB_GCC_VOTE_OWNER_GPU,
                                   0u, GPB_GPLL0_VOTES, nullptr))
        return -1;
    IODelay(10);
    gpb_result scratch = native_gpu_power_result;
    scratch.cc = GPB_DONE;
    (void)rd(nullptr, GPB_WIN_GCC_GPU, GPB_GCC_GPU_CFG_AHB, &scratch.cfg_ahb_after);
    (void)rd(nullptr, GPB_WIN_GPUCC, GPB_CC_CX_GDSCR, &scratch.cx_gdscr);
    gpb_gmu_clocks k{};
    gpb_read_gmu_clocks(&io, &scratch, &k);
    gpb_gmu_clock_on o{};
    gpb_gmu_clocks_on_locked(&io, &scratch, &k, &o, &sm8750_gcc_vote_owner, GPB_GCC_VOTE_OWNER_GPU);
    if (o.step != 7u || o.failed != 0) {
        IOLog("MuyuGpu: pm clock restore failed step=%u fail=%d cx=%#x cxgmu=%#x smmu=%#x pll1=%#x/%#x hub=%#x gmu=%#x\n",
              o.step, o.failed, scratch.cx_gdscr, o.cx_gmu, o.cc_smmu,
              o.pll1_mode, o.pll1_opmode, o.hub_cfg, o.gmu_cfg);
        return -1;
    }
    __atomic_store_n(&gPmCxCollapsed, false, __ATOMIC_RELEASE);
    return 0;
}

int pmWakeGmu(void *ctx, uint32_t timeoutUs) {
    if (gPmRscc.pending) {
        const bool ok = gPmRscc.wake(kPmOps, ctx, pmDelayUs);
        IOLog("MuyuGpu: RSCC wake ok=%u n=%u ack=%#x busy=%#x pending=%u\n",
              unsigned(ok), gPmRscc.wakes, gPmRscc.ack, gPmRscc.busy, unsigned(gPmRscc.pending));
        if (!ok) return -1;
    }
    // Warm slumber wake check: verify GMU is out of reset, HFI ready, and responds to perf vote.
    if (gColdDevice.hfi.poisoned) return -1;
    uint32_t reset = 1u, tcmRet = 0u, hfi = 0u;
    if (gColdDevice.io.read32(gColdDevice.io.cookie, ShengGmuCxMisc,
                              muyu_gpu_suspend::kCxMiscRegTcmRetCntl * 4u, &tcmRet) ||
        tcmRet != 1u) {
        IOLog("MuyuGpu: pmWakeGmu silent CXSD detected (TCM_RET_CNTL=%#x != 1), escalating to cold restart\n",
              tcmRet);
        return -1;
    }
    if (gColdDevice.io.read32(gColdDevice.io.cookie, ShengGmuCore,
                              muyu_gpu_suspend::gmuRegByte(muyu_gpu_suspend::kGmuRegCm3SysReset), &reset) ||
        reset != 0u)
        return -1;
    const uint64_t start = pmNowUs(nullptr);
    bool ready = false;
    while ((pmNowUs(nullptr) - start) < timeoutUs) {
        if (!gColdDevice.io.read32(gColdDevice.io.cookie, ShengGmuCore,
                                   muyu_gpu_suspend::gmuRegByte(muyu_gpu_suspend::kGmuRegHfiCtrlStatus), &hfi) &&
            (hfi & 1u)) {
            ready = true;
            break;
        }
        IODelay(100);
    }
    if (!ready) return -1;
    armGmuBusyCounter();
    const unsigned lvl = native_gpu_perf_vote[0] ? native_gpu_perf_vote[0] : 1u;
    if (!gpuVote(lvl)) return -1;
    if (!gIfpcWanted && !gmuSetOobGpuSet()) return -1;
    if (gIfpcWanted && __atomic_load_n(&gDcvsRunning, __ATOMIC_ACQUIRE)) ifpcHoldGx();
    return 0;
}

int pmReadReg(void *, muyu_gpu_suspend::RegWin win, uint32_t byteOff, uint32_t *out);
int pmWriteReg(void *, muyu_gpu_suspend::RegWin win, uint32_t byteOff, uint32_t val);
void pmBarrier(void *);
void pmDelayUs(void *, uint32_t us) { IODelay(us); }

void pmPostRecovery(void *, bool ok) {
    if (muyu_gpu_turnip_enabled()) {
        if (!ok) muyu_gpu_turnip_lose();
        return;
    }
    if (native_adreno_fence_page_after_recovery) native_adreno_fence_page_after_recovery(ok);
}

int pmColdRestart(void *) {
    if (!gGpuAux.quiesced(AuxGate::Sleep)) return -1;
    if (gPmRscc.pending) {
        IOLog("MuyuGpu: RSCC wake unconfirmed, leaving sequencer untouched\n");
        return -1;
    }
    // Clean cold-restart fallback when warm slumber wake fails or times out.
    if (!ShengGmuColdStart || !ShengGmuBindMmio) {
        IOLog("MuyuGpu: pm cold-restart missing ShengGmu hooks\n");
        return -1;
    }
    __atomic_store_n(&gGpuStartComplete, 0u, __ATOMIC_RELEASE);
    // Preserve monotonic fence seqno across cold restart (NEVER reset to 0!).
    const bool turnipMode = muyu_gpu_turnip_enabled();
    // Never bypass the retire worker's lock when restoring the legacy queue.
    if (!turnipMode && !native_adreno_suspend_reset_after_cold_restart) return -1;
    const uint32_t completed = turnipMode ? muyu_gpu_turnip_last_submitted() : gSubmit.lastIssuedFence();
    // Clear software IFPC state without writing write-only HOST2GMU_INTR_SET (0x1f994):
    // gmuClearOobPerf() (1<<29) / gmuClearOobGpuSet() (1<<31) latch pending HOST2GMU IRQs
    // that are NOT cleared by kG2hClr and trigger cm3=0x8000 (fwinit=0, lph=5) on CM3 boot.
    // Asserting CM3_SYSRESET=1 and cold-reloading firmware discards stale OOB votes cleanly.
    {
        ScopedIrqDisable irqGuard;
        (void)gIfpcKeepaliveRef.reset(&kIfpcOps, nullptr);
    }
    if (gPreemptWanted) {
        (void)pmWriteReg(nullptr, muyu_gpu_suspend::WinGmu,
                         muyu_gpu_suspend::gmuRegByte(0x1f8c4u), 0u);
        pmBarrier(nullptr);
    }
    if (gIfpcOobLock) IOLockLock(gIfpcOobLock);
    gBoardOobState.reset();
    __atomic_store_n(&gIfpcActive, 0u, __ATOMIC_RELEASE);
    if (gIfpcOobLock) IOLockUnlock(gIfpcOobLock);

    // Enforce ShengGmu.c preconditions: CM3_SYSRESET=1, TCM_RET_CNTL=0, RSCC_SEQ_BUSY=0, HFI_READY=0.
    // Clears HFI_CTRL_INIT (0x1f986), keepalive (0x1f8c3), and power counter (0x1f840), with one clean retry.
    const muyu_gpu_suspend::Ops prereqOps{
        nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
        nullptr, nullptr, nullptr, pmReadReg, pmWriteReg, pmBarrier, nullptr,
        nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    };
    const ShengGmuStartupLimits limits = {2000, 100, 150000, 2000000};
    ShengGmuDevice &d = gColdDevice;
    bool started = false;
    for (unsigned attempt = 0; attempt < 2u; ++attempt) {
        uint32_t reset = 0u, tcm = 1u, rsccBusy = 1u, hfi = 1u, hfiInit = 0u;
        if (!muyu_gpu_suspend::prepareColdRestartPrereqs(prereqOps, nullptr, 50000u,
                                                         &reset, &tcm, &rsccBusy, &hfi, pmDelayUs)) {
            (void)pmReadReg(nullptr, muyu_gpu_suspend::WinGmu,
                            muyu_gpu_suspend::gmuRegByte(muyu_gpu_suspend::kGmuRegHfiCtrlInit), &hfiInit);
            IOLog("MuyuGpu: pm cold-restart prereq failed try=%u rst=%u tcm=%u rscc=%u hfi=%#x hinit=%#x\n",
                  attempt, reset, tcm, rsccBusy, hfi, hfiInit);
            if (attempt == 0u) {
                (void)pmWriteReg(nullptr, muyu_gpu_suspend::WinGmu, kG2hClr, ~0u);
                (void)pmWriteReg(nullptr, muyu_gpu_suspend::WinGmu, kAoIrqClr, ~0u);
                (void)pmWriteReg(nullptr, muyu_gpu_suspend::WinGmu,
                                 muyu_gpu_suspend::gmuRegByte(muyu_gpu_suspend::kGmuRegAoAhbFenceCtrl), 0u);
                (void)pmWriteReg(nullptr, muyu_gpu_suspend::WinGmu,
                                 muyu_gpu_suspend::gmuRegByte(muyu_gpu_suspend::kGmuRegAhbFenceStatusClr), 0x7u);
                pmBarrier(nullptr);
                IODelay(1000);
                continue;
            }
            return -1;
        }
        // Restore GMU SMMU context bank, stream route, sCR0 (if wiped), and clear latched sGFSR
        // strictly while CM3_SYSRESET==1 (enforced by prepareColdRestartPrereqs() above) and BEFORE
        // ShengGmuColdStart() releases the Cortex-M3 to fetch icache/log/hfi.
        NativeAdrenoSmmuCollapseDiag gmuSmmuDiag{};
        if (NativeAdrenoGmuContextReprogramAfterCollapse) {
            gpb_io cxIo{nullptr, rd, wr, delayUs};
            uint32_t cxHw = 0u, cxCfg = 0u, smmuClk = 0u;
            const bool cxOn = muyu_gpu_suspend::isCxPoweredOn(&cxIo, &cxHw, &cxCfg);
            const bool smmuOn = (rd(nullptr, GPB_WIN_GPUCC, GPB_CC_SMMU_VOTE_CLK, &smmuClk) == 0) && gpb_clock_on(smmuClk);
            if (!cxOn || !smmuOn) {
                IOLog("MuyuGpu: pm cold-restart SMMU prereq off try=%u cx_hw=%#x cx_cfg=%#x smmu_clk=%#x\n",
                      attempt, cxHw, cxCfg, smmuClk);
                return -1;
            }
            const IOReturn gmuSmmuRc = NativeAdrenoGmuContextReprogramAfterCollapse(&gmuSmmuDiag);
            if (gmuSmmuRc != kIOReturnSuccess) {
                IOLog("MuyuGpu: pm cold-restart GMU SMMU reprogram failed try=%u rc=%#x "
                      "id0=%#x scr0=%#x->%#x gfsr=%#x->%#x sctlr=%#x->%#x smr=%#x s2cr=%#x clk=%#x\n",
                      attempt, unsigned(gmuSmmuRc), gmuSmmuDiag.id0,
                      gmuSmmuDiag.scr0_before, gmuSmmuDiag.scr0_after,
                      gmuSmmuDiag.gfsr_before, gmuSmmuDiag.gfsr_after,
                      gmuSmmuDiag.sctlr_before, gmuSmmuDiag.sctlr_after,
                      gmuSmmuDiag.smr_before, gmuSmmuDiag.s2cr_before, smmuClk);
                return -1;
            }
            if (gmuSmmuDiag.reprogrammed) {
                IOLog("MuyuGpu: pm cold-restart GMU SMMU reprogrammed try=%u "
                      "scr0=%#x->%#x gfsr=%#x->%#x sctlr=%#x->%#x smr=%#x s2cr=%#x clk=%#x\n",
                      attempt, gmuSmmuDiag.scr0_before, gmuSmmuDiag.scr0_after,
                      gmuSmmuDiag.gfsr_before, gmuSmmuDiag.gfsr_after,
                      gmuSmmuDiag.sctlr_before, gmuSmmuDiag.sctlr_after,
                      gmuSmmuDiag.smr_before, gmuSmmuDiag.s2cr_before, smmuClk);
            }
        }
        d = {};
        if (ShengGmuBindMmio(&gColdMmio, &d.io) != ShengGmuSuccess) {
            IOLog("MuyuGpu: pm cold-restart ShengGmuBindMmio failed try=%u\n", attempt);
            return -1;
        }
        d.services = {nullptr, coldSha256, coldNow, coldWait};
        d.io.write32(d.io.cookie, ShengGmuCore, kAoIrqClr, ~0u);
        d.io.write32(d.io.cookie, ShengGmuCore, kAoIrqMask, ~kAoFatal);
        // Clear any latched GMU2HOST CM3_FAULT (bit 23) and AHB fence before ShengGmuColdStart():
        // ShengGmu.c:110 check_faults() fails immediately with ShengGmuFault if bit 23 remained set.
        d.io.write32(d.io.cookie, ShengGmuCore, kG2hClr, ~0u);
        d.io.write32(d.io.cookie, ShengGmuCore,
                     muyu_gpu_suspend::gmuRegByte(muyu_gpu_suspend::kGmuRegAoAhbFenceCtrl), 0u);
        d.io.write32(d.io.cookie, ShengGmuCore,
                     muyu_gpu_suspend::gmuRegByte(muyu_gpu_suspend::kGmuRegAhbFenceStatusClr), 0x7u);
        d.io.barrier(d.io.cookie);
        const ShengGmuStatus st = ShengGmuColdStart(&d, &gColdConfig, &gStartup, &limits, &gColdResult);
        if (st == ShengGmuSuccess) {
            started = true;
            break;
        }
        const ShengGmuResult &l = gColdResult.load;
        const AdrenoHfiStartupResult &p = gColdResult.protocol;
        uint32_t q0rw = 0u, q1rw = 0u;
        pmReadHfiQueueRw(&q0rw, &q1rw);
        uint32_t failScr0 = 0u, failGfsr = 0u, failCxHw = 0u, failCxCfg = 0u, failSmmuClk = 0u, failPll1 = 0u;
        uint32_t failHubCfg = 0u, failGmuCfg = 0u, failGpll0 = 0u, failGxGdsc = 0u;
        gpb_io failCxIo{nullptr, rd, wr, delayUs};
        const bool failCxOn = muyu_gpu_suspend::isCxPoweredOn(&failCxIo, &failCxHw, &failCxCfg);
        const bool failSmmuOn = (rd(nullptr, GPB_WIN_GPUCC, GPB_CC_SMMU_VOTE_CLK, &failSmmuClk) == 0) && gpb_clock_on(failSmmuClk);
        if (failCxOn && failSmmuOn) {
            (void)rd(nullptr, GPB_WIN_SMMU, GPB_SMMU_SCR0, &failScr0);
            (void)rd(nullptr, GPB_WIN_SMMU, GPB_SMMU_GFSR, &failGfsr);
        }
        (void)rd(nullptr, GPB_WIN_GPUCC, GPB_CC_PLL1 + GPB_PLL_MODE, &failPll1);
        (void)rd(nullptr, GPB_WIN_GPUCC, GPB_CC_HUB_RCGR + 4u, &failHubCfg);
        (void)rd(nullptr, GPB_WIN_GPUCC, GPB_CC_GMU_RCGR + 4u, &failGmuCfg);
        (void)rd(nullptr, GPB_WIN_GPUCC, GPB_CC_GX_GDSCR, &failGxGdsc);
        (void)rd(nullptr, GPB_WIN_GCC_VOTE, GPB_GCC_PLL_VOTE, &failGpll0);
        IOLog("MuyuGpu: pm cold-restart ShengGmuColdStart failed try=%u st=%u proto=%u stage=%u "
              "tr=%u fwerr=%#x fwinit=%#x lph=%u ao=%#x cm3=%#x hfi=%#x skip=%u q0=%#x q1=%#x "
              "scr0=%#x gfsr=%#x gmu_sctlr=%#x cx_hw=%#x gx=%#x smmu_clk=%#x pll1=%#x "
              "hub=%#x gmu=%#x gpll0=%#x\n",
              attempt, unsigned(st), unsigned(gColdResult.protocol_status), unsigned(p.stage),
              unsigned(p.transport_status), p.firmware_error, l.firmware_init_result, l.phase,
              l.ao_fault_status, l.cm3_fault_status, l.hfi_status, d.hfi.skipped, q0rw, q1rw,
              failScr0, failGfsr, gmuSmmuDiag.sctlr_after, failCxHw, failGxGdsc, failSmmuClk, failPll1,
              failHubCfg, failGmuCfg, failGpll0);
        if (attempt == 0u) IODelay(1000);
    }
    if (!started) return -1;
    d.io.write32(d.io.cookie, ShengGmuCore, kG2hClr, ~0u);
    d.io.write32(d.io.cookie, ShengGmuCore, kG2hMask, ~(1u << 23));
    d.io.barrier(d.io.cookie);
    const unsigned lvl = native_gpu_perf_vote[0] ? native_gpu_perf_vote[0] : 1u;
    if (!gpuVote(lvl)) {
        IOLog("MuyuGpu: pm cold-restart gpuVote(%u) failed pois=%u pend=%#x\n",
              lvl, d.hfi.poisoned, d.hfi.pending_header);
        return -1;
    }
    if (!gmuSetOobGpuSet()) {
        IOLog("MuyuGpu: pm cold-restart gmuSetOobGpuSet failed gxs=%u\n", gxOn() ? 1u : 0u);
        return -1;
    }
    if (gIfpcWanted) boardOobAdoptBootHold();
    // Rebuild GPU SMMU CB0 and re-attach streams if CX collapse wiped SMMU state, then restore ACTLR.
    if (turnipMode) {
        const IOReturn smmuRc = muyu_gpu_turnip_reprogram_smmu_after_collapse();
        if (smmuRc != kIOReturnSuccess) {
            if (gIfpcWanted) boardOobRelease(nullptr);
            IOLog("MuyuGpu[turnip]: pm cold-restart SMMU CB0 reprogram failed rc=%#x\n", unsigned(smmuRc));
            return -1;
        }
    } else if (NativeAdrenoGpuContext *gctx = (&NativeAdrenoGpuContextObject) ? NativeAdrenoGpuContextObject() : nullptr) {
        const IOReturn smmuRc = gctx->reprogramAfterCollapse();
        if (smmuRc != kIOReturnSuccess) {
            if (gIfpcWanted) boardOobRelease(nullptr);
            IOLog("MuyuGpu: pm cold-restart SMMU CB0 reprogram failed rc=%#x\n", unsigned(smmuRc));
            return -1;
        }
    }
    gpuSetActlr();
    // Re-open the secure GPU SMMU CP aperture wiped by CX GDSC collapse strictly before
    // gpuRestart() so CP_SMMU_TABLE_UPDATE (0x53) never executes against a closed TZ aperture.
    if (!muyu_gpu_suspend::reopenCpApertureForColdRestart(
            turnipMode, &native_adreno_cp_aperture[0], &native_adreno_cp_aperture[1],
            gIfpcWanted, openCpAperture, gmuClearOobGpuSet)) {
        IOLog("MuyuGpu: pm cold-restart openCpAperture failed avail=%#x rc=%#x\n",
              unsigned(native_adreno_cp_aperture[0]), unsigned(native_adreno_cp_aperture[1]));
        return -1;
    }
    reverifySm8635LlccAfterColdRestart();
    // Keep gGpuIrqResetting & RBBM_INT_0_MASK masked and OOB_GPU_SET held across BOTH
    // gpuRestart() AND post-restart restore so ~GmuOobRestartGuard() cannot drop OOB_GPU_SET
    // or re-arm gIfpcActive=1 and gpuHwInit() cannot unmask RBBM_INT_0_MASK before
    // Machine::resume() / pmSetIrqEnabled(true) re-enables SPI 332.
    struct PmColdRestartGuard {
        bool active = true;
        PmColdRestartGuard() {
            __atomic_store_n(&gPmKeepIrqMasked, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&gPmKeepOobHeld, 1u, __ATOMIC_RELEASE);
        }
        void release() {
            if (!active) return;
            active = false;
            __atomic_store_n(&gPmKeepOobHeld, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&gPmKeepIrqMasked, 0u, __ATOMIC_RELEASE);
        }
        ~PmColdRestartGuard() { release(); }
    } pmGuard;
    const IOReturn rst = gpuRestartQuiesced(&gRing, completed);
    if (rst != kIOReturnSuccess) {
        pmGuard.release();
        if (gIfpcWanted) boardOobRelease(nullptr);
        IOLog("MuyuGpu: pm cold-restart gpuRestart failed rc=%#x\n", unsigned(rst));
        return -1;
    }
    // Restore Turnip core state (or legacy gSubmit table VM, secondary ring, and preemption engine state)
    // serialized under g.lock after draining any in-flight retire worker batch.
    const IOReturn subRc = turnipMode
        ? muyu_gpu_turnip_after_cold_restart()
        : native_adreno_suspend_reset_after_cold_restart(completed);
    pmGuard.release();
    {
        ScopedIrqDisable irqGuard;
        (void)gIfpcKeepaliveRef.reset(&kIfpcOps, nullptr);
    }
    if (gPreemptWanted) {
        (void)pmWriteReg(nullptr, muyu_gpu_suspend::WinGmu,
                         muyu_gpu_suspend::gmuRegByte(0x1f8c4u), 0u);
        pmBarrier(nullptr);
    }
    if (gIfpcWanted) {
        if (__atomic_load_n(&gDcvsRunning, __ATOMIC_ACQUIRE))
            ifpcHoldGx();
        boardOobRelease(nullptr);
    }
    if (subRc != kIOReturnSuccess) {
        IOLog("MuyuGpu: pm cold-restart gSubmit reset failed rc=%#x\n", unsigned(subRc));
        return -1;
    }
    armGmuBusyCounter();
    __atomic_store_n(&gGpuStartComplete, 1u, __ATOMIC_RELEASE);
    // Do NOT call native_adreno_fence_page_after_recovery(true) here: Machine calls kPmOps.postRecovery
    // strictly after gxReady == true is confirmed (or false on failure).
    return 0;
}

const muyu_gpu_suspend::Ops kPmOps = {
    pmNowUs,
    pmIsReady,
    pmIsPoisoned,
    pmPauseSubmits,
    pmDrainSubmits,
    pmStopTimers,
    pmStartTimers,
    pmSetIrqEnabled,
    pmReleaseOobVotes,
    pmRestoreOobVotes,
    pmIsGxOn,
    pmReadReg,
    pmWriteReg,
    pmBarrier,
    pmHfiPrepareSlumber,
    pmRsccSleep,
    nullptr,  // gbifHalt: UNVERIFIED GBIF_HALT_ACK on SM8635
    pmGateClocksAndCollapseCx,
    pmRestoreCxAndClocks,
    pmWakeGmu,
    pmColdRestart,
    pmAcquireGx,
    pmReleaseGx,
    pmCaptureDiag,
    pmSetSuspendFailed,
    pmPendingSubmits,
    pmPauseTimersForDrain,
    pmResumeTimersAfterDrain,
    pmPostRecovery,
};

}  // namespace

extern "C" void muyu_gpu_pm_configure(bool enabled, bool cxMiscEnabled) {
    if (!gPmLock) gPmLock = IOLockAlloc();
    gPmEnabled = enabled;
    muyu_gpu_suspend::Config cfg{};
    cfg.enabled = enabled;
    cfg.cxMiscIntMaskEnabled = cxMiscEnabled;  // opt-in muyu-gpu-suspend-cxmisc=1 (default 0)
    cfg.hasHfiSlumber = true;                  // gen7 opcode 33, cold-restart rollback on poison
    gPmRsccEnabled = enabled && bootArg("muyu-gpu-rscc", 0) == 1u;
    cfg.hasRsccSleep = gPmRsccEnabled;
    cfg.hasGbifHaltAck = false;                // unverified SM8635 GBIF_HALT_ACK 0x3c46
    cfg.collapseCxGdsc = true;                 // verified SM8635 GPB_CC_CX_GDSCR 0x908c
    gPmMachine.configure(cfg);
}

extern "C" int muyu_gpu_pm_stats_string(char *buf, size_t size) {
    if (!buf || !size) return -1;
    if (gPmLock) IOLockLock(gPmLock);
    const auto s = gPmMachine.stats();
    const auto rscc = gPmRscc;
    if (gPmLock) IOLockUnlock(gPmLock);
    const int n = muyu_gpu_suspend::Machine::formatStatsLine(buf, size, s);
    if (!gPmRsccEnabled || n <= 0 || static_cast<size_t>(n) >= size) return n;
    return n + snprintf(buf + n, size - n, " rscc=%u/%u pending=%u errors=%u status=%#x ack=%#x",
                        rscc.sleeps, rscc.wakes, unsigned(rscc.pending), rscc.failures,
                        rscc.status, rscc.ack);
}

extern "C" int muyu_gpu_pm_suspend(char *logBuf, size_t logSize) {
    if (!gPmEnabled) return static_cast<int>(muyu_gpu_suspend::ErrorCode::Disabled);
    if (gPmLock) IOLockLock(gPmLock);
    gPmDrainLabel = "ok";
    bool cxCollapsed = false;
    const auto before = gPmMachine.phase();
    const auto rc = gPmMachine.suspend(kPmOps, nullptr, &cxCollapsed);
    const auto after = gPmMachine.phase();
    const auto st = gPmMachine.stats();
    if (logBuf && logSize) {
        (void)muyu_gpu_suspend::Machine::formatSuspendLine(
            logBuf, logSize, rc, before, after, st.last_ms, gPmDrainLabel,
            cxCollapsed, gPmMachine.savedCxMiscMask(),
            gPmMachine.config().cxMiscIntMaskEnabled);
    }
    if (gPmLock) IOLockUnlock(gPmLock);
    return static_cast<int>(rc);
}

extern "C" int muyu_gpu_pm_resume(char *logBuf, size_t logSize) {
    if (!gPmEnabled) return static_cast<int>(muyu_gpu_suspend::ErrorCode::Disabled);
    if (gPmLock) IOLockLock(gPmLock);
    const auto before = gPmMachine.phase();
    bool cold = false;
    const auto rc = gPmMachine.resume(kPmOps, nullptr, &cold);
    const auto after = gPmMachine.phase();
    const auto st = gPmMachine.stats();
    if (logBuf && logSize) {
        (void)muyu_gpu_suspend::Machine::formatResumeLine(
            logBuf, logSize, rc, before, after, st.last_ms, cold,
            gPmMachine.restoredCxMiscMaskValue());
    }
    if (gPmLock) IOLockUnlock(gPmLock);
    return static_cast<int>(rc);
}

extern "C" bool muyu_gpu_turnip_cx_on(void *) {
    if (__atomic_load_n(&gPmCxCollapsed, __ATOMIC_ACQUIRE))
        return false;
    uint32_t gdscr = 0u;
    if (rd(nullptr, GPB_WIN_GPUCC, GPB_CC_CX_GDSCR, &gdscr) != 0)
        return false;
    return gpb_gdsc_on(gdscr) != 0;
}

namespace {
void gxClockFillMeta(uint32_t *voteLevelOut, uint32_t *voteMhzOut,
                     uint32_t *acdModeOut, uint32_t *acdWordOut) {
    const uint32_t rawVote = __atomic_load_n(&native_gpu_perf_vote[0], __ATOMIC_ACQUIRE);
    const uint32_t lvl = rawVote <= 11u ? rawVote : 0u;
    const uint32_t mhz = ShengGmuOppMhz
        ? ShengGmuOppMhz(lvl)
        : (lvl <= 11u ? muyu_gpu_dcvs::kGpuMHz[lvl] : 0u);
    const uint32_t acdMode = __atomic_load_n(&gGpuAcdMode, __ATOMIC_ACQUIRE);
    const uint32_t acdWord = ShengGmuAcdWordForLevel
        ? ShengGmuAcdWordForLevel(acdMode, lvl)
        : 0u;
    *voteLevelOut = lvl;
    *voteMhzOut = mhz;
    *acdModeOut = acdMode;
    *acdWordOut = acdWord;
}

void gxClockReadMeta(void *, muyu_gpu_gx_clock::GxClockSample *out) {
    if (!out) return;
    gxClockFillMeta(&out->vote_level, &out->vote_mhz, &out->acd_mode, &out->acd_word);
}

bool gxClockSnapshot(void *, bool allowArmSelector, muyu_gpu_gx_clock::GxClockSnapshot *out) {
    if (!out) return false;
    if (__atomic_load_n(&gGpuStartComplete, __ATOMIC_ACQUIRE) == 0u)
        return false;
    __atomic_fetch_add(&gHeartbeatInTick, 1u, __ATOMIC_SEQ_CST);
    struct InTickGuard {
        ~InTickGuard() { __atomic_fetch_sub(&gHeartbeatInTick, 1u, __ATOMIC_RELEASE); }
    } inTickGuard;
    if (__atomic_load_n(&gHeartbeatPaused, __ATOMIC_SEQ_CST) != 0u ||
        __atomic_load_n(&gDcvsPaused, __ATOMIC_SEQ_CST) != 0u)
        return false;
    GpuAuxReadGuard aux;
    if (!aux.active)
        return false;
    struct OobGuard {
        bool locked = false;
        OobGuard() {
            if (gIfpcWanted && gIfpcOobLock) {
                IOLockLock(gIfpcOobLock);
                locked = true;
            }
        }
        ~OobGuard() {
            if (locked) IOLockUnlock(gIfpcOobLock);
        }
    } oobGuard;

    const bool suspended = (__atomic_load_n(&gHeartbeatPaused, __ATOMIC_ACQUIRE) != 0u) ||
                           (__atomic_load_n(&gDcvsPaused, __ATOMIC_ACQUIRE) != 0u) ||
                           (__atomic_load_n(&gPmCxCollapsed, __ATOMIC_ACQUIRE) != 0u) ||
                           (muyu_gpu_turnip_enabled() && muyu_gpu_turnip_is_suspended());
    const bool cxOn = !suspended && muyu_gpu_turnip_cx_on(nullptr);
    const bool gxAwake = cxOn &&
                         (__atomic_load_n(&gIfpcActive, __ATOMIC_ACQUIRE) == 0u) &&
                         gxOn() &&
                         muyu_gpu_ifpc::ahbFenceClean(&kIfpcOps, nullptr);
    if (!muyuGpuTurnipCanReadGx(suspended, cxOn, gxAwake))
        return false;

    uint64_t cycles = 0ull;
    if (!muyu_gpu_gx_clock::readGxAlwaysCountGuarded(
            suspended, cxOn, gxAwake,
            [](uint32_t reg) { return gpuRd(reg); },
            [](uint32_t reg, uint32_t val) { gpuWr(reg, val); __asm__ volatile("dsb sy" ::: "memory"); },
            allowArmSelector, &cycles))
        return false;

    out->now_ns = gpuMachNs(mach_absolute_time());
    out->cycles = cycles;
    out->xo_busy_ticks = gpuBusyTicks();
    out->epoch = __atomic_load_n(&gGpuRestartEpoch, __ATOMIC_ACQUIRE);
    gxClockFillMeta(&out->vote_level, &out->vote_mhz, &out->acd_mode, &out->acd_word);
    return true;
}

void gxClockSleepMs(void *, uint32_t ms) {
    IOSleep(ms);
}
}  // namespace

extern "C" int muyu_gpu_gx_mhz_string(char *buf, size_t size) {
    if (!buf || !size) return -1;
    const muyu_gpu_gx_clock::GxClockSampleOps ops{
        nullptr, gxClockReadMeta, gxClockSnapshot, gxClockSleepMs
    };
    const muyu_gpu_gx_clock::GxClockSample sample =
        muyu_gpu_gx_clock::sampleGxClock(ops, muyu_gpu_gx_clock::kDefaultSampleWindowMs);
    return static_cast<int>(muyu_gpu_gx_clock::formatGxClockSample(sample, buf, size));
}

extern "C" void sheng_gpu_power_probe(void) {
    unsigned mode = 9;
    PE_parse_boot_argn("sheng-gpu-power", &mode, sizeof mode);
    if (!mode || native_gpu_power_stage) return;
    native_gpu_power_stage = 1;
    thread_t thread = nullptr;
    if (kernel_thread_start(probeThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else native_gpu_power_stage = 0xdead;
}
