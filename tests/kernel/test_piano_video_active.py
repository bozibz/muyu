#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the video adapter and the post-series XNU ACTIVE code together."""
from pathlib import Path
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[2]
VIDEO = ROOT / "drivers/soc/video/PianoVideo"


def run(arm64):
    pm = (arm64 / "piano_pm.c").read_text()
    kernel = pm[pm.index("static kern_return_t\npiano_rpmh_amc_send_chunk_locked("):
                pm.index("kern_return_t\npiano_rpmh_write(uint32_t state,")]
    cpp = (VIDEO / "PianoVideo.cpp").read_text()
    abi = cpp[cpp.index("struct piano_rpmh_cmd {"):cpp.index("extern volatile uint32_t sm8750_mm_votes_owner")]
    adapter = cpp[cpp.index("  int orderedActive("):cpp.index("  bool smmuLock(bool take)")]
    c = r"""
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "piano_rpmh.h"
typedef bool boolean_t;
#define FALSE false
static struct piano_rpmh_cache piano_rpmh_cache;
static bool piano_rpmh_tcs_stuck[3], piano_rpmh_first_logged, piano_rpmh_first_ok;
static uint32_t piano_rpmh_ncpt=16, piano_rpmh_tx_count, piano_rpmh_tx_err, piano_rpmh_max_waited_us;
static uint32_t piano_rpmh_first_tcs, piano_rpmh_first_addr, piano_rpmh_first_data;
static uint32_t piano_rpmh_first_rb_addr, piano_rpmh_first_rb_data;
static uint32_t piano_rpmh_first_waited_us, piano_rpmh_first_cmd_status;
static uint32_t reg[0x10000/4], elapsed, due, triggers, lock_count, bad, on_trigger, selected;
static bool held;
static void *piano_rsc_drv2 = reg;
#define BASE PIANO_RPMH_TCS_OFFSET
#define ST (BASE+PIANO_RSC_IRQ_STATUS)
#define EN (BASE+PIANO_RSC_IRQ_ENABLE)
#define T(t,r) piano_rpmh_tcs_off(t, PIANO_RSC_TCS_##r)
#define CMD(t,c,r) piano_rpmh_tcs_cmd_off(t,c,PIANO_RSC_TCS_CMD_##r)
#define REG(o) reg[(o)/4]
static void piano_rpmh_ensure_init(void) {}
static bool piano_rpmh_lock_acquire(bool *saved) {
    assert(!held); *saved=true; ++lock_count;
    if (bad == 6) return false;
    held=true; return true;
}
static void piano_rpmh_lock_release(bool saved) {assert(held && saved); held=false;}
static uint32_t piano_rpmh_io_rd32(void *ctx,uint32_t off) {
    assert(!ctx && held && off < sizeof(reg) && !(off&3));
    if (bad==1 && off==CMD(0,1,DATA)) return REG(off)^1;
    if (bad==2 && off==T(0,WAIT) && REG(off)) return 0;
    if (bad==3 && off==ST && triggers) return UINT32_MAX;
    return REG(off);
}
static void piano_rpmh_io_wr32(void *ctx,uint32_t off,uint32_t value) {
    assert(!ctx && held && off < sizeof(reg) && !(off&3));
    if (off==BASE+PIANO_RSC_IRQ_CLEAR) {
        if (bad!=4) REG(ST)&=~value;
        return;
    }
    REG(off)=value;
    for (unsigned t=0;t<3;++t) {
        if (off==T(t,CMD_ENABLE) && value && bad==5) REG(ST)|=1u<<t;
        if (off==T(t,CONTROL) && (value&PIANO_RSC_TCS_AMC_TRIGGER)) {
            selected=t;
            on_trigger=REG(T(t,WAIT));
            assert(REG(EN)&(1u<<t));
            ++triggers;
        }
    }
}
static void piano_rpmh_io_delay_us(void *ctx,uint32_t us) {
    assert(!ctx && held); elapsed+=us;
    if (triggers && due && elapsed>=due) REG(ST)|=1u<<selected;
}
""" + kernel + r"""
void setup(unsigned latency,unsigned retained,unsigned failure) {
    assert(!held);
    memset(reg,0,sizeof reg);
    memset(&piano_rpmh_cache,0,sizeof piano_rpmh_cache);
    memset(piano_rpmh_tcs_stuck,0,sizeof piano_rpmh_tcs_stuck);
    elapsed=triggers=lock_count=on_trigger=piano_rpmh_tx_count=0;
    selected=~0u; due=latency; bad=failure;
    REG(0)=0x30000; REG(12)=(16u<<27)|(8u<<12);
    REG(EN)=0x80u;
    for(unsigned i=0;i<3;i++) {
        REG(T(i,STATUS))=1;
        REG(CMD(i,0,STATUS))=REG(CMD(i,1,STATUS))=retained?0x10100:0;
    }
    piano_rpmh_cache.proxies[0].addr=0x30080;
    piano_rpmh_cache.proxies[0].level=9;
    if (bad==7) {REG(ST)=1; REG(T(1,WAIT))=3;}
}
void verify(bool success) {
    assert(!held && lock_count==1 && REG(EN)==0x80);
    assert(piano_rpmh_tx_count==(success?2:0));
    assert(piano_rpmh_own_vote(&piano_rpmh_cache,0x30080)==(success?2u:0u));
    if(bad==1 || bad==2 || bad==5 || bad==6) {assert(!triggers);return;}
    assert(triggers==1 && on_trigger==3 && selected==(bad==7?2u:0u));
    assert(REG(CMD(selected,1,DATA))==9);
    assert(REG(CMD(selected,0,MSGID))==0x10108 && REG(CMD(selected,1,MSGID))==0x10108);
    if(!due || bad==3) {
        assert(elapsed==100000 && piano_rpmh_tcs_stuck[selected]);
        assert(REG(T(selected,CONTROL))&PIANO_RSC_TCS_AMC_TRIGGER);
    } else {
        assert(elapsed==due && !REG(T(selected,CONTROL)) && !REG(T(selected,CMD_ENABLE)));
        assert(!REG(T(selected,WAIT)));
        if(bad==4) assert(piano_rpmh_tcs_stuck[selected]);
    }
    if(bad==7) assert(REG(ST)==1 && REG(T(1,WAIT))==3);
}
"""
    test = r"""
#include <cassert>
#include <cstdio>
#include "VideoRpmh.h"
using namespace pianovideo;
using kern_return_t=int;
constexpr int KERN_SUCCESS=0;
extern "C" {
void setup(unsigned,unsigned,unsigned);
void verify(bool);
""" + abi + r"""
}
static void note(const char *,...) {}
struct Hardware {
    uint32_t words[SM8750_MM_WORDS]={}, lock=0;
    volatile uint32_t *mmWords(){return words;}
    volatile uint32_t *mmLock(){return &lock;}
    void sleepMs(unsigned){assert(false);}
    void note(const char *,...) {}
""" + adapter + r"""
};
struct TestOps {Hardware hw;};
int main(){
    for(unsigned old=0;old<2;++old) for(unsigned delay: {500u,3000u,0u}) {
        for(unsigned fault=0;fault<=7;++fault) {
            setup(delay,old,fault);
            TestOps ops{};
            rpmh::Resources res{};
            res.error=0;
            res.mxc.addr=0x300a0;res.mmcx.addr=0x30080;
            for(auto *arc:{&res.mxc,&res.mmcx}) {
                arc->count=3;arc->vlvl[0]=0;arc->vlvl[1]=0x80;arc->vlvl[2]=0x140;
            }
            rpmh::Votes votes;
            const bool ok=delay && (fault==0 || fault==7);
            assert((rpmh::railsUp(ops,res,votes,0x80,0x140)==kOk)==ok);
            verify(ok);
            assert(!ops.hw.lock);
            assert(ops.hw.words[SM8750_MM_SENT_VALID]==(ok?3u:0u));
            assert(sm8750_mm_need(&votes.mm,SM8750_MM_MMCX,SM8750_MM_VIDEO)==(ok?0x140u:0u));
        }
    }
    puts("Video to XNU: 48 ordered ACTIVE, IRQ, proxy, readback and timeout cases passed");
}
"""
    with tempfile.TemporaryDirectory() as temp:
        obj, exe = Path(temp) / "kernel.o", Path(temp) / "video"
        flags = ["-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
        subprocess.run(["clang", "-std=c11", *flags, "-I", arm64, "-x", "c", "-c", "-", "-o", obj],
                       input=c, text=True, check=True)
        subprocess.run(["clang++", "-std=c++20", *flags, "-I", ROOT / "drivers/common/include",
                        "-I", VIDEO, "-include", "initializer_list", "-x", "c++", "-", "-x", "none",
                        obj, "-o", exe], input=test, text=True, check=True)
        subprocess.run([exe], check=True)


if __name__ == "__main__":
    run(Path(sys.argv[1]))
