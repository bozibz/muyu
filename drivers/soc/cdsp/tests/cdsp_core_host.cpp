/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * cdsp_core_host.cpp: Host ASan/UBSan unit tests for the clean-room SM8635
 * ("muyu") CDSP/NPU kernel skeleton.
 *
 * Verifies:
 *   1. All live-verified SM8635 static hardware table invariants in
 *      muyu_cdsp_board_default_sm8635() (carveouts, remoteproc, global_sync,
 *      IPCC SPI 229 client 6, wdog SPI 578, SMEM SMP2P 94/432, GLINK 478/479/480,
 *      APPS SMMU 0x15000000, 11 unprivileged dma-coherent compute CBs with
 *      ACTLR 0x303 and clamped 32-bit IOVA window).
 *   2. Explicit exclusion of secure compute_cb9 (0x0c09, VMID 0x0a).
 *   3. Integrated SM8635 HMX validation vs standalone HMX validation.
 *   4. Strict fail-closed behavior until the 4 runtime-probed fields
 *      (pas_cdsp, pas_cdsp_dtb, cmd-db rails, VTCM/arch rev) are resolved.
 *   5. Shared mxc.lvl preservation, VPU readiness gate, FastRPC SMQ v2 lifecycle,
 *      and SMMU IOVA/coherency policy.
 */
#include <assert.h>
#include <stddef.h>
#include "MuyuAneProgram.h"
#include "MuyuAneTraffic.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "MuyuCdspAbi.h"
#include "MuyuCdspBoard.h"
#include "MuyuCdspCore.h"
#include "MuyuCdspPowerPolicy.h"
#include "MuyuCdspRuntime.h"
#include "MuyuCdspSmmu.h"

namespace {

constexpr uint32_t kSynthCxAddr  = 0x00030000u;
constexpr uint32_t kSynthMxcAddr = 0x00030010u;
constexpr uint32_t kSynthNspAddr = 0x00030020u;

struct MockAppsRpmh {
    uint32_t cx_val = 3u;  /* Pre-existing shared vote held by MuyuThermal / MuyuGpu */
    uint32_t mxc_val = 5u; /* Pre-existing shared vote held by PianoVideo VPU & PianoDpu */
    uint32_t nsp_val = 0u;
    uint32_t cx_zero_writes = 0u;
    uint32_t cx_release_touches = 0u;
    uint32_t mxc_zero_writes = 0u;
    uint32_t mxc_release_touches = 0u;

    void apply(const MuyuCdspRailBatch &b)
    {
        assert(muyu_cdsp_power_batch_preserves_mxc(&b, kSynthMxcAddr));
        assert(muyu_cdsp_power_batch_preserves_shared_rails(&b, kSynthCxAddr, kSynthMxcAddr));
        for (uint32_t i = 0u; i < b.count; ++i) {
            if (b.addrs[i] == kSynthCxAddr) {
                if (b.vals[i] == 0u) cx_zero_writes++;
                if (b.op_kind != MuyuCdspRailOpStartupVote) cx_release_touches++;
                cx_val = b.vals[i];
            } else if (b.addrs[i] == kSynthMxcAddr) {
                if (b.vals[i] == 0u) mxc_zero_writes++;
                if (b.op_kind != MuyuCdspRailOpStartupVote) mxc_release_touches++;
                mxc_val = b.vals[i];
            } else if (b.addrs[i] == kSynthNspAddr) {
                nsp_val = b.vals[i];
            } else {
                assert(false && "unexpected rail address");
            }
        }
    }
};

/* Populate ONLY the runtime-probed fields (PAS IDs + cmd-db rails) onto the live SM8635 table. */
MuyuCdspBoardConfig make_runtime_resolved_sm8635_board()
{
    MuyuCdspBoardConfig cfg = muyu_cdsp_board_default_sm8635();
    /* Synthetic host-test stand-ins for runtime-probed PAS IDs & cmd-db rails */
    cfg.pas_cdsp           = 101u;
    cfg.pas_cdsp_dtb       = 102u;
    cfg.rails.cx_addr      = kSynthCxAddr;
    cfg.rails.mxc_addr     = kSynthMxcAddr;
    cfg.rails.nsp_addr     = kSynthNspAddr;
    cfg.rails.cx_boot_lvl  = 4u;
    cfg.rails.mxc_boot_lvl = 5u;
    cfg.rails.nsp_boot_lvl = 6u;
    cfg.rails.nsp_perf_lvl = 9u;
    return cfg;
}

MuyuCdspBoardConfig make_synthetic_board()
{
    MuyuCdspBoardConfig cfg = make_runtime_resolved_sm8635_board();
    /* Compact 3-CB fixture for deterministic PD selection tests */
    cfg.compute_cb_count = 3u;
    cfg.compute_cbs[0] = { 1u, 0x2001u, 0x0020u, MuyuCdspPdUser, 0x303u, 0u, { 0, 0, 0 } };
    cfg.compute_cbs[1] = { 2u, 0x2002u, 0x0020u, MuyuCdspPdUser, 0x303u, 0u, { 0, 0, 0 } };
    cfg.compute_cbs[2] = { 3u, 0x2003u, 0x0020u, MuyuCdspPdRoot, 0x303u, 0u, { 0, 0, 0 } };
    cfg.hexagon.hmx_present    = 0u;
    cfg.hexagon.hmx_integrated = 0u;
    return cfg;
}

void bring_up_to_ready(MuyuCdspCore *core, MockAppsRpmh *rpmh)
{
    MuyuCdspRailBatch rails{};
    assert(muyu_cdsp_core_start(core, 0ULL, 1000u, 5000u, 500u) == MUYU_CDSP_OK);
    assert(core->boot_state == MuyuCdspBootWaitingVpu);

    MuyuCdspVpuSnapshot snap{};
    snap.now_ms    = 1000ULL;
    snap.vpu_ready = 1u;
    assert(muyu_cdsp_core_poll_vpu(core, &snap, &rails) == MUYU_CDSP_OK);
    assert(core->boot_state == MuyuCdspBootWaitingVpu);
    assert(rails.count == 0u);

    snap.now_ms = 1500ULL;
    assert(muyu_cdsp_core_poll_vpu(core, &snap, &rails) == MUYU_CDSP_OK);
    assert(core->boot_state == MuyuCdspBootPasAuth);
    assert(rails.op_kind == MuyuCdspRailOpStartupVote);
    assert(rails.count == 3u);
    if (rpmh) rpmh->apply(rails);

    assert(muyu_cdsp_core_on_pas_result(core, true, 0, &rails) == MUYU_CDSP_OK);
    assert(core->boot_state == MuyuCdspBootGlinkUp);
    /* Proxy rails MUST stay voted after PAS auth_and_reset until SMP2P HANDOVER! */
    assert(rails.op_kind == MuyuCdspRailOpNone);
    assert(rails.count == 0u);
    assert(core->rails_voted == 1u);
    if (rpmh) {
        assert(rpmh->cx_val == 4u && rpmh->nsp_val == 6u && rpmh->mxc_val == 5u);
    }

    /* SMP2P HANDOVER releases ONLY nsp=0 while preserving shared cx.lvl & mxc.lvl */
    assert(muyu_cdsp_core_on_handover(core, &rails) == MUYU_CDSP_OK);
    assert(core->boot_state == MuyuCdspBootGlinkUp);
    assert(core->rails_voted == 0u);
    assert(rails.op_kind == MuyuCdspRailOpProxyRelease);
    assert(rails.count == 1u);
    if (rpmh) {
        rpmh->apply(rails);
        assert(rpmh->cx_val == 4u && rpmh->nsp_val == 0u && rpmh->mxc_val == 5u);
    }

    assert(muyu_cdsp_core_on_glink_up(core) == MUYU_CDSP_OK);
    assert(core->boot_state == MuyuCdspBootReady);
}

void test_sm8635_live_board_truth_and_fail_closed()
{
    const MuyuCdspBoardConfig def = muyu_cdsp_board_default_sm8635();

    /* 1. Default SM8635 board MUST fail closed until runtime PAS & cmd-db rails are resolved */
    assert(!def.isConfigured());
    assert(!def.isHmxConfigured());

    /* The 4 runtime-probed field groups MUST remain 0 (never fabricated) */
    assert(def.pas_cdsp == 0u);
    assert(def.pas_cdsp_dtb == 0u);
    assert(def.rails.cx_addr == 0u && def.rails.mxc_addr == 0u && def.rails.nsp_addr == 0u);
    assert(def.rails.cx_boot_lvl == 0u && def.rails.mxc_boot_lvl == 0u &&
           def.rails.nsp_boot_lvl == 0u && def.rails.nsp_perf_lvl == 0u);
    assert(def.hexagon.vtcm_size_bytes == 0ULL);
    assert(def.hexagon.dsp_arch_rev == 0u);

    /* 2. Every 100% live-verified SM8635 static hardware field is populated accurately */
    assert(def.remoteproc_pa == 0x32300000ULL && def.remoteproc_size == 0x00010000ULL);
    assert(def.cdsp_region_pa == 0x99900000ULL && def.cdsp_region_size == 0x01400000ULL);
    assert(def.q6_cdsp_dtb_region_pa == 0x9AD00000ULL && def.q6_cdsp_dtb_region_size == 0x00080000ULL);
    assert(def.global_sync_pa == 0x82600000ULL && def.global_sync_size == 0x00100000ULL);
    assert(!muyu_cdsp_ranges_overlap(def.cdsp_region_pa, def.cdsp_region_size,
                                     def.q6_cdsp_dtb_region_pa, def.q6_cdsp_dtb_region_size));

    assert(def.ipcc_base == 0x00406000ULL);
    assert(def.ipcc_spi == 229u);
    assert(def.wdog_spi == 578u);
    assert(def.remote_pid == 5u);
    assert(def.ipcc_client_id == 6u);
    assert(def.ipcc_sig_glink == 0u);
    assert(def.ipcc_sig_smp2p == 2u);
    assert(def.smem_smp2p_in_item == 94u);
    assert(def.smem_smp2p_out_item == 432u);
    assert(def.smem_glink_desc_item == 478u);
    assert(def.smem_glink_tx_item == 479u);
    assert(def.smem_glink_rx_item == 480u);
    assert(def.glink_fifo_bytes == 0x4000u);

    assert(def.apps_smmu_pa == 0x15000000ULL && def.apps_smmu_size == 0x00100000ULL);
    assert(def.iova_base == 0x10000000u && def.iova_size == 0xEFFFF000u);
    assert((uint64_t)def.iova_base + (uint64_t)def.iova_size == 0xFFFFF000ULL);

    /* 3. Verify all 11 unprivileged dma-coherent compute CBs & secure cb9 (0x0c09) exclusion */
    static const uint16_t kExpectedSids[11] = {
        0x0C01u, 0x0C02u, 0x0C03u, 0x0C04u, 0x0C05u, 0x0C06u,
        0x0C07u, 0x0C08u, 0x0C0Cu, 0x0C0Du, 0x0C0Eu,
    };
    assert(def.compute_cb_count == 11u);
    for (uint32_t i = 0u; i < def.compute_cb_count; ++i) {
        const MuyuCdspComputeCbSpec &cb = def.compute_cbs[i];
        assert(cb.sid == kExpectedSids[i]);
        assert(cb.sid != MUYU_CDSP_SM8635_SECURE_CB9_SID);
        assert(cb.sid_mask == 0x0000u);
        assert(cb.cb_reg == (uint32_t)(kExpectedSids[i] & 0x3Fu));
        assert(cb.actlr == 0x303u);
        assert(cb.dma_coherent == 1u);
        assert(cb.pd_type == ((i == 0u) ? (uint32_t)MuyuCdspPdRoot : (uint32_t)MuyuCdspPdUser));
    }

    /* 4. Integrated SM8635 HMX fields */
    assert(def.hexagon.hmx_present == 1u);
    assert(def.hexagon.hmx_integrated == 1u);
    assert(def.hexagon.hmx_pas_id == 0u);
    assert(def.hexagon.hmx_region_pa == 0ULL && def.hexagon.hmx_region_size == 0ULL);

    /* Core refuses bring-up on default board and keeps status flags fail-closed */
    auto core = std::make_unique<MuyuCdspCore>();
    muyu_cdsp_core_init(core.get(), nullptr);
    assert(muyu_cdsp_core_start(core.get(), 0ULL, 1000u, 5000u, 500u) == MUYU_CDSP_ERR_UNCONFIGURED);
    assert(core->boot_state == MuyuCdspBootOff);

    MuyuCdspStatus st{};
    muyu_cdsp_core_get_status(core.get(), &st);
    assert(st.abi_version == MUYU_CDSP_ABI_VERSION);
    assert(st.boot_state == MuyuCdspBootOff);
    assert((st.flags & MUYU_CDSP_STATUS_FLAG_BOARD_CONFIGURED) == 0u);
    assert((st.flags & MUYU_CDSP_STATUS_FLAG_DMA_COHERENT) == 0u);
    assert((st.flags & MUYU_CDSP_STATUS_FLAG_HMX_PRESENT) == 0u);
    assert(st.cb_count == 11u);
    assert(st.last_error == MUYU_CDSP_ERR_UNCONFIGURED);

    /* Resolving ONLY PAS IDs without cmd-db rails MUST still fail closed */
    {
        MuyuCdspBoardConfig partial = def;
        partial.pas_cdsp     = 101u;
        partial.pas_cdsp_dtb = 102u;
        assert(!partial.isConfigured());
    }
    /* Resolving ONLY cmd-db rails without PAS IDs MUST still fail closed */
    {
        MuyuCdspBoardConfig partial = def;
        partial.rails.cx_addr      = kSynthCxAddr;
        partial.rails.mxc_addr     = kSynthMxcAddr;
        partial.rails.nsp_addr     = kSynthNspAddr;
        partial.rails.cx_boot_lvl  = 4u;
        partial.rails.mxc_boot_lvl = 5u;
        partial.rails.nsp_boot_lvl = 6u;
        assert(!partial.isConfigured());
        assert(!partial.isHmxConfigured());
    }

    /* Resolving both runtime PAS IDs and cmd-db rails validates the live SM8635 board cleanly */
    const MuyuCdspBoardConfig live_resolved = make_runtime_resolved_sm8635_board();
    assert(live_resolved.isConfigured());
    assert(live_resolved.isHmxConfigured());
    muyu_cdsp_core_init(core.get(), &live_resolved);
    muyu_cdsp_core_get_status(core.get(), &st);
    assert((st.flags & MUYU_CDSP_STATUS_FLAG_BOARD_CONFIGURED) != 0u);
    assert((st.flags & MUYU_CDSP_STATUS_FLAG_DMA_COHERENT) != 0u);
    assert((st.flags & MUYU_CDSP_STATUS_FLAG_HMX_PRESENT) != 0u);

    /* Injecting secure compute_cb9 (0x0c09, VMID 0x0a) MUST be rejected by validator */
    {
        MuyuCdspBoardConfig bad_cb9 = live_resolved;
        bad_cb9.compute_cbs[bad_cb9.compute_cb_count++] = {
            9u, MUYU_CDSP_SM8635_SECURE_CB9_SID, 0x0000u, MuyuCdspPdUser, 0x303u, 1u, { 0, 0, 0 }
        };
        assert(!bad_cb9.isConfigured());
    }
    /* Duplicate compute CB SID rejected */
    {
        MuyuCdspBoardConfig bad_sid = live_resolved;
        bad_sid.compute_cbs[2].sid = bad_sid.compute_cbs[1].sid;
        assert(!bad_sid.isConfigured());
    }
    /* Integrated HMX with contradictory separate HMX PAS ID or carveout rejected */
    {
        MuyuCdspBoardConfig bad_hmx = live_resolved;
        bad_hmx.hexagon.hmx_pas_id = 103u;
        assert(!bad_hmx.isHmxConfigured());
        assert(!bad_hmx.isConfigured());
    }
    {
        MuyuCdspBoardConfig bad_hmx = live_resolved;
        bad_hmx.hexagon.hmx_region_pa   = 0x83000000ULL;
        bad_hmx.hexagon.hmx_region_size = 0x00400000ULL;
        assert(!bad_hmx.isHmxConfigured());
        assert(!bad_hmx.isConfigured());
    }
    /* hmx_integrated=1 while hmx_present=0 rejected */
    {
        MuyuCdspBoardConfig bad_hmx = live_resolved;
        bad_hmx.hexagon.hmx_present    = 0u;
        bad_hmx.hexagon.hmx_integrated = 1u;
        assert(!bad_hmx.isHmxConfigured());
        assert(!bad_hmx.isConfigured());
    }

    printf("[OK] test_sm8635_live_board_truth_and_fail_closed\n");
}

void test_board_fail_closed()
{
    /* Valid synthetic fixture */
    const MuyuCdspBoardConfig good = make_synthetic_board();
    assert(good.isConfigured());
    assert(!good.isHmxConfigured());

    /* Duplicate PAS IDs rejected */
    {
        MuyuCdspBoardConfig bad = good;
        bad.pas_cdsp_dtb = bad.pas_cdsp;
        assert(!bad.isConfigured());
    }
    /* Overlapping CDSP & DTB carveouts rejected */
    {
        MuyuCdspBoardConfig bad = good;
        bad.q6_cdsp_dtb_region_pa = bad.cdsp_region_pa + 0x100000ULL;
        assert(!bad.isConfigured());
    }
    /* Overlapping global_sync & CDSP carveout rejected */
    {
        MuyuCdspBoardConfig bad = good;
        bad.global_sync_pa = bad.cdsp_region_pa;
        assert(!bad.isConfigured());
    }
    /* Unaligned carveout rejected */
    {
        MuyuCdspBoardConfig bad = good;
        bad.cdsp_region_pa += 0x100ULL;
        assert(!bad.isConfigured());
    }
    /* Unaligned / zero remoteproc or IPCC rejected */
    {
        MuyuCdspBoardConfig bad = good;
        bad.remoteproc_pa = 0ULL;
        assert(!bad.isConfigured());
    }
    {
        MuyuCdspBoardConfig bad = good;
        bad.ipcc_spi = 0u;
        assert(!bad.isConfigured());
    }
    /* Non-power-of-two GLINK FIFO rejected */
    {
        MuyuCdspBoardConfig bad = good;
        bad.glink_fifo_bytes = 0x3000u;
        assert(!bad.isConfigured());
    }
    /* Overflowing 32-bit IOVA window rejected */
    {
        MuyuCdspBoardConfig bad = good;
        bad.iova_base = 0xD0000000u;
        bad.iova_size = 0x40000000u;
        assert(!bad.isConfigured());
    }
    /* Exact 4 GiB boundary (iova_base + iova_size == 0x100000000ULL) rejected to match MuyuCdspSmmu.h */
    {
        MuyuCdspBoardConfig bad = good;
        bad.iova_base = 0xF0000000u;
        bad.iova_size = 0x10000000u;
        assert(!bad.isConfigured());
        MuyuCdspIovaAlloc alloc{};
        assert(!muyu_cdsp_iova_init(&alloc, bad.iova_base, bad.iova_size));
    }
    /* Maximum valid page-aligned 32-bit IOVA upper bound (0xFFFFF000ULL <= 0xFFFFFFFFULL) accepted */
    {
        MuyuCdspBoardConfig edge = good;
        edge.iova_base = 0xF0000000u;
        edge.iova_size = 0x0FFFF000u;
        assert(edge.isConfigured());
        MuyuCdspIovaAlloc alloc{};
        assert(muyu_cdsp_iova_init(&alloc, edge.iova_base, edge.iova_size));
    }
    /* Duplicate compute CB reg rejected */
    {
        MuyuCdspBoardConfig bad = good;
        bad.compute_cbs[1].cb_reg = bad.compute_cbs[0].cb_reg;
        assert(!bad.isConfigured());
    }
    /* Zero SID rejected */
    {
        MuyuCdspBoardConfig bad = good;
        bad.compute_cbs[0].sid = 0u;
        assert(!bad.isConfigured());
    }
    /* Colliding rail addresses rejected */
    {
        MuyuCdspBoardConfig bad = good;
        bad.rails.mxc_addr = bad.rails.cx_addr;
        assert(!bad.isConfigured());
    }
    /* Standalone HMX: partial config rejected; complete config accepted */
    {
        MuyuCdspBoardConfig hmx = good;
        hmx.hexagon.hmx_present    = 1u;
        hmx.hexagon.hmx_integrated = 0u;
        assert(!hmx.isConfigured());
        hmx.hexagon.hmx_pas_id      = 103u;
        hmx.hexagon.hmx_region_pa   = 0x83000000ULL;
        hmx.hexagon.hmx_region_size = 0x00400000ULL;
        assert(hmx.isConfigured());
        assert(hmx.isHmxConfigured());
    }
    /* Integrated HMX: accepted with hmx_pas_id == 0 when pas_cdsp is resolved */
    {
        MuyuCdspBoardConfig hmx = good;
        hmx.hexagon.hmx_present    = 1u;
        hmx.hexagon.hmx_integrated = 1u;
        assert(hmx.isConfigured());
        assert(hmx.isHmxConfigured());
    }

    printf("[OK] test_board_fail_closed\n");
}

void test_mxc_preservation_policy()
{
    const MuyuCdspBoardConfig cfg = make_synthetic_board();
    auto core = std::make_unique<MuyuCdspCore>();
    MockAppsRpmh rpmh{};

    /* 1. Normal start -> handover -> perf boost/release -> stop */
    muyu_cdsp_core_init(core.get(), &cfg);
    bring_up_to_ready(core.get(), &rpmh);
    assert(rpmh.cx_val == 4u); /* Shared CX preserved after handover! */
    assert(rpmh.nsp_val == 0u);
    assert(rpmh.mxc_val == 5u); /* Shared MXC preserved after handover! */

    MuyuCdspRailBatch rails{};
    MuyuCdspPerfVoteIn perf_on{ 1u, 0u };
    assert(muyu_cdsp_core_perf_vote(core.get(), &perf_on, &rails) == MUYU_CDSP_OK);
    assert(rails.count == 1u && rails.addrs[0] == kSynthNspAddr && rails.vals[0] == 9u);
    rpmh.apply(rails);
    assert(rpmh.nsp_val == 9u && rpmh.cx_val == 4u && rpmh.mxc_val == 5u);

    MuyuCdspPerfVoteIn perf_off{ 0u, 0u };
    assert(muyu_cdsp_core_perf_vote(core.get(), &perf_off, &rails) == MUYU_CDSP_OK);
    assert(rails.count == 1u && rails.addrs[0] == kSynthNspAddr && rails.vals[0] == 0u);
    rpmh.apply(rails);
    assert(rpmh.nsp_val == 0u && rpmh.cx_val == 4u && rpmh.mxc_val == 5u);

    assert(muyu_cdsp_core_stop(core.get(), &rails) == MUYU_CDSP_OK);
    assert(core->boot_state == MuyuCdspBootOff);
    assert(rails.op_kind == MuyuCdspRailOpProxyRelease);
    assert(rails.count == 1u);
    rpmh.apply(rails);
    assert(rpmh.cx_val == 4u && rpmh.mxc_val == 5u);

    /* 2. PAS failure error path MUST release ONLY NSP while preserving shared CX & MXC */
    assert(muyu_cdsp_core_start(core.get(), 0ULL, 1000u, 5000u, 500u) == MUYU_CDSP_OK);
    MuyuCdspVpuSnapshot s1{ 1000ULL, 1u, 0u, {} };
    MuyuCdspVpuSnapshot s2{ 1500ULL, 1u, 0u, {} };
    assert(muyu_cdsp_core_poll_vpu(core.get(), &s1, &rails) == MUYU_CDSP_OK);
    assert(muyu_cdsp_core_poll_vpu(core.get(), &s2, &rails) == MUYU_CDSP_OK);
    assert(core->boot_state == MuyuCdspBootPasAuth);
    rpmh.apply(rails);
    assert(rpmh.cx_val == 4u && rpmh.nsp_val == 6u && rpmh.mxc_val == 5u);

    assert(muyu_cdsp_core_on_pas_result(core.get(), false, -5, &rails) == -5);
    assert(core->boot_state == MuyuCdspBootFaulted);
    assert(rails.op_kind == MuyuCdspRailOpProxyRelease);
    assert(rails.count == 1u);
    rpmh.apply(rails);
    assert(rpmh.cx_val == 4u && rpmh.nsp_val == 0u && rpmh.mxc_val == 5u);

    /* 3. Runtime fault path MUST preserve shared CX & MXC */
    assert(muyu_cdsp_core_stop(core.get(), &rails) == MUYU_CDSP_OK);
    rpmh.apply(rails);
    bring_up_to_ready(core.get(), &rpmh);
    assert(muyu_cdsp_core_perf_vote(core.get(), &perf_on, &rails) == MUYU_CDSP_OK);
    rpmh.apply(rails);
    assert(muyu_cdsp_core_on_fault(core.get(), -99, &rails) == MUYU_CDSP_OK);
    assert(core->boot_state == MuyuCdspBootFaulted);
    rpmh.apply(rails);
    assert(rpmh.cx_val == 4u && rpmh.nsp_val == 0u && rpmh.mxc_val == 5u);

    /* 3b. GLINK timeout / SMP2P fatal WHILE proxy rails are still held after PAS ok */
    assert(muyu_cdsp_core_stop(core.get(), &rails) == MUYU_CDSP_OK);
    rpmh.apply(rails);
    assert(muyu_cdsp_core_start(core.get(), 0ULL, 1000u, 5000u, 500u) == MUYU_CDSP_OK);
    assert(muyu_cdsp_core_poll_vpu(core.get(), &s1, &rails) == MUYU_CDSP_OK);
    assert(muyu_cdsp_core_poll_vpu(core.get(), &s2, &rails) == MUYU_CDSP_OK);
    rpmh.apply(rails);
    assert(rpmh.cx_val == 4u && rpmh.nsp_val == 6u && rpmh.mxc_val == 5u);
    /* handover before PAS ok is rejected */
    assert(muyu_cdsp_core_on_handover(core.get(), &rails) == MUYU_CDSP_ERR_BAD_STATE);
    assert(muyu_cdsp_core_on_pas_result(core.get(), true, 0, &rails) == MUYU_CDSP_OK);
    assert(rails.count == 0u && core->rails_voted == 1u);
    assert(rpmh.cx_val == 4u && rpmh.nsp_val == 6u && rpmh.mxc_val == 5u);
    /* Timeout / fatal rolls back ONLY nsp.lvl without touching shared cx.lvl or mxc.lvl */
    assert(muyu_cdsp_core_on_fault(core.get(), MUYU_CDSP_ERR_PROTO, &rails) == MUYU_CDSP_OK);
    assert(core->boot_state == MuyuCdspBootFaulted && core->rails_voted == 0u);
    assert(rails.op_kind == MuyuCdspRailOpProxyRelease && rails.count == 1u);
    rpmh.apply(rails);
    assert(rpmh.cx_val == 4u && rpmh.nsp_val == 0u && rpmh.mxc_val == 5u);

    /* 3c. GLINK-open fallback handover (when SMP2P HANDOVER wasn't asserted separately) */
    assert(muyu_cdsp_core_stop(core.get(), &rails) == MUYU_CDSP_OK);
    rpmh.apply(rails);
    assert(muyu_cdsp_core_start(core.get(), 0ULL, 1000u, 5000u, 500u) == MUYU_CDSP_OK);
    assert(muyu_cdsp_core_poll_vpu(core.get(), &s1, &rails) == MUYU_CDSP_OK);
    assert(muyu_cdsp_core_poll_vpu(core.get(), &s2, &rails) == MUYU_CDSP_OK);
    rpmh.apply(rails);
    assert(muyu_cdsp_core_on_pas_result(core.get(), true, 0, &rails) == MUYU_CDSP_OK);
    assert(rails.count == 0u && core->rails_voted == 1u);
    assert(muyu_cdsp_core_on_glink_up(core.get()) == MUYU_CDSP_OK);
    assert(core->boot_state == MuyuCdspBootReady && core->rails_voted == 1u);
    assert(muyu_cdsp_core_on_handover(core.get(), &rails) == MUYU_CDSP_OK);
    assert(rails.op_kind == MuyuCdspRailOpProxyRelease && rails.count == 1u);
    assert(core->rails_voted == 0u);
    rpmh.apply(rails);
    assert(rpmh.cx_val == 4u && rpmh.nsp_val == 0u && rpmh.mxc_val == 5u);
    /* Second handover call is an idempotent no-op */
    assert(muyu_cdsp_core_on_handover(core.get(), &rails) == MUYU_CDSP_OK);
    assert(rails.count == 0u && rails.op_kind == MuyuCdspRailOpNone);

    /* Verify SMEM GLINK descriptor layout & SMP2P handover bit constants match FDT/MuyuAdsp */
    assert(MUYU_CDSP_GLINK_DESC_BYTES == 32u);
    assert(MUYU_CDSP_GLINK_DESC_TX_TAIL_WORD == 0u);
    assert(MUYU_CDSP_GLINK_DESC_TX_HEAD_WORD == 1u);
    assert(MUYU_CDSP_GLINK_DESC_RX_TAIL_WORD == 2u);
    assert(MUYU_CDSP_GLINK_DESC_RX_HEAD_WORD == 3u);
    assert(MUYU_CDSP_SMP2P_FATAL == (1u << 0));
    assert(MUYU_CDSP_SMP2P_READY == (1u << 1));
    assert(MUYU_CDSP_SMP2P_HANDOVER == (1u << 2));
    assert(MUYU_CDSP_SMP2P_STOP_ACK == (1u << 3));

    assert(rpmh.cx_zero_writes == 0u);
    assert(rpmh.cx_release_touches == 0u);
    assert(rpmh.mxc_zero_writes == 0u);
    assert(rpmh.mxc_release_touches == 0u);

    /* 4. Negative invariant test: verifier rejects rogue batches touching CX or MXC */
    MuyuCdspRailBatch rogue{};
    rogue.op_kind  = MuyuCdspRailOpProxyRelease;
    rogue.count    = 3u;
    rogue.addrs[0] = kSynthCxAddr;
    rogue.vals[0]  = 0u;
    rogue.addrs[1] = kSynthMxcAddr;
    rogue.vals[1]  = 0u;
    rogue.addrs[2] = kSynthNspAddr;
    rogue.vals[2]  = 0u;
    assert(!muyu_cdsp_power_batch_preserves_mxc(&rogue, kSynthMxcAddr));
    assert(!muyu_cdsp_power_batch_preserves_shared_rails(&rogue, kSynthCxAddr, kSynthMxcAddr));

    MuyuCdspRailBatch rogue_cx{};
    rogue_cx.op_kind  = MuyuCdspRailOpProxyRelease;
    rogue_cx.count    = 2u;
    rogue_cx.addrs[0] = kSynthCxAddr;
    rogue_cx.vals[0]  = 0u;
    rogue_cx.addrs[1] = kSynthNspAddr;
    rogue_cx.vals[1]  = 0u;
    assert(!muyu_cdsp_power_batch_preserves_shared_rails(&rogue_cx, kSynthCxAddr, kSynthMxcAddr));

    MuyuCdspRailBatch rogue_boot{};
    rogue_boot.op_kind  = MuyuCdspRailOpStartupVote;
    rogue_boot.count    = 1u;
    rogue_boot.addrs[0] = kSynthMxcAddr;
    rogue_boot.vals[0]  = 0u;
    assert(!muyu_cdsp_power_batch_preserves_mxc(&rogue_boot, kSynthMxcAddr));
    assert(!muyu_cdsp_power_batch_preserves_shared_rails(&rogue_boot, kSynthCxAddr, kSynthMxcAddr));

    MuyuCdspRailBatch rogue_boot_cx{};
    rogue_boot_cx.op_kind  = MuyuCdspRailOpStartupVote;
    rogue_boot_cx.count    = 1u;
    rogue_boot_cx.addrs[0] = kSynthCxAddr;
    rogue_boot_cx.vals[0]  = 0u;
    assert(!muyu_cdsp_power_batch_preserves_shared_rails(&rogue_boot_cx, kSynthCxAddr, kSynthMxcAddr));

    MuyuCdspStats stats{};
    muyu_cdsp_core_get_stats(core.get(), &stats);
    assert(stats.mxc_preserved_teardowns >= 5u);

    printf("[OK] test_mxc_preservation_policy\n");
}

void test_vpu_boot_ordering_gate()
{
    const MuyuCdspBoardConfig cfg = make_synthetic_board();
    auto core = std::make_unique<MuyuCdspCore>();
    MuyuCdspRailBatch rails{};

    /* 1. Happy path with realistic 60s settle + 90s timeout + 3s stability window */
    muyu_cdsp_core_init(core.get(), &cfg);
    assert(muyu_cdsp_core_start(core.get(), 0ULL,
                                MUYU_CDSP_DEFAULT_BOOT_SETTLE_MS,
                                MUYU_CDSP_DEFAULT_VPU_TIMEOUT_MS,
                                MUYU_CDSP_DEFAULT_VPU_STABLE_MS) == MUYU_CDSP_OK);

    /* Even if VPU is ready at t=10s, must hold until 60s settle elapses */
    MuyuCdspVpuSnapshot snap{ 10000ULL, 1u, 0u, {} };
    assert(muyu_cdsp_core_poll_vpu(core.get(), &snap, &rails) == MUYU_CDSP_OK);
    assert(core->boot_state == MuyuCdspBootWaitingVpu);
    assert(rails.count == 0u);

    /* At t=60s, VPU not ready yet -> keep waiting */
    snap = { 60000ULL, 0u, 0u, {} };
    assert(muyu_cdsp_core_poll_vpu(core.get(), &snap, &rails) == MUYU_CDSP_OK);
    assert(core->boot_state == MuyuCdspBootWaitingVpu);

    /* At t=77s, VPU becomes ready -> enters Stabilize, still waiting */
    snap = { 77000ULL, 1u, 0u, {} };
    assert(muyu_cdsp_core_poll_vpu(core.get(), &snap, &rails) == MUYU_CDSP_OK);
    assert(core->boot_state == MuyuCdspBootWaitingVpu);
    assert(core->vpu_gate.state == MuyuCdspVpuGateStabilize);

    /* At t=79.9s (2900ms < 3000ms), still stabilizing */
    snap = { 79900ULL, 1u, 0u, {} };
    assert(muyu_cdsp_core_poll_vpu(core.get(), &snap, &rails) == MUYU_CDSP_OK);
    assert(core->boot_state == MuyuCdspBootWaitingVpu);

    /* At t=80s (3000ms), gate passes -> PAS_AUTH */
    snap = { 80000ULL, 1u, 0u, {} };
    assert(muyu_cdsp_core_poll_vpu(core.get(), &snap, &rails) == MUYU_CDSP_OK);
    assert(core->boot_state == MuyuCdspBootPasAuth);
    assert(rails.op_kind == MuyuCdspRailOpStartupVote);

    /* Never replay start() from non-OFF states */
    assert(muyu_cdsp_core_start(core.get(), 81000ULL, 0u, 0u, 0u) == MUYU_CDSP_ERR_BAD_STATE);

    /* 2. Timeout MUST fail closed (NEVER boot on timeout) */
    muyu_cdsp_core_init(core.get(), &cfg);
    assert(muyu_cdsp_core_start(core.get(), 0ULL, 60000u, 90000u, 3000u) == MUYU_CDSP_OK);
    snap = { 149999ULL, 0u, 0u, {} };
    assert(muyu_cdsp_core_poll_vpu(core.get(), &snap, &rails) == MUYU_CDSP_OK);
    assert(core->boot_state == MuyuCdspBootWaitingVpu);

    snap = { 150000ULL, 0u, 0u, {} };
    assert(muyu_cdsp_core_poll_vpu(core.get(), &snap, &rails) == MUYU_CDSP_ERR_VPU_GATE);
    assert(core->boot_state == MuyuCdspBootFaulted);
    assert(core->vpu_gate.state == MuyuCdspVpuGateTimedOut);
    assert(rails.count == 0u);

    /* 3. VPU readiness loss during stability window fails closed */
    muyu_cdsp_core_init(core.get(), &cfg);
    assert(muyu_cdsp_core_start(core.get(), 0ULL, 60000u, 90000u, 3000u) == MUYU_CDSP_OK);
    snap = { 60000ULL, 1u, 0u, {} };
    assert(muyu_cdsp_core_poll_vpu(core.get(), &snap, &rails) == MUYU_CDSP_OK);
    snap = { 61500ULL, 0u, 0u, {} };
    assert(muyu_cdsp_core_poll_vpu(core.get(), &snap, &rails) == MUYU_CDSP_ERR_VPU_GATE);
    assert(core->boot_state == MuyuCdspBootFaulted);
    assert(core->vpu_gate.state == MuyuCdspVpuGateVpuLost);

    /* 4. VPU sys_err != 0 fails closed immediately */
    muyu_cdsp_core_init(core.get(), &cfg);
    assert(muyu_cdsp_core_start(core.get(), 0ULL, 60000u, 90000u, 3000u) == MUYU_CDSP_OK);
    snap = { 60000ULL, 1u, 1u, {} };
    assert(muyu_cdsp_core_poll_vpu(core.get(), &snap, &rails) == MUYU_CDSP_ERR_VPU_GATE);
    assert(core->boot_state == MuyuCdspBootFaulted);
    assert(core->vpu_gate.state == MuyuCdspVpuGateVpuError);

    MuyuCdspStats stats{};
    muyu_cdsp_core_get_stats(core.get(), &stats);
    assert(stats.vpu_gate_rejections == 1u);

    printf("[OK] test_vpu_boot_ordering_gate\n");
}

void test_fastrpc_context_buffer_invoke_lifecycle()
{
    const MuyuCdspBoardConfig cfg = make_synthetic_board();
    auto core = std::make_unique<MuyuCdspCore>();
    MockAppsRpmh rpmh{};
    muyu_cdsp_core_init(core.get(), &cfg);

    /* Operations rejected before READY */
    uint32_t ctx1 = 0u, cb1 = 0u;
    int32_t cl1 = 0;
    assert(muyu_cdsp_ctx_open(core.get(), MuyuCdspPdUser, 0u, &ctx1, &cl1, &cb1) == MUYU_CDSP_ERR_BAD_STATE);

    bring_up_to_ready(core.get(), &rpmh);

    /* Open two contexts on distinct compute CBs */
    uint32_t ctx2 = 0u, cb2 = 0u;
    int32_t cl2 = 0;
    assert(muyu_cdsp_ctx_open(core.get(), MuyuCdspPdUser, MUYU_CDSP_ATTR_UNSIGNED_MODULE, &ctx1, &cl1, &cb1) == MUYU_CDSP_OK);
    assert(muyu_cdsp_ctx_open(core.get(), MuyuCdspPdRoot, 0u, &ctx2, &cl2, &cb2) == MUYU_CDSP_OK);
    assert(ctx1 != ctx2 && cl1 != cl2 && cb1 != cb2);
    assert(cb1 == 1u && cb2 == 3u); /* Preferred matching pd_type */

    /* Map buffers on ctx1 (4 KiB and 2 MiB) and ctx2 */
    MuyuCdspMmapIn map_in{};
    MuyuCdspMmapOut map_a{}, map_b{}, map_c{};
    map_in = { ctx1, MUYU_CDSP_MEM_FLAG_CONTIG, 5000ULL, 0ULL, 0u, 0u };
    assert(muyu_cdsp_buf_mmap(core.get(), &map_in, &map_a) == MUYU_CDSP_OK);
    assert(map_a.aligned_size == 8192ULL);
    assert((map_a.dsp_iova >> 32) == cb1);

    map_in = { ctx1, MUYU_CDSP_MEM_FLAG_CONTIG, 0x200000ULL, 0ULL, 0x200000u, 0u };
    assert(muyu_cdsp_buf_mmap(core.get(), &map_in, &map_b) == MUYU_CDSP_OK);
    assert(map_b.aligned_size == 0x200000ULL);
    assert((map_b.dsp_iova & 0x1FFFFFULL) == 0ULL);

    map_in = { ctx2, 0u, 4096ULL, 0ULL, 0u, 0u };
    assert(muyu_cdsp_buf_mmap(core.get(), &map_in, &map_c) == MUYU_CDSP_OK);
    assert((map_c.dsp_iova >> 32) == cb2);

    /* Invalid mmap requests rejected */
    map_in = { ctx1, 0u, 0ULL, 0ULL, 0u, 0u };
    MuyuCdspMmapOut bad_map{};
    assert(muyu_cdsp_buf_mmap(core.get(), &map_in, &bad_map) == MUYU_CDSP_ERR_INVAL);
    map_in = { 999u, 0u, 4096ULL, 0ULL, 0u, 0u };
    assert(muyu_cdsp_buf_mmap(core.get(), &map_in, &bad_map) == MUYU_CDSP_ERR_NOENT);

    /* Cross-context munmap rejected */
    MuyuCdspMunmapIn unmap_in{ ctx2, map_a.buf_id };
    MuyuCdspMunmapOut unmap_out{};
    assert(muyu_cdsp_buf_munmap(core.get(), &unmap_in, &unmap_out) == MUYU_CDSP_ERR_PERM);

    /* Prepare invoke control page on heap to keep stack frame small */
    std::vector<uint8_t> ctrl(65536u, 0u);
    const uint64_t ctrl_iova = muyu_cdsp_smmu_compose_dsp_iova(cb1, 0x10000000u);

    uint32_t in_scalar[2] = { 0x11223344u, 0x55667788u };
    uint32_t out_scalar[1] = { 0u };

    auto inv_in = std::make_unique<MuyuCdspInvokeIn>();
    memset(inv_in.get(), 0, sizeof(*inv_in));
    inv_in->ctx_id = ctx1;
    inv_in->handle = 0x1234u;
    inv_in->sc     = muyu_cdsp_scalars(0u, 4u, 2u, 1u, 0u, 0u);
    /* arg[0]: inline input */
    inv_in->args[0] = { 0ULL, sizeof(in_scalar), 0u, 0u };
    /* arg[1]: zero-copy mapped 2 MiB buffer with 4 KiB offset */
    inv_in->args[1] = { 4096ULL, 1048576ULL, map_b.buf_id, 0u };
    /* arg[2]: inline output */
    inv_in->args[2] = { 0ULL, sizeof(out_scalar), 0u, 0u };

    const void *in_ptrs[MUYU_CDSP_MAX_INVOKE_ARGS] = {};
    in_ptrs[0] = in_scalar;
    void *out_ptrs[MUYU_CDSP_MAX_INVOKE_ARGS] = {};
    out_ptrs[2] = out_scalar;

    MuyuCdspPackLayout layout{};
    MuyuCdspMsg msg{};
    uint64_t tx_ctx = 0ULL;

    /* Bounds check: foreign buffer rejected */
    inv_in->args[1].buf_id = map_c.buf_id;
    assert(muyu_cdsp_invoke_begin(core.get(), inv_in.get(), in_ptrs, ctrl.data(), ctrl_iova,
                                  static_cast<uint32_t>(ctrl.size()), &layout, &msg, &tx_ctx)
           == MUYU_CDSP_ERR_PERM);

    /* Bounds check: offset + length overflow rejected */
    inv_in->args[1].buf_id        = map_b.buf_id;
    inv_in->args[1].ptr_or_offset = UINT64_MAX - 16ULL;
    inv_in->args[1].length        = 64ULL;
    assert(muyu_cdsp_invoke_begin(core.get(), inv_in.get(), in_ptrs, ctrl.data(), ctrl_iova,
                                  static_cast<uint32_t>(ctrl.size()), &layout, &msg, &tx_ctx)
           == MUYU_CDSP_ERR_INVAL);

    /* Bounds check: exceeds mapped size rejected */
    inv_in->args[1].ptr_or_offset = 0x100000ULL;
    inv_in->args[1].length        = 0x100001ULL;
    assert(muyu_cdsp_invoke_begin(core.get(), inv_in.get(), in_ptrs, ctrl.data(), ctrl_iova,
                                  static_cast<uint32_t>(ctrl.size()), &layout, &msg, &tx_ctx)
           == MUYU_CDSP_ERR_INVAL);

    /* Bounds check: >16 total scalar args rejected */
    inv_in->sc = muyu_cdsp_scalars(0u, 4u, 10u, 7u, 0u, 0u);
    assert(muyu_cdsp_invoke_begin(core.get(), inv_in.get(), in_ptrs, ctrl.data(), ctrl_iova,
                                  static_cast<uint32_t>(ctrl.size()), &layout, &msg, &tx_ctx)
           == MUYU_CDSP_ERR_INVAL);

    /* Bounds check: ctrl_cap smaller than inline payload rejected */
    inv_in->sc                    = muyu_cdsp_scalars(0u, 4u, 2u, 1u, 0u, 0u);
    inv_in->args[1].ptr_or_offset = 4096ULL;
    inv_in->args[1].length        = 1048576ULL;
    assert(muyu_cdsp_invoke_begin(core.get(), inv_in.get(), in_ptrs, ctrl.data(), ctrl_iova,
                                  2048u, &layout, &msg, &tx_ctx)
           == MUYU_CDSP_ERR_INVAL);

    /* Valid invoke begins cleanly */
    assert(muyu_cdsp_invoke_begin(core.get(), inv_in.get(), in_ptrs, ctrl.data(), ctrl_iova,
                                  static_cast<uint32_t>(ctrl.size()), &layout, &msg, &tx_ctx)
           == MUYU_CDSP_OK);
    assert(tx_ctx != 0ULL);
    assert(msg.client_id == cl1);
    assert(msg.handle == 0x1234u);
    assert(layout.aligned_size == 4096u); /* Mapped 1 MiB arg did NOT copy into ctrl */

    uint64_t rpra1_pv = 0ULL;
    memcpy(&rpra1_pv, ctrl.data() + 16u, sizeof(rpra1_pv));
    assert(rpra1_pv == map_b.dsp_iova + 4096ULL);

    /* Busy checks while invoke is in flight */
    unmap_in = { ctx1, map_b.buf_id };
    assert(muyu_cdsp_buf_munmap(core.get(), &unmap_in, &unmap_out) == MUYU_CDSP_ERR_BUSY);
    assert(muyu_cdsp_ctx_close(core.get(), ctx1) == MUYU_CDSP_ERR_BUSY);

    /* Simulate DSP response + inline output write */
    const uint32_t fake_res = 0xCAFEBABEu;
    memcpy(ctrl.data() + layout.arg_off[2], &fake_res, sizeof(fake_res));
    uint8_t rsp_wire[16] = {};
    memcpy(rsp_wire, &tx_ctx, 8u);
    MuyuCdspRsp parsed{};
    assert(muyu_cdsp_parse_rsp(rsp_wire, sizeof(rsp_wire), &parsed) == MUYU_CDSP_OK);
    assert(parsed.ctx == tx_ctx && parsed.retval == 0);

    MuyuCdspInvokeOut inv_out{};
    assert(muyu_cdsp_invoke_complete(core.get(), parsed.ctx, parsed.retval,
                                     ctrl.data(), &layout, out_ptrs, &inv_out) == MUYU_CDSP_OK);
    assert(inv_out.dsp_ret == 0);
    assert(out_scalar[0] == 0xCAFEBABEu);

    /* Non-zero DSP return increments invoke_err without corrupting output */
    uint32_t err_out_val = 0x12345678u;
    out_ptrs[2] = &err_out_val;
    assert(muyu_cdsp_invoke_begin(core.get(), inv_in.get(), in_ptrs, ctrl.data(), ctrl_iova,
                                  static_cast<uint32_t>(ctrl.size()), &layout, &msg, &tx_ctx)
           == MUYU_CDSP_OK);
    assert(muyu_cdsp_invoke_complete(core.get(), tx_ctx, -42, ctrl.data(), &layout, out_ptrs, &inv_out)
           == MUYU_CDSP_OK);
    assert(inv_out.dsp_ret == -42 && err_out_val == 0x12345678u);

    MuyuCdspStats stats{};
    muyu_cdsp_core_get_stats(core.get(), &stats);
    assert(stats.invoke_total == 2u && stats.invoke_ok == 1u && stats.invoke_err == 1u);

    /* Buffer can now be unmapped cleanly */
    assert(muyu_cdsp_buf_munmap(core.get(), &unmap_in, &unmap_out) == MUYU_CDSP_OK);

    /* Closing ctx1 automatically releases map_a with zero leaks */
    assert(muyu_cdsp_ctx_close(core.get(), ctx1) == MUYU_CDSP_OK);
    MuyuCdspStatus st{};
    muyu_cdsp_core_get_status(core.get(), &st);
    assert(st.active_contexts == 1u);
    assert(st.active_buffers == 1u);
    assert(st.mapped_bytes == 4096ULL);

    /* Fault while an invoke is in flight tears down cleanly and preserves MXC */
    inv_in->ctx_id = ctx2;
    inv_in->sc     = muyu_cdsp_scalars(0u, 1u, 1u, 0u, 0u, 0u);
    inv_in->args[0] = { 0ULL, 4096ULL, map_c.buf_id, 0u };
    assert(muyu_cdsp_invoke_begin(core.get(), inv_in.get(), in_ptrs, ctrl.data(), ctrl_iova,
                                  static_cast<uint32_t>(ctrl.size()), &layout, &msg, &tx_ctx)
           == MUYU_CDSP_OK);
    assert(core->active_invokes == 1u);

    MuyuCdspRailBatch rails{};
    assert(muyu_cdsp_core_on_fault(core.get(), -77, &rails) == MUYU_CDSP_OK);
    rpmh.apply(rails);
    assert(rpmh.mxc_val == 5u);
    muyu_cdsp_core_get_status(core.get(), &st);
    assert(st.boot_state == MuyuCdspBootFaulted);
    assert(st.active_contexts == 0u && st.active_buffers == 0u && st.active_invokes == 0u && st.mapped_bytes == 0ULL);

    assert(muyu_cdsp_core_stop(core.get(), &rails) == MUYU_CDSP_OK);
    rpmh.apply(rails);
    assert(core->boot_state == MuyuCdspBootOff);

    printf("[OK] test_fastrpc_context_buffer_invoke_lifecycle\n");
}

void test_smmu_iova_and_coherency()
{
    auto alloc = std::make_unique<MuyuCdspIovaAlloc>();

    /* Invalid windows fail closed */
    assert(!muyu_cdsp_iova_init(alloc.get(), 0u, 0x100000u));
    assert(!muyu_cdsp_iova_init(alloc.get(), 0x10000100u, 0x100000u));
    assert(!muyu_cdsp_iova_init(alloc.get(), 0xF0000000u, 0x20000000u));

    /* Valid 16 MiB window */
    assert(muyu_cdsp_iova_init(alloc.get(), 0x10000000u, 0x01000000u));

    /* Explicit reservation + overlap rejection */
    assert(muyu_cdsp_iova_reserve(alloc.get(), 0x10004000u, 0x4000u));
    assert(!muyu_cdsp_iova_reserve(alloc.get(), 0x10004000u, 0x1000u)); /* exact start overlap */
    assert(!muyu_cdsp_iova_reserve(alloc.get(), 0x10003000u, 0x2000u)); /* leading overlap */
    assert(!muyu_cdsp_iova_reserve(alloc.get(), 0x10007000u, 0x2000u)); /* trailing overlap */
    assert(!muyu_cdsp_iova_reserve(alloc.get(), 0x10000000u, 0x10000u));/* superset overlap */
    assert(!muyu_cdsp_iova_reserve(alloc.get(), 0x0FFF0000u, 0x1000u)); /* below base */
    assert(!muyu_cdsp_iova_reserve(alloc.get(), 0x11000000u, 0x1000u)); /* at/above limit */

    /* Allocation fits around reserved range cleanly */
    const uint32_t a1 = muyu_cdsp_iova_alloc(alloc.get(), 0x4000u, 4096u);
    assert(a1 == 0x10000000u);
    const uint32_t a2 = muyu_cdsp_iova_alloc(alloc.get(), 0x4000u, 4096u);
    assert(a2 == 0x10008000u); /* skipped reserved [0x10004000..0x10008000) */
    const uint32_t a3 = muyu_cdsp_iova_alloc(alloc.get(), 0x200000u, 0x200000u);
    assert(a3 == 0x10200000u);

    /* Free and reuse */
    assert(muyu_cdsp_iova_free(alloc.get(), a3));
    assert(!muyu_cdsp_iova_free(alloc.get(), a3)); /* double free rejected */
    const uint32_t a4 = muyu_cdsp_iova_alloc(alloc.get(), 0x400000u, 0x200000u);
    assert(a4 == 0x10200000u);

    /* Clean all allocations and check accounting */
    assert(muyu_cdsp_iova_free(alloc.get(), 0x10004000u));
    assert(muyu_cdsp_iova_free(alloc.get(), a1));
    assert(muyu_cdsp_iova_free(alloc.get(), a2));
    assert(muyu_cdsp_iova_free(alloc.get(), a4));
    assert(alloc->active_count == 0u && alloc->active_bytes == 0ULL);

    /* DMA coherency policy: defaults non-coherent until FDT verified */
    MuyuCdspComputeCbSpec cb_nc = { 1u, 0x2001u, 0x20u, MuyuCdspPdUser, 0x303u, 0u, { 0, 0, 0 } };
    auto cb_state = std::make_unique<MuyuCdspSmmuCbState>();
    assert(muyu_cdsp_smmu_cb_bind(cb_state.get(), &cb_nc, 0x10000000u, 0x01000000u));
    assert(cb_state->coherency == MuyuCdspDmaNonCoherent);
    assert(muyu_cdsp_smmu_page_attr(static_cast<MuyuCdspDmaCoherency>(cb_state->coherency))
           == MUYU_CDSP_PTE_PAGE_NONCOHERENT);

    const MuyuCdspCacheOps nc_to = muyu_cdsp_dma_cache_ops(MuyuCdspDmaNonCoherent, MuyuCdspDmaToDevice);
    assert(nc_to.clean_before_dsp == 1u && nc_to.invalidate_after_dsp == 0u);
    const MuyuCdspCacheOps nc_from = muyu_cdsp_dma_cache_ops(MuyuCdspDmaNonCoherent, MuyuCdspDmaFromDevice);
    assert(nc_from.clean_before_dsp == 0u && nc_from.invalidate_after_dsp == 1u);
    const MuyuCdspCacheOps nc_bi = muyu_cdsp_dma_cache_ops(MuyuCdspDmaNonCoherent, MuyuCdspDmaBidirectional);
    assert(nc_bi.clean_before_dsp == 1u && nc_bi.invalidate_after_dsp == 1u);

    MuyuCdspComputeCbSpec cb_coh = { 2u, 0x2002u, 0x20u, MuyuCdspPdUser, 0x303u, 1u, { 0, 0, 0 } };
    assert(muyu_cdsp_smmu_cb_bind(cb_state.get(), &cb_coh, 0x10000000u, 0x01000000u));
    assert(cb_state->coherency == MuyuCdspDmaCoherent);
    assert(muyu_cdsp_smmu_page_attr(MuyuCdspDmaCoherent) == MUYU_CDSP_PTE_PAGE_COHERENT);
    const MuyuCdspCacheOps coh_bi = muyu_cdsp_dma_cache_ops(MuyuCdspDmaCoherent, MuyuCdspDmaBidirectional);
    assert(coh_bi.clean_before_dsp == 0u && coh_bi.invalidate_after_dsp == 0u);

    printf("[OK] test_smmu_iova_and_coherency\n");
}

void test_boot_config_disabled_noop_and_vpu_parser()
{
    /* 1. Default boot-arg config MUST default muyu-cdsp=0 (zero hardware touches) */
    MuyuCdspBootConfig cfg{};
    muyu_cdsp_boot_config_defaults(&cfg);
    assert(cfg.enabled == 0u);
    assert(cfg.skip_vpu_gate == 0u);
    assert(cfg.vpu_settle_ms == MUYU_CDSP_DEFAULT_BOOT_SETTLE_MS);
    assert(cfg.vpu_timeout_ms == MUYU_CDSP_DEFAULT_VPU_TIMEOUT_MS);
    assert(cfg.vpu_stable_ms == MUYU_CDSP_DEFAULT_VPU_STABLE_MS);
    assert(strcmp(cfg.fw_path, MUYU_CDSP_DEFAULT_FW_PATH) == 0);
    assert(strcmp(muyu_cdsp_state_name(cfg.enabled, MuyuCdspBootOff), "disabled") == 0);

    /* When muyu-cdsp=0, UserClient Status/Stats succeed with zero HW touches while mutations fail closed */
    auto core = std::make_unique<MuyuCdspCore>();
    auto cs   = std::make_unique<MuyuCdspClientState>();
    muyu_cdsp_core_init(core.get(), nullptr);
    muyu_cdsp_client_state_init(cs.get());

    MuyuCdspStatus st{};
    size_t outSz = sizeof(st);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), nullptr, MuyuCdspMethodStatus,
                                 nullptr, 0u, &st, &outSz) == MUYU_CDSP_OK);
    assert(outSz == sizeof(st));
    assert(st.abi_version == MUYU_CDSP_ABI_VERSION);
    assert(st.boot_state == MuyuCdspBootOff);
    assert((st.flags & MUYU_CDSP_STATUS_FLAG_GLINK_UP) == 0u);

    MuyuCdspInitAttachIn attIn = { MUYU_CDSP_ABI_VERSION, MuyuCdspPdRoot, 0u, 0u };
    MuyuCdspInitAttachOut attOut{};
    outSz = sizeof(attOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), nullptr, MuyuCdspMethodInitAttach,
                                 &attIn, sizeof(attIn), &attOut, &outSz) == MUYU_CDSP_OK);
    assert(attOut.status == MUYU_CDSP_ERR_BAD_STATE);
    assert(cs->ctx_id == 0u);

    /* 2. Diagnostic boot-arg overrides and clamping */
    muyu_cdsp_boot_config_apply(&cfg, 1u, 1u, 999999u, 5000u, 999999u, "EFI/UniXNU/firmware/MuyuCdsp/muyu-cdsp.pack");
    assert(cfg.enabled == 1u);
    assert(cfg.skip_vpu_gate == 1u);
    assert(cfg.vpu_settle_ms == 300000u);
    assert(cfg.vpu_timeout_ms == 5000u);
    assert(cfg.vpu_stable_ms == 30000u);
    assert(muyu_cdsp_str_ends_with(cfg.fw_path, ".pack"));
    assert(strcmp(muyu_cdsp_state_name(1u, MuyuCdspBootWaitingVpu), "waiting-vpu") == 0);
    assert(strcmp(muyu_cdsp_state_name(1u, MuyuCdspBootPasAuth), "pas-auth") == 0);
    assert(strcmp(muyu_cdsp_state_name(1u, MuyuCdspBootGlinkUp), "glink-wait") == 0);
    assert(strcmp(muyu_cdsp_state_name(1u, MuyuCdspBootReady), "ready") == 0);
    assert(strcmp(muyu_cdsp_state_name(1u, MuyuCdspBootFaulted), "faulted") == 0);

    /* 3. PianoVideo IORegistry property parser */
    MuyuCdspVpuSnapshot snap{};
    muyu_cdsp_parse_vpu_properties(nullptr, nullptr, 100ULL, &snap);
    assert(snap.vpu_ready == 0u && snap.vpu_sys_err == 0u);

    muyu_cdsp_parse_vpu_properties("V6 vt ready", nullptr, 150ULL, &snap);
    assert(snap.vpu_ready == 1u && snap.vpu_sys_err == 0u);

    muyu_cdsp_parse_vpu_properties("", "V6 vt quarantine=1", 175ULL, &snap);
    assert(snap.vpu_ready == 0u && snap.vpu_sys_err == 1u);

    muyu_cdsp_parse_vpu_properties("V5 native core ready: INIT/version 1 dma-held 1", nullptr, 200ULL, &snap);
    assert(snap.vpu_ready == 1u && snap.vpu_sys_err == 0u);

    muyu_cdsp_parse_vpu_properties("V4 ok: kernel AVC decoded 1", "", 300ULL, &snap);
    assert(snap.vpu_ready == 1u && snap.vpu_sys_err == 0u);

    muyu_cdsp_parse_vpu_properties("V3 FAILED at step 37: scm error", nullptr, 400ULL, &snap);
    assert(snap.vpu_ready == 0u && snap.vpu_sys_err == 1u);

    muyu_cdsp_parse_vpu_properties("V5 native core ready: INIT/version 1", "HFI sys_err 0x1", 500ULL, &snap);
    assert(snap.vpu_ready == 0u && snap.vpu_sys_err == 1u);

    printf("[OK] test_boot_config_disabled_noop_and_vpu_parser\n");
}

struct MockPasHarness {
    int lockDepth = 0;
    int lockCount = 0;
    int unlockCount = 0;
    int failAtStage = 0; /* 0=none, 1=dtb_mem, 2=dtb_auth, 3=cdsp_init, 4=cdsp_load, 5=cdsp_auth */
    std::vector<uint32_t> shutdownOrder;

    static void sLock(void *c) {
        auto *h = static_cast<MockPasHarness *>(c);
        assert(h->lockDepth == 0);
        h->lockDepth++;
        h->lockCount++;
    }
    static void sUnlock(void *c) {
        auto *h = static_cast<MockPasHarness *>(c);
        assert(h->lockDepth == 1);
        h->lockDepth--;
        h->unlockCount++;
    }
    static int sPrepDtb(void *c, uint64_t *mp, uint64_t *span, uint8_t *rel) {
        auto *h = static_cast<MockPasHarness *>(c);
        assert(h->lockDepth == 1);
        *mp = 0x80001000ULL; *span = 0x40000ULL; *rel = 1u;
        return 0;
    }
    static int sLoadDtb(void *c, uint64_t base, uint64_t size) {
        auto *h = static_cast<MockPasHarness *>(c);
        assert(h->lockDepth == 1);
        assert(base == MUYU_CDSP_SM8635_DTB_REGION_PA && size <= MUYU_CDSP_SM8635_DTB_REGION_SIZE);
        return 0;
    }
    static int sPrepCdsp(void *c, uint64_t *mp, uint64_t *span, uint8_t *rel) {
        auto *h = static_cast<MockPasHarness *>(c);
        assert(h->lockDepth == 1);
        *mp = 0x80002000ULL; *span = 0x01000000ULL; *rel = 1u;
        return 0;
    }
    static int sLoadCdsp(void *c, uint64_t base, uint64_t size) {
        auto *h = static_cast<MockPasHarness *>(c);
        assert(h->lockDepth == 1);
        assert(base == MUYU_CDSP_SM8635_REGION_PA && size <= MUYU_CDSP_SM8635_REGION_SIZE);
        return (h->failAtStage == 4) ? -5 : 0;
    }
    static int sInitImage(void *c, uint32_t pasId, uint64_t) {
        auto *h = static_cast<MockPasHarness *>(c);
        assert(h->lockDepth == 1);
        if (h->failAtStage == 3 && pasId == MUYU_CDSP_SM8635_PAS_ID) return -3;
        return 0;
    }
    static int sMemSetup(void *c, uint32_t pasId, uint64_t, uint64_t) {
        auto *h = static_cast<MockPasHarness *>(c);
        assert(h->lockDepth == 1);
        if (h->failAtStage == 1 && pasId == MUYU_CDSP_SM8635_DTB_PAS_ID) return -12;
        return 0;
    }
    static int sAuth(void *c, uint32_t pasId) {
        auto *h = static_cast<MockPasHarness *>(c);
        assert(h->lockDepth == 1);
        if (h->failAtStage == 2 && pasId == MUYU_CDSP_SM8635_DTB_PAS_ID) return -71;
        if (h->failAtStage == 5 && pasId == MUYU_CDSP_SM8635_PAS_ID) return -72;
        return 0;
    }
    static int sShutdown(void *c, uint32_t pasId) {
        auto *h = static_cast<MockPasHarness *>(c);
        assert(h->lockDepth == 1);
        h->shutdownOrder.push_back(pasId);
        return 0;
    }

    MuyuCdspPasOps makeOps() {
        return MuyuCdspPasOps{
            this, sLock, sUnlock, sPrepDtb, sLoadDtb, sPrepCdsp, sLoadCdsp,
            sInitImage, sMemSetup, sAuth, sShutdown
        };
    }
};

void test_pas_bringup_and_failure_rollback()
{
    MuyuCdspBoardConfig board = make_runtime_resolved_sm8635_board();
    board.pas_cdsp     = MUYU_CDSP_SM8635_PAS_ID;
    board.pas_cdsp_dtb = MUYU_CDSP_SM8635_DTB_PAS_ID;

    /* 1. Happy path + clean stop shutdown order (CDSP 18 before DTB 37) */
    {
        MockPasHarness h{};
        MuyuCdspPasOps ops = h.makeOps();
        MuyuCdspPasOutcome out{};
        assert(muyu_cdsp_run_pas_bringup(&board, &ops, &out) == 0);
        assert(h.lockDepth == 0 && h.lockCount == 1 && h.unlockCount == 1);
        assert(out.dtb_rc == 0 && out.cdsp_rc == 0);
        assert(out.own_dtb == 1u && out.own_cdsp == 1u && out.rolled_back == 0u);
        assert(h.shutdownOrder.empty());

        muyu_cdsp_run_pas_shutdown(&board, &ops, &out.own_dtb, &out.own_cdsp);
        assert(h.lockDepth == 0 && h.lockCount == 2 && h.unlockCount == 2);
        assert(out.own_dtb == 0u && out.own_cdsp == 0u);
        assert(h.shutdownOrder.size() == 2u);
        assert(h.shutdownOrder[0] == MUYU_CDSP_SM8635_PAS_ID);
        assert(h.shutdownOrder[1] == MUYU_CDSP_SM8635_DTB_PAS_ID);
    }

    /* 2. Failure at DTB auth_and_reset -> rolls back DTB only, mxc.lvl preserved on rail release */
    {
        MockPasHarness h{};
        h.failAtStage = 2;
        MuyuCdspPasOps ops = h.makeOps();
        MuyuCdspPasOutcome out{};
        assert(muyu_cdsp_run_pas_bringup(&board, &ops, &out) == -71);
        assert(h.lockDepth == 0);
        assert(out.dtb_rc == -71 && out.rolled_back == 1u);
        assert(out.own_dtb == 0u && out.own_cdsp == 0u);
        assert(h.shutdownOrder.size() == 1u && h.shutdownOrder[0] == MUYU_CDSP_SM8635_DTB_PAS_ID);
    }

    /* 3. Failure at CDSP auth_and_reset -> rolls back CDSP (18) then DTB (37) + preserves mxc.lvl */
    {
        MockPasHarness h{};
        h.failAtStage = 5;
        MuyuCdspPasOps ops = h.makeOps();
        MuyuCdspPasOutcome out{};
        assert(muyu_cdsp_run_pas_bringup(&board, &ops, &out) == -72);
        assert(h.lockDepth == 0);
        assert(out.dtb_rc == 0 && out.cdsp_rc == -72 && out.rolled_back == 1u);
        assert(out.own_dtb == 0u && out.own_cdsp == 0u);
        assert(h.shutdownOrder.size() == 2u);
        assert(h.shutdownOrder[0] == MUYU_CDSP_SM8635_PAS_ID);
        assert(h.shutdownOrder[1] == MUYU_CDSP_SM8635_DTB_PAS_ID);

        auto core = std::make_unique<MuyuCdspCore>();
        MockAppsRpmh rpmh{};
        MuyuCdspRailBatch rails{};
        muyu_cdsp_core_init(core.get(), &board);
        assert(muyu_cdsp_core_start(core.get(), 0ULL, 10u, 100u, 10u) == MUYU_CDSP_OK);
        MuyuCdspVpuSnapshot s1 = { 10ULL, 1u, 0u, {} };
        MuyuCdspVpuSnapshot s2 = { 20ULL, 1u, 0u, {} };
        assert(muyu_cdsp_core_poll_vpu(core.get(), &s1, &rails) == MUYU_CDSP_OK);
        assert(muyu_cdsp_core_poll_vpu(core.get(), &s2, &rails) == MUYU_CDSP_OK);
        rpmh.apply(rails);
        assert(muyu_cdsp_core_on_pas_result(core.get(), false, out.cdsp_rc, &rails) == -72);
        rpmh.apply(rails);
        assert(rpmh.cx_val == 4u && rpmh.nsp_val == 0u && rpmh.mxc_val == 5u);
        assert(rpmh.cx_zero_writes == 0u && rpmh.cx_release_touches == 0u);
        assert(rpmh.mxc_zero_writes == 0u && rpmh.mxc_release_touches == 0u);
    }

    printf("[OK] test_pas_bringup_and_failure_rollback\n");
}

struct MockUcHarness {
    MuyuCdspCore *core = nullptr;
    MockAppsRpmh *rpmh = nullptr;
    bool failNextAllocDma = false;
    uint32_t dmaAllocCount = 0;
    uint32_t dmaFreeCount  = 0;
    uint32_t invokeExecCount = 0;
    int32_t nextDspRet = 0;
    std::vector<uint8_t> ctrlBuf;

    static int sAllocDma(void *c, uint32_t, uint32_t, uint32_t, uint64_t, uint32_t, uint64_t, void **cookie) {
        auto *h = static_cast<MockUcHarness *>(c);
        if (h->failNextAllocDma) {
            h->failNextAllocDma = false;
            return MUYU_CDSP_ERR_NOMEM;
        }
        h->dmaAllocCount++;
        *cookie = reinterpret_cast<void *>(static_cast<uintptr_t>(0x1000u + h->dmaAllocCount));
        return MUYU_CDSP_OK;
    }
    static void sFreeDma(void *c, uint32_t, uint32_t, uint32_t, uint64_t, void *cookie) {
        auto *h = static_cast<MockUcHarness *>(c);
        assert(cookie != nullptr);
        h->dmaFreeCount++;
    }
    static int sInvoke(void *c, const MuyuCdspInvokeIn *in, MuyuCdspInvokeOut *out) {
        auto *h = static_cast<MockUcHarness *>(c);
        h->invokeExecCount++;
        MuyuCdspPackLayout layout{};
        MuyuCdspMsg msg{};
        uint64_t txCtx = 0;
        const void *inPtrs[MUYU_CDSP_MAX_INVOKE_ARGS] = {};
        void *outPtrs[MUYU_CDSP_MAX_INVOKE_ARGS] = {};
        const uint32_t inB = muyu_cdsp_sc_inbufs(in->sc);
        const uint32_t outB = muyu_cdsp_sc_outbufs(in->sc);
        for (uint32_t i = 0; i < inB + outB; ++i) {
            if (in->args[i].buf_id == 0u && in->args[i].length > 0u) {
                if (i < inB) inPtrs[i] = reinterpret_cast<const void *>(static_cast<uintptr_t>(in->args[i].ptr_or_offset));
                else outPtrs[i] = reinterpret_cast<void *>(static_cast<uintptr_t>(in->args[i].ptr_or_offset));
            }
        }
        int rc = muyu_cdsp_invoke_begin(h->core, in, inPtrs,
                                        h->ctrlBuf.data(), 0x10000000ULL,
                                        static_cast<uint32_t>(h->ctrlBuf.size()),
                                        &layout, &msg, &txCtx);
        if (rc != MUYU_CDSP_OK) return rc;
        /* Simulate DSP echoing inline arg0 into inline arg1 */
        if (inB >= 1u && outB >= 1u && !layout.is_mapped[0] && !layout.is_mapped[inB] &&
            layout.arg_len[0] == layout.arg_len[inB] && layout.arg_len[0] > 0u) {
            memcpy(h->ctrlBuf.data() + layout.arg_off[inB],
                   h->ctrlBuf.data() + layout.arg_off[0],
                   static_cast<size_t>(layout.arg_len[0]));
        }
        return muyu_cdsp_invoke_complete(h->core, txCtx, h->nextDspRet,
                                         h->ctrlBuf.data(), &layout, outPtrs, out);
    }
    static int sApplyRails(void *c, const MuyuCdspRailBatch *b) {
        auto *h = static_cast<MockUcHarness *>(c);
        if (h->rpmh) h->rpmh->apply(*b);
        return MUYU_CDSP_OK;
    }

    MuyuCdspUcBackend makeBackend() {
        return MuyuCdspUcBackend{
            this, sAllocDma, sFreeDma, sInvoke, sApplyRails,
            nullptr, nullptr, nullptr, nullptr, nullptr
        };
    }
};

void test_userclient_abi_dispatch_and_bounds()
{
    auto core = std::make_unique<MuyuCdspCore>();
    auto cs   = std::make_unique<MuyuCdspClientState>();
    MockAppsRpmh rpmh{};
    const MuyuCdspBoardConfig board = make_runtime_resolved_sm8635_board();
    muyu_cdsp_core_init(core.get(), &board);
    bring_up_to_ready(core.get(), &rpmh);
    muyu_cdsp_client_state_init(cs.get());

    MockUcHarness h{};
    h.core = core.get();
    h.rpmh = &rpmh;
    h.ctrlBuf.resize(65536u, 0u);
    MuyuCdspUcBackend be = h.makeBackend();

    /* Invalid selector & malformed output buffer sizes rejected */
    size_t sz = 0u;
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, 99u, nullptr, 0u, nullptr, &sz) == MUYU_CDSP_ERR_INVAL);
    uint8_t tiny[4];
    sz = sizeof(tiny);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodStatus, nullptr, 0u, tiny, &sz) == MUYU_CDSP_ERR_INVAL);

    /* Status (get_caps) & Stats (get_stats) */
    MuyuCdspStatus st{};
    sz = sizeof(st);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodStatus, nullptr, 0u, &st, &sz) == MUYU_CDSP_OK);
    assert(st.boot_state == MuyuCdspBootReady && st.cb_count == 11u);
    assert((st.flags & MUYU_CDSP_STATUS_FLAG_HMX_PRESENT) != 0u);
    assert((st.flags & MUYU_CDSP_STATUS_FLAG_DMA_COHERENT) != 0u);

    /* InitCreate strict bounds: bad ABI version, zero shell, oversized shell */
    MuyuCdspInitCreateIn badCreate{};
    MuyuCdspInitCreateOut cOut{};
    badCreate.abi_version = 99u;
    badCreate.shell_len = 4096u;
    badCreate.shell_user_va = 0x10000ULL;
    sz = sizeof(cOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodInitCreate, &badCreate, sizeof(badCreate), &cOut, &sz) == MUYU_CDSP_OK);
    assert(cOut.status == MUYU_CDSP_ERR_INVAL);

    badCreate.abi_version = MUYU_CDSP_ABI_VERSION;
    badCreate.shell_len = MUYU_CDSP_MAX_SHELL_BYTES + 1u;
    sz = sizeof(cOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodInitCreate, &badCreate, sizeof(badCreate), &cOut, &sz) == MUYU_CDSP_OK);
    assert(cOut.status == MUYU_CDSP_ERR_INVAL);

    /* Valid InitCreate opens a User PD session */
    badCreate.shell_len = 4096u;
    sz = sizeof(cOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodInitCreate, &badCreate, sizeof(badCreate), &cOut, &sz) == MUYU_CDSP_OK);
    assert(cOut.status == MUYU_CDSP_OK && cOut.ctx_id != 0u && cs->ctx_id == cOut.ctx_id);

    /* Double open on same client rejected with BUSY */
    MuyuCdspInitAttachIn attIn = { MUYU_CDSP_ABI_VERSION, MuyuCdspPdRoot, 0u, 0u };
    MuyuCdspInitAttachOut attOut{};
    sz = sizeof(attOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodInitAttach, &attIn, sizeof(attIn), &attOut, &sz) == MUYU_CDSP_OK);
    assert(attOut.status == MUYU_CDSP_ERR_BUSY);

    /* Mmap DMA allocation failure cleanly rolls back core buffer & IOVA */
    h.failNextAllocDma = true;
    MuyuCdspMmapIn mmIn = { cs->ctx_id, 0u, 8192u, 0ULL, 0u, 0u };
    MuyuCdspMmapOut mmOut{};
    sz = sizeof(mmOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodMmap, &mmIn, sizeof(mmIn), &mmOut, &sz) == MUYU_CDSP_OK);
    assert(mmOut.status == MUYU_CDSP_ERR_NOMEM);
    assert(core->active_buffers == 0u && cs->buf_count == 0u);

    /* Valid Mmap + DSP_ONLY token suppression */
    sz = sizeof(mmOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodMmap, &mmIn, sizeof(mmIn), &mmOut, &sz) == MUYU_CDSP_OK);
    assert(mmOut.status == MUYU_CDSP_OK && mmOut.buf_id != 0u && mmOut.cpu_token != 0u);
    assert(muyu_cdsp_client_find_token(cs.get(), mmOut.cpu_token) != nullptr);
    const uint32_t mappedBufId = mmOut.buf_id;

    MuyuCdspMmapIn dspOnlyIn = { cs->ctx_id, MUYU_CDSP_MEM_FLAG_DSP_ONLY, 4096u, 0ULL, 0u, 0u };
    MuyuCdspMmapOut dspOnlyOut{};
    sz = sizeof(dspOnlyOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodMmap, &dspOnlyIn, sizeof(dspOnlyIn), &dspOnlyOut, &sz) == MUYU_CDSP_OK);
    assert(dspOnlyOut.status == MUYU_CDSP_OK && dspOnlyOut.cpu_token == 0u);

    /* Invoke with inline echo + mapped buffer + out-of-bounds rejection */
    uint8_t inData[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
    uint8_t outData[16] = {};
    auto invIn = std::make_unique<MuyuCdspInvokeIn>();
    memset(invIn.get(), 0, sizeof(*invIn));
    invIn->ctx_id = cs->ctx_id;
    invIn->handle = MUYU_CDSP_HANDLE_UTILITIES;
    invIn->sc     = muyu_cdsp_scalars(0u, 1u, 1u, 1u, 0u, 0u);
    invIn->args[0].ptr_or_offset = reinterpret_cast<uintptr_t>(inData);
    invIn->args[0].length = sizeof(inData);
    invIn->args[1].ptr_or_offset = reinterpret_cast<uintptr_t>(outData);
    invIn->args[1].length = sizeof(outData);

    MuyuCdspInvokeOut invOut{};
    sz = sizeof(invOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodInvoke, invIn.get(), sizeof(*invIn), &invOut, &sz) == MUYU_CDSP_OK);
    assert(invOut.status == MUYU_CDSP_OK && invOut.dsp_ret == 0);
    assert(memcmp(inData, outData, sizeof(inData)) == 0);

    /* Out-of-bounds offset on mapped buffer rejected */
    memset(invIn.get(), 0, sizeof(*invIn));
    invIn->ctx_id = cs->ctx_id;
    invIn->sc     = muyu_cdsp_scalars(0u, 2u, 1u, 0u, 0u, 0u);
    invIn->args[0].buf_id = mappedBufId;
    invIn->args[0].ptr_or_offset = 4096u;
    invIn->args[0].length = 8192u; /* exceeds 8192 aligned_size */
    sz = sizeof(invOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodInvoke, invIn.get(), sizeof(*invIn), &invOut, &sz) == MUYU_CDSP_OK);
    assert(invOut.status == MUYU_CDSP_ERR_INVAL);

    /* PerfVote boosts and releases ONLY nsp.lvl, preserving mxc.lvl */
    MuyuCdspPerfVoteIn pv = { 1u, 0u };
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodPerfVote, &pv, sizeof(pv), nullptr, nullptr) == MUYU_CDSP_OK);
    assert(rpmh.nsp_val == 9u && rpmh.mxc_val == 5u && rpmh.mxc_release_touches == 0u);
    pv.enable = 0u;
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodPerfVote, &pv, sizeof(pv), nullptr, nullptr) == MUYU_CDSP_OK);
    assert(rpmh.nsp_val == 0u && rpmh.mxc_val == 5u && rpmh.mxc_release_touches == 0u);

    /* Explicit Munmap + explicit Close selector */
    MuyuCdspMunmapIn muIn = { cs->ctx_id, mappedBufId };
    MuyuCdspMunmapOut muOut{};
    sz = sizeof(muOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodMunmap, &muIn, sizeof(muIn), &muOut, &sz) == MUYU_CDSP_OK);
    assert(muOut.status == MUYU_CDSP_OK);

    MuyuCdspCloseIn clIn = { cs->ctx_id, 0u };
    MuyuCdspCloseOut clOut{};
    sz = sizeof(clOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodClose, &clIn, sizeof(clIn), &clOut, &sz) == MUYU_CDSP_OK);
    assert(clOut.status == MUYU_CDSP_OK);
    assert(cs->ctx_id == 0u && cs->buf_count == 0u);
    assert(h.dmaAllocCount == h.dmaFreeCount);
    assert(core->active_contexts == 0u && core->active_buffers == 0u);

    MuyuCdspStats stats{};
    sz = sizeof(stats);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodStats, nullptr, 0u, &stats, &sz) == MUYU_CDSP_OK);
    assert(stats.invoke_ok == 1u && stats.mmap_total == 3u && stats.munmap_total == 3u);

    printf("[OK] test_userclient_abi_dispatch_and_bounds\n");
}

void test_userclient_cross_client_isolation_and_exit_teardown()
{
    auto core = std::make_unique<MuyuCdspCore>();
    auto c1   = std::make_unique<MuyuCdspClientState>();
    auto c2   = std::make_unique<MuyuCdspClientState>();
    MockAppsRpmh rpmh{};
    const MuyuCdspBoardConfig board = make_runtime_resolved_sm8635_board();
    muyu_cdsp_core_init(core.get(), &board);
    bring_up_to_ready(core.get(), &rpmh);
    muyu_cdsp_client_state_init(c1.get());
    muyu_cdsp_client_state_init(c2.get());

    MockUcHarness h{};
    h.core = core.get();
    h.rpmh = &rpmh;
    h.ctrlBuf.resize(65536u, 0u);
    MuyuCdspUcBackend be = h.makeBackend();

    MuyuCdspInitAttachIn att = { MUYU_CDSP_ABI_VERSION, MuyuCdspPdUser, 0u, 0u };
    MuyuCdspInitAttachOut out1{}, out2{};
    size_t sz = sizeof(out1);
    assert(muyu_cdsp_uc_dispatch(core.get(), c1.get(), &be, MuyuCdspMethodInitAttach, &att, sizeof(att), &out1, &sz) == MUYU_CDSP_OK);
    sz = sizeof(out2);
    assert(muyu_cdsp_uc_dispatch(core.get(), c2.get(), &be, MuyuCdspMethodInitAttach, &att, sizeof(att), &out2, &sz) == MUYU_CDSP_OK);
    assert(out1.status == MUYU_CDSP_OK && out2.status == MUYU_CDSP_OK);
    assert(out1.ctx_id != out2.ctx_id && out1.cb_reg != out2.cb_reg);

    /* Client 1 maps two buffers */
    MuyuCdspMmapIn mm = { c1->ctx_id, 0u, 4096u, 0ULL, 0u, 0u };
    MuyuCdspMmapOut b1{}, b2{};
    sz = sizeof(b1);
    assert(muyu_cdsp_uc_dispatch(core.get(), c1.get(), &be, MuyuCdspMethodMmap, &mm, sizeof(mm), &b1, &sz) == MUYU_CDSP_OK);
    sz = sizeof(b2);
    assert(muyu_cdsp_uc_dispatch(core.get(), c1.get(), &be, MuyuCdspMethodMmap, &mm, sizeof(mm), &b2, &sz) == MUYU_CDSP_OK);
    assert(b1.status == MUYU_CDSP_OK && b2.status == MUYU_CDSP_OK);

    /* Client 2 MUST NOT unmap, invoke, or close Client 1's resources */
    MuyuCdspMunmapIn stealMu = { c1->ctx_id, b1.buf_id };
    MuyuCdspMunmapOut stealMuOut{};
    sz = sizeof(stealMuOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), c2.get(), &be, MuyuCdspMethodMunmap, &stealMu, sizeof(stealMu), &stealMuOut, &sz) == MUYU_CDSP_OK);
    assert(stealMuOut.status == MUYU_CDSP_ERR_PERM);

    auto stealInv = std::make_unique<MuyuCdspInvokeIn>();
    memset(stealInv.get(), 0, sizeof(*stealInv));
    stealInv->ctx_id = c2->ctx_id;
    stealInv->sc     = muyu_cdsp_scalars(0u, 1u, 1u, 0u, 0u, 0u);
    stealInv->args[0].buf_id = b1.buf_id; /* belongs to c1! */
    stealInv->args[0].length = 4096u;
    MuyuCdspInvokeOut stealInvOut{};
    sz = sizeof(stealInvOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), c2.get(), &be, MuyuCdspMethodInvoke, stealInv.get(), sizeof(*stealInv), &stealInvOut, &sz) == MUYU_CDSP_OK);
    assert(stealInvOut.status == MUYU_CDSP_ERR_PERM);

    MuyuCdspCloseIn stealClose = { c1->ctx_id, 0u };
    MuyuCdspCloseOut stealCloseOut{};
    sz = sizeof(stealCloseOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), c2.get(), &be, MuyuCdspMethodClose, &stealClose, sizeof(stealClose), &stealCloseOut, &sz) == MUYU_CDSP_OK);
    assert(stealCloseOut.status == MUYU_CDSP_ERR_PERM);

    /* Simulated abrupt process exit of Client 1 frees both DMA buffers & context cleanly */
    assert(muyu_cdsp_client_teardown(core.get(), c1.get(), &be) == MUYU_CDSP_OK);
    assert(c1->ctx_id == 0u && c1->buf_count == 0u);
    assert(h.dmaFreeCount == 2u);
    assert(core->active_buffers == 0u && core->active_contexts == 1u);

    assert(muyu_cdsp_client_teardown(core.get(), c2.get(), &be) == MUYU_CDSP_OK);
    assert(core->active_contexts == 0u);

    printf("[OK] test_userclient_cross_client_isolation_and_exit_teardown\n");
}

void test_qmp_load_state_and_smem_crash_contract()
{
    /* Verify exact AOP QMP load_state payloads for remoteproc-cdsp (qcom,signal-aop) */
    const char *qmpOn  = MUYU_CDSP_QMP_LOAD_STATE_ON;
    const char *qmpOff = MUYU_CDSP_QMP_LOAD_STATE_OFF;
    assert(strcmp(qmpOn, "{class: image, res: load_state, name: cdsp, val: on}") == 0);
    assert(strcmp(qmpOff, "{class: image, res: load_state, name: cdsp, val: off}") == 0);
    assert(strlen(qmpOn) < 0x64u);
    assert(strlen(qmpOff) < 0x64u);

    /* Verify SMEM crash diagnostic item IDs (primary 601 CDSP + legacy 421) */
    assert(MUYU_CDSP_SMEM_CRASH_ITEM == 601u);
    assert(MUYU_CDSP_SMEM_CRASH_ITEM_ALT == 421u);

    printf("[OK] test_qmp_load_state_and_smem_crash_contract\n");
}

void test_smmu_smr_collision_and_nsp_wake_sleep_helper()
{
    /* Exact SMR match (VALID=1, mask=0, id=0x0c01) */
    assert(muyu_cdsp_smmu_smr_covers(0x80000C01u, 0x0C01u));
    assert(!muyu_cdsp_smmu_smr_covers(0x80000C01u, 0x0C02u));
    /* Invalid SMR (VALID=0) must never cover any SID */
    assert(!muyu_cdsp_smmu_smr_covers(0x00000C01u, 0x0C01u));
    /* Masked SMR (mask=0x000f covers 0x0c00..0x0c0f, not 0x0c10) */
    assert(muyu_cdsp_smmu_smr_covers(0x800F0C00u, 0x0C01u));
    assert(muyu_cdsp_smmu_smr_covers(0x800F0C00u, 0x0C0Eu));
    assert(!muyu_cdsp_smmu_smr_covers(0x800F0C00u, 0x0C10u));

    /* NSP Wake/Sleep vote extractor: extracts ONLY nsp.lvl and refuses mxc.lvl aliasing */
    MuyuCdspBoardConfig cfg = make_synthetic_board();
    MuyuCdspRailBatch startup{}, release{};
    assert(muyu_cdsp_power_encode_startup(&cfg.rails, &startup));
    assert(muyu_cdsp_power_encode_release(&cfg.rails, &release));

    uint32_t nspVal = 999u;
    assert(muyu_cdsp_extract_nsp_vote(&startup, cfg.rails.nsp_addr, cfg.rails.mxc_addr, &nspVal));
    assert(nspVal == cfg.rails.nsp_boot_lvl);

    nspVal = 999u;
    assert(muyu_cdsp_extract_nsp_vote(&release, cfg.rails.nsp_addr, cfg.rails.mxc_addr, &nspVal));
    assert(nspVal == 0u);

    /* Never allow mxc_addr == nsp_addr */
    assert(!muyu_cdsp_extract_nsp_vote(&startup, cfg.rails.mxc_addr, cfg.rails.mxc_addr, &nspVal));

    printf("[OK] test_smmu_smr_collision_and_nsp_wake_sleep_helper\n");
}

void test_perf_vote_ctx_guard_and_teardown_release()
{
    auto core = std::make_unique<MuyuCdspCore>();
    auto c1   = std::make_unique<MuyuCdspClientState>();
    auto c2   = std::make_unique<MuyuCdspClientState>();
    auto c3   = std::make_unique<MuyuCdspClientState>();
    MockAppsRpmh rpmh{};
    const MuyuCdspBoardConfig board = make_runtime_resolved_sm8635_board();
    muyu_cdsp_core_init(core.get(), &board);
    bring_up_to_ready(core.get(), &rpmh);
    muyu_cdsp_client_state_init(c1.get());
    muyu_cdsp_client_state_init(c2.get());
    muyu_cdsp_client_state_init(c3.get());

    struct FailRailHarness {
        MockAppsRpmh *rpmh = nullptr;
        bool failNextRail = false;
        static int sApplyRails(void *c, const MuyuCdspRailBatch *b) {
            auto *h = static_cast<FailRailHarness *>(c);
            if (h->failNextRail) {
                h->failNextRail = false;
                return MUYU_CDSP_ERR_BUSY;
            }
            if (h->rpmh) h->rpmh->apply(*b);
            return MUYU_CDSP_OK;
        }
    };
    FailRailHarness fh{ &rpmh, false };
    MuyuCdspUcBackend be{};
    be.ctx         = &fh;
    be.apply_rails = FailRailHarness::sApplyRails;

    /* 1. PerfVote WITHOUT an open context MUST be rejected with MUYU_CDSP_ERR_PERM */
    MuyuCdspPerfVoteIn pvOn  = { 1u, 0u };
    MuyuCdspPerfVoteIn pvOff = { 0u, 0u };
    assert(muyu_cdsp_uc_dispatch(core.get(), c1.get(), &be, MuyuCdspMethodPerfVote,
                                 &pvOn, sizeof(pvOn), nullptr, nullptr) == MUYU_CDSP_ERR_PERM);
    assert(rpmh.nsp_val == 0u && c1->perf_voted == 0u && core->perf_vote_refs == 0u);

    /* Open contexts for c1, c2, c3 */
    MuyuCdspInitAttachIn att = { MUYU_CDSP_ABI_VERSION, MuyuCdspPdUser, 0u, 0u };
    MuyuCdspInitAttachOut aOut{};
    size_t sz = sizeof(aOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), c1.get(), &be, MuyuCdspMethodInitAttach, &att, sizeof(att), &aOut, &sz) == MUYU_CDSP_OK);
    assert(aOut.status == MUYU_CDSP_OK);
    sz = sizeof(aOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), c2.get(), &be, MuyuCdspMethodInitAttach, &att, sizeof(att), &aOut, &sz) == MUYU_CDSP_OK);
    assert(aOut.status == MUYU_CDSP_OK);
    sz = sizeof(aOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), c3.get(), &be, MuyuCdspMethodInitAttach, &att, sizeof(att), &aOut, &sz) == MUYU_CDSP_OK);
    assert(aOut.status == MUYU_CDSP_OK);

    /* 2. Failed apply_rails rolls back perf_voted state cleanly */
    fh.failNextRail = true;
    assert(muyu_cdsp_uc_dispatch(core.get(), c1.get(), &be, MuyuCdspMethodPerfVote,
                                 &pvOn, sizeof(pvOn), nullptr, nullptr) == MUYU_CDSP_ERR_BUSY);
    assert(c1->perf_voted == 0u && core->perf_voted == 0u && core->perf_vote_refs == 0u);

    /* 3. c1 and c2 both boost nsp.lvl; c3 (non-voter) cannot drop their boost */
    assert(muyu_cdsp_uc_dispatch(core.get(), c1.get(), &be, MuyuCdspMethodPerfVote,
                                 &pvOn, sizeof(pvOn), nullptr, nullptr) == MUYU_CDSP_OK);
    assert(c1->perf_voted == 1u && core->perf_vote_refs == 1u && rpmh.nsp_val == 9u);

    assert(muyu_cdsp_uc_dispatch(core.get(), c2.get(), &be, MuyuCdspMethodPerfVote,
                                 &pvOn, sizeof(pvOn), nullptr, nullptr) == MUYU_CDSP_OK);
    assert(c2->perf_voted == 1u && core->perf_vote_refs == 2u && rpmh.nsp_val == 9u);

    assert(muyu_cdsp_uc_dispatch(core.get(), c3.get(), &be, MuyuCdspMethodPerfVote,
                                 &pvOff, sizeof(pvOff), nullptr, nullptr) == MUYU_CDSP_OK);
    assert(core->perf_vote_refs == 2u && rpmh.nsp_val == 9u);

    /* 4. Abrupt exit (teardown) of c1 drops refcount 2->1 without killing c2's boost */
    assert(muyu_cdsp_client_teardown(core.get(), c1.get(), &be) == MUYU_CDSP_OK);
    assert(c1->ctx_id == 0u && c1->perf_voted == 0u);
    assert(core->perf_vote_refs == 1u && core->perf_voted == 1u && rpmh.nsp_val == 9u);

    /* 5. Abrupt exit (teardown) of c2 releases nsp.lvl=0 while preserving cx.lvl & mxc.lvl! */
    assert(muyu_cdsp_client_teardown(core.get(), c2.get(), &be) == MUYU_CDSP_OK);
    assert(c2->ctx_id == 0u && c2->perf_voted == 0u);
    assert(core->perf_vote_refs == 0u && core->perf_voted == 0u && rpmh.nsp_val == 0u);
    assert(rpmh.cx_val == 4u && rpmh.mxc_val == 5u);
    assert(rpmh.cx_release_touches == 0u && rpmh.mxc_release_touches == 0u);

    assert(muyu_cdsp_client_teardown(core.get(), c3.get(), &be) == MUYU_CDSP_OK);
    printf("[OK] test_perf_vote_ctx_guard_and_teardown_release\n");
}

void test_concurrent_invoke_ctrlva_serialization_and_teardown_wait()
{
    auto core = std::make_unique<MuyuCdspCore>();
    MockAppsRpmh rpmh{};
    const MuyuCdspBoardConfig board = make_runtime_resolved_sm8635_board();
    muyu_cdsp_core_init(core.get(), &board);
    bring_up_to_ready(core.get(), &rpmh);

    /* Mirrors MuyuCdsp's fLock + invokeBusy + shared ctrlVa + clientState closing/active_ops */
    struct SharedDriverSim {
        MuyuCdspCore *core = nullptr;
        MockAppsRpmh *rpmh = nullptr;
        std::mutex lock;
        std::condition_variable cvInvokeBusy;
        std::condition_variable cvClientDrain;
        std::condition_variable cvInvokeStarted;
        bool invokeBusy = false;
        MuyuCdspClientState *watchClient = nullptr;
        bool watchInvokeEntered = false;
        std::atomic<int> activeCtrlOwners{ 0 };
        std::atomic<int> maxCtrlOwners{ 0 };
        std::atomic<uint32_t> dmaAllocs{ 0 };
        std::atomic<uint32_t> dmaFrees{ 0 };
        std::vector<uint8_t> ctrlVa;

        static int sAllocDma(void *c, uint32_t, uint32_t, uint32_t, uint64_t, uint32_t, uint64_t, void **cookie) {
            auto *s = static_cast<SharedDriverSim *>(c);
            uint32_t id = ++s->dmaAllocs;
            *cookie = reinterpret_cast<void *>(static_cast<uintptr_t>(0x2000u + id));
            return MUYU_CDSP_OK;
        }
        static void sFreeDma(void *c, uint32_t, uint32_t, uint32_t, uint64_t, void *cookie) {
            auto *s = static_cast<SharedDriverSim *>(c);
            assert(cookie != nullptr);
            ++s->dmaFrees;
        }
        static int sApplyRails(void *c, const MuyuCdspRailBatch *b) {
            auto *s = static_cast<SharedDriverSim *>(c);
            if (s->rpmh) s->rpmh->apply(*b);
            return MUYU_CDSP_OK;
        }

        int runSerializedInvoke(MuyuCdspClientState *cs, uint32_t canary, uint32_t *outVal) {
            std::unique_lock<std::mutex> lk(lock);
            if (cs->closing) return MUYU_CDSP_ERR_BAD_STATE;
            cs->active_ops++;

            cvInvokeBusy.wait(lk, [&]() { return !invokeBusy || cs->closing != 0u; });
            if (cs->closing) {
                cs->active_ops--;
                if (cs->active_ops == 0u && !muyu_cdsp_client_has_in_flight(core, cs)) {
                    cvClientDrain.notify_all();
                }
                return MUYU_CDSP_ERR_BAD_STATE;
            }
            invokeBusy = true;
            const int owners = ++activeCtrlOwners;
            int prevMax = maxCtrlOwners.load();
            while (owners > prevMax && !maxCtrlOwners.compare_exchange_weak(prevMax, owners)) {}

            MuyuCdspInvokeIn in{};
            in.ctx_id = cs->ctx_id;
            in.handle = MUYU_CDSP_HANDLE_UTILITIES;
            in.sc     = muyu_cdsp_scalars(0u, 1u, 1u, 1u, 0u, 0u);
            in.args[0] = { reinterpret_cast<uintptr_t>(&canary), sizeof(canary), 0u, 0u };
            in.args[1] = { reinterpret_cast<uintptr_t>(outVal), sizeof(*outVal), 0u, 0u };

            const void *inPtrs[MUYU_CDSP_MAX_INVOKE_ARGS] = {};
            void *outPtrs[MUYU_CDSP_MAX_INVOKE_ARGS] = {};
            inPtrs[0]  = &canary;
            outPtrs[1] = outVal;

            MuyuCdspPackLayout layout{};
            MuyuCdspMsg msg{};
            uint64_t txCtx = 0;
            int rc = muyu_cdsp_invoke_begin(core, &in, inPtrs,
                                            ctrlVa.data(), 0x10000000ULL,
                                            static_cast<uint32_t>(ctrlVa.size()),
                                            &layout, &msg, &txCtx);
            assert(rc == MUYU_CDSP_OK);
            if (cs == watchClient) {
                watchInvokeEntered = true;
                cvInvokeStarted.notify_all();
            }

            /* Unlock fLock across simulated DSP wait (just like waitInvokeReply!) */
            lk.unlock();
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            /* Simulate DSP reading ctrlVa input and writing transformed output into ctrlVa */
            uint32_t inFromCtrl = 0;
            memcpy(&inFromCtrl, ctrlVa.data() + layout.arg_off[0], sizeof(inFromCtrl));
            assert(inFromCtrl == canary); /* Must NEVER be overwritten by concurrent invoke! */
            const uint32_t resp = inFromCtrl ^ 0xA5A55A5Au;
            memcpy(ctrlVa.data() + layout.arg_off[1], &resp, sizeof(resp));
            lk.lock();

            MuyuCdspInvokeOut invOut{};
            rc = muyu_cdsp_invoke_complete(core, txCtx, 0, ctrlVa.data(), &layout, outPtrs, &invOut);
            assert(rc == MUYU_CDSP_OK && invOut.dsp_ret == 0);

            --activeCtrlOwners;
            invokeBusy = false;
            cvInvokeBusy.notify_all();

            cs->active_ops--;
            if (cs->closing && cs->active_ops == 0u && !muyu_cdsp_client_has_in_flight(core, cs)) {
                cvClientDrain.notify_all();
            }
            return rc;
        }

        void runTeardownWait(MuyuCdspClientState *cs) {
            MuyuCdspUcBackend be{};
            be.ctx         = this;
            be.free_dma    = sFreeDma;
            be.apply_rails = sApplyRails;

            std::unique_lock<std::mutex> lk(lock);
            cs->closing = 1u;
            cvInvokeBusy.notify_all();
            cvClientDrain.wait(lk, [&]() {
                return cs->active_ops == 0u && !muyu_cdsp_client_has_in_flight(core, cs);
            });
            const int trc = muyu_cdsp_client_teardown(core, cs, &be);
            assert(trc == MUYU_CDSP_OK);
        }
    };

    SharedDriverSim sim{};
    sim.core = core.get();
    sim.rpmh = &rpmh;
    sim.ctrlVa.resize(65536u, 0u);
    MuyuCdspUcBackend be{
        &sim, SharedDriverSim::sAllocDma, SharedDriverSim::sFreeDma, nullptr,
        SharedDriverSim::sApplyRails, nullptr, nullptr, nullptr, nullptr, nullptr
    };

    auto c1 = std::make_unique<MuyuCdspClientState>();
    auto c2 = std::make_unique<MuyuCdspClientState>();
    muyu_cdsp_client_state_init(c1.get());
    muyu_cdsp_client_state_init(c2.get());

    MuyuCdspInitAttachIn att = { MUYU_CDSP_ABI_VERSION, MuyuCdspPdUser, 0u, 0u };
    MuyuCdspInitAttachOut aOut{};
    size_t sz = sizeof(aOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), c1.get(), &be, MuyuCdspMethodInitAttach, &att, sizeof(att), &aOut, &sz) == MUYU_CDSP_OK);
    sz = sizeof(aOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), c2.get(), &be, MuyuCdspMethodInitAttach, &att, sizeof(att), &aOut, &sz) == MUYU_CDSP_OK);

    /* Map a DMA buffer and vote perf on c1 to verify full teardown cleanup */
    MuyuCdspMmapIn mm = { c1->ctx_id, 0u, 8192u, 0ULL, 0u, 0u };
    MuyuCdspMmapOut mmOut{};
    sz = sizeof(mmOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), c1.get(), &be, MuyuCdspMethodMmap, &mm, sizeof(mm), &mmOut, &sz) == MUYU_CDSP_OK);
    assert(mmOut.status == MUYU_CDSP_OK);
    MuyuCdspPerfVoteIn pv = { 1u, 0u };
    assert(muyu_cdsp_uc_dispatch(core.get(), c1.get(), &be, MuyuCdspMethodPerfVote, &pv, sizeof(pv), nullptr, nullptr) == MUYU_CDSP_OK);
    assert(rpmh.nsp_val == 9u);

    /* Launch 2 concurrent invokes sharing ctrlVa + concurrent teardown of c1 */
    sim.watchClient = c1.get();
    uint32_t out1 = 0, out2 = 0;
    std::thread t1([&]() {
        assert(sim.runSerializedInvoke(c1.get(), 0x11223344u, &out1) == MUYU_CDSP_OK);
    });
    std::thread t2([&]() {
        assert(sim.runSerializedInvoke(c2.get(), 0x88776655u, &out2) == MUYU_CDSP_OK);
    });
    /* Deterministically wait until c1 has entered mid-invoke before starting teardown:
     * teardown MUST wait until c1's in-flight invoke completes, then free c1! */
    {
        std::unique_lock<std::mutex> lk(sim.lock);
        sim.cvInvokeStarted.wait(lk, [&]() { return sim.watchInvokeEntered; });
    }
    std::thread tClose([&]() {
        sim.runTeardownWait(c1.get());
        c1.reset(); /* Immediate free after teardown: ASan catches any UAF! */
    });

    t1.join();
    t2.join();
    tClose.join();

    assert(sim.maxCtrlOwners.load() == 1);
    assert(out1 == (0x11223344u ^ 0xA5A55A5Au));
    assert(out2 == (0x88776655u ^ 0xA5A55A5Au));
    assert(sim.dmaAllocs.load() == 1u && sim.dmaFrees.load() == 1u);
    assert(core->active_buffers == 0u && core->active_contexts == 1u);
    assert(core->perf_vote_refs == 0u && core->perf_voted == 0u && rpmh.nsp_val == 0u);
    assert(rpmh.mxc_release_touches == 0u && rpmh.cx_release_touches == 0u);

    sim.runTeardownWait(c2.get());
    c2.reset();
    assert(core->active_contexts == 0u);

    printf("[OK] test_concurrent_invoke_ctrlva_serialization_and_teardown_wait\n");
}

void test_ctrl_desc_rollback_and_sleep_client_invalidation()
{
    /* 1. ctrlDesc alloc / prepare / map_va rollback leaves buf cleanly null for retries */
    struct MockCtrlAlloc {
        int failMode = 0; /* 1=alloc, 2=prepare, 3=map_va, 0=ok */
        int allocs = 0;
        int prepares = 0;
        int completes = 0;
        int releases = 0;
        uint8_t dummy[16] = {};

        static void *sAlloc(void *c, uint32_t) {
            auto *m = static_cast<MockCtrlAlloc *>(c);
            if (m->failMode == 1) return nullptr;
            m->allocs++;
            return reinterpret_cast<void *>(static_cast<uintptr_t>(0x3000u + m->allocs));
        }
        static int sPrepare(void *c, void *d) {
            auto *m = static_cast<MockCtrlAlloc *>(c);
            assert(d != nullptr);
            m->prepares++;
            return (m->failMode == 2) ? -1 : 0;
        }
        static uint8_t *sMapVa(void *c, void *d) {
            auto *m = static_cast<MockCtrlAlloc *>(c);
            assert(d != nullptr);
            return (m->failMode == 3) ? nullptr : m->dummy;
        }
        static void sComplete(void *c, void *d) {
            auto *m = static_cast<MockCtrlAlloc *>(c);
            assert(d != nullptr);
            m->completes++;
        }
        static void sRelease(void *c, void *d) {
            auto *m = static_cast<MockCtrlAlloc *>(c);
            assert(d != nullptr);
            m->releases++;
        }
    };

    MockCtrlAlloc m{};
    MuyuCdspCtrlBuf cb{};
    MuyuCdspCtrlBufOps ops{
        &m, MockCtrlAlloc::sAlloc, MockCtrlAlloc::sPrepare, MockCtrlAlloc::sMapVa,
        MockCtrlAlloc::sComplete, MockCtrlAlloc::sRelease
    };

    m.failMode = 1;
    assert(!muyu_cdsp_ctrl_buf_ensure(&cb, 131072u, 0x10000000u, &ops));
    assert(cb.desc == nullptr && cb.va == nullptr && cb.prepared == 0u && m.releases == 0);

    m.failMode = 2; /* prepare() fails -> MUST release & null ctrlDesc! */
    assert(!muyu_cdsp_ctrl_buf_ensure(&cb, 131072u, 0x10000000u, &ops));
    assert(cb.desc == nullptr && cb.va == nullptr && cb.prepared == 0u);
    assert(m.allocs == 1 && m.completes == 0 && m.releases == 1);

    m.failMode = 3; /* map_va() fails -> MUST complete, release & null ctrlDesc! */
    assert(!muyu_cdsp_ctrl_buf_ensure(&cb, 131072u, 0x10000000u, &ops));
    assert(cb.desc == nullptr && cb.va == nullptr && cb.prepared == 0u);
    assert(m.allocs == 2 && m.completes == 1 && m.releases == 2);

    m.failMode = 0; /* Retry after previous failures MUST now succeed cleanly! */
    assert(muyu_cdsp_ctrl_buf_ensure(&cb, 131072u, 0x10000000u, &ops));
    assert(cb.desc != nullptr && cb.va == m.dummy && cb.prepared == 1u && cb.iova32 == 0x10000000u);
    assert(m.allocs == 3 && m.releases == 2);

    muyu_cdsp_ctrl_buf_release(&cb, &ops);
    assert(cb.desc == nullptr && cb.va == nullptr && cb.prepared == 0u);
    assert(m.completes == 2 && m.releases == 3);

    /* 2. Sleep teardown invalidates active client backing cookies without stale post-resume SMMU unmap */
    auto core = std::make_unique<MuyuCdspCore>();
    auto c1   = std::make_unique<MuyuCdspClientState>();
    auto c2   = std::make_unique<MuyuCdspClientState>();
    MockAppsRpmh rpmh{};
    const MuyuCdspBoardConfig board = make_runtime_resolved_sm8635_board();
    muyu_cdsp_core_init(core.get(), &board);
    bring_up_to_ready(core.get(), &rpmh);
    muyu_cdsp_client_state_init(c1.get());
    muyu_cdsp_client_state_init(c2.get());

    MockUcHarness h{};
    h.core = core.get();
    h.rpmh = &rpmh;
    h.ctrlBuf.resize(65536u, 0u);
    MuyuCdspUcBackend be = h.makeBackend();

    MuyuCdspInitAttachIn att = { MUYU_CDSP_ABI_VERSION, MuyuCdspPdUser, 0u, 0u };
    MuyuCdspInitAttachOut aOut{};
    size_t sz = sizeof(aOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), c1.get(), &be, MuyuCdspMethodInitAttach, &att, sizeof(att), &aOut, &sz) == MUYU_CDSP_OK);
    assert(aOut.status == MUYU_CDSP_OK);

    MuyuCdspMmapIn mm = { c1->ctx_id, 0u, 4096u, 0ULL, 0u, 0u };
    MuyuCdspMmapOut b1{}, b2{};
    sz = sizeof(b1);
    assert(muyu_cdsp_uc_dispatch(core.get(), c1.get(), &be, MuyuCdspMethodMmap, &mm, sizeof(mm), &b1, &sz) == MUYU_CDSP_OK);
    sz = sizeof(b2);
    assert(muyu_cdsp_uc_dispatch(core.get(), c1.get(), &be, MuyuCdspMethodMmap, &mm, sizeof(mm), &b2, &sz) == MUYU_CDSP_OK);
    MuyuCdspPerfVoteIn pv = { 1u, 0u };
    assert(muyu_cdsp_uc_dispatch(core.get(), c1.get(), &be, MuyuCdspMethodPerfVote, &pv, sizeof(pv), nullptr, nullptr) == MUYU_CDSP_OK);
    assert(h.dmaAllocCount == 2u && h.dmaFreeCount == 0u && rpmh.nsp_val == 9u);

    /* Simulate teardownHardware(true): core_stop + invalidate client without SMMU unmap */
    MuyuCdspRailBatch sleepRel{};
    assert(muyu_cdsp_core_stop(core.get(), &sleepRel) == MUYU_CDSP_OK);
    rpmh.apply(sleepRel);
    uint32_t backingOnlyFrees = 0u;
    auto freeBackingOnly = [](void *ctx, void *cookie) {
        assert(cookie != nullptr);
        (*static_cast<uint32_t *>(ctx))++;
    };
    muyu_cdsp_client_invalidate_hw(c1.get(), freeBackingOnly, &backingOnlyFrees);
    assert(backingOnlyFrees == 2u);
    assert(h.dmaFreeCount == 0u); /* SMMU unmap callback NOT invoked! */
    assert(c1->ctx_id == 0u && c1->buf_count == 0u && c1->perf_voted == 0u && c1->hw_invalidated == 1u);

    /* Simulate resume + fresh client c2 */
    bring_up_to_ready(core.get(), &rpmh);
    sz = sizeof(aOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), c2.get(), &be, MuyuCdspMethodInitAttach, &att, sizeof(att), &aOut, &sz) == MUYU_CDSP_OK);
    assert(aOut.status == MUYU_CDSP_OK);

    /* Stale pre-sleep c1 MUST be rejected on all mutating selectors */
    sz = sizeof(aOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), c1.get(), &be, MuyuCdspMethodInitAttach, &att, sizeof(att), &aOut, &sz) == MUYU_CDSP_OK);
    assert(aOut.status == MUYU_CDSP_ERR_BAD_STATE);
    assert(muyu_cdsp_uc_dispatch(core.get(), c1.get(), &be, MuyuCdspMethodPerfVote, &pv, sizeof(pv), nullptr, nullptr) == MUYU_CDSP_ERR_BAD_STATE);

    /* Closing stale c1 MUST NOT call free_dma / unmapPagesOnCb on post-resume SMMU! */
    assert(muyu_cdsp_client_teardown(core.get(), c1.get(), &be) == MUYU_CDSP_OK);
    assert(h.dmaFreeCount == 0u);
    assert(core->active_contexts == 1u);

    assert(muyu_cdsp_client_teardown(core.get(), c2.get(), &be) == MUYU_CDSP_OK);
    assert(core->active_contexts == 0u);

    printf("[OK] test_ctrl_desc_rollback_and_sleep_client_invalidation\n");
}

static uint32_t test_rd32_le(const uint8_t *p)
{
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static uint64_t test_rd64_le(const uint8_t *p)
{
    return (uint64_t)test_rd32_le(p) | ((uint64_t)test_rd32_le(p + 4u) << 32);
}

void test_smq_v2_pd_ctx_and_mapped_offset_packing()
{
    /* 1. SMMU CBn_FSR cold-reset clear helpers */
    assert(muyu_cdsp_smmu_fsr_clear_mask() == 0xc00001feu);
    assert(!muyu_cdsp_smmu_fsr_has_fault(0x400u));
    assert(!muyu_cdsp_smmu_fsr_has_fault(0x600u));
    assert(muyu_cdsp_smmu_fsr_has_fault(0x402u));
    assert((0x40000402u & muyu_cdsp_smmu_fsr_clear_mask()) == 0x40000002u);
    assert(!muyu_cdsp_smmu_fsr_has_fault(0u));

    /* 2. Wire msg.ctx encodes PD in bits [1:0] and non-zero sequence in bits [63:4] */
    assert(muyu_cdsp_encode_tx_ctx(1ULL, MuyuCdspPdRoot) == 0x10ULL);
    assert(muyu_cdsp_encode_tx_ctx(1ULL, MuyuCdspPdUser) == 0x11ULL);
    assert(muyu_cdsp_encode_tx_ctx(1ULL, MuyuCdspPdSensors) == 0x12ULL);
    assert(muyu_cdsp_encode_tx_ctx(0ULL, MuyuCdspPdRoot) == 0x10ULL);
    assert(muyu_cdsp_tx_ctx_pd(0x20ULL) == MuyuCdspPdRoot);
    assert(muyu_cdsp_tx_ctx_pd(0x21ULL) == MuyuCdspPdUser);

    /* 3. Verify live RootPD vs UserPD invoke_begin PD bits, kernel client_id=0, and mapped page offset */
    const MuyuCdspBoardConfig board = make_runtime_resolved_sm8635_board();
    auto core = std::make_unique<MuyuCdspCore>();
    MockAppsRpmh rpmh{};
    muyu_cdsp_core_init(core.get(), &board);
    bring_up_to_ready(core.get(), &rpmh);

    uint32_t rootCtx = 0u, rootCb = 0u, userCtx = 0u, userCb = 0u;
    int32_t rootClid = 0, userClid = 0;
    assert(muyu_cdsp_ctx_open(core.get(), MuyuCdspPdRoot, 0u, &rootCtx, &rootClid, &rootCb) == MUYU_CDSP_OK);
    assert(muyu_cdsp_ctx_open(core.get(), MuyuCdspPdUser, MUYU_CDSP_ATTR_UNSIGNED_MODULE,
                              &userCtx, &userClid, &userCb) == MUYU_CDSP_OK);
    assert(rootCb == 1u && userCb == 2u);

    /* RootPD HANDLE_UTILITIES (2) method 0 SC(0,1,1): must send client_id=0 and pd=0 in msg.ctx */
    std::vector<uint8_t> ctrl(65536u, 0u);
    uint32_t qCount = 8u;
    uint32_t qOut[8] = {};
    auto inv = std::make_unique<MuyuCdspInvokeIn>();
    memset(inv.get(), 0, sizeof(*inv));
    inv->ctx_id = rootCtx;
    inv->handle = MUYU_CDSP_HANDLE_UTILITIES;
    inv->sc     = muyu_cdsp_scalars(0u, 0u, 1u, 1u, 0u, 0u);
    inv->args[0] = { 0ULL, sizeof(qCount), 0u, 0u };
    inv->args[1] = { 0ULL, sizeof(qOut), 0u, 0u };

    const void *inPtrs[MUYU_CDSP_MAX_INVOKE_ARGS] = {};
    void *outPtrs[MUYU_CDSP_MAX_INVOKE_ARGS] = {};
    inPtrs[0]  = &qCount;
    outPtrs[1] = qOut;

    MuyuCdspPackLayout layout{};
    MuyuCdspMsg msg{};
    uint64_t txCtx = 0ULL;
    const uint64_t rootCtrlIova = muyu_cdsp_smmu_compose_dsp_iova(rootCb, 0x10000000u);
    assert(muyu_cdsp_invoke_begin(core.get(), inv.get(), inPtrs,
                                  ctrl.data(), rootCtrlIova, static_cast<uint32_t>(ctrl.size()),
                                  &layout, &msg, &txCtx) == MUYU_CDSP_OK);
    assert(msg.client_id == 0);
    assert(msg.tid == rootClid);
    assert(msg.ctx == txCtx);
    assert((txCtx & 0x3ULL) == MuyuCdspPdRoot);
    assert((txCtx >> 4) >= 1ULL);

    /* Simulate DSP filling attributes[1..8] into ctrl out buffer */
    const uint32_t fakeWireAttrs[8] = {
        1u,        /* out[0] = UnsignedPdSupport */
        4u,        /* out[1] = HvxSupport64B */
        2u,        /* out[2] = HvxSupport128B */
        0x400000u, /* out[3] = VtcmPage (4 MiB) */
        1u,        /* out[4] = VtcmCount */
        0x73u,     /* out[5] = ArchVer */
        1u,        /* out[6] = HmxSupportDepth */
        1u,        /* out[7] = HmxSupportSpatial */
    };
    memcpy(ctrl.data() + layout.arg_off[1], fakeWireAttrs, sizeof(fakeWireAttrs));
    MuyuCdspInvokeOut invOut{};
    assert(muyu_cdsp_invoke_complete(core.get(), txCtx, 0, ctrl.data(), &layout, outPtrs, &invOut)
           == MUYU_CDSP_OK);
    assert(invOut.dsp_ret == 0);
    assert(qOut[0] == 1u && qOut[3] == 0x400000u && qOut[5] == 0x73u);
    /* Verify invoke_complete automatically cached live DSP capabilities in core & status! */
    assert(core->dsp_caps_probed == 1u);
    assert(core->board.hexagon.vtcm_size_bytes == 0x400000ULL);
    assert(core->board.hexagon.dsp_arch_rev == 0x73u);
    MuyuCdspStatus st{};
    muyu_cdsp_core_get_status(core.get(), &st);
    assert(st.vtcm_size_bytes == 0x400000ULL);
    assert((st.flags & MUYU_CDSP_STATUS_FLAG_UNSIGNED_PD) != 0u);

    /* UserPD mapped buffer with non-zero page offset: pages[0].addr MUST include offset & exact size! */
    MuyuCdspMmapIn mmIn = { userCtx, MUYU_CDSP_MEM_FLAG_CONTIG, 0x200000ULL, 0ULL, 0x200000u, 0u };
    MuyuCdspMmapOut mmOut{};
    assert(muyu_cdsp_buf_mmap(core.get(), &mmIn, &mmOut) == MUYU_CDSP_OK);

    memset(inv.get(), 0, sizeof(*inv));
    inv->ctx_id = userCtx;
    inv->handle = 0x5678u;
    inv->sc     = muyu_cdsp_scalars(0u, 3u, 1u, 0u, 0u, 0u);
    inv->args[0] = { 8192ULL, 8192ULL, mmOut.buf_id, 0u };

    const uint64_t userCtrlIova = muyu_cdsp_smmu_compose_dsp_iova(userCb, 0x10000000u);
    assert(muyu_cdsp_invoke_begin(core.get(), inv.get(), nullptr,
                                  ctrl.data(), userCtrlIova, static_cast<uint32_t>(ctrl.size()),
                                  &layout, &msg, &txCtx) == MUYU_CDSP_OK);
    assert(msg.client_id == userClid);
    assert((txCtx & 0x3ULL) == MuyuCdspPdUser);
    const uint64_t rpra0Pv   = test_rd64_le(ctrl.data() + 0u);
    const uint64_t pages0Adr = test_rd64_le(ctrl.data() + 16u + 8u);
    const uint64_t pages0Sz  = test_rd64_le(ctrl.data() + 16u + 8u + 8u);
    assert(rpra0Pv == mmOut.dsp_iova + 8192ULL);
    assert(pages0Adr == mmOut.dsp_iova + 8192ULL);
    assert(pages0Sz == 8192ULL);
    assert(muyu_cdsp_invoke_complete(core.get(), txCtx, 0, ctrl.data(), &layout, nullptr, &invOut)
           == MUYU_CDSP_OK);

    const int32_t foregroundTid = msg.tid;
    inv->handle = MUYU_CDSP_HANDLE_LISTENER;
    assert(muyu_cdsp_invoke_begin(core.get(), inv.get(), nullptr,
                                  ctrl.data(), userCtrlIova, static_cast<uint32_t>(ctrl.size()),
                                  &layout, &msg, &txCtx) == MUYU_CDSP_OK);
    assert(msg.client_id == userClid && msg.tid != foregroundTid);
    assert(muyu_cdsp_invoke_complete(core.get(), txCtx, 0, ctrl.data(), &layout, nullptr, &invOut)
           == MUYU_CDSP_OK);

    const uint64_t rawBefore=core->stats.invoke_err;
    const uint32_t next=muyu_cdsp_scalars(0,4,2,2,0,0);
    const int32_t ended=static_cast<int32_t>(0x8000040du);
    const auto publish=[&](uint32_t handle, uint32_t sc, int32_t response, bool sent) {
        inv->handle=handle;
        inv->sc=sc;
        assert(muyu_cdsp_invoke_begin(core.get(), inv.get(), nullptr, ctrl.data(), userCtrlIova,
                                     static_cast<uint32_t>(ctrl.size()), &layout, &msg, &txCtx)==MUYU_CDSP_OK);
        assert(muyu_cdsp_invoke_complete(core.get(), txCtx, response, sent ? ctrl.data() : nullptr,
                                         sent ? &layout : nullptr, nullptr, &invOut)==MUYU_CDSP_OK);
        assert(invOut.dsp_ret==response && !core->active_invokes);
    };
    publish(MUYU_CDSP_HANDLE_LISTENER,next,ended,true);
    assert(core->listener_end_returns==1 && core->unsent_busy_returns==0);
    publish(MUYU_CDSP_HANDLE_LISTENER,muyu_cdsp_scalars(0,3,1,0,0,0),ended,true);
    publish(0x5678,next,ended,true);
    publish(MUYU_CDSP_HANDLE_LISTENER,next,MUYU_CDSP_ERR_BUSY,true);
    assert(core->listener_end_returns==1 && core->unsent_busy_returns==0);
    publish(MUYU_CDSP_HANDLE_LISTENER,next,MUYU_CDSP_ERR_BUSY,false);
    assert(core->listener_end_returns==1 && core->unsent_busy_returns==1);
    assert(core->stats.invoke_err==rawBefore+5);

    printf("[OK] test_smq_v2_pd_ctx_and_mapped_offset_packing\n");
}

void test_fastrpc_control_packets_and_dsp_caps_query()
{
    std::vector<uint8_t> ctrl(65536u, 0u);
    const uint64_t ctrlIova = muyu_cdsp_smmu_compose_dsp_iova(2u, 0x10000000u);
    MuyuCdspPackLayout layout{};
    MuyuCdspMsg msg{};

    /* 1. INIT_ATTACH (handle=1, SC(0,1,0), client_id=0, pd=0) */
    uint64_t tx = muyu_cdsp_encode_tx_ctx(1ULL, MuyuCdspPdRoot);
    assert(muyu_cdsp_pack_init_attach(ctrl.data(), ctrlIova, static_cast<uint32_t>(ctrl.size()),
                                      tx, 7, &layout, &msg) == MUYU_CDSP_OK);
    assert(msg.client_id == 0 && msg.tid == 7 && msg.ctx == 0x10ULL);
    assert(msg.handle == MUYU_CDSP_HANDLE_INIT);
    assert(msg.sc == muyu_cdsp_scalars(0u, MUYU_CDSP_RMID_INIT_ATTACH, 1u, 0u, 0u, 0u));
    assert(test_rd32_le(ctrl.data() + layout.arg_off[0]) == 7u);

    /* 2. INIT_CREATE_ATTR (handle=1, SC(7,4,0), client_id=0, pd=1, 24B inbuf + comm + shell + pages) */
    tx = muyu_cdsp_encode_tx_ctx(2ULL, MuyuCdspPdUser);
    const uint64_t shellIova = muyu_cdsp_smmu_compose_dsp_iova(2u, 0x10100000u);
    const uint64_t initIova  = muyu_cdsp_smmu_compose_dsp_iova(2u, 0x10400000u);
    assert(muyu_cdsp_pack_init_create(ctrl.data(), ctrlIova, static_cast<uint32_t>(ctrl.size()),
                                      tx, 9, "muyu-npu-probe",
                                      shellIova, 131072u,
                                      initIova, MUYU_CDSP_DEFAULT_INIT_MEM_BYTES,
                                      MUYU_CDSP_ATTR_UNSIGNED_MODULE, 0u,
                                      &layout, &msg) == MUYU_CDSP_OK);
    assert(msg.client_id == 0 && msg.tid == 9 && msg.ctx == 0x21ULL);
    assert(msg.handle == MUYU_CDSP_HANDLE_INIT);
    assert(msg.sc == muyu_cdsp_scalars(0u, MUYU_CDSP_RMID_INIT_CREATE_ATTR, 4u, 0u, 0u, 0u));
    assert(layout.in_bufs == 4u && layout.out_bufs == 0u);
    assert(test_rd32_le(ctrl.data() + layout.arg_off[0] + 0u) == 9u);
    assert(test_rd32_le(ctrl.data() + layout.arg_off[0] + 4u) == 15u); /* strlen("muyu-npu-probe")+1 */
    assert(test_rd32_le(ctrl.data() + layout.arg_off[0] + 8u) == 131072u);
    assert(test_rd32_le(ctrl.data() + layout.arg_off[0] + 12u) == 1u);
    assert(test_rd32_le(ctrl.data() + layout.arg_off[0] + 16u) == MUYU_CDSP_ATTR_UNSIGNED_MODULE);
    assert(test_rd32_le(ctrl.data() + layout.arg_off[0] + 20u) == 0u);
    assert(strcmp(reinterpret_cast<const char *>(ctrl.data() + layout.arg_off[1]), "muyu-npu-probe") == 0);
    assert(layout.is_mapped[2] == 1u);
    assert(test_rd64_le(ctrl.data() + 2u * 16u) == shellIova);
    assert(test_rd64_le(ctrl.data() + layout.arg_off[3] + 0u) == initIova);
    assert(test_rd64_le(ctrl.data() + layout.arg_off[3] + 8u) == MUYU_CDSP_DEFAULT_INIT_MEM_BYTES);

    /* 2b. INIT_CREATE (attrs == 0 -> SC(6,4,0)) */
    assert(muyu_cdsp_pack_init_create(ctrl.data(), ctrlIova, static_cast<uint32_t>(ctrl.size()),
                                      tx, 9, nullptr,
                                      shellIova, 65536u, initIova, 0x200000ULL,
                                      0u, 0u, &layout, &msg) == MUYU_CDSP_OK);
    assert(msg.sc == muyu_cdsp_scalars(0u, MUYU_CDSP_RMID_INIT_CREATE, 4u, 0u, 0u, 0u));

    /* 3. INIT_MEM_MAP (handle=1, SC(10,3,1)) & INIT_MEM_UNMAP (handle=1, SC(11,1,0)) */
    const uint64_t bufIova = muyu_cdsp_smmu_compose_dsp_iova(2u, 0x10800000u);
    assert(muyu_cdsp_pack_mem_map(ctrl.data(), ctrlIova, static_cast<uint32_t>(ctrl.size()),
                                  tx, 9, 42, MUYU_CDSP_FASTRPC_MAP_FD, bufIova, 65536ULL,
                                  &layout, &msg) == MUYU_CDSP_OK);
    assert(msg.client_id == 0 && msg.handle == MUYU_CDSP_HANDLE_INIT);
    assert(msg.sc == muyu_cdsp_scalars(0u, MUYU_CDSP_RMID_INIT_MEM_MAP, 3u, 1u, 0u, 0u));
    assert(test_rd32_le(ctrl.data() + layout.arg_off[0] + 0u) == 9u);
    assert(test_rd32_le(ctrl.data() + layout.arg_off[0] + 4u) == 42u);
    assert(test_rd32_le(ctrl.data() + layout.arg_off[0] + 12u) == MUYU_CDSP_FASTRPC_MAP_FD);
    assert(test_rd32_le(ctrl.data() + layout.arg_off[0] + 24u) == 16u);
    assert(test_rd64_le(ctrl.data() + layout.arg_off[1] + 0u) == bufIova);
    assert(test_rd64_le(ctrl.data() + layout.arg_off[1] + 8u) == 65536ULL);
    const uint64_t fakeDspVa = 0xE0010000ULL;
    memcpy(ctrl.data() + layout.arg_off[3], &fakeDspVa, sizeof(fakeDspVa));
    uint64_t unpackedVa = 0ULL;
    assert(muyu_cdsp_unpack_mem_map_rsp(ctrl.data(), &layout, &unpackedVa) == MUYU_CDSP_OK);
    assert(unpackedVa == fakeDspVa);

    assert(muyu_cdsp_pack_mem_unmap(ctrl.data(), ctrlIova, static_cast<uint32_t>(ctrl.size()),
                                    tx, 9, 42, fakeDspVa, 65536ULL, &layout, &msg) == MUYU_CDSP_OK);
    assert(msg.client_id == 0 && msg.handle == MUYU_CDSP_HANDLE_INIT);
    assert(msg.sc == muyu_cdsp_scalars(0u, MUYU_CDSP_RMID_INIT_MEM_UNMAP, 1u, 0u, 0u, 0u));
    assert(test_rd32_le(ctrl.data() + layout.arg_off[0] + 0u) == 9u);
    assert(test_rd32_le(ctrl.data() + layout.arg_off[0] + 4u) == 42u);
    assert(test_rd64_le(ctrl.data() + layout.arg_off[0] + 8u) == fakeDspVa);
    assert(test_rd64_le(ctrl.data() + layout.arg_off[0] + 16u) == 65536ULL);

    /* 4. INIT_RELEASE (handle=1, SC(1,1,0)) */
    assert(muyu_cdsp_pack_init_release(ctrl.data(), ctrlIova, static_cast<uint32_t>(ctrl.size()),
                                       tx, 9, &layout, &msg) == MUYU_CDSP_OK);
    assert(msg.client_id == 0 && msg.handle == MUYU_CDSP_HANDLE_INIT);
    assert(msg.sc == muyu_cdsp_scalars(0u, MUYU_CDSP_RMID_INIT_RELEASE, 1u, 0u, 0u, 0u));
    assert(test_rd32_le(ctrl.data() + layout.arg_off[0]) == 9u);

    /* 5. HANDLE_UTILITIES (2) GET_DSP_INFO packing + unpacking */
    assert(muyu_cdsp_pack_get_dsp_info(ctrl.data(), ctrlIova, static_cast<uint32_t>(ctrl.size()),
                                       muyu_cdsp_encode_tx_ctx(3ULL, MuyuCdspPdRoot),
                                       1, MUYU_CDSP_DSP_INFO_QUERY_COUNT,
                                       &layout, &msg) == MUYU_CDSP_OK);
    assert(msg.client_id == 0 && msg.handle == MUYU_CDSP_HANDLE_UTILITIES);
    assert(msg.sc == muyu_cdsp_scalars(0u, 0u, 1u, 1u, 0u, 0u));
    assert(test_rd32_le(ctrl.data() + layout.arg_off[0]) == MUYU_CDSP_DSP_INFO_QUERY_COUNT);

    printf("[OK] test_fastrpc_control_packets_and_dsp_caps_query\n");
}

void test_userclient_wire_attach_create_memmap_and_rollback()
{
    auto core = std::make_unique<MuyuCdspCore>();
    auto cs   = std::make_unique<MuyuCdspClientState>();
    MockAppsRpmh rpmh{};
    const MuyuCdspBoardConfig board = make_runtime_resolved_sm8635_board();
    muyu_cdsp_core_init(core.get(), &board);
    bring_up_to_ready(core.get(), &rpmh);
    muyu_cdsp_client_state_init(cs.get());

    struct WireUcHarness {
        MuyuCdspCore *core = nullptr;
        MockAppsRpmh *rpmh = nullptr;
        int32_t nextAttachDspRet = 0;
        int32_t nextCreateDspRet = 0;
        int32_t nextMemMapDspRet = 0;
        int mapRc = MUYU_CDSP_OK;
        MuyuCdspClientState *client = nullptr;
        bool closeOnMap = false;
        bool invalidateOnCreate = false;
        uint32_t racingBuf = 0;
        uint32_t attachCalls = 0;
        uint32_t createCalls = 0;
        uint32_t releaseCalls = 0;
        uint32_t memMapCalls = 0;
        uint32_t memUnmapCalls = 0;
        uint32_t dmaAllocs = 0;
        uint32_t dmaFrees = 0;
        std::vector<const char *> events;

        static int sAllocDma(void *c, uint32_t, uint32_t, uint32_t, uint64_t, uint32_t, uint64_t, void **cookie) {
            auto *h = static_cast<WireUcHarness *>(c);
            h->dmaAllocs++;
            *cookie = reinterpret_cast<void *>(static_cast<uintptr_t>(0x4000u + h->dmaAllocs));
            return MUYU_CDSP_OK;
        }
        static void sFreeDma(void *c, uint32_t, uint32_t, uint32_t, uint64_t, void *cookie) {
            auto *h = static_cast<WireUcHarness *>(c);
            assert(cookie != nullptr);
            h->dmaFrees++;
            h->events.push_back("free_dma");
        }
        static int sApplyRails(void *c, const MuyuCdspRailBatch *b) {
            auto *h = static_cast<WireUcHarness *>(c);
            if (h->rpmh) h->rpmh->apply(*b);
            return MUYU_CDSP_OK;
        }
        static int sAttach(void *c, uint32_t, uint32_t, int32_t, uint32_t, int32_t *outRet) {
            auto *h = static_cast<WireUcHarness *>(c);
            h->attachCalls++;
            *outRet = h->nextAttachDspRet;
            h->nextAttachDspRet = 0;
            return MUYU_CDSP_OK;
        }
        static int sCreate(void *c, uint32_t, int32_t, uint32_t, const MuyuCdspInitCreateIn *,
                           void **shCookie, uint32_t *shIova, uint64_t *shAligned,
                           void **imCookie, uint32_t *imIova, uint64_t *imAligned,
                           int32_t *outRet) {
            auto *h = static_cast<WireUcHarness *>(c);
            h->createCalls++;
            assert(h->client->ctrl_in_progress);
            if (h->invalidateOnCreate) muyu_cdsp_client_invalidate_hw(h->client, nullptr, nullptr);
            h->dmaAllocs += 2u;
            *shCookie  = reinterpret_cast<void *>(0x9001u);
            *shIova    = 0x10100000u;
            *shAligned = 65536ULL;
            *imCookie  = reinterpret_cast<void *>(0x9002u);
            *imIova    = 0x10400000u;
            *imAligned = MUYU_CDSP_DEFAULT_INIT_MEM_BYTES;
            *outRet    = h->nextCreateDspRet;
            h->nextCreateDspRet = 0;
            return MUYU_CDSP_OK;
        }
        static void sRelease(void *c, uint32_t, uint32_t, int32_t, uint32_t) {
            auto *h = static_cast<WireUcHarness *>(c);
            h->releaseCalls++;
            h->events.push_back("init_release");
        }
        static int sMemMap(void *c, uint32_t, uint32_t, int32_t, uint32_t, uint32_t,
                           uint32_t, uint64_t, uint64_t, uint64_t *outVa, int32_t *outRet) {
            auto *h = static_cast<WireUcHarness *>(c);
            h->memMapCalls++;
            *outRet = h->nextMemMapDspRet;
            *outVa  = (h->nextMemMapDspRet == 0) ? 0xD0001000ULL : 0ULL;
            h->nextMemMapDspRet = 0;
            assert(h->client->ctrl_in_progress);
            if (h->closeOnMap) h->client->closing = 1u;
            return h->mapRc;
        }
        static void sMemUnmap(void *c, uint32_t, uint32_t, int32_t, uint32_t, uint32_t,
                              uint64_t dspVa, uint64_t) {
            auto *h = static_cast<WireUcHarness *>(c);
            assert(dspVa == 0xD0001000ULL);
            h->memUnmapCalls++;
            if (h->racingBuf) {
                // Re-enter while the real backend would have dropped fLock.
                auto inv = std::make_unique<MuyuCdspInvokeIn>();
                inv->ctx_id = h->client->ctx_id;
                inv->handle = 2u;
                inv->sc = muyu_cdsp_scalars(0u, 0u, 1u, 0u, 0u, 0u);
                inv->args[0].buf_id = h->racingBuf;
                inv->args[0].length = 16u;
                MuyuCdspInvokeOut io{};
                size_t n = sizeof(io);
                assert(muyu_cdsp_uc_dispatch(h->core, h->client, nullptr, MuyuCdspMethodInvoke,
                                             inv.get(), sizeof(*inv), &io, &n) == MUYU_CDSP_OK);
                assert(io.status == MUYU_CDSP_ERR_BUSY);
                MuyuCdspCloseIn ci{inv->ctx_id, 0u};
                MuyuCdspCloseOut co{};
                n = sizeof(co);
                assert(muyu_cdsp_uc_dispatch(h->core, h->client, nullptr, MuyuCdspMethodClose,
                                             &ci, sizeof(ci), &co, &n) == MUYU_CDSP_OK);
                assert(co.status == MUYU_CDSP_ERR_BUSY);
            }
            h->events.push_back("mem_unmap");
        }
    };

    WireUcHarness h{};
    h.client = cs.get();
    h.core = core.get();
    h.rpmh = &rpmh;
    MuyuCdspUcBackend be{
        &h, WireUcHarness::sAllocDma, WireUcHarness::sFreeDma, nullptr, WireUcHarness::sApplyRails,
        WireUcHarness::sAttach, WireUcHarness::sCreate, WireUcHarness::sRelease,
        WireUcHarness::sMemMap, WireUcHarness::sMemUnmap
    };

    /* 1. RootPD InitAttach failure rolls back context & propagates dsp_ret */
    h.nextAttachDspRet = -11;
    MuyuCdspInitAttachIn attIn = { MUYU_CDSP_ABI_VERSION, MuyuCdspPdRoot, 0u, 0u };
    MuyuCdspInitAttachOut attOut{};
    size_t sz = sizeof(attOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodInitAttach,
                                 &attIn, sizeof(attIn), &attOut, &sz) == MUYU_CDSP_OK);
    assert(attOut.status == MUYU_CDSP_ERR_PROTO && attOut.dsp_ret == -11);
    assert(cs->ctx_id == 0u && core->active_contexts == 0u && h.attachCalls == 1u);

    /* 2. Direct userland invoke on HANDLE_INIT (1) MUST be rejected with PERM */
    sz = sizeof(attOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodInitAttach,
                                 &attIn, sizeof(attIn), &attOut, &sz) == MUYU_CDSP_OK);
    assert(attOut.status == MUYU_CDSP_OK && attOut.dsp_ret == 0 && cs->dsp_attached == 1u);
    auto initInv = std::make_unique<MuyuCdspInvokeIn>();
    memset(initInv.get(), 0, sizeof(*initInv));
    initInv->ctx_id = cs->ctx_id;
    initInv->handle = MUYU_CDSP_HANDLE_INIT;
    initInv->sc     = muyu_cdsp_scalars(0u, MUYU_CDSP_RMID_INIT_RELEASE, 1u, 0u, 0u, 0u);
    MuyuCdspInvokeOut invOut{};
    sz = sizeof(invOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodInvoke,
                                 initInv.get(), sizeof(*initInv), &invOut, &sz) == MUYU_CDSP_OK);
    assert(invOut.status == MUYU_CDSP_ERR_PERM);

    MuyuCdspCloseIn clIn = { cs->ctx_id, 0u };
    MuyuCdspCloseOut clOut{};
    sz = sizeof(clOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodClose,
                                 &clIn, sizeof(clIn), &clOut, &sz) == MUYU_CDSP_OK);
    assert(clOut.status == MUYU_CDSP_OK && h.releaseCalls == 1u);

    /* 3. Unsigned UserPD InitCreate failure rolls back shell & init_mem DMA cookies cleanly */
    h.nextCreateDspRet = -19;
    MuyuCdspInitCreateIn crIn{};
    crIn.abi_version   = MUYU_CDSP_ABI_VERSION;
    crIn.shell_len     = 65536u;
    crIn.shell_user_va = 0x100000ULL;
    crIn.attrs         = MUYU_CDSP_ATTR_UNSIGNED_MODULE;
    MuyuCdspInitCreateOut crOut{};
    sz = sizeof(crOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodInitCreate,
                                 &crIn, sizeof(crIn), &crOut, &sz) == MUYU_CDSP_OK);
    assert(crOut.status == MUYU_CDSP_ERR_PROTO && crOut.dsp_ret == -19);
    assert(cs->ctx_id == 0u && core->active_contexts == 0u);
    assert(h.dmaAllocs == 2u && h.dmaFrees == 2u); /* Both shell and init_mem rolled back! */

    /* 4. Unsigned UserPD InitCreate success -> strict DSP_MAP fail rollback -> valid Mmap/Munmap -> Close order */
    sz = sizeof(crOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodInitCreate,
                                 &crIn, sizeof(crIn), &crOut, &sz) == MUYU_CDSP_OK);
    assert(crOut.status == MUYU_CDSP_OK && crOut.dsp_ret == 0);
    assert(cs->shell_cookie != nullptr && cs->initmem_cookie != nullptr);

    /* Strict MUYU_CDSP_MEM_FLAG_DSP_MAP failure rolls back SMMU + core buffer */
    h.nextMemMapDspRet = -5;
    MuyuCdspMmapIn mmIn = { cs->ctx_id, MUYU_CDSP_MEM_FLAG_CONTIG | MUYU_CDSP_MEM_FLAG_DSP_MAP,
                            16384ULL, 0ULL, 0u, 0u };
    MuyuCdspMmapOut mmOut{};
    sz = sizeof(mmOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodMmap,
                                 &mmIn, sizeof(mmIn), &mmOut, &sz) == MUYU_CDSP_OK);
    assert(mmOut.status == MUYU_CDSP_ERR_PROTO && core->active_buffers == 0u);

    /* Valid UserPD Mmap -> dsp_mem_map succeeds -> teardown sends mem_unmap -> init_release -> free_dma! */
    sz = sizeof(mmOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodMmap,
                                 &mmIn, sizeof(mmIn), &mmOut, &sz) == MUYU_CDSP_OK);
    assert(mmOut.status == MUYU_CDSP_OK && h.memMapCalls == 2u);

    h.racingBuf = mmOut.buf_id;
    MuyuCdspMunmapIn unmap{cs->ctx_id, h.racingBuf};
    MuyuCdspMunmapOut unmapped{};
    sz = sizeof(unmapped);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodMunmap,
                                 &unmap, sizeof(unmap), &unmapped, &sz) == MUYU_CDSP_OK);
    assert(unmapped.status == MUYU_CDSP_OK && !cs->ctrl_in_progress && !cs->buf_count);
    h.racingBuf = 0u;

    for (bool strict : {false, true}) {
        mmIn.flags = MUYU_CDSP_MEM_FLAG_CONTIG | (strict ? MUYU_CDSP_MEM_FLAG_DSP_MAP : 0u);
        for (bool closing : {false, true}) {
            h.closeOnMap = closing;
            h.mapRc = closing ? MUYU_CDSP_OK : MUYU_CDSP_ERR_BAD_STATE;
            const auto frees = h.dmaFrees;
            sz = sizeof(mmOut);
            assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodMmap,
                                         &mmIn, sizeof(mmIn), &mmOut, &sz) == MUYU_CDSP_OK);
            assert(mmOut.status == MUYU_CDSP_ERR_BAD_STATE && !mmOut.buf_id);
            assert(!cs->buf_count && !core->active_buffers && !cs->ctrl_in_progress);
            assert(h.dmaFrees == frees + 1u);
            cs->closing = 0u;
        }
    }
    h.closeOnMap = false;
    h.mapRc = MUYU_CDSP_OK;
    // Loader pages require a private UserPD mapping, never a CPU token.
    mmIn.flags |= MUYU_CDSP_MEM_FLAG_HEAP;
    sz = sizeof(mmOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodMmap,
                                 &mmIn, sizeof(mmIn), &mmOut, &sz) == MUYU_CDSP_OK);
    assert(mmOut.status == MUYU_CDSP_ERR_INVAL && !cs->buf_count);
    mmIn.flags |= MUYU_CDSP_MEM_FLAG_DSP_ONLY;
    sz = sizeof(mmOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodMmap,
                                 &mmIn, sizeof(mmIn), &mmOut, &sz) == MUYU_CDSP_OK);
    assert(mmOut.status == MUYU_CDSP_OK && !mmOut.cpu_token && mmOut.dsp_va == 0xd0001000u);
    h.events.clear();
    clIn.ctx_id = cs->ctx_id;
    sz = sizeof(clOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodClose,
                                 &clIn, sizeof(clIn), &clOut, &sz) == MUYU_CDSP_OK);
    assert(clOut.status == MUYU_CDSP_OK);
    assert(h.memUnmapCalls == 2u && h.releaseCalls == 2u);
    assert(h.dmaAllocs == h.dmaFrees);
    assert(h.events.size() == 5u);
    assert(strcmp(h.events[0], "mem_unmap") == 0);
    assert(strcmp(h.events[1], "init_release") == 0);
    assert(strcmp(h.events[2], "free_dma") == 0);
    assert(strcmp(h.events[3], "free_dma") == 0);
    assert(strcmp(h.events[4], "free_dma") == 0);

    /* 5. Sleep invalidation frees shell_cookie + initmem_cookie without SMMU unmap */
    sz = sizeof(crOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodInitCreate,
                                 &crIn, sizeof(crIn), &crOut, &sz) == MUYU_CDSP_OK);
    assert(crOut.status == MUYU_CDSP_OK);
    uint32_t backingOnlyFrees = 0u;
    auto countFree = [](void *ctx, void *cookie) {
        assert(cookie != nullptr);
        (*static_cast<uint32_t *>(ctx))++;
    };
    muyu_cdsp_client_invalidate_hw(cs.get(), countFree, &backingOnlyFrees);
    assert(backingOnlyFrees == 2u); /* shell + init_mem */
    assert(cs->shell_cookie == nullptr && cs->initmem_cookie == nullptr && cs->dsp_attached == 0u);

    muyu_cdsp_client_state_init(cs.get());
    h.invalidateOnCreate = true;
    const auto frees = h.dmaFrees;
    sz = sizeof(crOut);
    assert(muyu_cdsp_uc_dispatch(core.get(), cs.get(), &be, MuyuCdspMethodInitCreate,
                                 &crIn, sizeof(crIn), &crOut, &sz) == MUYU_CDSP_OK);
    assert(crOut.status == MUYU_CDSP_ERR_BAD_STATE && !cs->ctx_id && !cs->ctrl_in_progress);
    assert(h.dmaFrees == frees + 2u && !cs->shell_cookie && !cs->initmem_cookie);

    printf("[OK] test_userclient_wire_attach_create_memmap_and_rollback\n");
}

} // namespace

static void test_image_job()
{
    static_assert(sizeof(MuyuAneImageJob) == 96);
    MuyuAneImageJob job = {1, 2, 3, 2, 5, {6, 7}};
    assert(muyu_ane_image_job_valid(&job, 2, 2));
    assert(!muyu_ane_image_job_valid(&job, 3, 2));
    assert(!muyu_ane_image_job_valid(&job, 2, 1));
    job.outputs[2] = 8;
    assert(!muyu_ane_image_job_valid(&job, 2, 2));
    job.outputs[2] = 0;
    for (unsigned id : {0u, 5u, 6u}) {
        job.outputs[1] = id;
        assert(!muyu_ane_image_job_valid(&job, 2, 2));
    }
    auto layout = std::make_unique<MuyuAneImageLayout>();
    strcpy(layout->procedure, "main_ane");
    layout->input = {"image", 480, 480, 4};
    layout->outputs = 2;
    layout->output[0] = {"first@output", 240, 240, 1};
    layout->output[1] = {"second@output", 120, 120, 9};
    static_assert(sizeof(MuyuAneImageDelivery) <= 4096 && sizeof(MuyuAneImageReply) <= 4096);
    auto reply = std::make_unique<MuyuAneImageReply>();
    MuyuAneAutoJob request = {};
    request.job.sequence = reply->sequence = 4;
    memset(request.key, 'A', sizeof(request.key));
    memcpy(reply->key, request.key, sizeof(request.key));
    reply->layout = *layout;
    reply->program = 9;
    assert(muyu_ane_image_reply_valid(&request, reply.get()));
    ++reply->sequence;
    assert(!muyu_ane_image_reply_valid(&request, reply.get()));
    --reply->sequence;
    reply->key[1] = 'B';
    assert(!muyu_ane_image_reply_valid(&request, reply.get()));
    auto frame = std::make_unique<MuyuAneFrame>();
    frame->program = 9;
    frame->inputs = 1;
    frame->outputs = 2;
    frame->surfaces[0] = 6;
    frame->surfaces[1] = 7;
    frame->surfaces[2] = 8;
    frame->symbols[2] = 1;
    assert(muyu_ane_image_frame_valid(frame.get(), 2));
    assert(!muyu_ane_frame_valid(frame.get()) && !muyu_ane_image_frame_valid(frame.get(), 1));
    frame->symbols[2] = 0;
    assert(!muyu_ane_image_frame_valid(frame.get(), 2));
    frame->symbols[2] = 1;
    frame->surfaces[2] = 6;
    assert(!muyu_ane_image_frame_valid(frame.get(), 2));
    frame->surfaces[2] = 8;
    frame->outputs = 7;
    uint32_t ports[MuyuAneImageOutputs] = {};
    const unsigned order[] = {5, 0, 3, 1, 6, 2, 4};
    for (unsigned i = 0; i < 7; ++i) {
        frame->symbols[i+1] = order[i];
        frame->surfaces[i+1] = 100 + order[i];
    }
    assert(muyu_ane_image_frame_ports(frame.get(), 7, ports));
    for (unsigned i = 0; i < 7; ++i) assert(ports[i] == 100 + i);
    MuyuAneSurfaceSet prepared = {9, 7, {6,100,101,102,103,104,105,106}};
    assert(muyu_ane_mapped_image_matches(&prepared, frame.get(), ports));
    frame->events = 0x1000;
    assert(!muyu_ane_image_frame_valid(frame.get(), 7));
    assert(muyu_ane_image_symbols(frame.get(), 7, ports));
    assert(muyu_ane_signal_valid({1,0,UINT64_MAX}));
    assert(!muyu_ane_signal_valid({1,1,1}));
    assert(!muyu_ane_signal_valid({0,0,1}));
    assert(!muyu_ane_signal_valid({1,0,0}));
    assert(muyu_ane_single_signal(frame->events, {0,1}));
    assert(!muyu_ane_single_signal(frame->events, {1,1}));
    assert(!muyu_ane_single_signal(frame->events, {0,2}));
    assert(!muyu_ane_single_signal(0, {0,1}));
    assert(!muyu_ane_single_signal(7, {0,1}));
    assert(!muyu_ane_single_signal(UINT64_MAX-7, {0,1}));
    uint64_t completion[MuyuAneCallbackWords];
    muyu_ane_completion_words(0x100000002ull, 0x300000004ull, completion);
    assert(completion[1] == 4 && completion[2] == 3 && completion[3] == 1 && completion[4] == 2);
    frame->events = 0;
    prepared.ids[0]++;
    assert(!muyu_ane_mapped_image_matches(&prepared, frame.get(), ports));
    prepared.ids[0]--;
    prepared.ids[7]++;
    assert(!muyu_ane_mapped_image_matches(&prepared, frame.get(), ports));
    prepared.ids[7]--;
    prepared.program++;
    assert(!muyu_ane_mapped_image_matches(&prepared, frame.get(), ports));
    frame->symbols[7] = 5;
    assert(!muyu_ane_image_frame_valid(frame.get(), 7));
    frame->symbols[7] = UINT32_MAX;
    assert(!muyu_ane_image_frame_valid(frame.get(), 7));
    frame->symbols[7] = 4;
    frame->symbols[0] = 1;
    assert(!muyu_ane_image_frame_valid(frame.get(), 7));
    const auto size = muyu_ane_image_table_size(2);
    assert(size == 4860 && muyu_ane_image_table_size(7) == 8160);
    assert(!muyu_ane_image_table_size(0) && !muyu_ane_image_table_size(17));
    auto data = std::make_unique<uint8_t[]>(size + 4);
    memset(data.get(), 0xaa, size + 4);
    assert(!muyu_ane_image_table(data.get(), size - 1, layout.get()));
    assert(!muyu_ane_image_table(data.get()+1, size, layout.get()));
    assert(data[0] == 0xaa && muyu_ane_image_table(data.get(), size, layout.get()));
    assert(data[size] == 0xaa);
    auto *buf = reinterpret_cast<MuyuAneBufferInfo *>(data.get());
    auto *proc = reinterpret_cast<MuyuAneProcedureInfo *>(buf + 3);
    const auto *outputs = data.get() + 660;
    const uint32_t sizes[] = {122880, 276480};
    assert(buf[0].bytes == 921600 && !memcmp(outputs, sizes, sizeof(sizes)));
    assert(!strcmp(reinterpret_cast<const char *>(outputs + 88), "first@output"));
    assert(!strcmp(reinterpret_cast<const char *>(outputs + 88 + 512), "second@output"));
    const uint64_t strides[] = {276480, 30720, 256, 2, 276480};
    assert(!memcmp(outputs + 1112 + 104 + 44, strides, sizeof(strides)));
    assert(proc->inputs == 1 && proc->outputs == 2 && proc->outputIndices[1] == 1);
    layout->output[1].channels = UINT32_MAX;
    assert(!muyu_ane_image_layout_valid(layout.get()));
    layout->output[1] = layout->output[0];
    assert(!muyu_ane_image_layout_valid(layout.get()));
    puts("[OK] image delivery, descriptor bounds, BGRA and ordered FP16 planes");
}

static void test_ane_traffic()
{
    static_assert(sizeof(MuyuAneStage)==32 && sizeof(MuyuAneTraffic)==232);
    assert(muyu_ane_stage(MuyuAneController,MuyuAneProgramCreate)==MuyuAneStageCreate);
    assert(muyu_ane_stage(1,MuyuAneExecute)==MuyuAneStageExecute);
    assert(muyu_ane_stage(1,MuyuAneOpen)==MuyuAneStageOpen);
    assert(muyu_ane_stage(1,MuyuAneMapRequest)==MuyuAneStageMap);
    assert(muyu_ane_stage(MuyuAneController,MuyuAnePopulate)==MuyuAneStagePopulate);
    assert(muyu_ane_stage(MuyuAneController,MuyuAnePrepare)==MuyuAneStagePrepare);
    assert(muyu_ane_stage(MuyuAneController,MuyuAneDestroy)==MuyuAneStageCount);
    assert(muyu_ane_stage(1,MuyuAneUnmapRequest)==MuyuAneStageCount);
    assert(muyu_ane_stage(1,0x7fff)==MuyuAneStageOther);
    assert(muyu_ane_stage(MuyuAneWorker,MuyuAneReadTraffic)==MuyuAneStageCount);
    assert(muyu_ane_stage(MuyuAneWorker,MuyuAneFinish)==MuyuAneStageCount);
    MuyuAneTraffic t={};
    assert(!muyu_ane_traffic_idle(&t));
    assert(!muyu_ane_traffic_start(&t,MuyuAneStageExecute));
    muyu_ane_traffic_reset(&t);
    assert(muyu_ane_traffic_idle(&t) && !muyu_ane_traffic_start(&t,MuyuAneStageCount));
    const unsigned stage=MuyuAneStageExecute;
    uint64_t first=muyu_ane_traffic_start(&t,stage);
    assert(first && first==muyu_ane_traffic_start(&t,stage));
    assert(!muyu_ane_traffic_idle(&t));
    muyu_ane_traffic_end(&t,stage,first,0xe00002c2);
    assert(!muyu_ane_traffic_idle(&t));
    muyu_ane_traffic_end(&t,stage,first,0);
    assert(muyu_ane_traffic_idle(&t));
    assert(t.stages[stage].started==2 && t.stages[stage].finished==2 &&
           t.stages[stage].failed==1 && t.stages[stage].lastFailure==0xe00002c2);
    assert(muyu_ane_traffic_start(&t,stage)==first);
    muyu_ane_traffic_reset(&t);
    uint64_t second=muyu_ane_traffic_start(&t,stage);
    muyu_ane_traffic_end(&t,stage,first,1);
    assert(first!=second && !muyu_ane_traffic_idle(&t));
    muyu_ane_traffic_end(&t,stage,second,0);
    muyu_ane_traffic_end(&t,stage,second,1);
    assert(muyu_ane_traffic_idle(&t) && !t.stages[stage].failed && !t.stages[stage].lastFailure);
    t.stages[stage].reserved=1;
    assert(!muyu_ane_traffic_idle(&t));
    t.generation=UINT64_MAX;
    muyu_ane_traffic_reset(&t);
    assert(t.generation==1 && muyu_ane_traffic_idle(&t));
    puts("[OK] native ANE stage accounting, concurrent operations, stale completions and empty windows");
}

static void test_tensor_pair_delivery()
{
    auto frames = std::make_unique<MuyuAneFrame[]>(2);
    auto &f = frames[0];
    f.program = 91;
    f.transaction = 11;
    f.inputs = f.outputs = 1;
    f.surfaces[0] = 8;
    f.surfaces[1] = 17;
    MuyuAneSurfaceSet set = {};
    assert(muyu_ane_tensor_binding(&set, &f));
    assert(muyu_ane_frame_valid(&f));
    static_assert(offsetof(MuyuAneObservedDelivery, origin) == sizeof(MuyuAneImageDelivery));
    static_assert(sizeof(MuyuAneObservedDelivery) == sizeof(MuyuAneImageDelivery) + 16);
    MuyuAneJob job = {44, f.program, f.transaction, 7, 9};
    assert(muyu_ane_origin_valid({44, 77, 0}, &job));
    assert(muyu_ane_origin_valid({44, 77, 1}, &job));
    assert(!muyu_ane_origin_valid({43, 77, 1}, &job));
    assert(!muyu_ane_origin_valid({44, 0, 1}, &job));
    assert(!muyu_ane_origin_valid({44, UINT32_MAX, 1}, &job));
    assert(!muyu_ane_origin_valid({44, 77, 2}, &job));
    job.program = 0;
    assert(!muyu_ane_origin_valid({44, 77, 1}, &job));
    assert(muyu_ane_typed_plane_bytes(1, {64, 256}, MuyuAneFP16) == 32768);
    assert(muyu_ane_typed_plane_bytes(1, {64, 128}, MuyuAneFP16) == 16384);
    for (auto event : {UINT64_C(0), UINT64_C(0x1000), UINT64_C(7), UINT64_MAX - 7}) {
        f.events = event;
        for (unsigned sync = 0; sync <= 2; ++sync)
            for (unsigned waits = 0; waits <= 2; ++waits)
                for (unsigned signals = 0; signals <= 2; ++signals) {
                    bool expected = sync <= 1 && !waits &&
                                    ((!signals && (event == 0 || event == 0x1000)) ||
                                     (!sync && signals == 1 && event == 0x1000));
                    assert(muyu_ane_tensor_frame(&f, sync, {waits, signals}) == expected);
                }
        assert(muyu_ane_frame_valid(&f) == !event);
    }
    f.events = 0;
    auto request = std::make_unique<MuyuAneMapRequestInfo>();
    auto &map = *request;
    map.program = f.program;
    map.count = 2;
    map.entries[0] = {17, 0, 0, 2, 0};
    map.entries[1] = {8, 0, 0, 1, 0};
    set.program = map.program;
    set.outputs = 1;
    assert(muyu_ane_map_order(&map, 1, set.ids));
    assert(set.ids[0] == 8 && set.ids[1] == 17);
    assert(muyu_ane_tensor_binding(&set, &f) && muyu_ane_same_set(&set, &map));
    std::swap(map.entries[0], map.entries[1]);
    assert(muyu_ane_same_set(&set, &map));
    map.entries[1].symbol = 1;
    assert(!muyu_ane_same_set(&set, &map));
    map.entries[1].symbol = 0;
    map.entries[0].surface = 17;
    assert(!muyu_ane_same_set(&set, &map));
    for (unsigned i = 0; i < 8; ++i) {
        MuyuAneFrame &bad = frames[1];
        bad = f;
        switch (i) {
        case 0:
            bad.program = 0;
            break;
        case 1:
            ++bad.procedure;
            break;
        case 2:
            ++bad.inputs;
            break;
        case 3:
            ++bad.outputs;
            break;
        case 4:
            bad.surfaces[0] = 0;
            break;
        case 5:
            bad.surfaces[0] = bad.surfaces[1];
            break;
        case 6:
            ++bad.symbols[0];
            break;
        default:
            ++bad.symbols[1];
            break;
        }
        assert(!muyu_ane_tensor_binding(&set, &bad) && !muyu_ane_tensor_frame(&bad, 0, {0, 0}));
        bad.events = 0x1000;
        assert(!muyu_ane_tensor_frame(&bad, 0, {0, 1}));
    }
    std::swap(f.surfaces[0], f.surfaces[1]);
    assert(!muyu_ane_tensor_binding(&set, &f));
    std::swap(f.surfaces[0], f.surfaces[1]);
    ++set.outputs;
    assert(!muyu_ane_tensor_binding(&set, &f));
    --set.outputs;
    ++set.program;
    assert(!muyu_ane_tensor_binding(&set, &f));
    set.program = 0;
    assert(!muyu_ane_tensor_binding(&set, &f));
    puts("[OK] tensor callbacks, synchronous/empty events, signal and preflight pair validation");
}

static void test_orientation_procedures()
{
    const size_t cjSize = muyu_ane_cj_table_size();
    auto cj = std::make_unique<uint8_t[]>(cjSize);
    assert(!muyu_ane_cj_table(cj.get(),cjSize-1));
    assert(muyu_ane_cj_table(cj.get(),cjSize));
    auto procedures = (const MuyuAneProcedureInfo *)(cj.get()+122*sizeof(MuyuAneBufferInfo));
    for (unsigned i=0; i<61; ++i) {
        char name[64];
        snprintf(name,sizeof(name),"0@img_input_1_4_1_32_%u_",muyu_ane_cj_width(i));
        assert(!strcmp(procedures[i].name,i ? name : "0@default"));
        assert(procedures[i].inputs == 1 && procedures[i].outputs == 1);
        assert(procedures[i].inputIndices[0] == i && procedures[i].outputIndices[0] == i);
        auto request = std::make_unique<MuyuAneMapRequestInfo>();
        auto &r = *request;
        r.program = 7;
        r.count = 2;
        r.procedure = i;
        r.entries[0] = {42,i,0,2,0};
        r.entries[1] = {41,i,0,1,0};
        uint32_t ids[3];
        unsigned p;
        assert(muyu_ane_sequence_map(&r,ids,&p,192) && p==i && ids[0]==41 && ids[1]==42 && !ids[2]);
        auto frame = std::make_unique<MuyuAneFrame>();
        auto &f = *frame;
        f.program = r.program;
        f.inputs = f.outputs = 1;
        f.procedure = f.symbols[0] = f.symbols[1] = i;
        f.surfaces[0] = 41;
        f.surfaces[1] = 42;
        for (unsigned mode : {0u,1u}) {
            f.events = 0;
            assert(muyu_ane_sequence_frame(&f,192,mode,{0,0},ids));
            assert(!muyu_ane_sequence_frame(&f,192,mode,{0,1},ids));
            f.events = 0x1000;
            assert(muyu_ane_sequence_frame(&f,192,mode,{0,0},ids));
            assert(ids[0]==41 && ids[1]==42 && !ids[2]);
            assert(muyu_ane_sequence_frame(&f,192,mode,{0,1},ids) == !mode);
            assert(!muyu_ane_sequence_frame(&f,192,mode,{1,0},ids));
            assert(!muyu_ane_sequence_frame(&f,192,mode,{1,1},ids));
            assert(!muyu_ane_sequence_frame(&f,192,mode,{0,2},ids));
            assert(!muyu_ane_sequence_frame(&f,34,mode,{0,0},ids));
            f.events = 7;
            assert(!muyu_ane_sequence_frame(&f,192,mode,{0,0},ids));
            f.events = UINT64_MAX-7;
            assert(!muyu_ane_sequence_frame(&f,192,mode,{0,0},ids));
        }
        f.events = 0;
        assert(!muyu_ane_sequence_frame(&f,192,2,{0,0},ids));
        ++f.symbols[1];
        assert(!muyu_ane_sequence_frame(&f,192,1,{0,0},ids));
        ++r.entries[0].symbol;
        assert(!muyu_ane_sequence_map(&r,ids,&p,192));
        --r.entries[0].symbol;
        r.entries[0].surface=41;
        assert(!muyu_ane_sequence_map(&r,ids,&p,192));
    }
    assert(muyu_ane_cj_bytes(60,1)==4608 && muyu_ane_cj_bytes(13,1)==58368);
    assert(!muyu_ane_cj_bytes(61,0) && !muyu_ane_cj_bytes(1,2));
    const size_t size = muyu_ane_orient_table_size();
    auto bytes = std::make_unique<uint8_t[]>(size);
    assert(!muyu_ane_orient_table(bytes.get(), size-1,34));
    assert(!muyu_ane_orient_table(bytes.get(), size,440));
    assert(muyu_ane_orient_table(bytes.get(), size,439));
    assert(muyu_ane_orient_bytes(8,2,439)==229376);
    assert(muyu_ane_orient_table(bytes.get(), size,34));
    const auto *proc = (const MuyuAneProcedureInfo *)(bytes.get()+66*sizeof(MuyuAneBufferInfo));
    for (unsigned i=0; i<22; ++i) {
        char name[32];
        snprintf(name,sizeof(name),"main_ane_%u",muyu_ane_orient_width(i));
        assert(!strcmp(proc[i].name,name) && proc[i].index == i);
        assert(proc[i].inputs == 2 && proc[i].outputs == 1);
        assert(proc[i].inputIndices[0] == 2*i && proc[i].inputIndices[1] == 2*i+1);
        assert(proc[i].outputIndices[0] == i);
        auto request = std::make_unique<MuyuAneMapRequestInfo>();
        auto &r = *request;
        r.program = 7;
        r.count = 3;
        r.procedure = i;
        r.entries[0] = {42,2*i+1,0,1,0};
        r.entries[1] = {43,i,0,2,0};
        r.entries[2] = {41,2*i,0,1,0};
        uint32_t ids[3];
        unsigned p;
        assert(muyu_ane_orient_map(&r,ids,&p) && p == i && ids[0] == 41 && ids[1] == 42 && ids[2] == 43);
        auto frame = std::make_unique<MuyuAneFrame>();
        auto &f = *frame;
        f.program = r.program;
        f.inputs = 2;
        f.outputs = 1;
        f.procedure = f.symbols[2] = i;
        f.symbols[0] = 2*i+1;
        f.symbols[1] = 2*i;
        f.surfaces[0] = 42;
        f.surfaces[1] = 41;
        f.surfaces[2] = 43;
        for (unsigned channels : {34u,439u}) {
            f.events = 0;
            assert(muyu_ane_sequence_frame(&f,channels,1,{0,0},ids));
            assert(ids[0]==41 && ids[1]==42 && ids[2]==43);
            assert(!muyu_ane_sequence_frame(&f,channels,0,{0,0},ids));
            f.events = 0x1000;
            assert(!muyu_ane_sequence_frame(&f,channels,1,{0,0},ids));
            assert(!muyu_ane_sequence_frame(&f,channels,0,{0,0},ids));
            assert(muyu_ane_sequence_frame(&f,channels,0,{0,1},ids));
            assert(!muyu_ane_sequence_frame(&f,channels,1,{0,1},ids));
        }
        r.procedure = (i+1)%22;
        assert(!muyu_ane_orient_map(&r,ids,&p));
        r.procedure = i;
        r.entries[2].surface = 42;
        assert(!muyu_ane_orient_map(&r,ids,&p));
        r.entries[2].surface = 41;
        r.entries[2].symbol++;
        assert(!muyu_ane_orient_map(&r,ids,&p));
    }
    assert(!muyu_ane_orient_width(22) && !muyu_ane_orient_bytes(22,0,34));
    assert(muyu_ane_orient_bytes(1,0,34)==32768 && muyu_ane_orient_bytes(1,1,34)==1280000 &&
           muyu_ane_orient_bytes(1,2,34)==16384);
}

static __attribute__((noinline)) void test_ane_admission()
{
    MuyuAneJob job{15, 7, 8, 9, 10};
    MuyuAneResult result{15, 4};
    assert(!muyu_ane_can_publish(&job,14,true,true));
    assert(!muyu_ane_can_publish(&job,15,true,false));
    assert(!muyu_ane_can_publish(&job,15,false,true));
    assert(muyu_ane_can_publish(&job,15,true,true));
    assert(!muyu_ane_can_finish(&job,&result,true,true,false));
    assert(muyu_ane_can_finish(&job,&result,false,true,false));
    assert(muyu_ane_can_finish(&job,&result,true,false,true));
    result.calls=0;
    assert(muyu_ane_can_finish(&job,&result,true,true,false));
    ++job.sequence;
    assert(!muyu_ane_can_finish(&job,&result,true,false,true));
    assert(!muyu_ane_can_publish(&job,15,true,true));
    job.program=0;
    assert(!muyu_ane_can_publish(&job,16,true,true));
    MuyuAneAdmission q{};
    int clients[4]{};
    MuyuAneWaiter full[MuyuAneHandles+1]{};
    for (unsigned i=0; i<=MuyuAneHandles; ++i) {
        full[i].client = &clients[i%4];
        assert(muyu_ane_enqueue(&q,&full[i]) == (i<MuyuAneHandles));
    }
    assert(!muyu_ane_turn(&q,&full[0],false));
    assert(!muyu_ane_turn(&q,&full[1],true));
    // A timeout in the middle must not allow the new tail to cut in.
    muyu_ane_leave(&q,&full[7]);
    assert(muyu_ane_enqueue(&q,&full[MuyuAneHandles]));
    assert(q.entries[7] == &full[8] && q.entries[MuyuAneHandles-1] == &full[MuyuAneHandles]);
    muyu_ane_cancel(&q,nullptr);
    while (q.count) {
        auto *head=q.entries[0];
        assert(head->cancelled && !muyu_ane_turn(&q,head,true));
        muyu_ane_leave(&q,head);
        assert(!q.entries[q.count]);
    }

    // Schedule callers in a known order while another frame holds the
    // worker. Close two handles with waiters at the front and in the middle.
    std::mutex gate;
    std::condition_variable cv;
    bool idle=false;
    std::vector<unsigned> ran;
    std::vector<std::thread> requests;
    for (unsigned i=0; i<12; ++i) {
        std::unique_lock<std::mutex> lock(gate);
        requests.emplace_back([&,i] {
            std::unique_lock<std::mutex> guard(gate);
            MuyuAneWaiter w{&clients[i%4],0};
            assert(muyu_ane_enqueue(&q,&w));
            cv.notify_all();
            assert(cv.wait_for(guard,std::chrono::seconds(5),[&] {
                return w.cancelled || muyu_ane_turn(&q,&w,idle);
            }));
            muyu_ane_leave(&q,&w);
            if (!w.cancelled) {
                assert(idle);
                idle=false;
                ran.push_back(i);
                guard.unlock();
                std::this_thread::yield();
                guard.lock();
                assert(!idle);
                idle=true;
            }
            cv.notify_all();
        });
        assert(cv.wait_for(lock,std::chrono::seconds(5),[&] { return q.count==i+1; }));
    }
    {
        std::lock_guard<std::mutex> lock(gate);
        muyu_ane_cancel(&q,&clients[0]);
        muyu_ane_cancel(&q,&clients[2]);
        idle=true;
        cv.notify_all();
    }
    for (auto &request:requests) request.join();
    assert(!q.count && idle && ran==std::vector<unsigned>({1,3,5,7,9,11}));
    puts("[OK] ANE ordered admission, capacity, timeout removal and disconnect cancellation");
}

static void test_ane_program_key()
{
    static_assert(sizeof(MuyuAneCreateInfo) == 232);
    static_assert(offsetof(MuyuAneCreateInfo, inputs) == 0x48);
    static_assert(offsetof(MuyuAneCreateInfo, outputs) == 0x90);
    static_assert(offsetof(MuyuAneCreateInfo, procedures) == 0x94);
    static_assert(sizeof(MuyuAneRegistration) == 80);
    static_assert(offsetof(MuyuAneCreateInfo, table) == 0xd8);
    static_assert(offsetof(MuyuAneCreateInfo, tableBytes) == 0xe0);
    static_assert(sizeof(MuyuAneProgramTable) == 4200);
    static_assert(sizeof(MuyuAneMapRequestInfo) == 3112);
    static_assert(offsetof(MuyuAneMapRequestInfo, program) == 3080);
    auto mapStorage = std::make_unique<MuyuAneMapRequestInfo>();
    auto &map = *mapStorage;
    map.program = 99;
    map.count = 8;
    map.tag = 1;
    map.entries[0] = {95, 0, 0, 1, 0};
    for (unsigned i = 0; i < 7; ++i) map.entries[i+1] = {103-i, 6-i, 0, 2, 0};
    uint32_t ordered[1 + MuyuAneImageOutputs];
    assert(muyu_ane_map_order(&map, 7, ordered) && ordered[0] == 95);
    for (unsigned i = 1; i <= 7; ++i) assert(ordered[i] == 96+i);
    map.tag = 2;
    assert(muyu_ane_map_order(&map, 7, ordered));
    MuyuAneSurfaceSet mapped = {map.program, 7, {}};
    memcpy(mapped.ids, ordered, 8*sizeof(*ordered));
    assert(muyu_ane_same_set(&mapped, &map));
    auto saved = map.entries[7];
    map.entries[7] = map.entries[1];
    map.entries[1] = saved;
    assert(muyu_ane_same_set(&mapped, &map));
    map.entries[7].surface = 200;
    assert(muyu_ane_map_order(&map, 7, ordered));
    assert(!muyu_ane_same_set(&mapped, &map));
    map.entries[7] = map.entries[1];
    map.entries[1] = {103,6,0,2,0};
    ++mapped.program;
    assert(!muyu_ane_same_set(&mapped, &map));
    map.extra = 1;
    assert(!muyu_ane_map_order(&map, 7, ordered));
    map.extra = 0;
    for (auto bad : {MuyuAneMapEntry{0,6,0,2,0}, MuyuAneMapEntry{95,6,0,2,0},
                     MuyuAneMapEntry{103,5,0,2,0}, MuyuAneMapEntry{103,7,0,2,0},
                     MuyuAneMapEntry{103,6,0,1,0}, MuyuAneMapEntry{103,6,1,2,0},
                     MuyuAneMapEntry{103,6,0,2,1}}) {
        map.entries[1] = bad;
        assert(!muyu_ane_map_order(&map, 7, ordered));
    }
    map.entries[1] = {103,6,0,2,0};
    assert(!muyu_ane_map_order(&map, 6, ordered));
    static_assert(offsetof(MuyuAneMapRequestInfo, procedure) == 3092);
    map.procedure = 8;
    assert(!muyu_ane_map_order(&map, 7, ordered));
    map.procedure = 0;
    map.count = UINT32_MAX;
    assert(!muyu_ane_map_order(&map, 7, ordered));
    MuyuAneResident cache[MuyuAneSlots] = {};
    for (unsigned n = 1; n <= 16; ++n) {
        uint64_t h = (1ULL << 40) + (n-1)%4;
        unsigned i = muyu_ane_resident_slot(cache, h);
        assert(i < MuyuAneSlots && cache[i].handle != h);
        if (n > 3) assert(cache[i].used == n-3);
        cache[i] = {h, 100+n, n};
        assert(muyu_ane_resident_slot(cache, h) == i);
    }
    cache[1] = {};
    assert(muyu_ane_resident_slot(cache, 0) == 1);
    assert(muyu_ane_resident_slot(cache, cache[2].handle) == 2);
    cache[1] = {1, 2, 999};
    assert(muyu_ane_resident_slot(cache, 0) != 1);
    uint64_t ids[MuyuAneSlots] = {0x100000001ULL, 1, 0};
    assert(muyu_ane_find_program(ids, 0) == MuyuAneSlots);
    assert(muyu_ane_find_program(ids, 1) == 1);
    assert(muyu_ane_find_program(ids, 0x100000001ULL) == 0);
    ids[0] = 0;
    ids[2] = 0x200000001ULL;
    assert(muyu_ane_find_program(ids, 0x100000001ULL) == MuyuAneSlots);
    assert(muyu_ane_find_program(ids, 0x200000001ULL) == 2);
    assert(muyu_ane_find_program(ids, 1) == 1);
    static_assert(sizeof(MuyuAneBufferInfo) == 660);
    static_assert(offsetof(MuyuAneBufferInfo, name) == 44);
    static_assert(offsetof(MuyuAneBufferInfo, layout) == 556);
    static_assert(offsetof(MuyuAneProcedureInfo, inputs) == 0x600);
    static_assert(offsetof(MuyuAneProcedureInfo, outputs) == 0xa00);
    auto tableStorage = std::make_unique<MuyuAneProgramTable>();
    auto &table = *tableStorage;
    MuyuAneRegistration registration = {};
    assert(!muyu_ane_program_table(&table, &registration));
    registration.program = 42;
    registration.inputChannels = 64;
    registration.outputChannels = 10;
    assert(muyu_ane_program_table(&table, &registration));
    assert(table.input.bytes == 4096 && table.output.bytes == 640);
    assert(table.procedure.inputs == 1 && table.procedure.outputs == 1);
    assert(table.procedure.inputIndices[0] == 0 && table.procedure.outputIndices[0] == 0);
    MuyuAneBufferInfo plane = {};
    assert(muyu_ane_plane_info(&plane, 8, {6, 9}) && plane.bytes == 3072);
    const uint32_t dims[] = {5, 1, 8, 6, 9, 1};
    const uint64_t strides[] = {3072, 384, 64, 2, 3072};
    assert(!memcmp(plane.layout, dims, sizeof(dims)));
    assert(!memcmp(plane.layout + 44, strides, sizeof(strides)));
    assert(muyu_ane_typed_plane_info(&plane, 32, {64,64}, MuyuAneFP32) && plane.bytes == 524288);
    assert(muyu_ane_typed_plane_info(&plane, 64, {62,62}, MuyuAneFP32) && plane.bytes == 1015808);
    const uint32_t fp32Dims[] = {6, 1, 64, 62, 62, 1};
    const uint64_t fp32Strides[] = {1015808, 15872, 256, 4, 1015808};
    assert(!memcmp(plane.layout, fp32Dims, sizeof(fp32Dims)));
    assert(!memcmp(plane.layout + 44, fp32Strides, sizeof(fp32Strides)));
    assert(!muyu_ane_typed_plane_info(&plane, 64, {62,62}, 7));
    assert(muyu_ane_typed_plane_bytes(4096, {4,64}, MuyuAneFP32) == 4194304);
    assert(!muyu_ane_typed_plane_bytes(4096, {5,64}, MuyuAneFP32));
    assert(muyu_ane_plane_bytes(8, {6, 33}) == 6144);
    assert(muyu_ane_plane_bytes(4096, {8, 64}) == 4194304);
    assert(!muyu_ane_plane_bytes(4096, {9, 33}));
    assert(!muyu_ane_plane_bytes(8, {6, 65}));
    assert(muyu_ane_plane_info(&plane, 1, {256,512}) && plane.bytes == 262144);
    const uint64_t batchedStrides[] = {262144,262144,1024,2,262144};
    assert(!memcmp(plane.layout + 44, batchedStrides, sizeof(batchedStrides)));
    assert(muyu_ane_plane_bytes(1, {64,1024}) == 131072);
    assert(!muyu_ane_plane_bytes(1, {257,512}));
    assert(!muyu_ane_plane_bytes(2, {64,512}));
    assert(!muyu_ane_plane_bytes(1, {64,1056}));
    assert(!muyu_ane_plane_bytes(1, {64,511}));
    assert(muyu_ane_typed_plane_info(&plane, 1, {256,512}, MuyuAneFP32) && plane.bytes == 524288);
    const uint64_t floatStrides[] = {524288,524288,2048,4,524288};
    assert(!memcmp(plane.layout + 44, floatStrides, sizeof(floatStrides)));
    assert(muyu_ane_typed_plane_bytes(1, {64,1024}, MuyuAneFP32) == 262144);
    assert(!muyu_ane_typed_plane_bytes(1, {257,512}, MuyuAneFP32));
    assert(!muyu_ane_typed_plane_bytes(2, {64,512}, MuyuAneFP32));
    assert(!muyu_ane_typed_plane_bytes(1, {64,1056}, MuyuAneFP32));
    assert(muyu_ane_typed_plane_bytes(1, {256,784}, MuyuAneFP16) == 256*1600);
    assert(muyu_ane_typed_plane_bytes(1, {256,784}, MuyuAneFP32) == 256*3136);
    assert(!muyu_ane_typed_plane_bytes(2, {256,784}, MuyuAneFP16));
    assert(!muyu_ane_typed_plane_bytes(1, {256,783}, MuyuAneFP16));
    assert(!muyu_ane_typed_plane_bytes(1, {64,511}, MuyuAneFP32));
    assert(!muyu_ane_typed_plane_bytes(1, {64,512}, 7));
    assert(!muyu_ane_plane_bytes(1, {1, UINT32_MAX}));
    assert(!muyu_ane_plane_bytes(0, {1, 1}));
    assert(!muyu_ane_plane_bytes(4096, {17, 1}));
    assert(!muyu_ane_plane_bytes(1, {UINT32_MAX, 1}));
    assert(muyu_ane_plane_bytes(4096, {16, 32}) == 4194304);
    MuyuAneAutoJob load = {};
    load.job.sequence = 7;
    memset(load.key, 'A', sizeof(load.key));
    MuyuAneLoadedInfo reply = {7, registration, {"features", "logits@output", "net"}};
    memcpy(reply.model.key, load.key, sizeof(load.key));
    assert(muyu_ane_load_valid(&load, &reply));
    ++load.job.sequence;
    assert(!muyu_ane_load_valid(&load, &reply));
    --load.job.sequence;
    load.key[63] = 'B';
    assert(!muyu_ane_load_valid(&load, &reply));
    load.key[63] = 'A';
    load.job.program = 42;
    assert(!muyu_ane_load_valid(&load, &reply));
    load.job.program = 0;
    reply.model.inputChannels = 4097;
    assert(!muyu_ane_load_valid(&load, &reply));
    reply.model.inputChannels = 64;
    reply.model.outputChannels = 0;
    assert(!muyu_ane_load_valid(&load, &reply));
    reply.model.outputChannels = 10;
    assert(muyu_ane_load_valid(&load, &reply));
    memset(reply.names.input, 'x', sizeof(reply.names.input));
    assert(!muyu_ane_load_valid(&load, &reply));
    registration.outputChannels = 4097;
    assert(!muyu_ane_program_table(&table, &registration));
    static uint8_t args[MuyuAneCreateBytes] = {};
    const char prefix[] = "/Library/Caches/com.apple.aned/26C5035r/ModelAssetsCache/test_client/";
    char *path = reinterpret_cast<char *>(args + MuyuAneCreatePath);
    memcpy(path, prefix, sizeof(prefix) - 1);
    char *model = path + sizeof(prefix) - 1;
    memset(model, 'A', 64);
    model[64] = '/';
    memset(model + 65, 'B', 64);
    memcpy(model + 129, "/model.hwx", 11);
    char key[64];
    assert(muyu_ane_model_key(args, sizeof(args), key));
    assert(!memcmp(key, model, sizeof(key)));
    assert(!muyu_ane_model_key(args, sizeof(args) - 1, key));
    model[63] = 'C';
    assert(muyu_ane_model_key(args, sizeof(args), key) && key[63] == 'C');
    for (unsigned n : {0u, 63u, 64u, 65u, 128u, 129u, 138u, 139u}) {
        char saved = model[n];
        model[n] = '!';
        assert(!muyu_ane_model_key(args, sizeof(args), key));
        model[n] = saved;
    }
    memset(path, 'A', sizeof(args) - MuyuAneCreatePath);
    memcpy(path, prefix, sizeof(prefix) - 1);
    assert(!muyu_ane_model_key(args, sizeof(args), key));
    printf("[OK] test_ane_program_key\n");
}

static void test_ane_frame()
{
    static_assert(sizeof(MuyuAneCreateRequest) == 32);
    MuyuAneCreateRequest req{4096, 4096, 8192, 700000};
    assert(muyu_ane_create_ranges_valid(&req));
    req.inputBytes++;
    assert(!muyu_ane_create_ranges_valid(&req));
    req.inputBytes = 4096;
    req.output = UINT64_MAX - 700;
    assert(!muyu_ane_create_ranges_valid(&req));
    req.output = 8192;
    req.outputBytes = 1048577;
    assert(!muyu_ane_create_ranges_valid(&req));
    req.outputBytes = 0;
    assert(!muyu_ane_create_ranges_valid(&req));
    static_assert(sizeof(MuyuAneFrame) == 0xc38);
    static_assert(offsetof(MuyuAneFrame, surfaces) == 0x24);
    static_assert(offsetof(MuyuAneFrame, symbols) == 0x420);
    static_assert(offsetof(MuyuAneFrame, outputs) == 0x81c);
    static_assert(offsetof(MuyuAneFrame, events) == 0xc30);
    static MuyuAneFrame frame{};
    assert(!muyu_ane_frame_valid(nullptr));
    assert(!muyu_ane_frame_valid(&frame));
    frame.program = 42;
    frame.inputs = frame.outputs = 1;
    frame.surfaces[0] = 2;
    frame.surfaces[1] = 3;
    assert(muyu_ane_frame_valid(&frame));
    frame.events = 1;
    assert(!muyu_ane_frame_valid(&frame));
    frame.events = 0;
    frame.inputs = 2;
    assert(!muyu_ane_frame_valid(&frame));
    frame.inputs = 1;
    frame.surfaces[1] = 2;
    assert(!muyu_ane_frame_valid(&frame));
    printf("[OK] test_ane_frame\n");
}

int main()
{
    assert(muyu_cdsp_init_mem_bytes(65536u, 0u) == 2u * 1024u * 1024u);
    assert(muyu_cdsp_init_mem_bytes(1306416u, 0u) == 5u * 1024u * 1024u);
    assert(muyu_cdsp_init_mem_bytes(MUYU_CDSP_MAX_SHELL_BYTES, 0u) == MUYU_CDSP_MAX_INIT_MEM_BYTES);
    assert(muyu_cdsp_init_mem_bytes(1306416u, 4194304u) == 4194304u);
    test_image_job();
    test_tensor_pair_delivery();
    test_ane_traffic();
    test_orientation_procedures();
    test_ane_admission();
    test_ane_program_key();
    test_ane_frame();
    test_sm8635_live_board_truth_and_fail_closed();
    test_board_fail_closed();
    test_mxc_preservation_policy();
    test_vpu_boot_ordering_gate();
    test_fastrpc_context_buffer_invoke_lifecycle();
    test_smmu_iova_and_coherency();
    test_boot_config_disabled_noop_and_vpu_parser();
    test_pas_bringup_and_failure_rollback();
    test_userclient_abi_dispatch_and_bounds();
    test_userclient_cross_client_isolation_and_exit_teardown();
    test_qmp_load_state_and_smem_crash_contract();
    test_smmu_smr_collision_and_nsp_wake_sleep_helper();
    test_perf_vote_ctx_guard_and_teardown_release();
    test_concurrent_invoke_ctrlva_serialization_and_teardown_wait();
    test_ctrl_desc_rollback_and_sleep_client_invalidation();
    test_smq_v2_pd_ctx_and_mapped_offset_packing();
    test_fastrpc_control_packets_and_dsp_caps_query();
    test_userclient_wire_attach_create_memmap_and_rollback();
    printf("ALL MUYU CDSP CLEAN-ROOM HOST TESTS PASSED!\n");
    return 0;
}
