// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise the actual identity transaction and CCI command encoder on a simulated board.
#include "MuyuCameraProbe.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace muyu_cam;

namespace {
using Trace = std::vector<std::string>;
const Trace up = {"bobb1+", "smpb2+", "reset-", "ldon4+", "ldon1+", "ldon3+", "reset+", "mclk+"};
const Trace down = {"mclk-", "reset-", "ldon3-", "ldon1-", "ldon4-", "smpb2-", "bobb1-"};

struct Board {
    uint32_t version = 0x20000001, mask = 0, irq = 0, level = 0;
    uint32_t data = 0, foreign = 0, writes = 0, starts = 0, selects = 0, reads = 0, acquisitions = 0;
    uint32_t pending[2]{}, words[2][3]{}, ack[2]{}, id[2] = {0x38e1, 0x38e1};
    unsigned fail = 0, nack = 0, shortQueue = 0;
    bool held = false, finishing = false, deny = false, refuseRelease = false, refuseFinish = false;
    bool badReset = false, badHalt = false, stale = false;
    bool enforceClocks = false, cciOn = false, mclkOn = false;
    Trace calls;
    std::vector<unsigned> delays;

    bool action(const std::string &name)
    {
        assert(held);
        calls.push_back(name);
        return calls.size() != fail;
    }

    uint32_t rd(uint32_t off)
    {
        assert(held && (!enforceClocks || cciOn));
        if (off == kCciHwVersion) return version;
        if (off == kCciIrqMask) return mask;
        if (off == kCciIrqStatus) return irq;
        if (off == cciCurCount(0, 0)) return foreign;
        if (off == cciReadLevel(1)) return level;
        if (off == cciReadData(1)) {
            assert(level == 1);
            level = stale ? 1 : 0;
            return data;
        }
        for (unsigned q = 0; q < 2; ++q)
            if (off == cciCurCount(1, q)) return pending[q];
        return 0;
    }

    void wr(uint32_t off, uint32_t v)
    {
        assert(held && off < kCamCci0Size && off % 4 == 0);
        assert(!enforceClocks || (cciOn && mclkOn));
        ++writes;
        if (off == kCciIrqMask) mask = v;
        if (off == kCciIrqClear) irq &= ~v;
        if (off == kCciHaltReq) {
            assert(v == 2);
            if (!badHalt) irq |= cciHaltAck(1);
        }
        if (off == kCciResetCmd) {
            assert(v == kCciResetAll || v == kCciResetM1);
            if (!badReset) {
                pending[0] = pending[1] = 0;
                irq |= kCciRstDone;
            }
        }
        if (off == cciSclCtl(1)) assert(v == 0x00100016);
        if (off == cciMiscCtl(1)) assert(v == 0x33);
        for (unsigned q = 0; q < 2; ++q) {
            if (off == cciLoad(1, q)) {
                if (shortQueue == starts + 1) return;
                assert(pending[q] < 3);
                words[q][pending[q]++] = v;
            }
            if (off == cciExecCount(1, q)) ack[q] = v;
        }
        if (off != kCciQueueStart) return;
        // No data write, arbitrary address or transaction on CCI master 0.
        assert(!finishing && calls == up && delays.size() == 7 && delays.back() == 12);
        assert(v == 4 || v == 8);
        const unsigned q = v == 4 ? 0 : 1;
        assert(ack[q] == pending[q] && words[q][0] == 0x101);
        if (++starts == nack) {
            irq |= cciNack(1,q);
            return;
        }
        if (!q) {
            assert(reads == selects && pending[0] == 3 && words[0][1] == 0x29 && words[0][2] == 0x108);
            ++selects;
            irq |= cciQReport(1,0);
        } else {
            assert(selects == reads + 1 && reads < 2 && pending[1] == 2 && words[1][1] == 0x2a);
            const uint32_t sample = id[reads++];
            data = 0x10 | (sample & 0xff00) | ((sample & 0xff) << 16);
            level = 1;
            irq |= cciRdDone(1);
        }
        pending[q] = 0;
    }

    static Board &self(void *ctx) { return *static_cast<Board *>(ctx); }

    RearProbeOps ops()
    {
        return {
            this,
            [](void *c, const BoardSensorRoute &r, unsigned hz) {
                auto &b = self(c);
                assert(!b.held && r.camIdx == kCamRear && r.busPa == 0xac15000 && r.cciMaster == 1);
                assert(r.sdaGpio == 72 && r.sclGpio == 73 && hz == 37500000);
                ++b.acquisitions;
                b.held = !b.deny;
                return b.held;
            },
            [](void *c, const SensorSupplySpec &s, bool on) {
                assert(std::strcmp(s.cmdDbName,"ldon7") && s.minUv == s.maxUv && s.loadUa);
                return self(c).action(std::string(s.cmdDbName) + (on ? "+" : "-"));
            },
            [](void *c, uint16_t pin, bool high) {
                assert(pin == 14);
                return self(c).action(high ? "reset+" : "reset-");
            },
            [](void *c, const BoardSensorRoute &r, unsigned hz) {
                assert(r.mclkGpio == 64 && r.mclkCamccClkId == 0x69 && (!hz || hz == 19200000));
                return self(c).action(hz ? "mclk+" : "mclk-");
            },
            [](void *c, unsigned ms) { self(c).delays.push_back(ms); },
            [](void *c) {
                auto &b = self(c);
                b.finishing = true;
                if (b.refuseFinish) return false;
                b.pending[0] = b.pending[1] = b.level = 0;
                return true;
            },
            [](void *c) {
                auto &b = self(c);
                assert(b.held);
                if (b.refuseRelease) return false;
                b.held = false;
                return true;
            },
            {this, [](void *c, unsigned o) { return self(c).rd(o); },
             [](void *c, unsigned o, unsigned v) { self(c).wr(o, v); },
             [](void *, unsigned us) { assert(us == 10); }},
        };
    }
};

// Only the two leaf RCGs and their branches may be changed. Use the
// observed register offsets directly so an erroneous plan cannot pass.
struct Camcc {
    static constexpr uint32_t off = 0x80000000u;
    Board &b;
    RearClockGrant lease{true, 600000000, 960000000, 0xc0, 0x80, 0x140};
    uint32_t cci[7]{off, 0x400001, 0, 0, 0, 0, off};
    uint32_t mclk[7]{off, 0x400003, 0xa511, 0xa522, 0xa533, 0, off};
    unsigned writes = 0, waits = 0;
    bool badDomain = false, stuckUpdate = false, ignoreN = false, stuckOff = false, missingParent = false;

    uint32_t &reg(uint32_t o)
    {
        assert(b.held && !(o & 3));
        if (o >= 0x131cc && o <= 0x131e4) return cci[(o - 0x131cc) / 4];
        assert(o >= 0x15000 && o <= 0x15018);
        return mclk[(o - 0x15000) / 4];
    }
    static Camcc &self(void *ctx) { return *static_cast<Camcc *>(ctx); }
    static bool grant(void *ctx, RearClockGrant &out)
    {
        auto &s = self(ctx);
        assert(s.b.held);
        out = s.lease;
        return !s.missingParent;
    }
    static uint32_t rd(void *ctx, uint32_t o)
    {
        auto &s = self(ctx);
        if (o == 0x132bc) return off;
        if (o == 0x132c0) return s.badDomain ? 0x18000u : 0x10000u;
        return s.reg(o);
    }
    static void wr(void *ctx, uint32_t o, uint32_t v)
    {
        auto &s = self(ctx);
        ++s.writes;
        auto &r = s.reg(o);
        if (o == 0x131cc || o == 0x15000) {
            assert(v == (off | 1u));
            r = s.stuckUpdate && o == 0x15000 ? v : off;
        } else if (o == 0x131e4 || o == 0x15018) {
            const bool sensor = o == 0x15018;
            const bool on = v & 1;
            assert((r ^ v) == 1);
            if (sensor && !on && s.stuckOff) return;
            r = on ? 1 : off;
            if (sensor) {
                assert(s.b.cciOn);
                if (on) {
                    assert(s.mclk[1] == 0x502501 && s.mclk[2] == 0xa501);
                    assert(s.mclk[3] == 0xa5ce && s.mclk[4] == 0xa5cd);
                }
                s.b.mclkOn = on;
                s.mclk[0] = on ? 0 : off;
                assert(s.b.action(on ? "mclk+" : "mclk-"));
            } else {
                assert(!s.b.mclkOn);
                if (on) assert(s.cci[1] == 0x50021f);
                s.b.cciOn = on;
                s.cci[0] = on ? 0 : off;
            }
        } else {
            assert(o == 0x131d0 || o == 0x15004 || o == 0x15008 || o == 0x1500c || o == 0x15010);
            if (o != 0x1500c || !s.ignoreN) r = v;
        }
    }
    static void delay(void *ctx, uint32_t us)
    {
        assert(us == 1 && ++self(ctx).waits <= 1000);
    }
};

void clockedProbe()
{
    enum Fault { Good, Denied, Mx, Mxc, Mmcx, Rate, Invalid, Domain, InUse, ForeignMclk,
                 IgnoreN, Update, GateOff, CciNack, CciBusy };
    for (unsigned f = Good; f <= CciBusy; ++f) {
        Board b;
        b.enforceClocks = true;
        Camcc m{b};
        RearCamcc clocks({&m, Camcc::rd, Camcc::wr, Camcc::delay}, Camcc::grant);
        auto ops = b.ops();
        ops.camcc = &clocks;
        assert(RearIdProbe(ops).run(true).status == Status::kBadArg && !b.acquisitions);
        ops.clock = nullptr;
        RearIdProbe probe(ops);
        assert(probe.run(false).status == Status::kDisabled && !b.acquisitions);
        if (f == Denied) m.lease.exclusive = false;
        if (f == Mx) m.lease.mx = 0x40;
        if (f == Mxc) m.lease.mxc = 0x80;
        if (f == Mmcx) m.lease.mmcx = 0x100;
        if (f == Rate) m.lease.pll2Hz = 19200000;
        if (f == Invalid) m.lease.mx = UINT32_MAX;
        if (f == Domain) m.badDomain = true;
        if (f == InUse) m.cci[6] = 1;
        if (f == ForeignMclk) m.mclk[6] = 1;
        if (f == IgnoreN) m.ignoreN = true;
        if (f == Update) m.stuckUpdate = true;
        if (f == GateOff) m.stuckOff = true;
        if (f == CciNack) b.nack = 2;
        if (f == CciBusy) b.refuseFinish = true;
        const auto r = probe.run(true);
        if (f == Good) {
            Trace want = up;
            want.insert(want.end(), down.begin(), down.end());
            assert(b.calls == want && r.reads == 2 && r.status == Status::kOk && b.starts == 4);
        } else if (f == Update || f == GateOff || f == CciBusy) {
            assert(r.status == Status::kRollbackPartial && probe.retained() && clocks.retained());
            assert(b.held && b.cciOn && b.calls.back() == (f == Update ? "reset+" : "mclk+"));
            if (f == Update) assert(m.waits == 1000 && !b.writes);
            assert(probe.run(true).status == Status::kInvalidState);
            m.stuckOff = m.stuckUpdate = b.refuseFinish = false;
            m.mclk[0] &= ~1u; // delayed UPDATE acknowledgement
            m.missingParent = true;
            const auto old = m.writes, busWrites = b.writes;
            assert(!probe.finish() && b.held && m.writes == old && b.writes == busWrites);
            m.missingParent = false;
            assert(probe.finish());
        } else if (f == CciNack) {
            assert(r.status == Status::kBusError && !r.reads);
        } else {
            assert(r.status == Status::kVoteError && !r.reads && !b.writes);
            if (f <= InUse) assert(!m.writes && b.calls.empty());
            if (f == ForeignMclk) assert(m.mclk[6] == 1);
        }
        assert(!b.held && !b.cciOn && !b.mclkOn && !clocks.retained() && !probe.retained());
        assert(m.cci[1] == 0x400001 && m.mclk[1] == 0x400003);
        assert(m.mclk[2] == 0xa511 && m.mclk[3] == 0xa522 && m.mclk[4] == 0xa533);
    }
}

void gate()
{
    static_assert(kDefaultProbeTableCount == 0 && kDefaultProbeTable == nullptr);
    Board b;
    RearIdProbe probe(b.ops());
    assert(probe.run(false).status == Status::kDisabled && !b.acquisitions);
    auto bad = b.ops();
    bad.finishCci = nullptr;
    assert(RearIdProbe(bad).run(true).status == Status::kBadArg && !b.acquisitions);
    b.deny = true;
    assert(probe.run(true).status == Status::kVoteError && !b.held && !b.writes);
    for (unsigned fault = 0; fault != 7; ++fault) {
        Board m;
        switch (fault) {
        case 0: m.version = 0; break;
        case 1: m.version = UINT32_MAX; break;
        case 2: m.mask = 1; break;
        case 3: m.irq = 1; break;
        case 4: m.level = 1; break;
        case 5: m.foreign = 1; break;
        case 6: m.pending[1] = 2; break;
        }
        const auto r = RearIdProbe(m.ops()).run(true);
        assert(r.status == Status::kBusError && !m.held && !m.writes && m.calls.empty());
    }
}

void power()
{
    for (unsigned fault = 0; fault <= up.size()+down.size(); ++fault) {
        Board b;
        b.fail = fault;
        RearIdProbe probe(b.ops());
        const auto r = probe.run(true);
        Trace want = up;
        if (!fault) {
            assert(r.status == Status::kOk && r.samples[0] == 0x38e1 && r.samples[1] == 0x38e1);
            assert(r.reads == 2 && b.starts == 4);
            assert(b.delays == (std::vector<unsigned>{1,1,1,1,1,1,12,1,2}));
            want.insert(want.end(),down.begin(),down.end());
        } else if (fault <= up.size()) {
            assert(r.status == Status::kVoteError && !r.reads && !b.writes && r.applied == fault-1);
            want.resize(fault);
            const unsigned first[] = {8,3,6,5,4,2,1};
            for (unsigned i = 0; i < down.size(); ++i)
                if (fault >= first[i]) want.push_back(down[i]);
        } else {
            assert(r.status == Status::kRollbackPartial && r.primary == Status::kOk && probe.retained());
            assert(b.calls.size() == fault && probe.run(true).status == Status::kInvalidState);
            assert(b.acquisitions == 1 && probe.finish());
            want.insert(want.end(),down.begin(),down.end());
            want.insert(want.begin()+fault, down[fault-up.size()-1]);
        }
        assert(probe.finish() && !probe.retained() && !b.held && !b.mask && b.calls == want);
    }
}

void reads()
{
    for (unsigned fault = 0; fault != 14; ++fault) {
        Board b;
        switch (fault) {
        case 0: b.id[0] = 0; break;
        case 1: b.id[0] = 0xffff; break;
        case 2: b.id[0] = 0xe138; break;
        case 3: b.id[1] = 0x38e0; break;
        case 4: b.badReset = true; break;
        case 5: b.stale = true; break;
        case 6: b.shortQueue = 2; break;
        case 7: b.nack = 1; b.badHalt = true; break;
        case 8: b.refuseFinish = true; break;
        case 9: b.refuseRelease = true; break;
        default: b.nack = fault-9; break;
        }
        RearIdProbe probe(b.ops());
        const auto r = probe.run(true);
        if (fault == 8 || fault == 9) {
            assert(r.status == Status::kRollbackPartial && r.primary == Status::kOk);
            assert(probe.retained() && b.held);
            if (fault == 8) assert(b.calls == up);
            b.refuseFinish = b.refuseRelease = false;
            assert(probe.finish());
        } else {
            assert(r.status == (fault < 3 ? Status::kUnknownChipId : Status::kBusError));
            if (fault < 3) assert(r.reads == 1);
            if (fault == 3) assert(r.reads == 2 && r.samples[0] != r.samples[1]);
            if (fault == 4) assert(r.cci == CciResult::kResetTimeout && !b.starts);
            if (fault == 5) assert(r.cci == CciResult::kBadRead && b.reads == 1);
            if (fault == 6) assert(r.cci == CciResult::kQueueBusy && b.starts == 1);
            if (b.nack) assert(r.cci == CciResult::kNack && b.starts == b.nack);
        }
        assert(!b.held && !probe.retained() && b.calls.size() == up.size()+down.size());
    }
}
} // namespace

int main()
{
    gate();
    clockedProbe();
    power();
    reads();
    std::puts("rear sensor: 15 CAM_CC cases, cold ownership, 8+7 power steps, repeated CCI ID and rollback passed (model only)");
}
