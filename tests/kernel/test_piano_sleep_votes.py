#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the post-series sysctl report and its host reader together."""
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile


def run(arm64: Path):
    pm = (arm64 / "piano_pm.c").read_text()
    control = pm[pm.index("#define PIANO_RSC_CMD_WAIT_FOR_CMPL"):pm.index("/* Read back APPS DRV2")]
    sample = pm[pm.index("static void\npiano_rpmh_capture_snap_irqs_off"):
                pm.index("\tfor (uint32_t i = 0u; i < piano_rpmh_cache.count && piano_rpmh_snap.cache_count")]
    start = pm.index("static _Atomic uint32_t piano_votes_busy;")
    end = pm.index("static void\npiano_rpmh_log_tcs_snap", start)
    edges = pm[pm.index("/* No lookup, allocation"):pm.index("/* Only publish a completed wake")]
    edges = edges.replace('__builtin_arm_rsr64("CNTFRQ_EL0")', '19200000u')
    ack = pm[pm.index("kern_return_t\npiano_rpmh_set_adsp_handover(bool ready)"):
             pm.index("/* Preserve the original entry point for older drivers.")]
    programming = pm[pm.index("static void\npiano_rpmh_write_ctrl_tcs"):
                     pm.index("void\npiano_s2idle_set_display_quiesced")]
    plans = pm[pm.index("#define PIANO_MC0_ADDR"):
               pm.index("static struct piano_rpmh_suspend_snap piano_rpmh_snap;")]
    origin = pm[pm.index("static struct piano_rpmh_boot_active_cap piano_boot_active;"):
                pm.index("static uint32_t piano_rpmh_io_rd32(void *ctx, uint32_t off);")]
    source = r"""
#include <assert.h>
#include <stdio.h>
#include <stdatomic.h>
#include <string.h>
#include "piano_rpmh.h"
#include "piano_s2idle_policy.h"
#include "piano_pm_blockers.h"
#include "piano_sys_pm_vx.h"
#include "piano_sleep_trace.h"
#define os_atomic_cmpxchg(p, old, value, order) atomic_compare_exchange_strong(p, &(uint32_t){old}, value)
#define os_atomic_store(p, value, order) atomic_store(p, value)
static uint32_t piano_sleep_vx;
static uint32_t piano_sleep_rpmh_flush = 1;
static uint32_t piano_rpmh_flush_count, piano_rpmh_flush_busy, piano_rpmh_flush_err;
static uint32_t piano_rpmh_last_sleep_cmds, piano_rpmh_last_wake_cmds;
static bool piano_sleep_drv_trace;
static bool piano_sleep_fp_trace;
static bool piano_sleep_dsp_trace;
static bool piano_sleep_aop7;
static bool piano_sleep_mc0;
static void *piano_rsc_drv2;
static struct piano_rpmh_cache piano_rpmh_cache;
static struct piano_rpmh_suspend_snap piano_rpmh_snap;
static struct piano_ddr_stats_snap piano_ddr_stats_entry, piano_ddr_stats_wake;
static struct piano_sys_pm_vx_snap piano_sys_pm_vx_snap;
static uint32_t piano_vx_monitor, vx_reads;
static uint32_t vx_test[256];
static const volatile uint32_t *piano_sys_pm_vx;
static bool vx_change;
static uint32_t piano_sys_pm_vx_rd32(void *unused, uint32_t off) {
    assert(!unused && off < sizeof(vx_test) && !(off & 3u));
    ++vx_reads;
    return piano_sys_pm_vx[off / 4] + (vx_change && vx_reads == 512u);
}
typedef bool boolean_t;
#define FALSE false
static bool lock_ok;
static void piano_rpmh_ensure_init(void) {}
static bool piano_rpmh_lock_acquire(boolean_t *value) { *value = true; return lock_ok; }
static void piano_rpmh_lock_release(boolean_t value) { assert(value && lock_ok); }
#define piano_tcs_off piano_rpmh_tcs_off
#define piano_tcs_cmd_off piano_rpmh_tcs_cmd_off
static uint32_t piano_rpmh_ncpt = PIANO_RPMH_MAX_NCPT;
static uint32_t regs[PIANO_RPMH_DRV2_SIZE / 4];
static uint32_t reads;
static const volatile uint32_t *piano_smem;
static const volatile uint32_t *piano_rpmh_stats;
static struct piano_rpmh_stats_cache piano_rpmh_stats_cache;
static uint64_t piano_counter(void) { static uint64_t ticks; return ticks += 19200; }
#ifndef __unused
#define __unused __attribute__((unused))
#endif
static uint32_t piano_rsc_rd32(uint32_t offset) {
    assert(offset < sizeof(regs) && !(offset & 3u));
    ++reads;
    return regs[offset / 4];
}
uint32_t sm8750_rpmh_drv2_owner;
static unsigned stores;
static bool corrupt_sn2;
static void piano_rsc_wr32(uint32_t off, uint32_t value) {
    assert(!(off & 3u) && off >= piano_tcs_off(3,0) && off < piano_tcs_off(7,0));
    if (corrupt_sn2 && off == piano_tcs_cmd_off(5,4,PIANO_RSC_TCS_CMD_DATA)) {
        corrupt_sn2 = false;
        value ^= 1u;
    }
    regs[off/4]=value;
    ++stores;
}
static void piano_tcs_wr32_sync(uint32_t off, uint32_t value) {
    const bool mc0 = off==piano_tcs_cmd_off(3,0,PIANO_RSC_TCS_CMD_DATA);
    assert(mc0 || (off-piano_tcs_off(3,PIANO_RSC_TCS_CMD_ENABLE)) % PIANO_RSC_TCS_STRIDE == 0);
    piano_rsc_wr32(off,value);
}
""" + origin + programming + plans + ack + control + sample + "}\n" + edges + pm[start:end] + r"""
static void origin_test(void) {
    size_t used = 0;
    piano_boot_active.captured = true;
    piano_boot_active.count = 1;
    piano_boot_active.words[0] = (struct piano_rpmh_boot_active_word){2,15,0x50068,0x60000008};
    piano_initial_sets.enable[6] = 0x8000;
    piano_initial_sets.slots[3][15].addr = 0x30000;
    piano_initial_sets.slots[3][15].data = 4;
    piano_initial_sets.slots[0][0].addr = 0x50000;
    unsigned old_stores = stores;
    piano_origin_emit(&used);
    assert(strstr(piano_votes_text, "origin drv2=1 ncpt=16 retained=1\n"));
    assert(strstr(piano_votes_text, "origin-enable 6 0x8000\n"));
    assert(strstr(piano_votes_text, "origin-word 6 15 0x30000 0x4 "));
    assert(strstr(piano_votes_text, "origin-word 2 15 0x50068 0x60000008 "));
    assert(!strstr(piano_votes_text, "origin-word 3 ") && stores == old_stores);
    piano_votes_text[0] = 0;
}
static void mc0_test(void) {
    struct piano_rpmh_cache db = {0};
    struct piano_rpmh_flush_plan plan = {0};
    db.names[0] = (struct piano_rpmh_name){PIANO_MC0_ADDR,5,"MC0"};
    db.name_count = 1;
    plan.sleep[0].count = 16;
    plan.wake[0].count = 1;
    plan.sleep[0].cmds[0] = (struct piano_rpmh_cmd){PIANO_MC0_ADDR,PIANO_BCM_COMMIT_BIT,0};
    plan.wake[0].cmds[0] = (struct piano_rpmh_cmd){PIANO_MC0_ADDR,0x61285724,1};
    plan.wake[0].resp_req[0] = true;
    for (unsigned i = 0; i < 9; i++) {
        struct piano_rpmh_flush_plan bad = plan;
        db.names[0].name[2] = '0';
        switch (i) {
        case 0: bad.sleep[0].cmds[0].data |= 1; break;
        case 1: bad.sleep[0].cmds[0].addr++; break;
        case 2: bad.wake[0].cmds[0].data = 0x60000001; break;
        case 3: bad.wake[0].resp_req[0] = false; break;
        case 4: bad.sleep[0].resp_req[0] = true; break;
        case 5: bad.sleep[1].count = 1; bad.sleep[1].cmds[0].addr = PIANO_MC0_ADDR; break;
        case 6: bad.wake[1].count = 17; break;
        case 7: db.names[0].name[2] = '4'; break;
        case 8: bad.wake[0].cmds[0].addr++; break;
        }
        assert(!piano_mc0_plan(&db, &bad));
    }
    struct piano_rpmh_flush_plan ref = plan;
    piano_mc0.staged = piano_mc0_plan(&db, &plan);
    assert(piano_mc0.staged && piano_mc0.enable == 0xffff && piano_mc0.wake == 0x61285724);
    ref.sleep[0].cmds[0].data = 0x600007f2;
    assert(!memcmp(&ref, &plan, sizeof(plan)));
    const unsigned en = piano_tcs_off(3,PIANO_RSC_TCS_CMD_ENABLE)/4;
    const unsigned data = piano_tcs_cmd_off(3,0,PIANO_RSC_TCS_CMD_DATA)/4;
    regs[en] = 0xffff;
    regs[data] = 0x600007f2;
    regs[piano_tcs_cmd_off(3,0,PIANO_RSC_TCS_CMD_ADDR)/4] = PIANO_MC0_ADDR;
    regs[piano_tcs_cmd_off(3,0,PIANO_RSC_TCS_CMD_MSGID)/4] = 0x10008;
    piano_rsc_drv2 = regs;
    assert(!piano_mc0_restore() && !stores);
    regs[piano_tcs_off(3,PIANO_RSC_TCS_STATUS)/4] = 1;
    sm8750_rpmh_drv2_owner = 1;
    assert(!piano_mc0_restore() && !stores);
    sm8750_rpmh_drv2_owner = 0;
    regs[en] ^= 2;
    assert(!piano_mc0_restore() && !stores);
    regs[en] ^= 2;
    assert(piano_mc0_restore() && stores == 3 && regs[en] == 0xffff && regs[data] == PIANO_BCM_COMMIT_BIT);
    assert(!piano_mc0_restore() && stores == 3);
    memset(regs,0,sizeof(regs));
    piano_mc0 = (struct piano_mc0_result){0};
    piano_rsc_drv2 = NULL;
    reads = 0;
}
static void dcvs_test(void) {
    const struct piano_fp_state idle = {.addr={0x50058,0x5005c}, .vcd={0,1},
                                        .status=1, .idle=true, .resolved=true};
    const struct piano_rpmh_cache db = {.mmcx_addr=0x30080,
                                        .adsp_handover_done=true, .mmcx_sleep_released=true};
    struct piano_rpmh_flush_plan plan = {.total_sleep_cmds=21, .total_wake_cmds=13};
    plan.sleep[0].count=16;
    plan.sleep[0].cmds[0]=(struct piano_rpmh_cmd){PIANO_MC0_ADDR,PIANO_BCM_COMMIT_BIT,0};
    plan.sleep[1].count=5;
    plan.sleep[1].cmds[2].addr=db.mmcx_addr;
    plan.wake[0].count=13;
    assert(!piano_dcvs_plan(NULL, &db, &plan));
    for (unsigned i=0; i<21; ++i) {
        struct piano_fp_state fp=idle;
        struct piano_rpmh_cache c=db;
        struct piano_rpmh_flush_plan p=plan;
        switch (i) {
        case 0: fp.vcd[1]=0; break;
        case 1: fp.addr[0]=0x50000; break;
        case 2: fp.idle=false; break;
        case 3: fp.words=1; break;
        case 4: fp.cached=1; break;
        case 5: fp.owned=1; break;
        case 6: fp.boot=1; break;
        case 7: fp.control=1; break;
        case 8: fp.enable=1; break;
        case 9: fp.status=0; break;
        case 10: fp.resolved=false; break;
        case 11: c.adsp_handover_done=false; break;
        case 12: c.mmcx_sleep_released=false; break;
        case 13: p.wake[0].count=15; break;
        case 14: p.sleep[0].count=17; break;
        case 15: p.wake[1].count=1; break;
        case 16: p.sleep[1].cmds[0].addr=idle.addr[0]; break;
        case 17: p.wake[0].cmds[12].addr=idle.addr[1]; break;
        case 18: p.total_wake_cmds=12; break;
        case 19: p.sleep[1].cmds[2].data=6; break;
        case 20: p.sleep[0].cmds[0].data=0x600007f2; break;
        }
        struct piano_rpmh_flush_plan original=p;
        assert(!piano_dcvs_plan(&fp,&c,&p));
        assert(!memcmp(&original,&p,sizeof(p)));
    }
    struct piano_rpmh_flush_plan expected=plan;
    expected.sleep[1].count=7;
    expected.wake[0].count=15;
    expected.total_sleep_cmds=23;
    expected.total_wake_cmds=15;
    for (unsigned i=0; i<2; i++) {
        expected.sleep[1].cmds[5+i]=(struct piano_rpmh_cmd){idle.addr[i],0x60000000,0};
        expected.wake[0].cmds[13+i]=(struct piano_rpmh_cmd){idle.addr[i],0x60000001,1};
        expected.wake[0].resp_req[13+i]=true;
    }
    assert(piano_dcvs_plan(&idle,&db,&plan));
    assert(!piano_dcvs_plan(&idle,&db,&plan));
    assert(!memcmp(&expected,&plan,sizeof(plan)));
}
static void sn2_test(void) {
    static const uint32_t bcm[] = {0x50000,0x50004,0x50008,0x50010,0x50018,0x5001c,
        0x50028,0x50030,0x50038,0x5003c,0x50040,0x50044,0x50048,0x50068};
    static const uint32_t wake[] = {0x21285724,0x20800bff,0x20000001,0x20004001,0,
        UINT32_MAX,0x215d482f,0x20004001,UINT32_MAX,0x20004001,0x20004001,UINT32_MAX,
        UINT32_MAX,0x20000008};
    static const uint8_t vcd[] = {0,1,1,2,2,2,3,4,5,6,6,7,8,9};
    static const uint32_t arcs[] = {0x30000,0x30010,0x30020,0x30050,0x30060,0x30080,0x30090,0x300d0};
    static const uint32_t levels[] = {4,4,UINT32_MAX,UINT32_MAX,UINT32_MAX,6,UINT32_MAX,3};
    struct piano_rpmh_cache db = {.bcm_all_enabled=true,.adsp_handover_done=true,
                                  .mmcx_sleep_released=true,.mmcx_addr=0x30080};
    db.names[0]=(struct piano_rpmh_name){0x50018,5,"SN2"};
    db.names[1]=(struct piano_rpmh_name){0x50010,5,"SN0"};
    db.name_count=2;
    for (unsigned i=0;i<14;i++) {
        db.bcms[db.bcm_count++]=(struct piano_rpmh_bcm_meta){bcm[i],vcd[i],i==3,false};
        struct piano_rpmh_cache_entry *e=piano_rpmh_cache_get_or_add(&db,bcm[i],5);
        e->wake_val=wake[i]; e->sleep_val=0; e->bcm_withdraw=true;
    }
    for (unsigned i=0;i<8;i++) {
        struct piano_rpmh_cache_entry *e=piano_rpmh_cache_get_or_add(&db,arcs[i],3);
        e->wake_val=levels[i]; e->sleep_val=0; e->arc_withdraw=true;
    }
    memset(&piano_initial_sets,0,sizeof(piano_initial_sets));
    piano_boot_active.count=16;
    for (unsigned i=0;i<16;i++)
        piano_boot_active.words[i]=(struct piano_rpmh_boot_active_word){0,i,0x60000+i,0};
    piano_boot_active.words[3]=(struct piano_rpmh_boot_active_word){0,3,0x50018,0x213c44f0};
    piano_boot_active.words[4]=(struct piano_rpmh_boot_active_word){0,4,0x50010,0x613c44f0};
    piano_boot_active.words[7]=(struct piano_rpmh_boot_active_word){0,7,0x50018,0};
    piano_boot_active.words[8]=(struct piano_rpmh_boot_active_word){0,8,0x50010,0x60004001};
    assert(piano_rpmh_apply_boot_active_words(&db,&piano_boot_active)==2);
    assert(!db.entries[4].wake_val && db.entries[4].boot_word);
    for (unsigned i=0;i<11;i++) {
        struct piano_rpmh_cache bad=db;
        switch (i) {
        case 0: bad.bcms[4].keepalive=true; break;
        case 1: bad.bcms[4].fastpath_reserved=true; break;
        case 2: bad.bcms[4].vcd++; break;
        case 3: bad.names[0].name[2]='4'; break;
        case 4: bad.adsp_handover_done=false; break;
        case 5: bad.mmcx_sleep_released=false; break;
        case 6: bad.entries[4].wake_val=1; break;
        case 7: bad.entries[4].boot_word=false; break;
        case 8: assert(piano_rpmh_cache_update(&bad,PIANO_RPMH_STATE_ACTIVE,0x50018,0)); break;
        case 9: piano_initial_sets.enable[0]=1; break;
        case 10: piano_boot_active.words[3].data++; break;
        }
        assert(!piano_sn2_plan(&bad,&piano_sn2_trial));
        piano_initial_sets.enable[0]=0;
        piano_boot_active.words[3].data=0x213c44f0;
    }
    piano_rpmh_cache=db;
    piano_rsc_drv2=regs;
    regs[0]=0x30200;
    regs[PIANO_RSC_DRV_PRNT_CHLD_CFG/4]=0x800c8104;
    for(unsigned t=0;t<7;t++) regs[piano_tcs_off(t,PIANO_RSC_TCS_STATUS)/4]=1;
    for (unsigned flags=0;flags<16;flags++) {
        piano_sleep_sn2=!!(flags&8);
        piano_s2idle_set_ufs_quiesced(flags&1);
        piano_s2idle_set_usb_quiesced(flags&2);
        piano_sn2_begin(2,flags&4);
        assert(piano_sn2.requested==(flags==15));
        piano_sn2_begin(2,true);
        assert(!piano_sn2.requested && !piano_sn2.ready);
    }
    for (unsigned n=1;n<=4;n++) {
        bool expected=n==2 || n==3;
        piano_s2idle_set_ufs_quiesced(true);
        piano_s2idle_set_usb_quiesced(true);
        piano_sn2_begin(n,true);
        piano_rpmh_flush_irqs_off(true,false,NULL);
        assert(piano_sn2.requested==expected && piano_sn2.staged==expected && piano_sn2.checked==expected);
        assert(piano_rpmh_last_sleep_cmds==21+expected && piano_rpmh_last_wake_cmds==13+expected);
        assert(!memcmp(db.entries,piano_rpmh_cache.entries,sizeof(db.entries)));
        if (expected) {
            assert(piano_sn2_matches(&piano_sn2_trial));
            piano_sn2_restore();
            assert(piano_sn2.restored && piano_sn2_matches(&piano_sn2_normal));
        }
    }
    assert(!piano_rpmh_flush_err && !piano_sleep_sn2_blocked);
    piano_sleep_sn2=false;
    piano_sleep_a1noc=true;
    // Without diagnostic flags, require both providers anew on every
    // sleep, including the first. Restoring the baseline must not leave
    // an SN2 slot installed across a cancelled or partial power-down.
    for (unsigned n=1;n<=128;n++) {
        bool usb=n%4!=0;
        piano_s2idle_set_ufs_quiesced(true);
        piano_s2idle_set_usb_quiesced(usb);
        piano_sn2_begin(n,true);
        piano_rpmh_flush_irqs_off(true,false,NULL);
        assert(piano_sn2.checked==usb);
        if (usb) piano_sn2_restore();
        piano_a1noc_publish(n);
        assert(piano_a1noc_last==(((uint64_t)n<<32)|(usb?63u:1u)));
        assert(piano_sn2_matches(&piano_sn2_normal));
        assert(!memcmp(db.entries,piano_rpmh_cache.entries,sizeof(db.entries)));
    }
    piano_s2idle_set_ufs_quiesced(true);
    piano_s2idle_set_usb_quiesced(true);
    piano_sn2_begin(2,true);
    corrupt_sn2=true;
    piano_rpmh_flush_irqs_off(true,false,NULL);
    assert(!corrupt_sn2 && !piano_sn2.checked && piano_sn2.restored && piano_rpmh_flush_err==1);
    assert(piano_sn2_matches(&piano_sn2_normal));
    piano_s2idle_set_ufs_quiesced(true);
    piano_s2idle_set_usb_quiesced(true);
    piano_sn2_begin(3,true);
    assert(piano_sleep_sn2_blocked && piano_sn2.ready==3 && !piano_sn2.requested);
    piano_sleep_sn2_blocked=false;
    sm8750_rpmh_drv2_owner=1;
    unsigned old=stores;
    piano_sn2_begin(1,false);
    piano_sn2_restore();
    assert(stores==old && piano_sleep_sn2_blocked);
    sm8750_rpmh_drv2_owner=0;
    piano_sleep_a1noc=false;
    piano_sleep_sn2_blocked=false;
    memset(regs,0,sizeof(regs));
    memset(&piano_rpmh_cache,0,sizeof(piano_rpmh_cache));
    piano_rsc_drv2=NULL;
    reads=stores=0;
}
int main(void) {
    origin_test();
    mc0_test();
    dcvs_test();
    sn2_test();
    static char out[16384];
    assert(piano_sleep_votes_format(out, 0) == 0);
    piano_votes_publish(1);
    assert(piano_sleep_votes_format(out, sizeof(out)) == strlen("disabled"));
    piano_sleep_vx = 1;
    piano_sleep_votes_format(out, sizeof(out));
    assert(!strcmp(out, "no completed suspend"));
    piano_sleep_dsp_trace = true;
    piano_trace_prepare();
    assert(!piano_dsp_nrows && !piano_dsp_map.clients && !piano_dsp_map.event);
    piano_dsp_sample(true);
    piano_dsp_sample(false);
    assert(piano_dsp_nrows == 1 && !piano_dsp_rows[0].q6_valid);
    for (unsigned i = 1; i < PIANO_DSP_ROWS + 2; ++i) {
        piano_dsp_rows[piano_dsp_nrows - 1].tick -= 4u * 19200000u;
        piano_dsp_sample(false);
    }
    assert(piano_dsp_nrows == PIANO_DSP_ROWS - 1);
    piano_dsp_sample(true);
    assert(piano_dsp_nrows == PIANO_DSP_ROWS);
    size_t test_used = 0;
    piano_dsp_emit(&test_used);
    assert(strstr(piano_votes_text, "q6-event 15 unavailable"));
    piano_votes_text[0] = 0;
    piano_sleep_dsp_trace = false;
    assert(piano_rpmh_set_adsp_handover(true) == KERN_FAILURE);
    piano_rsc_drv2 = out;
    assert(piano_rpmh_set_adsp_handover(true) == KERN_OPERATION_TIMED_OUT);
    assert(!piano_rpmh_cache.adsp_handover_done);
    lock_ok = true;
    assert(!piano_rpmh_set_adsp_handover(true) && piano_rpmh_cache.adsp_handover_done);
    assert(piano_rpmh_cache.dirty);
    piano_rpmh_cache.dirty = false;
    assert(!piano_rpmh_set_adsp_handover(true) && !piano_rpmh_cache.dirty);
    assert(!piano_rpmh_set_adsp_handover(false) && piano_rpmh_cache.dirty);
    assert(!piano_rpmh_cache.adsp_handover_done);
    piano_sleep_vx = 0;
    piano_trace_prepare();
    piano_trace_sample(false);
    piano_rpmh_capture_snap_irqs_off();
    assert(reads == 5);
    piano_sleep_vx = 1;
    regs[piano_tcs_off(3, PIANO_RSC_TCS_CMD_ENABLE)/4] = 3;
    regs[piano_tcs_off(3, PIANO_RSC_CMD_WAIT_FOR_CMPL)/4] = 2;
    regs[piano_tcs_cmd_off(3, 0, PIANO_RSC_TCS_CMD_MSGID)/4] = 0x10108;
    piano_rpmh_capture_snap_irqs_off();
    assert(piano_vote_controls[3].enable == 3 && piano_vote_controls[3].wait == 2);
    assert(piano_vote_controls[3].response == 1 && piano_vote_controls[3].invalid == 2);
    memset(regs, 0, sizeof(regs));
    piano_rpmh_capture_snap_irqs_off();
    assert(piano_vote_controls[3].invalid == 0 && piano_vote_controls[3].response == 0);
    piano_vote_controls[3].enable = 0xffff;
    piano_vote_controls[4].enable = 0x1f;
    regs[piano_tcs_off(3, PIANO_RSC_TCS_CMD_ENABLE)/4] = 0xffff;
    regs[piano_tcs_off(4, PIANO_RSC_TCS_CMD_ENABLE)/4] = 0x1f;
    piano_trace_prepare();
    strcpy(piano_vote_smem[0][0], "adsp 123/4.000s*");
    strcpy(piano_vote_smem[1][0], "adsp 125/5.100s");
    strcpy(piano_vote_loop, "loop polls=10 ipis=2 spurious=0 ipcc=4");
    piano_rpmh_snap.sleep_count = 21;
    for (unsigned i = 0; i < 21; ++i) {
        piano_rpmh_snap.sleep_slots[i] = (struct piano_rpmh_tcs_slot_snap){
            3 + i/16, i%16, 0x50000u + i*4u, 0x40000000u};
    }
    piano_rpmh_snap.sleep_slots[20].addr = 0x30080;
    piano_rpmh_snap.sleep_slots[20].data = 6;
    for (unsigned i = 0; i < 21; ++i) {
        const struct piano_rpmh_tcs_slot_snap *slot = &piano_rpmh_snap.sleep_slots[i];
        regs[piano_tcs_cmd_off(slot->tcs,slot->cmd,PIANO_RSC_TCS_CMD_ADDR)/4] = slot->addr;
        regs[piano_tcs_cmd_off(slot->tcs,slot->cmd,PIANO_RSC_TCS_CMD_DATA)/4] = slot->data;
        regs[piano_tcs_cmd_off(slot->tcs,slot->cmd,PIANO_RSC_TCS_CMD_MSGID)/4] = 0x10008;
    }
    regs[piano_tcs_cmd_off(3,1,PIANO_RSC_TCS_CMD_STATUS)/4] = 0x10100;
    piano_sys_pm_vx = vx_test;
    piano_trace_sample(false);
    assert(!vx_reads);
    piano_vx_monitor = 1;
    vx_change = true;
    piano_trace_sample(false);
    assert(vx_reads == 512 && !piano_trace[0].vx_valid);
    vx_change = false;
    vx_reads = 0;
    piano_trace_sample(false);
    regs[0] = 0x30200;
    regs[3] = 0x80008000;
    static uint32_t events[PIANO_AOP_ROWS*4];
    assert(piano_aop_tag(0x5f435352, 0x4445454e) == 0);
    assert(piano_aop_tag(0, 0) == PIANO_AOP_TAGS);
    piano_aop_scan(true);
    assert(!piano_power_events.valid);
    piano_aop7 = events;
    piano_aop_scan(true);
    assert(!piano_power_events.valid);
    memset(events, 0xff, sizeof(events));
    piano_aop_scan(true);
    assert(!piano_power_events.valid);
    memset(events, 0, sizeof(events));
    events[0] = 42;
    memcpy(&events[1], "IDLE_CHK", 8);
    events[58*4] = 700;
    memcpy(&events[58*4+1], "RSC_NEED", 8);
    events[58*4+3] = 0x40100;
    piano_aop_scan(true);
    assert(piano_power_events.valid && piano_power_events.known == 2);
    assert(piano_power_events.prior_count == 1 && !piano_power_events.saved);
    events[4] = (uint32_t)piano_power_events.start + 5;
    memcpy(&events[5], "RSC_NEED", 8);
    events[7] = 0x60000;
    events[8] = events[4] + 1;
    events[9] = 0xff;
    events[12] = 1;
    memcpy(&events[13], "DDR  OFF", 8);
    events[16] = events[4] + 2;
    memcpy(&events[17], "UNKNOWN!", 8);
    piano_aop_scan(false);
    assert(piano_power_events.saved == 1 && piano_power_events.torn == 1);
    assert(piano_power_events.outside == 1 && piano_power_events.events[0].value == 0x60000);
    memcpy(&events[9], "DDR  OFF", 8);
    piano_aop_scan(false);
    assert(piano_power_events.saved == 2 && piano_power_events.counts[5] == 1);
    assert(piano_power_events.events[1].time == 6 && piano_power_events.events[1].tag == 5);
    piano_sleep_aop7 = true;
    piano_sleep_drv_trace = true;
    piano_channel_start(&piano_drv_trace, piano_rsc_rd32);
    vx_test[0] = 0x1fccu;
    vx_test[255] = 0x12345678u;
    regs[piano_tcs_cmd_off(3,0,PIANO_RSC_TCS_CMD_STATUS)/4] = 0x10100;
    regs[0x494/4] = 3;
    piano_channel_sample(&piano_drv_trace, piano_rsc_rd32, false);
    piano_channel_sample(&piano_drv_trace, piano_rsc_rd32, true);
    piano_trace_sample(true);
    assert(vx_reads == 1024 && piano_trace[0].vx_valid && piano_trace[1].vx_valid);
    piano_rpmh_snap.fast_count = 1;
    piano_rpmh_snap.fast_slots[0] = (struct piano_rpmh_tcs_slot_snap){7, 0, 0x50008, 0x60004001};
    piano_votes_publish(3);
    piano_votes_busy = 1;
    piano_votes_publish(4);
    piano_sleep_votes_format(out, sizeof(out));
    assert(!strcmp(out, "busy"));
    piano_votes_busy = 0;
    assert(piano_sleep_votes_format(out, 4) == 3 && out[3] == 0);
    piano_sleep_votes_format(out, sizeof(out));
    assert(!strncmp(out,"suspend=3 ",10));
    assert(strstr(out, "smem entry adsp 123/4.000s*") && strstr(out, "smem wake adsp 125/5.100s"));
    assert(strstr(out, "adsp-at-park accepted=0"));
    assert(!strstr(out, "origin drv2="));
    assert(strstr(out, "loop polls=10") && strstr(out, "tcs3 enable=0xffff"));
    assert(strstr(out, "fresh=0x1 retained=0x2 unknown=0xfffe"));
    assert(strstr(out, "drv2-channel valid=1 id=0x30200 cfg=0x80008000 samples=3 returns=1"));
    assert(strstr(out, "drv2-bank tcs3 en=0xffff changed=0 bad=0 issue=0x1 complete=0x1"));
    assert(strstr(out, "aop7-ev 5 0 0x60000") && strstr(out, "aop7-ev 6 5 0"));
    assert(strstr(out, "aop7-prior 1\naop7-old 58 700 0 0x40100\n"));
    assert(!strstr(out, "UNKNOWN!"));
    assert(strstr(out, "vx-window entry 000 00000000 ") && strstr(out, "vx-window wake 000 00001fcc "));
    assert(strstr(out, "vx-window wake 240 ") && strstr(out, " 12345678\n"));
    puts(out);
    piano_sys_pm_vx = NULL;
    piano_trace_sample(true);
    assert(vx_reads == 1024 && !piano_trace[1].vx_valid);
    piano_votes_publish(4);
    piano_sleep_votes_format(out, sizeof(out));
    assert(strstr(out, "vx-window wake unavailable") && !strstr(out, "vx-window wake 240 "));
    size_t used = sizeof(piano_votes_text) - 3;
    piano_votes_append(&used, "oversize");
    assert(used == sizeof(piano_votes_text));
    piano_votes_append(&used, "end");
}
"""
    with tempfile.TemporaryDirectory() as temp:
        exe = Path(temp) / "check"
        subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", "-I", str(arm64), "-x", "c", "-", "-o", exe],
                       input=source, text=True, check=True)
        data = subprocess.check_output([exe], text=True)
    reader = Path(__file__).resolve().parents[2] / "tools/lab/bench/check-sleep.py"
    summary = runpy.run_path(str(reader))["vote_summary"]
    result = summary(data, "suspends 3", require_trace=True, require_sleep_done=True)
    assert "0x30080)=0x6" in result and "0x50008)=0x60004001" in result
    assert "0x40000000" not in result
    assert "sleep=new wake=new" in result and "commit=1 payload=0x0 issue-edge=1 completion-edge=1" in result
    sticky = data.replace("rise=0x3", "rise=0").replace("trigger=0 done=0 ", "trigger=0 done=0x3 ")
    assert "sleep=pre-existing wake=pre-existing" in summary(sticky, "suspends 3")
    try:
        summary(sticky, "suspends 3", require_sleep_done=True)
    except ValueError as error:
        assert "pre-existing" in str(error)
    else:
        raise AssertionError("accepted an old channel completion")
    for bad in (data.replace("suspend=3", "suspend=2"), data.replace("\nend\n", ""),
                data.replace("tcs3[1]", "tcs3[0]"), data.replace("(21.0)", "(22.0)"),
                data.replace("tcs7[0]", "tcs6[0]"), data.replace("samples=3", "samples=4"),
                data.replace("rise=0x3", "rise=0x2"), data.replace("valid=1 id=", "valid=0 id="),
                data.replace("changed=0 bad=0", "changed=0 bad=1"), data.replace("over=0", "over=1"),
                data.replace("drv2-bank tcs4", "drv2-bank tcs3")):
        assert bad != data
        try:
            summary(bad, "suspends 3")
        except ValueError:
            continue
        raise AssertionError("accepted incomplete or stale report")
    print("sleep votes: kernel report and reader passed")


if __name__ == "__main__":
    run(Path(sys.argv[1]).resolve())
