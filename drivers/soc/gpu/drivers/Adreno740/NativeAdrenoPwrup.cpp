/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoPwrup.h"
#include <IOKit/IOLib.h>
#include <string.h>
#include "NativeAdrenoPwrupRegs.h"
enum : size_t { HeaderBytes=16, PairBytes=8, TripletBytes=12 };
size_t NativeAdrenoPwrupList::requiredBytes(const NativeAdrenoPwrupCounts &counts)
{
    return HeaderBytes+size_t(counts.ifpc+counts.preemption)*PairBytes+
        size_t(counts.dynamic)*TripletBytes;
}
IOReturn NativeAdrenoPwrupList::buildA7xx(int (*read)(void *,uint32_t,uint32_t *),
    void *cookie,uint8_t *out,size_t capacity,size_t *written)
{
    return buildA740(read,cookie,out,capacity,written);
}
IOReturn NativeAdrenoPwrupList::buildA740(int (*read)(void *,uint32_t,uint32_t *),
    void *cookie,uint8_t *out,size_t capacity,size_t *written)
{
    if(!read || !out || !written)return kIOReturnBadArgument;
    uint32_t values[NATIVE_ADRENO_A740_PWRUP_COUNT]={};
    for(size_t index=0;index<NATIVE_ADRENO_A740_PWRUP_COUNT;++index)
        if(read(cookie,NativeAdrenoA740PwrupRegs[index],&values[index]))
            return kIOReturnIOError;
    const NativeAdrenoPwrupCounts counts={0,NATIVE_ADRENO_A740_PWRUP_COUNT,0};
    return pack(counts,nullptr,nullptr,NativeAdrenoA740PwrupRegs,values,nullptr,
        out,capacity,written);
}
static inline void apertureBarrier()
{
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static IOReturn readBrBvGrasDynamic(
    int (*read)(void *,uint32_t,uint32_t *),
    int (*write)(void *,uint32_t,uint32_t),
    void *cookie,uint32_t dynamic_triplets[2*3])
{
    const uint32_t pipes[2]={NativeAdrenoA7xxPipeBr,NativeAdrenoA7xxPipeBv};
    IOReturn dyn_err=kIOReturnSuccess;
    for(size_t p=0;p<2;++p) {
        if(write(cookie,NativeAdrenoA7xxApertureCntlHost,pipes[p])) {
            dyn_err=kIOReturnIOError;
            break;
        }
        uint32_t posted=0;
        if(read(cookie,NativeAdrenoA7xxApertureCntlHost,&posted)) {
            dyn_err=kIOReturnIOError;
            break;
        }
        apertureBarrier();
        uint32_t val=0;
        if(read(cookie,NativeAdrenoA7xxGrasNcModeCntl,&val)) {
            dyn_err=kIOReturnIOError;
            break;
        }
        dynamic_triplets[p*3+0]=pipes[p];
        dynamic_triplets[p*3+1]=NativeAdrenoA7xxGrasNcModeCntl;
        dynamic_triplets[p*3+2]=val;
    }
    if(write(cookie,NativeAdrenoA7xxApertureCntlHost,0u) && !dyn_err)
        dyn_err=kIOReturnIOError;
    uint32_t posted=0;
    if(read(cookie,NativeAdrenoA7xxApertureCntlHost,&posted) && !dyn_err)
        dyn_err=kIOReturnIOError;
    apertureBarrier();
    return dyn_err;
}

IOReturn NativeAdrenoPwrupList::buildA7xxPreempt(
    int (*read)(void *,uint32_t,uint32_t *),
    int (*write)(void *,uint32_t,uint32_t),
    void *cookie,uint8_t *out,size_t capacity,size_t *written)
{
    if(written)*written=0;
    if(!read || !write || !out || !written)return kIOReturnBadArgument;
    uint32_t preempt_values[NATIVE_ADRENO_A740_PWRUP_COUNT]={};
    for(size_t index=0;index<NATIVE_ADRENO_A740_PWRUP_COUNT;++index)
        if(read(cookie,NativeAdrenoA740PwrupRegs[index],&preempt_values[index]))
            return kIOReturnIOError;
    uint32_t dynamic_triplets[2*3]={};
    const IOReturn dyn_err=readBrBvGrasDynamic(read,write,cookie,dynamic_triplets);
    if(dyn_err)return dyn_err;
    const NativeAdrenoPwrupCounts counts={0u,NATIVE_ADRENO_A740_PWRUP_COUNT,2u};
    return pack(counts,nullptr,nullptr,
        NativeAdrenoA740PwrupRegs,preempt_values,dynamic_triplets,
        out,capacity,written);
}

IOReturn NativeAdrenoPwrupList::buildA7xxIfpc(
    int (*read)(void *,uint32_t,uint32_t *),
    int (*write)(void *,uint32_t,uint32_t),
    void *cookie,uint8_t *out,size_t capacity,size_t *written)
{
    if(written)*written=0;
    if(!read || !write || !out || !written)return kIOReturnBadArgument;
    uint32_t ifpc_values[NATIVE_ADRENO_A735_IFPC_PWRUP_COUNT]={};
    for(size_t index=0;index<NATIVE_ADRENO_A735_IFPC_PWRUP_COUNT;++index)
        if(read(cookie,NativeAdrenoA735IfpcPwrupRegs[index],&ifpc_values[index]))
            return kIOReturnIOError;
    uint32_t preempt_values[NATIVE_ADRENO_A740_PWRUP_COUNT]={};
    for(size_t index=0;index<NATIVE_ADRENO_A740_PWRUP_COUNT;++index)
        if(read(cookie,NativeAdrenoA740PwrupRegs[index],&preempt_values[index]))
            return kIOReturnIOError;
    uint32_t dynamic_triplets[2*3]={};
    const IOReturn dyn_err=readBrBvGrasDynamic(read,write,cookie,dynamic_triplets);
    if(dyn_err)return dyn_err;
    const NativeAdrenoPwrupCounts counts={
        NATIVE_ADRENO_A735_IFPC_PWRUP_COUNT,
        NATIVE_ADRENO_A740_PWRUP_COUNT,
        2u
    };
    return pack(counts,NativeAdrenoA735IfpcPwrupRegs,ifpc_values,
        NativeAdrenoA740PwrupRegs,preempt_values,dynamic_triplets,
        out,capacity,written);
}
IOReturn NativeAdrenoPwrupList::pack(const NativeAdrenoPwrupCounts &counts,
    const uint32_t *ifpc_regs,const uint32_t *ifpc_values,
    const uint32_t *preemption_regs,const uint32_t *preemption_values,
    const uint32_t *dynamic_triplets,uint8_t *out,size_t capacity,size_t *written)
{
    if(!out || !written)return kIOReturnBadArgument;
    *written=0;
    if(counts.ifpc>0xff || counts.preemption>0xff || counts.dynamic>0xffff)
        return kIOReturnBadArgument;
    const size_t needed=requiredBytes(counts);
    if(capacity<needed)return kIOReturnNoResources;
    if((counts.ifpc && (!ifpc_regs || !ifpc_values)) ||
        (counts.preemption && (!preemption_regs || !preemption_values)) ||
        (counts.dynamic && !dynamic_triplets))return kIOReturnBadArgument;
    memset(out,0,needed);
    /* gpu_req/cpu_req/turn stay zero; unions carry the list lengths. */
    out[12]=static_cast<uint8_t>(counts.ifpc);
    out[13]=static_cast<uint8_t>(counts.preemption);
    out[14]=static_cast<uint8_t>(counts.dynamic&0xff);
    out[15]=static_cast<uint8_t>((counts.dynamic>>8)&0xff);
    uint32_t *cursor=reinterpret_cast<uint32_t *>(out+HeaderBytes);
    for(uint32_t i=0;i<counts.ifpc;++i) {
        *cursor++=ifpc_regs[i];*cursor++=ifpc_values[i];
    }
    for(uint32_t i=0;i<counts.preemption;++i) {
        *cursor++=preemption_regs[i];*cursor++=preemption_values[i];
    }
    for(uint32_t i=0;i<counts.dynamic;++i) {
        *cursor++=dynamic_triplets[i*3];
        *cursor++=dynamic_triplets[i*3+1];
        *cursor++=dynamic_triplets[i*3+2];
    }
    *written=needed;
    return kIOReturnSuccess;
}
