/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoSmmuContext.h"
#include <IOKit/IOLib.h>
IOReturn NativeAdrenoSmmuContext::prepare(NativeAdrenoTablePages *tables,unsigned upper,uint64_t iova,
    uint64_t bytes,size_t leaf_budget,unsigned bank,unsigned asid,unsigned poll_budget,unsigned output_bits,unsigned input_bits)
{
    if(prepared_ || poisoned_)return kIOReturnBusy;
    if(!tables || upper>1 || !bytes || (iova&4095) || !leaf_budget || input_bits<32 || input_bits>48 ||
        bank>63 || asid>0xffff || !poll_budget || poll_budget>4096)
        return kIOReturnBadArgument;
    const IOReturn prepared=NativeAdrenoPrepareSmmuMemory(tables,input_bits,output_bits,iova,bytes,upper,leaf_budget,
        &arena_,&state_,&visibility_);
    if(prepared!=kIOReturnSuccess)return prepared==kIOReturnNoResources?prepared:kIOReturnBadArgument;
    /* The adreno SMMU node is dma-coherent at the pinned tree, so table walks are inner write-back. */
    config_=(ArmSmmu4KContextConfig){.lower=upper?nullptr:&arena_.config,.upper=upper?&arena_.config:nullptr,
        .lower_tables=upper?nullptr:&state_.tables,.upper_tables=upper?&state_.tables:nullptr,.id0=0,.id2=0,
        .asid=asid,.coherent_walk=1,.stall_on_fault=0,.continue_after_fault=1};
    tables_=tables;bank_=bank;poll_budget_=poll_budget;prepared_=true;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSmmuContext::program(const ArmSmmu4KIo *io)
{
    if(!prepared_ || programmed_ || poisoned_ || !io)return kIOReturnBadArgument;
    const ArmSmmu4KStatus status=ArmSmmu4KProgramDisabledContext(io,bank_,&config_,
        poll_budget_,&program_);
    program_status_=status;
    if(status!=ArmSmmu4KSuccess) {poisoned_=true;return kIOReturnIOError;}
    io_=*io;programmed_=true;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSmmuContext::attach(const ArmSmmu4KStream *routes,size_t count)
{
    if(!programmed_ || attached_ || poisoned_ || !routes || !count || count>8)
        return kIOReturnBadArgument;
    const ArmSmmu4KStatus status=ArmSmmu4KAttachStreams(&io_,&streams_,routes,count,
        bank_,&config_,&routes_);
    attach_status_=status;
    if(status!=ArmSmmu4KSuccess) {poisoned_=true;return kIOReturnIOError;}
    attached_=true;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSmmuContext::observe() const
{
    if(!programmed_ || poisoned_)return kIOReturnBadArgument;
    ArmSmmu4KProgramResult result{};
    return ArmSmmu4KObserveOwnedContext(&io_,bank_,&config_,&result)==ArmSmmu4KSuccess?
        kIOReturnSuccess:kIOReturnIOError;
}
IOReturn NativeAdrenoSmmuContext::disable()
{
    if(!attached_ || poisoned_)return kIOReturnBadArgument;
    ArmSmmu4KProgramResult result{};
    if(ArmSmmu4KDisableOwnedContext(&io_,bank_,&config_,poll_budget_,&result)!=ArmSmmu4KSuccess) {
        poisoned_=true;
        return kIOReturnIOError;
    }
    attached_=false;programmed_=false;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSmmuContext::reprogramAfterCollapse(NativeAdrenoSmmuCollapseDiag *diagOut)
{
    NativeAdrenoSmmuCollapseDiag diag{};
    auto finish=[&](IOReturn rc) {
        if(diagOut)*diagOut=diag;
        return rc;
    };
    if(!prepared_ || !attached_ || poisoned_ || !io_.read32 || !io_.write32 || !io_.barrier)
        return finish(kIOReturnNotReady);
    const ArmSmmu4KStreamState saved_streams=streams_;
    if(!saved_streams.count || saved_streams.count>8)return finish(kIOReturnNotReady);
    const unsigned saved_switched=config_.ttbr0_switched;
    ArmSmmu4KProgramResult prog{};
    ArmSmmu4KStreamResult obs{};
    if(ArmSmmu4KObserveOwnedContext(&io_,bank_,&config_,&prog)==ArmSmmu4KSuccess &&
       ArmSmmu4KObserveOwnedStreams(&io_,&streams_,&config_,&obs)==ArmSmmu4KSuccess) {
        diag.id0=prog.id0;
        diag.scr0_before=diag.scr0_after=obs.scr0;
        diag.gfsr_before=diag.gfsr_after=obs.global_fault;
        diag.sctlr_before=diag.sctlr_after=prog.readback.sctlr;
        return finish(kIOReturnSuccess);
    }

    constexpr uint32_t kS2crFault=UINT32_C(2)<<16;
    constexpr uint32_t kScr0PolicyMask=0x407u;
    constexpr uint32_t kScr0PolicyValue=0x406u;
    constexpr uint32_t kScr0ExidsBit=8u;
    constexpr uint32_t kId0ExidsBit=1u<<8;
    constexpr uint32_t kId0SmsBit=1u<<27;

    if(io_.register_bytes<0xc04u)return finish(kIOReturnIOError);
    if(io_.read32(io_.cookie,0x20,&diag.id0) || io_.read32(io_.cookie,0x0,&diag.scr0_before) ||
       io_.read32(io_.cookie,0x48,&diag.gfsr_before))
        return finish(kIOReturnIOError);
    diag.scr0_after=diag.scr0_before;
    diag.gfsr_after=diag.gfsr_before;
    const unsigned num_smr=diag.id0&255u;
    if(!diag.id0 || !(diag.id0&kId0SmsBit) || !num_smr || 0xc00u+4u*num_smr>io_.register_bytes)
        return finish(kIOReturnIOError);

    const uint64_t cb_off=program_.context_offset?program_.context_offset:state_.context_offset;
    uint32_t sctlr=0u;
    if(cb_off) {
        if(io_.read32(io_.cookie,(size_t)cb_off,&sctlr)!=0)return finish(kIOReturnIOError);
        diag.sctlr_before=sctlr;
    }

    /* Pre-flight every saved stream slot BEFORE mutating any register:
     * refuse foreign live routes or unexpected non-FAULT S2CRs without touching hardware or poisoning. */
    const unsigned exids_now=(diag.id0&kId0ExidsBit)?1u:0u;
    const uint32_t valid_smr=exids_now?0u:(UINT32_C(1)<<31);
    const uint32_t valid_s2cr=exids_now?(1u<<10):0u;
    uint32_t slot_smr[8]{},slot_s2cr[8]{};
    bool slot_needs_fault[8]{};
    for(unsigned i=0;i<saved_streams.count;++i) {
        const ArmSmmu4KStream &s=saved_streams.streams[i];
        if(s.slot>=num_smr)return finish(kIOReturnIOError);
        if(io_.read32(io_.cookie,0x800u+4u*s.slot,&slot_smr[i]) ||
           io_.read32(io_.cookie,0xc00u+4u*s.slot,&slot_s2cr[i]))
            return finish(kIOReturnIOError);
        if(i==0u) {
            diag.smr_before=slot_smr[i];
            diag.s2cr_before=slot_s2cr[i];
        }
        const uint32_t exact_smr=valid_smr|s.sid;
        const uint32_t exact_s2cr=bank_|valid_s2cr;
        const bool live=exids_now?!!(slot_s2cr[i]&(1u<<10)):!!(slot_smr[i]&(UINT32_C(1)<<31));
        const bool already_fault=((slot_s2cr[i]&~valid_s2cr)==kS2crFault) && (!live || slot_smr[i]==exact_smr);
        const bool exact_owned=live && (slot_smr[i]==exact_smr) && (slot_s2cr[i]==exact_s2cr);
        if(already_fault) {
            slot_needs_fault[i]=false;
        } else if((!live && slot_s2cr[i]==0u) || exact_owned) {
            /* Invalid reset state (SMR/EXIDVALID clear and S2CR=0) or still our exact owned route. */
            slot_needs_fault[i]=true;
        } else {
            /* Foreign live route or unexpected non-zero S2CR: never clobber it. */
            return finish(kIOReturnBusy);
        }
    }

    /* Read-only context-bank ownership check BEFORE mutating global sCR0, sGFSR, or any S2CR. */
    if(cb_off && (sctlr&1u)!=0u) {
        ArmSmmu4KContextConfig check_cfg=config_;
        check_cfg.ttbr0_switched=0;
        ArmSmmu4KProgramResult owner{};
        const ArmSmmu4KStatus ost=ArmSmmu4KObserveOwnedContext(&io_,bank_,&check_cfg,&owner);
        if(ost!=ArmSmmu4KSuccess && ost!=ArmSmmu4KFault)
            return finish(ost==ArmSmmu4KIoError?kIOReturnIOError:kIOReturnBusy);
    }

    /* Validate global sCR0 before enabling anything; only write if CX collapse reset it. */
    const unsigned saved_exids=(saved_streams.id0&kId0ExidsBit)?1u:0u;
    const bool scr0_ok=((diag.scr0_before&kScr0PolicyMask)==kScr0PolicyValue) &&
        (!!(diag.scr0_before&kScr0ExidsBit)==!!exids_now);
    const bool saved_scr0_valid=((saved_streams.scr0&kScr0PolicyMask)==kScr0PolicyValue) &&
        (!!(saved_streams.scr0&kScr0ExidsBit)==!!exids_now) &&
        (saved_exids==exids_now);
    if(!scr0_ok) {
        if(!saved_scr0_valid)return finish(kIOReturnIOError);
        if(io_.write32(io_.cookie,0x0,saved_streams.scr0) || io_.barrier(io_.cookie) ||
           io_.read32(io_.cookie,0x0,&diag.scr0_after))
            return finish(kIOReturnIOError);
        if((diag.scr0_after&kScr0PolicyMask)!=kScr0PolicyValue ||
           !!(diag.scr0_after&kScr0ExidsBit)!=!!exids_now)
            return finish(kIOReturnIOError);
    }

    config_.ttbr0_switched=0;
    /* If the bank is still enabled (e.g. stale/faulted TTBR0 or CB_FSR when CX did not collapse),
     * quiesce it only if it validates as our owned context; never clobber an unknown bank. */
    if(cb_off && (sctlr&1u)!=0u) {
        ArmSmmu4KProgramResult dis{};
        const ArmSmmu4KStatus dst=ArmSmmu4KDisableOwnedContext(&io_,bank_,&config_,poll_budget_,&dis);
        if(dst!=ArmSmmu4KSuccess) {
            config_.ttbr0_switched=saved_switched;
            return finish(kIOReturnBusy);
        }
    }

    /* Clear any latched global fault status (W1C) after recording it in diag.gfsr_before. */
    if(diag.gfsr_before!=0u) {
        if(io_.write32(io_.cookie,0x48,diag.gfsr_before) || io_.barrier(io_.cookie) ||
           io_.read32(io_.cookie,0x48,&diag.gfsr_after)) {
            config_.ttbr0_switched=saved_switched;
            return finish(kIOReturnIOError);
        }
    }

    /* Put wiped (S2CR=0) or stale exact-owned stream slots into FAULT before attach. */
    for(unsigned i=0;i<saved_streams.count;++i) {
        if(!slot_needs_fault[i])continue;
        const size_t s2cr_off=0xc00u+4u*saved_streams.streams[i].slot;
        uint32_t rb=0u;
        if(io_.write32(io_.cookie,s2cr_off,kS2crFault) || io_.barrier(io_.cookie) ||
           io_.read32(io_.cookie,s2cr_off,&rb) || rb!=kS2crFault) {
            config_.ttbr0_switched=saved_switched;
            return finish(kIOReturnIOError);
        }
    }

    ArmSmmu4KStatus st=ArmSmmu4KProgramDisabledContext(&io_,bank_,&config_,poll_budget_,&program_);
    program_status_=st;
    diag.sctlr_after=program_.readback.sctlr;
    if(st!=ArmSmmu4KSuccess) {
        config_.ttbr0_switched=saved_switched;
        if(st!=ArmSmmu4KBusy)poisoned_=true;
        return finish(st==ArmSmmu4KBusy?kIOReturnBusy:kIOReturnIOError);
    }
    streams_={};
    st=ArmSmmu4KAttachStreams(&io_,&streams_,saved_streams.streams,saved_streams.count,
        bank_,&config_,&routes_);
    attach_status_=st;
    config_.ttbr0_switched=saved_switched;
    if(st!=ArmSmmu4KSuccess) {
        attached_=false;
        poisoned_=true;
        return finish(kIOReturnIOError);
    }
    attached_=true;
    diag.reprogrammed=1u;
    return finish(kIOReturnSuccess);
}
