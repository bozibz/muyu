/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_HANDLE_INDEX_H
#define NATIVE_ADRENO_HANDLE_INDEX_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <IOKit/IOLib.h>
/* Handle -> slot of a table whose handles are never 0: open addressing with linear probing, deletion by backward shift (no tombstones), so
 * a lookup is a few probes instead of a walk over every slot. i567: the submit path looked each IB's handle up three times by walking a
 * 4096-entry table. */
/* The cells grow with the keys (from 64, doubling at half load) with no limit but memory, so an index over a few objects costs a few cells:
 * every process that uses the GPU has two of them. reserve() makes room before a key must go in; insert() never drops one after it. */
class NativeAdrenoHandleIndex {
    enum : size_t {FirstSize=64};
    struct Cell {uint64_t key;uint32_t value;};
    Cell *cells_=nullptr;
    size_t size_=0,count_=0;
    size_t home(uint64_t key) const {return (size_t)((key*UINT64_C(0x9e3779b97f4a7c15))>>40)&(size_-1);}
    void place(uint64_t key,uint32_t value)
    {
        size_t i=home(key);
        while(cells_[i].key && cells_[i].key!=key)i=(i+1)&(size_-1);
        if(!cells_[i].key)++count_;
        cells_[i]={key,value};
    }
    /* Twice the cells, every key placed again; false (nothing changed) without memory. */
    bool grow()
    {
        if(size_>SIZE_MAX/(2*sizeof(Cell)))return false;
        Cell *old=cells_;const size_t oldSize=size_;
        Cell *made=IONewData(Cell,oldSize*2);
        if(!made)return false;
        memset(made,0,sizeof(Cell)*oldSize*2);
        cells_=made;size_=oldSize*2;count_=0;
        for(size_t i=0;i<oldSize;++i)if(old[i].key)place(old[i].key,old[i].value);
        IODeleteData(old,Cell,oldSize);
        return true;
    }
public:
    bool allocate()
    {
        release();
        cells_=IONewData(Cell,FirstSize);
        if(!cells_)return false;
        memset(cells_,0,sizeof(Cell)*FirstSize);size_=FirstSize;count_=0;
        return true;
    }
    void release() {if(cells_)IODeleteData(cells_,Cell,size_);cells_=nullptr;size_=0;count_=0;}
    /* UINT32_MAX: not present. */
    uint32_t find(uint64_t key) const
    {
        if(!cells_ || !key)return UINT32_MAX;
        for(size_t i=home(key),n=0;n<size_;i=(i+1)&(size_-1),++n) {
            if(!cells_[i].key)return UINT32_MAX;
            if(cells_[i].key==key)return cells_[i].value;
        }
        return UINT32_MAX;
    }
    /* Room for `keys` keys at most half the cells: false (nothing changed) without memory. */
    bool reserve(size_t keys)
    {
        if(!cells_ || keys>SIZE_MAX/2)return false;
        while(keys*2>size_)if(!grow())return false;
        return true;
    }
    /* After reserve(count+1); without it a key goes in while one free cell is left. */
    bool insert(uint64_t key,uint32_t value)
    {
        if(!cells_ || !key)return false;
        if((count_+1)*2>size_ && !grow() && count_+1>=size_)return false;
        place(key,value);return true;
    }
    void erase(uint64_t key)
    {
        if(!cells_ || !key)return;
        const size_t mask=size_-1;
        size_t i=home(key);
        for(size_t n=0;;i=(i+1)&mask,++n) {
            if(n==size_ || !cells_[i].key)return;
            if(cells_[i].key==key)break;
        }
        /* Pull back each later cell of the run whose home is not cyclically inside (i, j]. */
        for(size_t j=i;;) {
            j=(j+1)&mask;
            if(!cells_[j].key)break;
            const size_t k=home(cells_[j].key);
            if(i<=j?(i<k && k<=j):(i<k || k<=j))continue;
            cells_[i]=cells_[j];i=j;
        }
        cells_[i]={0,0};
        --count_;
    }
};
/* FIFO handle-slot quarantine (ported from Snapdragon8Elite-Hackintosh TASK-BO-LIFETIME-001, MIT):
 * user-client handle slots recycled first in, first out and quarantined. A freed slot is handed out
 * again only after at least Quarantine further allocations, preventing sparse-array ABA races where
 * a handle a client thread still holds could immediately alias a newly allocated buffer. The handle
 * encodes slot + 1 in the low 32 bits and the slot's monotonic generation in the high 32 bits.
 * Never-used slots are issued first in order. Serialized by the owner's lock. */
template<size_t Slots,size_t Quarantine=4096> class NativeAdrenoHandleSlots {
    static_assert(Slots && Slots<UINT32_MAX,"slot numbers fit 32 bits");
    struct Free {uint32_t slot;uint64_t freed_at;};
    Free *queue_=nullptr;              /* ring of free slots, oldest first */
    uint32_t *generation_=nullptr;
    size_t head_=0,count_=0;
    uint64_t allocations_=0;
public:
    bool allocate()
    {
        if(!queue_)queue_=IONewData(Free,Slots);
        if(!generation_)generation_=IONewData(uint32_t,Slots);
        if(!queue_ || !generation_) {release();return false;}
        for(size_t i=0;i<Slots;++i) {queue_[i]={uint32_t(i),0};generation_[i]=0;}
        head_=0;count_=Slots;allocations_=Quarantine;   /* never-used slots are past any quarantine */
        return true;
    }
    void release()
    {
        if(queue_)IODeleteData(queue_,Free,Slots);
        if(generation_)IODeleteData(generation_,uint32_t,Slots);
        queue_=nullptr;generation_=nullptr;head_=count_=0;
    }
    /* The oldest free slot past its quarantine, or UINT32_MAX (none free, or the oldest freed too recently). */
    uint32_t take()
    {
        if(!queue_ || !count_)return UINT32_MAX;
        const Free &front=queue_[head_];
        if(allocations_-front.freed_at<Quarantine)return UINT32_MAX;
        const uint32_t slot=front.slot;
        head_=(head_+1)%Slots;--count_;++allocations_;
        return slot;
    }
    /* Back to the queue; its next handle has the next generation. */
    bool give(uint32_t slot)
    {
        if(!queue_ || slot>=Slots || count_>=Slots)return false;
        ++generation_[slot];
        queue_[(head_+count_)%Slots]={slot,allocations_};++count_;
        return true;
    }
    uint64_t handleFor(uint32_t slot) const {return slot<Slots && generation_?encode(slot,generation_[slot]):0;}
    static uint64_t encode(uint32_t slot,uint32_t generation) {return uint64_t(generation)<<32|(uint64_t(slot)+1);}
    /* UINT32_MAX for a handle no slot of this table can have issued. */
    static uint32_t slotOf(uint64_t handle)
    {
        const uint32_t low=uint32_t(handle);
        return low && low<=Slots?low-1:UINT32_MAX;
    }
    /* Whether handle is the current one of its slot (a stale generation is not). */
    bool current(uint64_t handle) const
    {
        const uint32_t slot=slotOf(handle);
        return slot!=UINT32_MAX && generation_ && generation_[slot]==uint32_t(handle>>32);
    }
    size_t freeSlots() const {return count_;}
    uint64_t allocations() const {return allocations_;}
};
#endif
