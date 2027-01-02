// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "loop_bounds.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/DenseSet.h>
#include <llvm/ADT/PostOrderIterator.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/AssumptionCache.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/Analysis/LoopIterator.h>
#include <llvm/Analysis/OptimizationRemarkEmitter.h>
#include <llvm/Analysis/ScalarEvolution.h>
#include <llvm/Analysis/ScalarEvolutionExpressions.h>
#include <llvm/Analysis/TargetLibraryInfo.h>
#include <llvm/Analysis/TargetTransformInfo.h>
#include <llvm/IR/ConstantRange.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/PassInstrumentation.h>
#include <llvm/IR/PassManager.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <llvm/Transforms/Utils/LoopUtils.h>
#include <llvm/Transforms/Utils/UnrollLoop.h>

namespace compiler {
namespace {

// Non-wrapping unsigned integer interval [lo, hi] in a `bits`-wide integer type (1 <= bits <= 64).
struct Interval {
    uint64_t lo;
    uint64_t hi;
    unsigned bits;

    static constexpr uint64_t maxUnsigned(unsigned bits) {
        return bits >= 64 ? ~uint64_t(0) : (uint64_t(1) << bits) - 1;
    }
    static constexpr uint64_t maxSigned(unsigned bits) {
        return bits >= 64 ? uint64_t(INT64_MAX) : (uint64_t(1) << (bits - 1)) - 1;
    }
};

std::optional<Interval> joinInterval(std::optional<Interval> a, std::optional<Interval> b) {
    if (!a || !b || a->bits != b->bits) return std::nullopt;
    return Interval{std::min(a->lo, b->lo), std::max(a->hi, b->hi), a->bits};
}

std::optional<Interval> addNoWrap(std::optional<Interval> a, std::optional<Interval> b) {
    if (!a || !b || a->bits != b->bits) return std::nullopt;
    const __uint128_t hi = __uint128_t(a->hi) + b->hi;
    if (hi > Interval::maxUnsigned(a->bits)) return std::nullopt;
    return Interval{a->lo + b->lo, uint64_t(hi), a->bits};
}

std::optional<Interval> subNoWrap(std::optional<Interval> a, std::optional<Interval> b) {
    if (!a || !b || a->bits != b->bits) return std::nullopt;
    if (b->hi > a->lo) return std::nullopt;
    return Interval{a->lo - b->hi, a->hi - b->lo, a->bits};
}

// init + [0, maxBackedges] * delta, returning nullopt if the upper bound could wrap `bits`.
std::optional<Interval> addScaledNoWrap(const Interval &init, const Interval &delta, uint64_t maxBackedges) {
    if (init.bits != delta.bits) return std::nullopt;
    const __uint128_t hi = __uint128_t(init.hi) + __uint128_t(maxBackedges) * delta.hi;
    if (hi > Interval::maxUnsigned(init.bits)) return std::nullopt;
    return Interval{init.lo, uint64_t(hi), init.bits};
}

std::optional<Interval> zextInterval(std::optional<Interval> a, unsigned dstBits) {
    if (!a || dstBits <= a->bits || dstBits > 64) return std::nullopt;
    return Interval{a->lo, a->hi, dstBits};
}

std::optional<Interval> sextInterval(std::optional<Interval> a, unsigned dstBits) {
    if (!a || dstBits <= a->bits || dstBits > 64) return std::nullopt;
    if (a->hi > Interval::maxSigned(a->bits)) return std::nullopt;
    return Interval{a->lo, a->hi, dstBits};
}

std::optional<Interval> truncInterval(std::optional<Interval> a, unsigned dstBits) {
    if (!a || dstBits == 0 || dstBits >= a->bits) return std::nullopt;
    if (a->hi > Interval::maxUnsigned(dstBits)) return std::nullopt;
    return Interval{a->lo, a->hi, dstBits};
}

std::optional<Interval> constantInterval(const llvm::Value *v) {
    auto *c = llvm::dyn_cast<llvm::ConstantInt>(v);
    if (!c || c->getBitWidth() == 0 || c->getBitWidth() > 64) return std::nullopt;
    const uint64_t u = c->getZExtValue();
    return Interval{u, u, c->getBitWidth()};
}

std::optional<bool> evalUnsignedCmp(llvm::CmpInst::Predicate pred, const Interval &a, const Interval &b) {
    switch (pred) {
    case llvm::CmpInst::ICMP_EQ:
        if (a.lo == a.hi && b.lo == b.hi && a.lo == b.lo) return true;
        if (a.hi < b.lo || b.hi < a.lo) return false;
        return std::nullopt;
    case llvm::CmpInst::ICMP_NE:
        if (a.hi < b.lo || b.hi < a.lo) return true;
        if (a.lo == a.hi && b.lo == b.hi && a.lo == b.lo) return false;
        return std::nullopt;
    case llvm::CmpInst::ICMP_ULT:
        if (a.hi < b.lo) return true;
        if (a.lo >= b.hi) return false;
        return std::nullopt;
    case llvm::CmpInst::ICMP_ULE:
        if (a.hi <= b.lo) return true;
        if (a.lo > b.hi) return false;
        return std::nullopt;
    case llvm::CmpInst::ICMP_UGT: return evalUnsignedCmp(llvm::CmpInst::ICMP_ULT, b, a);
    case llvm::CmpInst::ICMP_UGE: return evalUnsignedCmp(llvm::CmpInst::ICMP_ULE, b, a);
    default: return std::nullopt;
    }
}

std::optional<bool> evalICmp(llvm::CmpInst::Predicate pred, const Interval &a, const Interval &b) {
    if (a.bits != b.bits) return std::nullopt;
    switch (pred) {
    case llvm::CmpInst::ICMP_EQ:
    case llvm::CmpInst::ICMP_NE:
    case llvm::CmpInst::ICMP_ULT:
    case llvm::CmpInst::ICMP_ULE:
    case llvm::CmpInst::ICMP_UGT:
    case llvm::CmpInst::ICMP_UGE:
        return evalUnsignedCmp(pred, a, b);
    case llvm::CmpInst::ICMP_SLT:
        if (a.hi > Interval::maxSigned(a.bits) || b.hi > Interval::maxSigned(b.bits)) return std::nullopt;
        return evalUnsignedCmp(llvm::CmpInst::ICMP_ULT, a, b);
    case llvm::CmpInst::ICMP_SLE:
        if (a.hi > Interval::maxSigned(a.bits) || b.hi > Interval::maxSigned(b.bits)) return std::nullopt;
        return evalUnsignedCmp(llvm::CmpInst::ICMP_ULE, a, b);
    case llvm::CmpInst::ICMP_SGT:
        if (a.hi > Interval::maxSigned(a.bits) || b.hi > Interval::maxSigned(b.bits)) return std::nullopt;
        return evalUnsignedCmp(llvm::CmpInst::ICMP_UGT, a, b);
    case llvm::CmpInst::ICMP_SGE:
        if (a.hi > Interval::maxSigned(a.bits) || b.hi > Interval::maxSigned(b.bits)) return std::nullopt;
        return evalUnsignedCmp(llvm::CmpInst::ICMP_UGE, a, b);
    default: return std::nullopt;
    }
}

bool isZeroInitUnitStepHeaderPhi(const llvm::Value *v, const llvm::Loop *loop);

class BoundedLoopAnalyzer {
public:
    struct DeltaResult {
        Interval delta;
        // If set, valid only when headerPhi <= *maxHeaderPhi on every iteration (inductive side condition
        // proving a skipped sub-loop guard-exit edge with a sentinel constant is never taken).
        std::optional<uint64_t> maxHeaderPhi;
    };

    BoundedLoopAnalyzer(llvm::LoopInfo &li, llvm::ScalarEvolution &se) : li(li), se(se) {}

    // Returns a provable upper bound on backedge-taken count of L (so L's header executes at most B + 1 times per entry).
    std::optional<uint64_t> maxBackedges(const llvm::Loop *loop) {
        if (!loop) return std::nullopt;
        if (auto it = backedgesCache.find(loop); it != backedgesCache.end()) return it->second;
        std::optional<uint64_t> result;
        if (loop->getLoopPreheader() && loop->getLoopLatch()) {
            if (auto *c = llvm::dyn_cast<llvm::SCEVConstant>(se.getConstantMaxBackedgeTakenCount(loop))) {
                if (c->getAPInt().getActiveBits() <= 32) result = c->getAPInt().getZExtValue();
            }
        }
        backedgesCache[loop] = result;
        return result;
    }

    // Computes a sound per-iteration unsigned offset interval [dLo, dHi] for headerPhi across one iteration of `loop`
    // (header -> latch), including monotonic updates inside bounded nested sub-loops.
    std::optional<DeltaResult> loopDelta(const llvm::Loop *loop, const llvm::PHINode *headerPhi) {
        const auto key = std::make_pair(loop, headerPhi);
        if (auto it = deltaCache.find(key); it != deltaCache.end()) return it->second;
        // Guard against any unexpected recursion cycle by pre-populating nullopt.
        deltaCache[key] = std::nullopt;

        const llvm::BasicBlock *header = loop->getHeader();
        const llvm::BasicBlock *preheader = loop->getLoopPreheader();
        const llvm::BasicBlock *latch = loop->getLoopLatch();
        if (!preheader || !latch || headerPhi->getParent() != header || headerPhi->getNumIncomingValues() != 2)
            return std::nullopt;
        const auto *intTy = llvm::dyn_cast<llvm::IntegerType>(headerPhi->getType());
        if (!intTy || intTy->getBitWidth() == 0 || intTy->getBitWidth() > 64) return std::nullopt;
        const unsigned bits = intTy->getBitWidth();
        const int latchIdx = headerPhi->getBasicBlockIndex(latch);
        if (latchIdx < 0 || headerPhi->getBasicBlockIndex(preheader) < 0) return std::nullopt;

        llvm::DenseMap<const llvm::Value *, Interval> offsets;
        llvm::DenseSet<const llvm::BasicBlock *> visited;
        offsets[headerPhi] = Interval{0, 0, bits};
        std::optional<uint64_t> maxHeaderPhi;
        auto tightenMax = [&](uint64_t limit) {
            maxHeaderPhi = maxHeaderPhi ? std::min(*maxHeaderPhi, limit) : limit;
        };

        llvm::LoopBlocksRPO rpo(const_cast<llvm::Loop *>(loop));
        rpo.perform(&li);

        auto lookup = [&](const llvm::Value *v) -> std::optional<Interval> {
            auto it = offsets.find(v);
            return it == offsets.end() ? std::nullopt : std::optional(it->second);
        };

        // Returns a sound upper bound `M` on headerPhi such that edge `pred -> target` (exiting a proper
        // bounded sub-loop of `loop`) is provably NEVER taken whenever `headerPhi <= M`.
        auto guardEdgeMaxHeaderPhi = [&](const llvm::BasicBlock *pred, const llvm::BasicBlock *target) -> std::optional<uint64_t> {
            const llvm::Loop *subLoop = li.getLoopFor(pred);
            if (!subLoop || subLoop == loop || !loop->contains(subLoop) || subLoop->contains(target))
                return std::nullopt;
            const auto subB = maxBackedges(subLoop);
            if (!subB) return std::nullopt;
            auto *br = llvm::dyn_cast<llvm::BranchInst>(pred->getTerminator());
            if (!br || !br->isConditional()) return std::nullopt;
            const bool takesTrue = br->getSuccessor(0) == target;
            const bool takesFalse = br->getSuccessor(1) == target;
            if (takesTrue == takesFalse) return std::nullopt;
            auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(br->getCondition());
            if (!cmp) return std::nullopt;

            for (int swap = 0; swap < 2; ++swap) {
                const llvm::Value *lhs = cmp->getOperand(swap);
                const llvm::Value *rhs = cmp->getOperand(1 - swap);
                auto predOp = swap ? cmp->getSwappedPredicate() : cmp->getPredicate();
                const auto takePred = takesTrue ? predOp : llvm::CmpInst::getInversePredicate(predOp);
                const bool isSigned = llvm::CmpInst::isSigned(takePred);

                // Pattern A: `subIV == (K - (headerPhi + off))` (IndVarSimplify inner-limit rewrite).
                if (auto *sub = llvm::dyn_cast<llvm::BinaryOperator>(rhs);
                    sub && sub->getOpcode() == llvm::Instruction::Sub && isZeroInitUnitStepHeaderPhi(lhs, subLoop)) {
                    const auto k = constantInterval(sub->getOperand(0));
                    const auto off = lookup(sub->getOperand(1));
                    if (!k || !off || k->bits != bits || off->bits != bits) continue;
                    const bool validPred = takePred == llvm::CmpInst::ICMP_EQ || takePred == llvm::CmpInst::ICMP_UGE ||
                                           takePred == llvm::CmpInst::ICMP_UGT || takePred == llvm::CmpInst::ICMP_SGE ||
                                           takePred == llvm::CmpInst::ICMP_SGT;
                    if (!validPred) continue;
                    if (isSigned && k->lo > Interval::maxSigned(bits)) continue;
                    const __uint128_t need = __uint128_t(*subB) + off->hi + 1;
                    if (__uint128_t(k->lo) > need) return uint64_t(k->lo - need);
                }
                // Pattern B: `(headerPhi + off) >= K` or `> K - 1`.
                if (auto off = lookup(lhs), k = constantInterval(rhs); off && k && off->bits == bits && k->bits == bits) {
                    if (isSigned && k->lo > Interval::maxSigned(bits)) continue;
                    if (takePred == llvm::CmpInst::ICMP_UGE || takePred == llvm::CmpInst::ICMP_EQ ||
                        takePred == llvm::CmpInst::ICMP_SGE) {
                        const __uint128_t need = __uint128_t(off->hi) + 1;
                        if (__uint128_t(k->lo) >= need) return uint64_t(k->lo - need);
                    } else if (takePred == llvm::CmpInst::ICMP_UGT || takePred == llvm::CmpInst::ICMP_SGT) {
                        if (k->lo >= off->hi) return uint64_t(k->lo - off->hi);
                    }
                }
            }
            return std::nullopt;
        };

        for (llvm::BasicBlock *bb : rpo) {
            if (bb != header) {
                llvm::Loop *subLoop = li.getLoopFor(bb);
                if (subLoop && subLoop != loop && subLoop->getHeader() == bb) {
                    const llvm::BasicBlock *subPre = subLoop->getLoopPreheader();
                    const llvm::BasicBlock *subLatch = subLoop->getLoopLatch();
                    const auto subB = maxBackedges(subLoop);
                    if (subPre && subLatch && subB && visited.contains(subPre)) {
                        for (const llvm::PHINode &subPhi : bb->phis()) {
                            if (subPhi.getType() != intTy || subPhi.getNumIncomingValues() != 2) continue;
                            const int subPreIdx = subPhi.getBasicBlockIndex(subPre);
                            if (subPreIdx < 0 || subPhi.getBasicBlockIndex(subLatch) < 0) continue;
                            const auto initOff = lookup(subPhi.getIncomingValue(subPreIdx));
                            if (!initOff) continue;
                            const auto subDelta = loopDelta(subLoop, &subPhi);
                            if (!subDelta) continue;
                            if (auto bound = addScaledNoWrap(*initOff, subDelta->delta, *subB)) {
                                if (subDelta->maxHeaderPhi) {
                                    if (*subDelta->maxHeaderPhi < initOff->hi) continue;
                                    tightenMax(*subDelta->maxHeaderPhi - initOff->hi);
                                }
                                offsets[&subPhi] = *bound;
                            }
                        }
                    }
                } else {
                    for (const llvm::PHINode &phi : bb->phis()) {
                        if (phi.getType() != intTy || phi.getNumIncomingValues() == 0) continue;
                        std::optional<Interval> merged;
                        std::optional<uint64_t> phiMax;
                        bool ok = true;
                        for (unsigned i = 0; i < phi.getNumIncomingValues(); ++i) {
                            const llvm::BasicBlock *pred = phi.getIncomingBlock(i);
                            if (!visited.contains(pred)) {
                                ok = false;
                                break;
                            }
                            const auto inOff = lookup(phi.getIncomingValue(i));
                            if (inOff) {
                                merged = merged ? joinInterval(merged, inOff) : inOff;
                                continue;
                            }
                            if (auto guardLimit = guardEdgeMaxHeaderPhi(pred, bb)) {
                                phiMax = phiMax ? std::min(*phiMax, *guardLimit) : *guardLimit;
                                continue;
                            }
                            ok = false;
                            break;
                        }
                        if (ok && merged) {
                            offsets[&phi] = *merged;
                            if (phiMax) tightenMax(*phiMax);
                        }
                    }
                }
            }

            for (const llvm::Instruction &inst : *bb) {
                if (llvm::isa<llvm::PHINode>(inst)) continue;
                if (inst.getType() != intTy) continue;
                if (auto *bin = llvm::dyn_cast<llvm::BinaryOperator>(&inst); bin && bin->getOpcode() == llvm::Instruction::Add) {
                    llvm::Value *op0 = bin->getOperand(0), *op1 = bin->getOperand(1);
                    if (auto o0 = lookup(op0), c1 = constantInterval(op1); o0 && c1) {
                        if (auto sum = addNoWrap(o0, c1)) offsets[&inst] = *sum;
                    } else if (auto o1 = lookup(op1), c0 = constantInterval(op0); o1 && c0) {
                        if (auto sum = addNoWrap(o1, c0)) offsets[&inst] = *sum;
                    }
                } else if (auto *sel = llvm::dyn_cast<llvm::SelectInst>(&inst)) {
                    if (auto joined = joinInterval(lookup(sel->getTrueValue()), lookup(sel->getFalseValue())))
                        offsets[&inst] = *joined;
                }
            }
            visited.insert(bb);
        }

        if (const auto delta = lookup(headerPhi->getIncomingValue(latchIdx))) {
            const DeltaResult result{*delta, maxHeaderPhi};
            deltaCache[key] = result;
            return result;
        }
        return std::nullopt;
    }

private:
    llvm::LoopInfo &li;
    llvm::ScalarEvolution &se;
    llvm::DenseMap<const llvm::Loop *, std::optional<uint64_t>> backedgesCache;
    llvm::DenseMap<std::pair<const llvm::Loop *, const llvm::PHINode *>, std::optional<DeltaResult>> deltaCache;
};

bool isSingleSidedLoopExitBranch(const llvm::BranchInst *br, const llvm::LoopInfo &li) {
    if (!br || !br->isConditional()) return false;
    const llvm::Loop *loop = li.getLoopFor(br->getParent());
    if (!loop) return false;
    return loop->contains(br->getSuccessor(0)) != loop->contains(br->getSuccessor(1));
}

bool isZeroInitUnitStepHeaderPhi(const llvm::Value *v, const llvm::Loop *loop) {
    auto *phi = llvm::dyn_cast<llvm::PHINode>(v);
    if (!phi || phi->getParent() != loop->getHeader() || phi->getNumIncomingValues() != 2) return false;
    const llvm::BasicBlock *pre = loop->getLoopPreheader();
    const llvm::BasicBlock *latch = loop->getLoopLatch();
    if (!pre || !latch) return false;
    const int preIdx = phi->getBasicBlockIndex(pre), latchIdx = phi->getBasicBlockIndex(latch);
    if (preIdx < 0 || latchIdx < 0) return false;
    auto init = constantInterval(phi->getIncomingValue(preIdx));
    if (!init || init->lo != 0 || init->hi != 0) return false;
    auto *bin = llvm::dyn_cast<llvm::BinaryOperator>(phi->getIncomingValue(latchIdx));
    if (!bin || bin->getOpcode() != llvm::Instruction::Add) return false;
    const llvm::Value *op0 = bin->getOperand(0), *op1 = bin->getOperand(1);
    if (op0 == phi) {
        auto c = constantInterval(op1);
        return c && c->lo == 1 && c->hi == 1;
    }
    if (op1 == phi) {
        auto c = constantInterval(op0);
        return c && c->lo == 1 && c->hi == 1;
    }
    return false;
}

enum class CountedExitKind { None, Constant, Uniform };

// Returns whether `loop` has a dominating NON-GUARD counted induction exit with a constant non-zero
// step toward a loop-invariant bound that strictly guarantees termination without infinite wrap-around.
// Distinguishes compile-time Constant bounds from runtime Uniform bounds so constant-bounded nests
// remain governed strictly by exact interval arithmetic.
CountedExitKind classifyCountedTerminatingLoop(
    const llvm::Loop *loop,
    const llvm::DominatorTree &dt,
    const llvm::DenseSet<const llvm::Instruction *> &guardGroup) {
    const llvm::BasicBlock *pre = loop->getLoopPreheader() ? loop->getLoopPreheader() : loop->getLoopPredecessor();
    const llvm::BasicBlock *latch = loop->getLoopLatch();
    if (!pre || !latch) return CountedExitKind::None;

    CountedExitKind best = CountedExitKind::None;
    llvm::SmallVector<llvm::BasicBlock *, 4> exitingBlocks;
    loop->getExitingBlocks(exitingBlocks);
    for (llvm::BasicBlock *exiting : exitingBlocks) {
        if (!dt.dominates(exiting, latch)) continue;
        auto *br = llvm::dyn_cast<llvm::BranchInst>(exiting->getTerminator());
        if (!br || !br->isConditional()) continue;
        const bool exitsTrue = !loop->contains(br->getSuccessor(0));
        const bool exitsFalse = !loop->contains(br->getSuccessor(1));
        if (exitsTrue == exitsFalse) continue;
        auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(br->getCondition());
        if (!cmp) continue;

        // Skip any exit driven by the forward-progress guard counter itself.
        if (auto *op0 = llvm::dyn_cast<llvm::Instruction>(cmp->getOperand(0)); op0 && guardGroup.contains(op0)) continue;
        if (auto *op1 = llvm::dyn_cast<llvm::Instruction>(cmp->getOperand(1)); op1 && guardGroup.contains(op1)) continue;

        for (int swap = 0; swap < 2; ++swap) {
            const llvm::Value *ivCmp = cmp->getOperand(swap);
            const llvm::Value *bound = cmp->getOperand(1 - swap);
            if (!loop->isLoopInvariant(bound)) continue;
            // Also skip IndVarSimplify inner-limit guards (`sub K, %outerProg`) where bound uses guardGroup.
            if (auto *sub = llvm::dyn_cast<llvm::BinaryOperator>(bound);
                sub && sub->getOpcode() == llvm::Instruction::Sub) {
                if (auto *s1 = llvm::dyn_cast<llvm::Instruction>(sub->getOperand(1)); s1 && guardGroup.contains(s1))
                    continue;
            }
            auto pred = swap ? cmp->getSwappedPredicate() : cmp->getPredicate();
            const auto exitPred = exitsTrue ? pred : llvm::CmpInst::getInversePredicate(pred);

            const llvm::PHINode *ivPhi = llvm::dyn_cast<llvm::PHINode>(ivCmp);
            const llvm::BinaryOperator *ivAdd = nullptr;
            const llvm::Value *initVal = nullptr;
            if (ivPhi) {
                if (ivPhi->getParent() != loop->getHeader() || ivPhi->getNumIncomingValues() != 2) continue;
                const int preIdx = ivPhi->getBasicBlockIndex(pre), latchIdx = ivPhi->getBasicBlockIndex(latch);
                if (preIdx < 0 || latchIdx < 0) continue;
                initVal = ivPhi->getIncomingValue(preIdx);
                if (!loop->isLoopInvariant(initVal)) continue;
                ivAdd = llvm::dyn_cast<llvm::BinaryOperator>(ivPhi->getIncomingValue(latchIdx));
            } else if (auto *bin = llvm::dyn_cast<llvm::BinaryOperator>(ivCmp);
                       bin && bin->getOpcode() == llvm::Instruction::Add) {
                for (unsigned idx = 0; idx < 2; ++idx) {
                    if (auto *p = llvm::dyn_cast<llvm::PHINode>(bin->getOperand(idx));
                        p && p->getParent() == loop->getHeader() && p->getNumIncomingValues() == 2) {
                        const int preIdx = p->getBasicBlockIndex(pre), latchIdx = p->getBasicBlockIndex(latch);
                        if (preIdx >= 0 && latchIdx >= 0 && p->getIncomingValue(latchIdx) == bin &&
                            loop->isLoopInvariant(p->getIncomingValue(preIdx))) {
                            ivPhi = p;
                            ivAdd = bin;
                            initVal = p->getIncomingValue(preIdx);
                            break;
                        }
                    }
                }
            }
            if (!ivPhi || !ivAdd || !initVal || ivAdd->getOpcode() != llvm::Instruction::Add) continue;
            if (guardGroup.contains(ivPhi) || guardGroup.contains(ivAdd)) continue;

            const llvm::Value *other = ivAdd->getOperand(0) == ivPhi ? ivAdd->getOperand(1)
                                     : ivAdd->getOperand(1) == ivPhi ? ivAdd->getOperand(0)
                                                                     : nullptr;
            auto *stepConst = llvm::dyn_cast_or_null<llvm::ConstantInt>(other);
            if (!stepConst || stepConst->getBitWidth() == 0 || stepConst->getBitWidth() > 64) continue;
            const int64_t step = stepConst->getSExtValue();
            bool terminates = false;
            if (step > 0 && step <= 65536) {
                if (exitPred == llvm::CmpInst::ICMP_EQ && step == 1) terminates = true;
                else if (exitPred == llvm::CmpInst::ICMP_UGE && (ivAdd->hasNoUnsignedWrap() || step == 1)) terminates = true;
                else if (exitPred == llvm::CmpInst::ICMP_UGT && ivAdd->hasNoUnsignedWrap()) terminates = true;
                else if (exitPred == llvm::CmpInst::ICMP_SGE && (ivAdd->hasNoSignedWrap() || step == 1)) terminates = true;
                else if (exitPred == llvm::CmpInst::ICMP_SGT && ivAdd->hasNoSignedWrap()) terminates = true;
            } else if (step < 0 && step >= -65536) {
                if (exitPred == llvm::CmpInst::ICMP_EQ && step == -1) terminates = true;
                else if (exitPred == llvm::CmpInst::ICMP_ULE && (ivAdd->hasNoUnsignedWrap() || step == -1)) terminates = true;
                else if (exitPred == llvm::CmpInst::ICMP_ULT && ivAdd->hasNoUnsignedWrap()) terminates = true;
                else if (exitPred == llvm::CmpInst::ICMP_SLE && (ivAdd->hasNoSignedWrap() || step == -1)) terminates = true;
                else if (exitPred == llvm::CmpInst::ICMP_SLT && ivAdd->hasNoSignedWrap()) terminates = true;
            }
            if (!terminates) continue;

            const bool isConst = llvm::isa<llvm::ConstantInt>(bound) && llvm::isa<llvm::ConstantInt>(initVal);
            if (isConst) return CountedExitKind::Constant;
            best = CountedExitKind::Uniform;
        }
    }
    return best;
}

constexpr uint64_t kForwardProgressThreshold = 1048574u;

// Recognizes a pure synthetic forward-progress counter (WebKit __wgslEnsureForwardProgress)
// whose only uses are its own +1/-1 recurrence and single-sided loop-exit guards, inside a loop
// nest where every enclosing loop provably terminates and at least one loop has a non-constant
// (uniform) bound. Constant-bounded nests are left exclusively to exact interval analysis above.
bool isPureForwardProgressCounterInUniformCountedNest(
    const llvm::Value *seed,
    const llvm::Loop *branchLoop,
    int64_t expectedStep,
    const llvm::LoopInfo &li,
    const llvm::DominatorTree &dt) {
    auto *seedInst = llvm::dyn_cast<llvm::Instruction>(seed);
    if (!seedInst) return false;
    auto *intTy = llvm::dyn_cast<llvm::IntegerType>(seedInst->getType());
    if (!intTy || intTy->getBitWidth() < 24 || intTy->getBitWidth() > 64) return false;

    llvm::DenseSet<const llvm::Instruction *> group;
    llvm::SmallVector<const llvm::Instruction *, 16> worklist;
    auto enqueue = [&](const llvm::Instruction *inst) {
        if (group.insert(inst).second) worklist.push_back(inst);
    };
    enqueue(seedInst);

    unsigned initCount = 0;
    unsigned stepCount = 0;
    const llvm::Loop *topLoop = branchLoop;
    llvm::SmallPtrSet<const llvm::Loop *, 8> touchedLoops;
    touchedLoops.insert(branchLoop);

    while (!worklist.empty()) {
        const llvm::Instruction *cur = worklist.pop_back_val();
        if (cur->getType() != intTy) return false;
        const llvm::Loop *curLoop = li.getLoopFor(cur->getParent());
        if (!curLoop) return false;
        touchedLoops.insert(curLoop);
        if (curLoop->getLoopDepth() < topLoop->getLoopDepth()) topLoop = curLoop;

        if (auto *phi = llvm::dyn_cast<llvm::PHINode>(cur)) {
            if (phi->getNumIncomingValues() == 0) return false;
            for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i) {
                const llvm::Value *inVal = phi->getIncomingValue(i);
                const llvm::BasicBlock *inBB = phi->getIncomingBlock(i);
                if (auto *c = llvm::dyn_cast<llvm::ConstantInt>(inVal)) {
                    if (curLoop->contains(inBB)) return false;  // in-loop constant reset is not a monotonic guard
                    const uint64_t u = c->getZExtValue();
                    if (expectedStep > 0) {
                        if (u != 0) return false;
                    } else {
                        if (u < kForwardProgressThreshold + 1) return false;
                    }
                    ++initCount;
                } else if (auto *inInst = llvm::dyn_cast<llvm::Instruction>(inVal)) {
                    enqueue(inInst);
                } else {
                    return false;
                }
            }
        } else if (auto *bin = llvm::dyn_cast<llvm::BinaryOperator>(cur);
                   bin && bin->getOpcode() == llvm::Instruction::Add) {
            const llvm::Value *op0 = bin->getOperand(0), *op1 = bin->getOperand(1);
            const llvm::ConstantInt *c0 = llvm::dyn_cast<llvm::ConstantInt>(op0);
            const llvm::ConstantInt *c1 = llvm::dyn_cast<llvm::ConstantInt>(op1);
            const llvm::Instruction *prev = nullptr;
            if (c1 && c1->getSExtValue() == expectedStep) prev = llvm::dyn_cast<llvm::Instruction>(op0);
            else if (c0 && c0->getSExtValue() == expectedStep) prev = llvm::dyn_cast<llvm::Instruction>(op1);
            if (!prev) return false;
            ++stepCount;
            enqueue(prev);
        } else {
            return false;
        }
    }

    if (initCount == 0 || stepCount == 0) return false;

    // Purity check: counter values must NEVER escape to memory, addresses, arithmetic, selects, or returns.
    auto isOnlyGuardCmp = [&](const llvm::ICmpInst *cmp) -> bool {
        if (cmp->use_empty()) return false;
        for (const llvm::User *u : cmp->users()) {
            auto *br = llvm::dyn_cast<llvm::BranchInst>(u);
            if (!isSingleSidedLoopExitBranch(br, li)) return false;
        }
        return true;
    };
    for (const llvm::Instruction *inst : group) {
        for (const llvm::User *u : inst->users()) {
            auto *uInst = llvm::dyn_cast<llvm::Instruction>(u);
            if (!uInst) return false;
            if (group.contains(uInst)) continue;
            if (auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(uInst)) {
                if (!isOnlyGuardCmp(cmp)) return false;
                continue;
            }
            // Allow metalfe/IndVarSimplify inner-limit rewrite: `sub K, %outerProg` (K >= 1048574) feeding only exit guards.
            if (expectedStep > 0) {
                if (auto *sub = llvm::dyn_cast<llvm::BinaryOperator>(uInst);
                    sub && sub->getOpcode() == llvm::Instruction::Sub && sub->getOperand(1) == inst) {
                    auto k = constantInterval(sub->getOperand(0));
                    if (!k || k->lo < kForwardProgressThreshold || sub->use_empty()) return false;
                    for (const llvm::User *su : sub->users()) {
                        auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(su);
                        if (!cmp || !isOnlyGuardCmp(cmp)) return false;
                    }
                    continue;
                }
            }
            return false;
        }
    }

    // Every loop in the nest up to topLoop must have a dominating non-guard counted terminating exit,
    // and at least one must have a non-constant (uniform) bound so constant-bounded nests remain
    // governed strictly by exact interval analysis above.
    bool anyUniform = false;
    llvm::SmallPtrSet<const llvm::Loop *, 8> checkedLoops;
    for (const llvm::Loop *start : touchedLoops) {
        for (const llvm::Loop *l = start; l; l = l->getParentLoop()) {
            if (checkedLoops.insert(l).second) {
                const auto kind = classifyCountedTerminatingLoop(l, dt, group);
                if (kind == CountedExitKind::None) return false;
                if (kind == CountedExitKind::Uniform) anyUniform = true;
            }
            if (l == topLoop) break;
        }
    }
    return anyUniform;
}

bool isDeadUniformForwardProgressExit(
    const llvm::BranchInst *br,
    const llvm::Loop *loop,
    const llvm::LoopInfo &li,
    const llvm::DominatorTree &dt) {
    auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(br->getCondition());
    if (!cmp) return false;
    const bool exitsTrue = !loop->contains(br->getSuccessor(0));

    for (int swap = 0; swap < 2; ++swap) {
        const llvm::Value *lhs = cmp->getOperand(swap);
        const llvm::Value *rhs = cmp->getOperand(1 - swap);
        auto pred = swap ? cmp->getSwappedPredicate() : cmp->getPredicate();
        const auto exitPred = exitsTrue ? pred : llvm::CmpInst::getInversePredicate(pred);

        if (auto k = constantInterval(rhs)) {
            // Case A: Direct +1 counter compare against WebKit forward-progress sentinel (>= 1048576 / > 1048575).
            const bool geHigh = (exitPred == llvm::CmpInst::ICMP_UGE || exitPred == llvm::CmpInst::ICMP_EQ ||
                                 exitPred == llvm::CmpInst::ICMP_SGE) && k->lo >= kForwardProgressThreshold + 2;
            const bool gtHigh = (exitPred == llvm::CmpInst::ICMP_UGT || exitPred == llvm::CmpInst::ICMP_SGT) &&
                                k->lo >= kForwardProgressThreshold + 1;
            if ((geHigh || gtHigh) &&
                isPureForwardProgressCounterInUniformCountedNest(lhs, loop, +1, li, dt)) {
                return true;
            }
            // Case C: Countdown -1 counter hitting 0.
            if (exitPred == llvm::CmpInst::ICMP_EQ && k->lo == 0 && k->hi == 0 &&
                isPureForwardProgressCounterInUniformCountedNest(lhs, loop, -1, li, dt)) {
                return true;
            }
        } else if (auto *sub = llvm::dyn_cast<llvm::BinaryOperator>(rhs);
                   sub && sub->getOpcode() == llvm::Instruction::Sub) {
            // Case B: IndVarSimplify inner-limit rewrite (`icmp eq/uge %k, (sub K, %outerProg)`).
            const bool validPred = exitPred == llvm::CmpInst::ICMP_EQ || exitPred == llvm::CmpInst::ICMP_UGE ||
                                   exitPred == llvm::CmpInst::ICMP_UGT || exitPred == llvm::CmpInst::ICMP_SGE ||
                                   exitPred == llvm::CmpInst::ICMP_SGT;
            auto k = constantInterval(sub->getOperand(0));
            if (validPred && k && k->lo >= kForwardProgressThreshold &&
                isZeroInitUnitStepHeaderPhi(lhs, loop) &&
                isPureForwardProgressCounterInUniformCountedNest(sub->getOperand(1), loop, +1, li, dt)) {
                return true;
            }
        }
    }
    return false;
}

bool isPureRemovable(const llvm::Instruction &inst) {
    if (inst.isTerminator() || inst.mayHaveSideEffects()) return false;
    return llvm::isa<llvm::PHINode>(inst) || llvm::isa<llvm::BinaryOperator>(inst) ||
           llvm::isa<llvm::CastInst>(inst) || llvm::isa<llvm::SelectInst>(inst) ||
           llvm::isa<llvm::ICmpInst>(inst);
}

// Pure-dataflow dead instruction sweep that also eliminates dead PHI cycles (e.g. an unused
// forward-progress counter across nested loops) while never modifying control flow or side effects.
void sweepDeadPureInstructions(llvm::Function &function) {
    llvm::DenseSet<llvm::Instruction *> live;
    llvm::SmallVector<llvm::Instruction *, 64> worklist;
    for (llvm::BasicBlock &bb : function) {
        for (llvm::Instruction &inst : bb) {
            if (!isPureRemovable(inst)) {
                live.insert(&inst);
                worklist.push_back(&inst);
            }
        }
    }
    while (!worklist.empty()) {
        llvm::Instruction *cur = worklist.pop_back_val();
        for (llvm::Value *op : cur->operands()) {
            if (auto *opInst = llvm::dyn_cast<llvm::Instruction>(op)) {
                if (live.insert(opInst).second) worklist.push_back(opInst);
            }
        }
    }
    llvm::SmallVector<llvm::Instruction *, 32> dead;
    for (llvm::BasicBlock &bb : function)
        for (llvm::Instruction &inst : bb)
            if (!live.contains(&inst)) dead.push_back(&inst);
    for (llvm::Instruction *inst : dead) inst->dropAllReferences();
    for (llvm::Instruction *inst : dead) inst->eraseFromParent();
}

struct FunctionAnalysisCache {
    llvm::ModuleAnalysisManager modules;
    llvm::FunctionAnalysisManager functions;

    FunctionAnalysisCache() {
        modules.registerPass([] { return llvm::PassInstrumentationAnalysis(); });
        functions.registerPass([] { return llvm::PassInstrumentationAnalysis(); });
        functions.registerPass([this] { return llvm::ModuleAnalysisManagerFunctionProxy(modules); });
        functions.registerPass([] { return llvm::DominatorTreeAnalysis(); });
        functions.registerPass([] { return llvm::LoopAnalysis(); });
        functions.registerPass([] { return llvm::AssumptionAnalysis(); });
        functions.registerPass([] { return llvm::TargetLibraryAnalysis(); });
        functions.registerPass([] { return llvm::TargetIRAnalysis(); });
        functions.registerPass([] { return llvm::ScalarEvolutionAnalysis(); });
        functions.registerPass([] { return llvm::OptimizationRemarkEmitterAnalysis(); });
    }

    FunctionAnalysisCache(const FunctionAnalysisCache &) = delete;
    FunctionAnalysisCache &operator=(const FunctionAnalysisCache &) = delete;

    void invalidate(llvm::Function &function) {
        functions.invalidate(function, llvm::PreservedAnalyses::none());
    }
};

bool foldDeadBoundedLoopExitsPass(llvm::Function &function, FunctionAnalysisCache &cache) {
    if (function.isDeclaration() || function.size() < 2) return false;

    auto &dt = cache.functions.getResult<llvm::DominatorTreeAnalysis>(function);
    auto &li = cache.functions.getResult<llvm::LoopAnalysis>(function);
    if (li.empty()) return false;
    auto &se = cache.functions.getResult<llvm::ScalarEvolutionAnalysis>(function);

    BoundedLoopAnalyzer analyzer(li, se);
    llvm::DenseMap<const llvm::Value *, Interval> ranges;
    llvm::DenseSet<const llvm::BasicBlock *> visited;

    auto rangeOf = [&](const llvm::Value *v) -> std::optional<Interval> {
        if (auto c = constantInterval(v)) return c;
        auto it = ranges.find(v);
        return it == ranges.end() ? std::nullopt : std::optional(it->second);
    };

    llvm::ReversePostOrderTraversal<llvm::Function *> rpo(&function);
    for (llvm::BasicBlock *bb : rpo) {
        llvm::Loop *loop = li.getLoopFor(bb);
        if (loop && loop->getHeader() == bb) {
            const llvm::BasicBlock *pre = loop->getLoopPreheader() ? loop->getLoopPreheader() : loop->getLoopPredecessor();
            const llvm::BasicBlock *latch = loop->getLoopLatch();
            const auto maxB = analyzer.maxBackedges(loop);
            if (pre && latch && maxB && visited.contains(pre)) {
                for (const llvm::PHINode &phi : bb->phis()) {
                    const auto *intTy = llvm::dyn_cast<llvm::IntegerType>(phi.getType());
                    if (!intTy || intTy->getBitWidth() == 0 || intTy->getBitWidth() > 64) continue;
                    if (phi.getNumIncomingValues() != 2) continue;
                    const int preIdx = phi.getBasicBlockIndex(pre);
                    if (preIdx < 0 || phi.getBasicBlockIndex(latch) < 0) continue;
                    const auto initR = rangeOf(phi.getIncomingValue(preIdx));
                    if (!initR) continue;
                    const auto deltaRes = analyzer.loopDelta(loop, &phi);
                    if (!deltaRes) continue;
                    if (auto bound = addScaledNoWrap(*initR, deltaRes->delta, *maxB)) {
                        if (!deltaRes->maxHeaderPhi || bound->hi <= *deltaRes->maxHeaderPhi)
                            ranges[&phi] = *bound;
                    }
                }
            }
        } else {
            for (const llvm::PHINode &phi : bb->phis()) {
                const auto *intTy = llvm::dyn_cast<llvm::IntegerType>(phi.getType());
                if (!intTy || intTy->getBitWidth() == 0 || intTy->getBitWidth() > 64) continue;
                if (phi.getNumIncomingValues() == 0) continue;
                std::optional<Interval> merged;
                bool ok = true;
                for (unsigned i = 0; i < phi.getNumIncomingValues(); ++i) {
                    if (!visited.contains(phi.getIncomingBlock(i))) {
                        ok = false;
                        break;
                    }
                    const auto inR = rangeOf(phi.getIncomingValue(i));
                    if (!inR) {
                        ok = false;
                        break;
                    }
                    merged = merged ? joinInterval(merged, inR) : inR;
                }
                if (ok && merged) ranges[&phi] = *merged;
            }
        }

        for (const llvm::Instruction &inst : *bb) {
            if (llvm::isa<llvm::PHINode>(inst)) continue;
            const auto *intTy = llvm::dyn_cast<llvm::IntegerType>(inst.getType());
            if (!intTy || intTy->getBitWidth() == 0 || intTy->getBitWidth() > 64) continue;
            std::optional<Interval> out;
            if (auto *bin = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
                if (bin->getOpcode() == llvm::Instruction::Add)
                    out = addNoWrap(rangeOf(bin->getOperand(0)), rangeOf(bin->getOperand(1)));
                else if (bin->getOpcode() == llvm::Instruction::Sub)
                    out = subNoWrap(rangeOf(bin->getOperand(0)), rangeOf(bin->getOperand(1)));
            } else if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(&inst)) {
                out = zextInterval(rangeOf(zext->getOperand(0)), intTy->getBitWidth());
            } else if (auto *sext = llvm::dyn_cast<llvm::SExtInst>(&inst)) {
                out = sextInterval(rangeOf(sext->getOperand(0)), intTy->getBitWidth());
            } else if (auto *trunc = llvm::dyn_cast<llvm::TruncInst>(&inst)) {
                out = truncInterval(rangeOf(trunc->getOperand(0)), intTy->getBitWidth());
            } else if (auto *sel = llvm::dyn_cast<llvm::SelectInst>(&inst)) {
                out = joinInterval(rangeOf(sel->getTrueValue()), rangeOf(sel->getFalseValue()));
            }
            if (out) ranges[&inst] = *out;
        }
        visited.insert(bb);
    }

    auto evalConstCmp = [&](const llvm::ICmpInst *cmp) -> std::optional<bool> {
        const auto lhs = rangeOf(cmp->getOperand(0)), rhs = rangeOf(cmp->getOperand(1));
        if (!lhs || !rhs) return std::nullopt;
        return evalICmp(cmp->getPredicate(), *lhs, *rhs);
    };

    // Collect provably-constant branch conditions (Phase 1: exact constant-bound interval
    // analysis including pre-loop forward-progress guards & compound select/or loop exits;
    // Phase 2: pure WebKit forward-progress guards in uniform-bounded counted loops).
    llvm::SmallVector<std::pair<llvm::BranchInst *, bool>, 8> foldedBranches;
    bool simplifiedCompound = false;
    for (llvm::BasicBlock &bb : function) {
        auto *br = llvm::dyn_cast<llvm::BranchInst>(bb.getTerminator());
        if (!br || !br->isConditional()) continue;
        llvm::Loop *loop = li.getLoopFor(&bb);

        if (!loop) {
            // Exact interval folding for post-loop / pre-loop forward-progress guards (e.g. `%p + 2 > 1048575`).
            auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(br->getCondition());
            if (!cmp) continue;
            auto k0 = constantInterval(cmp->getOperand(0)), k1 = constantInterval(cmp->getOperand(1));
            const bool hasHighSentinel = (k0 && k0->lo >= kForwardProgressThreshold) ||
                                         (k1 && k1->lo >= kForwardProgressThreshold);
            if (!hasHighSentinel) continue;
            if (const auto val = evalConstCmp(cmp)) foldedBranches.emplace_back(br, *val);
            continue;
        }

        const bool exitsTrue = !loop->contains(br->getSuccessor(0));
        const bool exitsFalse = !loop->contains(br->getSuccessor(1));
        if (exitsTrue == exitsFalse) continue;  // not a single-sided loop exit

        if (auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(br->getCondition())) {
            bool folded = false;
            if (const auto val = evalConstCmp(cmp)) {
                // Only fold when the exiting branch is provably NEVER taken (dead exit).
                const bool exitTaken = (*val && exitsTrue) || (!*val && exitsFalse);
                if (!exitTaken) {
                    foldedBranches.emplace_back(br, *val);
                    folded = true;
                }
            }
            if (!folded && isDeadUniformForwardProgressExit(br, loop, li, dt)) {
                // Fold toward the non-exiting successor.
                foldedBranches.emplace_back(br, !exitsTrue);
            }
            continue;
        }

        // Handle compound loop-exit conditions emitted by metalfe (e.g. `select i1 %ivDone, i1 true, i1 %guard`
        // or `or i1 %ivDone, %guard` where %guard is provably false by exact interval analysis).
        llvm::Value *cond = br->getCondition();
        if (auto *sel = llvm::dyn_cast<llvm::SelectInst>(cond)) {
            auto *tConst = llvm::dyn_cast<llvm::ConstantInt>(sel->getTrueValue());
            auto *fConst = llvm::dyn_cast<llvm::ConstantInt>(sel->getFalseValue());
            if (tConst && tConst->isOne()) {
                // logical OR: cond || falseVal
                if (auto *c = llvm::dyn_cast<llvm::ICmpInst>(sel->getFalseValue())) {
                    if (auto v = evalConstCmp(c); v && !*v) {
                        br->setCondition(sel->getCondition());
                        simplifiedCompound = true;
                    }
                } else if (auto *c = llvm::dyn_cast<llvm::ICmpInst>(sel->getCondition())) {
                    if (auto v = evalConstCmp(c); v && !*v) {
                        br->setCondition(sel->getFalseValue());
                        simplifiedCompound = true;
                    }
                }
            } else if (fConst && fConst->isZero()) {
                // logical AND: cond && trueVal
                if (auto *c = llvm::dyn_cast<llvm::ICmpInst>(sel->getTrueValue())) {
                    if (auto v = evalConstCmp(c); v && *v) {
                        br->setCondition(sel->getCondition());
                        simplifiedCompound = true;
                    }
                } else if (auto *c = llvm::dyn_cast<llvm::ICmpInst>(sel->getCondition())) {
                    if (auto v = evalConstCmp(c); v && *v) {
                        br->setCondition(sel->getTrueValue());
                        simplifiedCompound = true;
                    }
                }
            }
        } else if (auto *bin = llvm::dyn_cast<llvm::BinaryOperator>(cond);
                   bin && (bin->getOpcode() == llvm::Instruction::Or || bin->getOpcode() == llvm::Instruction::And)) {
            const bool isOr = bin->getOpcode() == llvm::Instruction::Or;
            for (unsigned idx = 0; idx < 2; ++idx) {
                if (auto *c = llvm::dyn_cast<llvm::ICmpInst>(bin->getOperand(idx))) {
                    if (auto v = evalConstCmp(c); v && (*v == !isOr)) {
                        br->setCondition(bin->getOperand(1 - idx));
                        simplifiedCompound = true;
                        break;
                    }
                }
            }
        }
    }

    if (foldedBranches.empty() && !simplifiedCompound) return false;

    for (auto [br, condVal] : foldedBranches) {
        llvm::BasicBlock *bb = br->getParent();
        llvm::BasicBlock *taken = br->getSuccessor(condVal ? 0 : 1);
        llvm::BasicBlock *dead = br->getSuccessor(condVal ? 1 : 0);
        dead->removePredecessor(bb);
        llvm::BranchInst::Create(taken, br->getIterator());
        br->eraseFromParent();
    }

    llvm::EliminateUnreachableBlocks(function);

    bool merged = true;
    while (merged) {
        merged = false;
        for (auto it = std::next(function.begin()); it != function.end();) {
            llvm::BasicBlock *bb = &*it++;
            if (llvm::MergeBlockIntoPredecessor(bb)) merged = true;
        }
    }

    // Simplify trivial single-entry PHIs created after dead-edge removal so subsequent passes see exact init values.
    for (llvm::BasicBlock &bb : function) {
        for (auto it = bb.begin(); it != bb.end();) {
            auto *phi = llvm::dyn_cast<llvm::PHINode>(&*it++);
            if (!phi) break;
            if (llvm::Value *v = phi->hasConstantValue()) {
                phi->replaceAllUsesWith(v);
                phi->eraseFromParent();
            }
        }
    }

    sweepDeadPureInstructions(function);
    return true;
}

// Returns true iff `loop` has a dominating logical right-shift halving induction variable
// (e.g. `for (uint stride = 32u; stride > 0u; stride >>= 1)`), proving it executes at most
// `bitWidth` iterations (<= 64).
bool isBoundedRightShiftLoop(const llvm::Loop *loop, const llvm::DominatorTree &dt, uint64_t maxSafeTrips) {
    const llvm::BasicBlock *pre = loop->getLoopPreheader() ? loop->getLoopPreheader() : loop->getLoopPredecessor();
    const llvm::BasicBlock *latch = loop->getLoopLatch();
    if (!pre || !latch) return false;

    llvm::SmallVector<llvm::BasicBlock *, 4> exitingBlocks;
    loop->getExitingBlocks(exitingBlocks);
    for (llvm::BasicBlock *exiting : exitingBlocks) {
        if (!dt.dominates(exiting, latch)) continue;
        auto *br = llvm::dyn_cast<llvm::BranchInst>(exiting->getTerminator());
        if (!br || !br->isConditional()) continue;
        const bool exitsTrue = !loop->contains(br->getSuccessor(0));
        const bool exitsFalse = !loop->contains(br->getSuccessor(1));
        if (exitsTrue == exitsFalse) continue;
        auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(br->getCondition());
        if (!cmp) continue;

        for (int swap = 0; swap < 2; ++swap) {
            const llvm::Value *lhs = cmp->getOperand(swap);
            const llvm::Value *rhs = cmp->getOperand(1 - swap);
            auto k = constantInterval(rhs);
            if (!k || k->lo != k->hi) continue;
            auto pred = swap ? cmp->getSwappedPredicate() : cmp->getPredicate();
            const auto exitPred = exitsTrue ? pred : llvm::CmpInst::getInversePredicate(pred);

            const llvm::PHINode *phi = llvm::dyn_cast<llvm::PHINode>(lhs);
            const llvm::BinaryOperator *lshr = nullptr;
            bool cmpOnNext = false;
            if (phi) {
                if (phi->getParent() != loop->getHeader() || phi->getNumIncomingValues() != 2) continue;
                const int preIdx = phi->getBasicBlockIndex(pre), latchIdx = phi->getBasicBlockIndex(latch);
                if (preIdx < 0 || latchIdx < 0) continue;
                lshr = llvm::dyn_cast<llvm::BinaryOperator>(phi->getIncomingValue(latchIdx));
            } else if (auto *bin = llvm::dyn_cast<llvm::BinaryOperator>(lhs);
                       bin && bin->getOpcode() == llvm::Instruction::LShr) {
                auto *p = llvm::dyn_cast<llvm::PHINode>(bin->getOperand(0));
                if (!p || p->getParent() != loop->getHeader() || p->getNumIncomingValues() != 2) continue;
                const int preIdx = p->getBasicBlockIndex(pre), latchIdx = p->getBasicBlockIndex(latch);
                if (preIdx < 0 || latchIdx < 0 || p->getIncomingValue(latchIdx) != bin) continue;
                phi = p;
                lshr = bin;
                cmpOnNext = true;
            }
            if (!phi || !lshr || lshr->getOpcode() != llvm::Instruction::LShr || lshr->getOperand(0) != phi) continue;
            auto shiftAmt = constantInterval(lshr->getOperand(1));
            if (!shiftAmt || shiftAmt->lo == 0 || shiftAmt->lo >= k->bits) continue;
            const unsigned maxTrips = (k->bits + unsigned(shiftAmt->lo) - 1) / unsigned(shiftAmt->lo) + 1;
            if (maxTrips > maxSafeTrips) continue;

            if (cmpOnNext) {
                if ((exitPred == llvm::CmpInst::ICMP_EQ || exitPred == llvm::CmpInst::ICMP_ULE) && k->lo == 0)
                    return true;
                if (exitPred == llvm::CmpInst::ICMP_ULT && k->lo <= 1) return true;
            } else {
                const uint64_t stepThreshold = uint64_t(1) << shiftAmt->lo;
                if (exitPred == llvm::CmpInst::ICMP_ULT && k->lo >= stepThreshold) return true;
                if (exitPred == llvm::CmpInst::ICMP_ULE && k->lo + 1 >= stepThreshold) return true;
            }
        }
    }
    return false;
}

// Returns true iff `loop` is a uniform-bounded counted loop whose dominating non-guard exit is
// mathematically proven to execute at most `maxSafeTrips` header iterations (never relies on an
// unbounded runtime value staying below the forward-progress sentinel).
bool isUniformCountedLoopBoundedBy(
    const llvm::Loop *loop,
    const llvm::DominatorTree &dt,
    llvm::ScalarEvolution &se,
    uint64_t maxSafeTrips) {
    if (maxSafeTrips == 0) return false;
    const llvm::BasicBlock *pre = loop->getLoopPreheader() ? loop->getLoopPreheader() : loop->getLoopPredecessor();
    const llvm::BasicBlock *latch = loop->getLoopLatch();
    if (!pre || !latch) return false;

    llvm::SmallVector<llvm::BasicBlock *, 4> exitingBlocks;
    loop->getExitingBlocks(exitingBlocks);
    for (llvm::BasicBlock *exiting : exitingBlocks) {
        if (!dt.dominates(exiting, latch)) continue;
        auto *br = llvm::dyn_cast<llvm::BranchInst>(exiting->getTerminator());
        if (!br || !br->isConditional()) continue;
        const bool exitsTrue = !loop->contains(br->getSuccessor(0));
        const bool exitsFalse = !loop->contains(br->getSuccessor(1));
        if (exitsTrue == exitsFalse) continue;
        auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(br->getCondition());
        if (!cmp) continue;

        for (int swap = 0; swap < 2; ++swap) {
            const llvm::Value *ivCmp = cmp->getOperand(swap);
            const llvm::Value *bound = cmp->getOperand(1 - swap);
            if (!loop->isLoopInvariant(bound)) continue;
            auto *boundTy = llvm::dyn_cast<llvm::IntegerType>(bound->getType());
            if (!boundTy || boundTy->getBitWidth() == 0 || boundTy->getBitWidth() > 64) continue;
            const unsigned ivBits = boundTy->getBitWidth();

            auto pred = swap ? cmp->getSwappedPredicate() : cmp->getPredicate();
            const auto exitPred = exitsTrue ? pred : llvm::CmpInst::getInversePredicate(pred);
            if (exitPred != llvm::CmpInst::ICMP_EQ &&
                exitPred != llvm::CmpInst::ICMP_UGE &&
                exitPred != llvm::CmpInst::ICMP_UGT)
                continue;

            const llvm::PHINode *ivPhi = llvm::dyn_cast<llvm::PHINode>(ivCmp);
            const llvm::BinaryOperator *ivAdd = nullptr;
            bool cmpOnNext = false;
            if (ivPhi) {
                if (ivPhi->getParent() != loop->getHeader() || ivPhi->getNumIncomingValues() != 2) continue;
                const int preIdx = ivPhi->getBasicBlockIndex(pre), latchIdx = ivPhi->getBasicBlockIndex(latch);
                if (preIdx < 0 || latchIdx < 0) continue;
                auto init = constantInterval(ivPhi->getIncomingValue(preIdx));
                if (!init || init->lo != 0 || init->hi != 0) continue;
                ivAdd = llvm::dyn_cast<llvm::BinaryOperator>(ivPhi->getIncomingValue(latchIdx));
            } else if (auto *bin = llvm::dyn_cast<llvm::BinaryOperator>(ivCmp);
                       bin && bin->getOpcode() == llvm::Instruction::Add) {
                for (unsigned idx = 0; idx < 2; ++idx) {
                    if (auto *p = llvm::dyn_cast<llvm::PHINode>(bin->getOperand(idx));
                        p && p->getParent() == loop->getHeader() && p->getNumIncomingValues() == 2) {
                        const int preIdx = p->getBasicBlockIndex(pre), latchIdx = p->getBasicBlockIndex(latch);
                        if (preIdx >= 0 && latchIdx >= 0 && p->getIncomingValue(latchIdx) == bin) {
                            auto init = constantInterval(p->getIncomingValue(preIdx));
                            if (!init || init->lo != 0 || init->hi != 0) continue;
                            ivPhi = p;
                            ivAdd = bin;
                            cmpOnNext = true;
                            break;
                        }
                    }
                }
            }
            if (!ivPhi || !ivAdd || ivAdd->getOpcode() != llvm::Instruction::Add) continue;
            const llvm::Value *other = ivAdd->getOperand(0) == ivPhi ? ivAdd->getOperand(1)
                                     : ivAdd->getOperand(1) == ivPhi ? ivAdd->getOperand(0)
                                                                     : nullptr;
            auto step = constantInterval(other);
            if (!step || step->lo != 1 || step->hi != 1) continue;

            const uint64_t maxForBits = ivBits == 64 ? UINT64_MAX : (uint64_t(1) << ivBits) - 1;

            // Narrow IV types cannot exceed 2^ivBits iterations even across wrap-around for EQ/UGE.
            // ICMP_UGT is excluded because bound == maxForBits makes `iv > bound` always false (infinite loop).
            if (exitPred != llvm::CmpInst::ICMP_UGT && ivBits < 64 && (uint64_t(1) << ivBits) <= maxSafeTrips)
                return true;

            if (!se.isSCEVable(bound->getType())) continue;
            const llvm::ConstantRange &cr = se.getUnsignedRange(se.getSCEV(const_cast<llvm::Value *>(bound)));
            const llvm::APInt &minAP = cr.getUnsignedMin();
            const llvm::APInt &maxAP = cr.getUnsignedMax();
            if (minAP.getActiveBits() > 64 || maxAP.getActiveBits() > 64) continue;
            const uint64_t boundMin = minAP.getZExtValue();
            const uint64_t boundMax = maxAP.getZExtValue();

            if (exitPred == llvm::CmpInst::ICMP_UGT && boundMax >= maxForBits) continue;

            if (cmpOnNext) {
                if (exitPred == llvm::CmpInst::ICMP_EQ && boundMin >= 1 && boundMax <= maxSafeTrips) return true;
                if (exitPred == llvm::CmpInst::ICMP_UGE && boundMax <= maxSafeTrips) return true;
                if (exitPred == llvm::CmpInst::ICMP_UGT && boundMax < maxSafeTrips) return true;
            } else {
                if ((exitPred == llvm::CmpInst::ICMP_EQ || exitPred == llvm::CmpInst::ICMP_UGE) &&
                    boundMax < maxSafeTrips)
                    return true;
                if (exitPred == llvm::CmpInst::ICMP_UGT && boundMax < UINT64_MAX && boundMax + 1 < maxSafeTrips)
                    return true;
            }
        }
    }
    return false;
}

// Recognizes and folds macOS 26 WebKit's block-scoped volatile forward-progress watchdog on a
// non-escaping thread-private stack alloca:
//   { volatile uint32_t __wgslEnsureForwardProgress = 0;
//     if (!__wgslEnsureForwardProgress)
//       for (...) { if (++__wgslEnsureForwardProgress == 4294967295u) break; ... } }
// Because addrspace(0) alloca is strictly thread-private and never escapes, folding its provably-dead
// entry and exit guards on provably-terminating loops is 100% sound and unlocks 4x partial unrolling
// plus constant-load hoisting on real Safari WebGPU shaders.
bool foldDeadVolatileForwardProgressPass(llvm::Function &function, FunctionAnalysisCache &cache) {
    if (function.isDeclaration() || function.size() < 2) return false;

    llvm::SmallVector<llvm::AllocaInst *, 8> allocas;
    for (llvm::Instruction &inst : function.getEntryBlock()) {
        if (auto *ai = llvm::dyn_cast<llvm::AllocaInst>(&inst)) {
            auto *intTy = llvm::dyn_cast<llvm::IntegerType>(ai->getAllocatedType());
            if (intTy && intTy->getBitWidth() >= 24 && intTy->getBitWidth() <= 64 &&
                !ai->isArrayAllocation() && ai->getAddressSpace() == 0) {
                allocas.push_back(ai);
            }
        }
    }
    if (allocas.empty()) return false;

    auto &dt = cache.functions.getResult<llvm::DominatorTreeAnalysis>(function);
    auto &li = cache.functions.getResult<llvm::LoopAnalysis>(function);
    if (li.empty()) return false;
    auto &se = cache.functions.getResult<llvm::ScalarEvolutionAnalysis>(function);

    llvm::SmallVector<std::pair<llvm::BranchInst *, bool>, 8> foldedBranches;
    llvm::SmallVector<llvm::Instruction *, 32> deadInsts;
    llvm::DenseSet<const llvm::BranchInst *> plannedBranches;

    for (llvm::AllocaInst *ai : allocas) {
        auto *intTy = llvm::cast<llvm::IntegerType>(ai->getAllocatedType());
        const unsigned bits = intTy->getBitWidth();

        llvm::StoreInst *initStore = nullptr;
        llvm::StoreInst *stepStore = nullptr;
        llvm::LoadInst *stepLoad = nullptr;
        llvm::BinaryOperator *stepAdd = nullptr;
        llvm::SmallVector<llvm::LoadInst *, 4> entryLoads;
        llvm::SmallVector<llvm::Instruction *, 8> lifetimeInsts;
        bool valid = true;

        // Pass 1: classify every user of `ai` and reject any escape or unexpected access.
        llvm::SmallVector<llvm::StoreInst *, 4> stores;
        llvm::SmallVector<llvm::LoadInst *, 4> loads;
        for (llvm::User *u : ai->users()) {
            if (auto *intr = llvm::dyn_cast<llvm::IntrinsicInst>(u)) {
                const auto id = intr->getIntrinsicID();
                if (id == llvm::Intrinsic::lifetime_start || id == llvm::Intrinsic::lifetime_end) {
                    lifetimeInsts.push_back(intr);
                    continue;
                }
                valid = false;
                break;
            }
            if (auto *bc = llvm::dyn_cast<llvm::BitCastInst>(u)) {
                bool bcOk = true;
                for (llvm::User *bu : bc->users()) {
                    auto *intr = llvm::dyn_cast<llvm::IntrinsicInst>(bu);
                    if (!intr || (intr->getIntrinsicID() != llvm::Intrinsic::lifetime_start &&
                                  intr->getIntrinsicID() != llvm::Intrinsic::lifetime_end)) {
                        bcOk = false;
                        break;
                    }
                    lifetimeInsts.push_back(intr);
                }
                if (!bcOk) {
                    valid = false;
                    break;
                }
                lifetimeInsts.push_back(bc);
                continue;
            }
            if (auto *st = llvm::dyn_cast<llvm::StoreInst>(u)) {
                if (st->getPointerOperand() != ai || st->getValueOperand()->getType() != intTy || st->isAtomic()) {
                    valid = false;
                    break;
                }
                stores.push_back(st);
                continue;
            }
            if (auto *ld = llvm::dyn_cast<llvm::LoadInst>(u)) {
                if (ld->getPointerOperand() != ai || ld->getType() != intTy || ld->isAtomic()) {
                    valid = false;
                    break;
                }
                loads.push_back(ld);
                continue;
            }
            valid = false;
            break;
        }
        if (!valid || stores.size() != 2 || loads.empty()) continue;

        for (llvm::StoreInst *st : stores) {
            if (auto c = constantInterval(st->getValueOperand()); c && c->lo == 0 && c->hi == 0) {
                if (initStore) {
                    valid = false;
                    break;
                }
                initStore = st;
            } else if (auto *bin = llvm::dyn_cast<llvm::BinaryOperator>(st->getValueOperand());
                       bin && bin->getOpcode() == llvm::Instruction::Add) {
                if (stepStore) {
                    valid = false;
                    break;
                }
                llvm::Value *op0 = bin->getOperand(0), *op1 = bin->getOperand(1);
                llvm::LoadInst *ld = nullptr;
                if (auto c1 = constantInterval(op1); c1 && c1->lo == 1 && c1->hi == 1)
                    ld = llvm::dyn_cast<llvm::LoadInst>(op0);
                else if (auto c0 = constantInterval(op0); c0 && c0->lo == 1 && c0->hi == 1)
                    ld = llvm::dyn_cast<llvm::LoadInst>(op1);
                if (!ld || ld->getPointerOperand() != ai || ld->getParent() != st->getParent() ||
                    bin->getParent() != st->getParent()) {
                    valid = false;
                    break;
                }
                stepStore = st;
                stepLoad = ld;
                stepAdd = bin;
            } else {
                valid = false;
                break;
            }
        }
        if (!valid || !initStore || !stepStore || !stepLoad || !stepAdd) continue;

        // Verify no intervening store to `ai` between stepLoad and stepStore (and stepLoad precedes stepStore).
        auto comesBeforeNoOtherStore = [&](llvm::Instruction *first, llvm::Instruction *second) -> bool {
            if (first->getParent() != second->getParent()) return false;
            for (auto it = std::next(first->getIterator()), end = first->getParent()->end(); it != end; ++it) {
                if (&*it == second) return true;
                if (auto *st = llvm::dyn_cast<llvm::StoreInst>(&*it); st && st->getPointerOperand() == ai)
                    return false;
            }
            return false;
        };
        if (!comesBeforeNoOtherStore(stepLoad, stepStore)) continue;

        // Verify stepLoad's only use is stepAdd.
        if (!stepLoad->hasOneUse() || *stepLoad->user_begin() != stepAdd) continue;

        // Verify stepLoad is inside a loop `L`, and initStore is immediately outside `L` in the same parent loop
        // (resetting the alloca to 0 before every entry to `L`).
        llvm::Loop *loop = li.getLoopFor(stepLoad->getParent());
        if (!loop || !loop->getLoopLatch()) continue;
        if (loop->contains(initStore->getParent())) continue;
        if (li.getLoopFor(initStore->getParent()) != loop->getParentLoop()) continue;
        if (!dt.dominates(initStore->getParent(), loop->getHeader())) continue;

        // Classify all other loads as entry-guard loads immediately after initStore.
        llvm::SmallVector<std::pair<llvm::BranchInst *, bool>, 4> localBranches;
        llvm::SmallVector<llvm::Instruction *, 8> localDead;
        for (llvm::LoadInst *ld : loads) {
            if (ld == stepLoad) continue;
            if (!comesBeforeNoOtherStore(initStore, ld)) {
                valid = false;
                break;
            }
            if (ld->use_empty()) {
                entryLoads.push_back(ld);
                continue;
            }
            for (llvm::User *lu : ld->users()) {
                auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(lu);
                if (!cmp || cmp->use_empty()) {
                    valid = false;
                    break;
                }
                const llvm::Value *other = cmp->getOperand(0) == ld ? cmp->getOperand(1) : cmp->getOperand(0);
                auto zero = constantInterval(other);
                if (!zero || zero->lo != 0 || zero->hi != 0) {
                    valid = false;
                    break;
                }
                const auto pred = cmp->getOperand(0) == ld ? cmp->getPredicate() : cmp->getSwappedPredicate();
                std::optional<bool> constVal;
                if (pred == llvm::CmpInst::ICMP_EQ) constVal = true;
                else if (pred == llvm::CmpInst::ICMP_NE) constVal = false;
                else {
                    valid = false;
                    break;
                }
                for (llvm::User *cu : cmp->users()) {
                    auto *br = llvm::dyn_cast<llvm::BranchInst>(cu);
                    if (!br || !br->isConditional() || plannedBranches.contains(br)) {
                        valid = false;
                        break;
                    }
                    localBranches.emplace_back(br, *constVal);
                }
                if (!valid) break;
                localDead.push_back(cmp);
            }
            if (!valid) break;
            entryLoads.push_back(ld);
        }
        if (!valid) continue;

        // Verify stepAdd's only non-stepStore uses are high-sentinel loop-exit compares on `loop`.
        uint64_t minSafeTrips = UINT64_MAX;
        unsigned exitGuardCount = 0;
        for (llvm::User *au : stepAdd->users()) {
            if (au == stepStore) continue;
            auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(au);
            if (!cmp || cmp->use_empty()) {
                valid = false;
                break;
            }
            const bool addOnLhs = cmp->getOperand(0) == stepAdd;
            const llvm::Value *rhs = addOnLhs ? cmp->getOperand(1) : cmp->getOperand(0);
            auto k = constantInterval(rhs);
            if (!k || k->lo != k->hi) {
                valid = false;
                break;
            }
            const auto pred = addOnLhs ? cmp->getPredicate() : cmp->getSwappedPredicate();
            for (llvm::User *cu : cmp->users()) {
                auto *br = llvm::dyn_cast<llvm::BranchInst>(cu);
                if (!br || !br->isConditional() || plannedBranches.contains(br) ||
                    li.getLoopFor(br->getParent()) != loop) {
                    valid = false;
                    break;
                }
                const bool exitsTrue = !loop->contains(br->getSuccessor(0));
                const bool exitsFalse = !loop->contains(br->getSuccessor(1));
                if (exitsTrue == exitsFalse) {
                    valid = false;
                    break;
                }
                const auto exitPred = exitsTrue ? pred : llvm::CmpInst::getInversePredicate(pred);
                std::optional<uint64_t> safeTrips;
                if (exitPred == llvm::CmpInst::ICMP_EQ || exitPred == llvm::CmpInst::ICMP_UGE) {
                    if (k->lo >= kForwardProgressThreshold + 1) safeTrips = k->lo - 1;
                } else if (exitPred == llvm::CmpInst::ICMP_UGT) {
                    if (k->lo >= kForwardProgressThreshold) safeTrips = k->lo;
                } else if (exitPred == llvm::CmpInst::ICMP_SGE) {
                    if (k->lo >= kForwardProgressThreshold + 1 && k->lo <= Interval::maxSigned(bits))
                        safeTrips = k->lo - 1;
                } else if (exitPred == llvm::CmpInst::ICMP_SGT) {
                    if (k->lo >= kForwardProgressThreshold && k->lo <= Interval::maxSigned(bits))
                        safeTrips = k->lo;
                }
                if (!safeTrips) {
                    valid = false;
                    break;
                }
                minSafeTrips = std::min(minSafeTrips, *safeTrips);
                // Fold toward the non-exiting (in-loop) successor.
                localBranches.emplace_back(br, !exitsTrue);
                ++exitGuardCount;
            }
            if (!valid) break;
            localDead.push_back(cmp);
        }
        if (!valid || exitGuardCount == 0 || minSafeTrips < kForwardProgressThreshold) continue;

        // Prove `loop` terminates within `minSafeTrips` iterations:
        //   (1) SCEV constant max backedge-taken count + 1 <= minSafeTrips (i.e. backedges < minSafeTrips), OR
        //   (2) logical right-shift halving loop (<= bitWidth iterations), OR
        //   (3) CountedExitKind::Uniform loop with a proven upper bound <= minSafeTrips.
        // Constant-bounded loops exceeding minSafeTrips and unbounded uniform loops are rejected.
        bool bounded = false;
        if (auto *c = llvm::dyn_cast<llvm::SCEVConstant>(se.getConstantMaxBackedgeTakenCount(loop))) {
            if (c->getAPInt().getActiveBits() <= 64 && c->getAPInt().getZExtValue() < minSafeTrips)
                bounded = true;
        }
        if (!bounded && isBoundedRightShiftLoop(loop, dt, minSafeTrips)) bounded = true;
        if (!bounded) {
            llvm::DenseSet<const llvm::Instruction *> emptyGuard;
            if (classifyCountedTerminatingLoop(loop, dt, emptyGuard) == CountedExitKind::Uniform &&
                isUniformCountedLoopBoundedBy(loop, dt, se, minSafeTrips))
                bounded = true;
        }
        if (!bounded) continue;

        for (auto &b : localBranches) {
            plannedBranches.insert(b.first);
            foldedBranches.push_back(b);
        }
        deadInsts.append(localDead.begin(), localDead.end());
        deadInsts.push_back(stepStore);
        deadInsts.push_back(stepAdd);
        deadInsts.push_back(stepLoad);
        for (llvm::LoadInst *ld : entryLoads) deadInsts.push_back(ld);
        deadInsts.push_back(initStore);
        deadInsts.append(lifetimeInsts.begin(), lifetimeInsts.end());
        deadInsts.push_back(ai);
    }

    if (foldedBranches.empty()) return false;

    for (auto [br, condVal] : foldedBranches) {
        llvm::BasicBlock *bb = br->getParent();
        llvm::BasicBlock *taken = br->getSuccessor(condVal ? 0 : 1);
        llvm::BasicBlock *dead = br->getSuccessor(condVal ? 1 : 0);
        dead->removePredecessor(bb);
        llvm::BranchInst::Create(taken, br->getIterator());
        br->eraseFromParent();
    }

    // Drop references on the dead volatile guard instructions before erasing so volatile loads/stores
    // and their alloca are removed completely (never left behind in the IR).
    llvm::DenseSet<llvm::Instruction *> uniqueDead(deadInsts.begin(), deadInsts.end());
    for (llvm::Instruction *inst : uniqueDead) inst->dropAllReferences();
    for (llvm::Instruction *inst : uniqueDead) inst->eraseFromParent();

    llvm::EliminateUnreachableBlocks(function);

    bool merged = true;
    while (merged) {
        merged = false;
        for (auto it = std::next(function.begin()); it != function.end();) {
            llvm::BasicBlock *bb = &*it++;
            if (llvm::MergeBlockIntoPredecessor(bb)) merged = true;
        }
    }

    for (llvm::BasicBlock &bb : function) {
        for (auto it = bb.begin(); it != bb.end();) {
            auto *phi = llvm::dyn_cast<llvm::PHINode>(&*it++);
            if (!phi) break;
            if (llvm::Value *v = phi->hasConstantValue()) {
                phi->replaceAllUsesWith(v);
                phi->eraseFromParent();
            }
        }
    }

    sweepDeadPureInstructions(function);
    return true;
}

bool foldDeadBoundedLoopExitsImpl(llvm::Function &function, FunctionAnalysisCache &cache) {
    bool anyChanged = false;
    for (unsigned round = 0; round < 4; ++round) {
        bool volChanged = foldDeadVolatileForwardProgressPass(function, cache);
        if (volChanged) cache.invalidate(function);
        bool boundChanged = foldDeadBoundedLoopExitsPass(function, cache);
        if (boundChanged) cache.invalidate(function);
        if (!volChanged && !boundChanged) break;
        anyChanged = true;
    }
    return anyChanged;
}

bool hoistLoopInvariantConstantLoadsImpl(llvm::Function &function, FunctionAnalysisCache &cache) {
    if (function.isDeclaration() || function.size() < 2) return false;

    auto &li = cache.functions.getResult<llvm::LoopAnalysis>(function);
    if (li.empty()) return false;
    auto &dt = cache.functions.getResult<llvm::DominatorTreeAnalysis>(function);

    // Process innermost loops first so a constant load hoisted out of an inner loop can continue
    // hoisting out of an enclosing outer loop when guaranteed to execute there too.
    llvm::SmallVector<llvm::Loop *, 8> loopsPostOrder;
    for (llvm::Loop *top : li)
        for (llvm::Loop *L : llvm::post_order(top)) loopsPostOrder.push_back(L);

    constexpr unsigned kMetalConstantAddrSpace = 2;
    bool changed = false;
    bool mutated = false;

    for (llvm::Loop *L : loopsPostOrder) {
        if (!L->getLoopLatch()) continue;

        llvm::SmallVector<llvm::BasicBlock *, 8> mustDominate;
        L->getExitingBlocks(mustDominate);
        for (llvm::BasicBlock *bb : L->blocks()) {
            const llvm::Instruction *term = bb->getTerminator();
            if (llvm::isa<llvm::ReturnInst>(term) || llvm::isa<llvm::UnreachableInst>(term))
                mustDominate.push_back(bb);
        }
        if (mustDominate.empty()) continue;

        auto executesGuaranteedOnEntry = [&](const llvm::BasicBlock *bb) -> bool {
            if (li.getLoopFor(bb) != L) return false;
            for (const llvm::BasicBlock *exitBB : mustDominate)
                if (!dt.dominates(bb, exitBB)) return false;
            for (const llvm::Loop *sub : L->getSubLoops())
                if (!dt.dominates(bb, sub->getHeader())) return false;
            return true;
        };

        auto canHoistAddress = [&](llvm::Value *v, auto &&self,
                                   llvm::SmallVectorImpl<llvm::Instruction *> &chain) -> bool {
            if (L->isLoopInvariant(v)) return true;
            auto *inst = llvm::dyn_cast<llvm::Instruction>(v);
            if (!inst) return false;
            if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(inst)) {
                for (unsigned i = 0; i < gep->getNumOperands(); ++i)
                    if (!self(gep->getOperand(i), self, chain)) return false;
                chain.push_back(gep);
                return true;
            }
            if (auto *bc = llvm::dyn_cast<llvm::BitCastInst>(inst)) {
                if (!self(bc->getOperand(0), self, chain)) return false;
                chain.push_back(bc);
                return true;
            }
            return false;
        };

        llvm::SmallVector<llvm::LoadInst *, 8> toHoist;
        for (llvm::BasicBlock *bb : L->blocks()) {
            if (!executesGuaranteedOnEntry(bb)) continue;
            for (llvm::Instruction &inst : *bb) {
                auto *ld = llvm::dyn_cast<llvm::LoadInst>(&inst);
                if (!ld || ld->isVolatile() || ld->isAtomic()) continue;
                if (ld->getPointerAddressSpace() != kMetalConstantAddrSpace) continue;
                llvm::SmallVector<llvm::Instruction *, 4> addrChain;
                if (!canHoistAddress(ld->getPointerOperand(), canHoistAddress, addrChain)) continue;
                toHoist.push_back(ld);
            }
        }
        if (toHoist.empty()) continue;

        llvm::BasicBlock *preheader = L->getLoopPreheader();
        if (!preheader) {
            preheader = llvm::InsertPreheaderForLoop(L, &dt, &li, nullptr, /*PreserveLCSSA=*/false);
            if (!preheader) continue;
            mutated = true;
        }
        llvm::Instruction *insertPt = preheader->getTerminator();

        for (llvm::LoadInst *ld : toHoist) {
            llvm::SmallVector<llvm::Instruction *, 4> addrChain;
            if (!canHoistAddress(ld->getPointerOperand(), canHoistAddress, addrChain)) continue;
            for (llvm::Instruction *addrInst : addrChain)
                if (!L->isLoopInvariant(addrInst)) addrInst->moveBefore(insertPt->getIterator());
            ld->moveBefore(insertPt->getIterator());
            changed = true;
            mutated = true;
        }
    }
    if (mutated) cache.invalidate(function);
    return changed;
}

bool partialUnrollCompactLoopsImpl(llvm::Function &function, FunctionAnalysisCache &cache) {
    if (function.isDeclaration() || function.size() < 2) return false;

    auto &li = cache.functions.getResult<llvm::LoopAnalysis>(function);
    if (li.empty()) return false;
    auto &dt = cache.functions.getResult<llvm::DominatorTreeAnalysis>(function);
    auto &se = cache.functions.getResult<llvm::ScalarEvolutionAnalysis>(function);
    auto &ac = cache.functions.getResult<llvm::AssumptionAnalysis>(function);
    auto &tti = cache.functions.getResult<llvm::TargetIRAnalysis>(function);
    auto &ore = cache.functions.getResult<llvm::OptimizationRemarkEmitterAnalysis>(function);

    auto isCompactUnrollableLoop = [](const llvm::Loop *L, unsigned &bodyInstrs, unsigned &loadCount) -> bool {
        bodyInstrs = 0;
        loadCount = 0;
        if (!L->isInnermost()) return false;
        if (!L->getLoopLatch()) return false;
        llvm::BasicBlock *exiting = L->getExitingBlock();
        if (!exiting || exiting != L->getLoopLatch()) return false;
        if (L->getNumBlocks() > 2) return false;
        for (const llvm::BasicBlock *bb : L->blocks()) {
            for (const llvm::Instruction &i : *bb) {
                ++bodyInstrs;
                if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&i)) {
                    if (load->isVolatile() || load->isAtomic()) return false;
                    ++loadCount;
                    continue;
                }
                if (llvm::isa<llvm::StoreInst>(i) ||
                    llvm::isa<llvm::AllocaInst>(i) || llvm::isa<llvm::AtomicRMWInst>(i) ||
                    llvm::isa<llvm::AtomicCmpXchgInst>(i) || llvm::isa<llvm::FenceInst>(i))
                    return false;
                if (auto *call = llvm::dyn_cast<llvm::CallInst>(&i)) {
                    if (!call->doesNotAccessMemory() || call->isConvergent()) return false;
                }
            }
        }
        // Pure-ALU loops allow up to 48 IR instrs (covers scalarized vec4 / 2-accumulator WGSL loops);
        // compact read-only-load loops (e.g. FP16 GEMM / dot products) are capped tightly (<= 4 loads,
        // <= 28 instrs) so 4x unrolling coalesces contiguous loads (ldg.a.u16 x4) and overlaps strided
        // loads in flight with zero register-spilling risk.
        if (loadCount > 0) return loadCount <= 4 && bodyInstrs <= 28;
        return bodyInstrs > 0 && bodyInstrs <= 48;
    };

    llvm::SmallVector<std::pair<llvm::Loop *, unsigned>, 4> targets;
    for (llvm::Loop *top : li) {
        for (llvm::Loop *L : llvm::depth_first(top)) {
            unsigned bodyInstrs = 0, loadCount = 0;
            if (!isCompactUnrollableLoop(L, bodyInstrs, loadCount)) continue;
            const unsigned tc = se.getSmallConstantTripCount(L);
            if (tc < 32) continue;  // NIR's max_unroll_iterations=32 already handles smaller loops.
            const unsigned max4 = loadCount > 0 ? 112u : 192u;
            const unsigned max2 = loadCount > 0 ? 80u : 144u;
            unsigned factor = 0;
            if ((tc % 4) == 0 && bodyInstrs * 4 <= max4) factor = 4;
            else if ((tc % 2) == 0 && bodyInstrs * 2 <= max2) factor = 2;
            if (factor >= 2) targets.emplace_back(L, factor);
        }
    }

    bool changed = false;
    bool mutated = false;
    for (auto [L, factor] : targets) {
        if (!L->getLoopPreheader()) {
            llvm::BasicBlock *preheader = llvm::InsertPreheaderForLoop(L, &dt, &li, nullptr, /*PreserveLCSSA=*/false);
            if (preheader) mutated = true;
            if (!L->getLoopPreheader()) continue;
        }
        // UnrollLoop rewrites live-outs through the exit phis. An AIR
        // reduction may instead store the latch value directly in an exit
        // block. Without LCSSA that store still uses the original iteration,
        // losing the last (factor-1) terms even though all clones exist.
        if (llvm::formLCSSA(*L, dt, &li, &se)) mutated = true;
        llvm::UnrollLoopOptions ulo{};
        ulo.Count = factor;
        ulo.Force = true;
        ulo.Runtime = false;
        ulo.AllowExpensiveTripCount = false;
        ulo.UnrollRemainder = false;
        ulo.ForgetAllSCEV = false;
        if (llvm::UnrollLoop(L, ulo, &li, &se, &dt, &ac, &tti, &ore, /*PreserveLCSSA=*/true) !=
            llvm::LoopUnrollResult::Unmodified) {
            changed = true;
            mutated = true;
        }
    }
    if (mutated) cache.invalidate(function);
    return changed;
}

}  // namespace

bool foldDeadBoundedLoopExits(llvm::Function &function) {
    FunctionAnalysisCache cache;
    return foldDeadBoundedLoopExitsImpl(function, cache);
}

bool hoistLoopInvariantConstantLoads(llvm::Function &function) {
    FunctionAnalysisCache cache;
    return hoistLoopInvariantConstantLoadsImpl(function, cache);
}

bool partialUnrollCompactLoops(llvm::Function &function) {
    FunctionAnalysisCache cache;
    return partialUnrollCompactLoopsImpl(function, cache);
}

void optimizeBoundedLoops(llvm::Function &function) {
    FunctionAnalysisCache cache;
    foldDeadBoundedLoopExitsImpl(function, cache);
    hoistLoopInvariantConstantLoadsImpl(function, cache);
    partialUnrollCompactLoopsImpl(function, cache);
}

}  // namespace compiler
