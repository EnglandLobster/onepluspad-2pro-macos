// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "A830Gmu.h"
#include "A830PowerState.h"
#include "A830Recovery.h"
#include "A830Regs.h"
#include "Adreno830Status.h"
#include "Sm8750GpuPower.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#define CHECK(x) do { \
    if (!(x)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
        std::exit(1); \
    } \
} while (0)

int Sm8750RpmhWriteActive(const Sm8750RpmhIo *, const Sm8750RpmhCmd *, unsigned, uint32_t, Sm8750RpmhResult *) { return 0; }
int Sm8750RpmhArcLevel(const Sm8750RpmhArc *, uint32_t, uint32_t *) { return 0; }
IOReturn A830GmuFirmware::load(const A830GmuBlocks &, A830GmuIo &, NativeAdrenoGmuMemory &, unsigned, A830GmuLoadCheck *)
{
    return kIOReturnSuccess;
}
uint32_t A830GmuFirmware::tcmOffset(uint32_t) { return 0; }
IOReturn A830GmuFirmware::checkItcm(const A830GmuBlocks &, A830GmuIo &, uint32_t *) { return kIOReturnSuccess; }

namespace {

constexpr uint32_t kGxGdscrOff = uint32_t(A830_GX_GDSCR_PHYS - A830_GMU_PHYS);
constexpr uint32_t kGxCfgGdscrOff = uint32_t(A830_GX_CFG_GDSCR_PHYS - A830_GMU_PHYS);
constexpr uint32_t kCxCfgGdscr = 0x9084u;
constexpr uint32_t kGdscPowerDownComplete = 1u << 15;

void testSm8750PowerOffRejectsAllOnes()
{
    struct RegCtx {
        std::map<std::pair<uint32_t, uint32_t>, uint32_t> regs;
    } ctx;

    Sm8750GpuPowerIo io{};
    io.cookie = &ctx;
    io.read32 = [](void *c, unsigned b, uint32_t off, uint32_t *val) -> int {
        auto &m = static_cast<RegCtx *>(c)->regs;
        auto it = m.find({uint32_t(b), off});
        *val = it == m.end() ? 0u : it->second;
        return 0;
    };
    io.write32 = [](void *c, unsigned b, uint32_t off, uint32_t val) -> int {
        static_cast<RegCtx *>(c)->regs[{uint32_t(b), off}] = val;
        return 0;
    };
    io.delay_us = [](void *, unsigned) -> int { return 0; };

    /* 1. All-ones CX CFG_GDSCR must flag Sm8750GpuOffCxStillOn (unclocked block read). */
    ctx.regs[{uint32_t(Sm8750GpuGpuCc), kCxCfgGdscr}] = UINT32_MAX;
    Sm8750GpuPowerTrace trace{};
    CHECK(Sm8750GpuPowerOff(&io, &trace) == Sm8750GpuPowerOk);
    CHECK((trace.warnings & Sm8750GpuOffCxStillOn) != 0);

    /* 2. Valid POWER_DOWN_COMPLETE bit 15 clears Sm8750GpuOffCxStillOn. */
    ctx.regs[{uint32_t(Sm8750GpuGpuCc), kCxCfgGdscr}] = kGdscPowerDownComplete;
    trace = {};
    CHECK(Sm8750GpuPowerOff(&io, &trace) == Sm8750GpuPowerOk);
    CHECK((trace.warnings & Sm8750GpuOffCxStillOn) == 0);

    std::puts("PASS: Sm8750GpuPowerOff rejects 0xFFFFFFFF and accepts real POWER_DOWN_COMPLETE");
}

struct FakeGmuBus {
    uint8_t gmuWindow[0x50000]{};
    std::vector<int> votes;
    uint32_t reads = 0;
    uint32_t collapseAfterReads = 2;
    bool allOnesCfg = false;
    bool neverComplete = false;
    uint64_t now = 1000;
};

int gmuRead32(void *c, unsigned win, uint32_t off, uint32_t *v)
{
    auto *b = static_cast<FakeGmuBus *>(c);
    if (win != A830GmuWindowGmu || off + 4 > sizeof(b->gmuWindow))
        return 1;
    if (off == kGxCfgGdscrOff) {
        if (b->allOnesCfg) {
            *v = UINT32_MAX;
            return 0;
        }
        ++b->reads;
        if (!b->neverComplete && b->reads >= b->collapseAfterReads) {
            uint32_t cur = 0;
            std::memcpy(&cur, b->gmuWindow + kGxCfgGdscrOff, 4);
            cur |= kGdscPowerDownComplete;
            std::memcpy(b->gmuWindow + kGxCfgGdscrOff, &cur, 4);
        }
    }
    std::memcpy(v, b->gmuWindow + off, 4);
    return 0;
}

int gmuWrite32(void *c, unsigned win, uint32_t off, uint32_t v)
{
    auto *b = static_cast<FakeGmuBus *>(c);
    if (win != A830GmuWindowGmu || off + 4 > sizeof(b->gmuWindow))
        return 1;
    std::memcpy(b->gmuWindow + off, &v, 4);
    return 0;
}

void testGmuCollapseGxForCxOff()
{
    auto bus = std::make_unique<FakeGmuBus>();

    A830Gmu gmu;
    CHECK(gmu.collapseGxForCxOff() == kIOReturnNotReady);

    A830GmuIo gio{};
    gio.cookie = bus.get();
    gio.read32 = gmuRead32;
    gio.write32 = gmuWrite32;
    gio.barrier = [](void *) {};

    A830GmuOs gos{};
    gos.cookie = bus.get();
    gos.now_us = [](void *c) { return static_cast<FakeGmuBus *>(c)->now; };
    gos.sleep_us = [](void *c, uint32_t us) { static_cast<FakeGmuBus *>(c)->now += us; };
    gos.delay_us = [](void *c, uint32_t us) { static_cast<FakeGmuBus *>(c)->now += us; };

    A830GmuHooks hooks{};
    hooks.cookie = bus.get();
    hooks.gx_cookie = bus.get();
    hooks.gx_vote = [](void *c, int on) -> int {
        static_cast<FakeGmuBus *>(c)->votes.push_back(on);
        return 0;
    };

    A830GmuConfig cfg{};
    A830GmuDefaultConfig(&cfg);
    CHECK(gmu.bind(gio, gos, cfg, nullptr, nullptr, &hooks) == kIOReturnSuccess);

    /* 1. Already collapsed: no GX host vote needed. */
    uint32_t down = kGdscPowerDownComplete;
    std::memcpy(bus->gmuWindow + kGxCfgGdscrOff, &down, 4);
    bus->votes.clear();
    CHECK(gmu.collapseGxForCxOff() == kIOReturnSuccess);
    CHECK(bus->votes.empty());

    /* 2. GX still on: votes 1, writes SW_COLLAPSE, polls POWER_DOWN_COMPLETE, votes 0. */
    std::memset(bus->gmuWindow, 0, sizeof(bus->gmuWindow));
    bus->reads = 0;
    bus->collapseAfterReads = 3;
    bus->votes.clear();
    CHECK(gmu.collapseGxForCxOff() == kIOReturnSuccess);
    CHECK(bus->votes == (std::vector<int>{1, 0}));
    uint32_t gdscr = 0;
    std::memcpy(&gdscr, bus->gmuWindow + kGxGdscrOff, 4);
    CHECK((gdscr & SM8750_GDSC_SW_COLLAPSE) != 0);

    /* 3. Timeout waiting for POWER_DOWN_COMPLETE: still drops host GX vote. */
    std::memset(bus->gmuWindow, 0, sizeof(bus->gmuWindow));
    bus->reads = 0;
    bus->neverComplete = true;
    bus->votes.clear();
    CHECK(gmu.collapseGxForCxOff() == kIOReturnTimeout);
    CHECK(bus->votes == (std::vector<int>{1, 0}));
    bus->neverComplete = false;

    /* 4. Unclocked 0xFFFFFFFF read: fails immediately with IOError. */
    bus->allOnesCfg = true;
    bus->votes.clear();
    CHECK(gmu.collapseGxForCxOff() == kIOReturnIOError);
    CHECK(bus->votes.empty());

    std::puts("PASS: A830Gmu::collapseGxForCxOff votes GX, asserts SW_COLLAPSE, always unvotes, rejects 0xFFFFFFFF");
}

struct ColdHarness {
    A830PowerState power;
    A830Recovery rec;
    uint32_t regs[0x40000]{};
    uint64_t nowNs = 1000000;
    std::vector<std::string> calls;
    std::vector<uint8_t> gates;
    bool cxAccessibleVal = true;
    bool lastGmuStartCxLost = false;
    IOReturn forceOffResult = kIOReturnSuccess;
    IOReturn prepareCollapseResult = kIOReturnSuccess;
    IOReturn cxPowerOffResult = kIOReturnSuccess;
    uint32_t cxPowerOffWarnings = 0;
    uint32_t gmuReads = 0;

    void setup(uint32_t drainUs = 1000)
    {
        std::memset(regs, 0, sizeof(regs));
        nowNs = 1000000;
        calls.clear();
        gates.clear();
        cxAccessibleVal = true;
        lastGmuStartCxLost = false;
        forceOffResult = kIOReturnSuccess;
        prepareCollapseResult = kIOReturnSuccess;
        cxPowerOffResult = kIOReturnSuccess;
        cxPowerOffWarnings = 0;
        gmuReads = 0;
        adreno830_status = Adreno830Status{};

        A830PowerIo io{this,
            [](void *c, uint8_t win, uint32_t off) -> uint32_t {
                auto *h = static_cast<ColdHarness *>(c);
                if (win == A830PowerWinGmu) ++h->gmuReads;
                if (win == A830PowerWinGpu && off == A830_GPU_REG_BYTE(A8XX_GBIF_HALT_ACK))
                    return h->regs[A830_GPU_REG_BYTE(A8XX_GBIF_HALT) & 0x3ffffu];
                if (win == A830PowerWinGpu && off == A830_GPU_REG_BYTE(A8XX_RBBM_GBIF_HALT_ACK))
                    return h->regs[A830_GPU_REG_BYTE(A8XX_RBBM_GBIF_HALT) & 0x3ffffu];
                return h->regs[off & 0x3ffffu];
            },
            [](void *c, uint8_t, uint32_t off, uint32_t v) {
                static_cast<ColdHarness *>(c)->regs[off & 0x3ffffu] = v;
            },
            [](void *) {}};
        A830PowerEnv env{this,
            [](void *c) { return static_cast<ColdHarness *>(c)->nowNs; },
            [](void *c, uint32_t us) { static_cast<ColdHarness *>(c)->nowNs += uint64_t(us) * 1000; },
            [](void *c, uint32_t us) { static_cast<ColdHarness *>(c)->nowNs += uint64_t(us) * 1000; },
            [](void *) {}, [](void *) {}, [](void *, uint64_t) {}, [](void *) {},
            [](void *, void (*)(void *), void *) -> IOReturn { return kIOReturnSuccess; }};

        A830PowerOps pops{};
        pops.context = this;
        pops.cxPowerOn = [](void *c) -> IOReturn {
            static_cast<ColdHarness *>(c)->calls.push_back("cxPowerOn");
            return kIOReturnSuccess;
        };
        pops.cxPowerOff = [](void *c, uint32_t *w) -> IOReturn {
            auto *h = static_cast<ColdHarness *>(c);
            h->calls.push_back("cxPowerOff");
            *w = h->cxPowerOffWarnings;
            return h->cxPowerOffResult;
        };
        pops.smmuRestore = [](void *c) -> IOReturn {
            static_cast<ColdHarness *>(c)->calls.push_back("smmuRestore");
            return kIOReturnSuccess;
        };
        pops.cxTimerSeed = [](void *c) { static_cast<ColdHarness *>(c)->calls.push_back("cxTimerSeed"); };
        pops.gmuStart = [](void *c, const A830GmuStartArgs *args, uint16_t *) -> IOReturn {
            auto *h = static_cast<ColdHarness *>(c);
            h->calls.push_back("gmuStart");
            h->lastGmuStartCxLost = args->cxLost;
            return kIOReturnSuccess;
        };
        pops.gmuForceOff = [](void *c) -> IOReturn {
            auto *h = static_cast<ColdHarness *>(c);
            h->calls.push_back("gmuForceOff");
            return h->forceOffResult;
        };
        pops.rsccSleep = [](void *) -> IOReturn { return kIOReturnSuccess; };
        pops.oobSet = [](void *) -> IOReturn { return kIOReturnSuccess; };
        pops.oobClear = [](void *) {};
        pops.hfiSend = [](void *, uint8_t, const uint32_t *, uint8_t) -> IOReturn { return kIOReturnSuccess; };
        pops.cpStart = [](void *c, uint32_t, uint16_t *) -> IOReturn {
            static_cast<ColdHarness *>(c)->calls.push_back("cpStart");
            return kIOReturnSuccess;
        };
        pops.secureResume = [](void *c, uint16_t *) -> IOReturn {
            static_cast<ColdHarness *>(c)->calls.push_back("secureResume");
            return kIOReturnSuccess;
        };
        pops.irqEnable = [](void *, uint32_t, bool) {};
        pops.lastSubmitted = [](void *) -> uint32_t { return 10; };
        pops.retired = [](void *) -> uint32_t { return 9; };
        pops.prepareCxCollapse = [](void *c) -> IOReturn {
            auto *h = static_cast<ColdHarness *>(c);
            h->calls.push_back("prepareCxCollapse");
            return h->prepareCollapseResult;
        };

        A830RecoveryOps rops{};
        rops.context = this;
        rops.failInflight = [](void *) -> uint32_t { return 1; };
        rops.gate = [](void *c, uint8_t g, uint8_t) {
            static_cast<ColdHarness *>(c)->gates.push_back(g);
        };
        rops.fenceSignal = [](void *) {};
        rops.irqRestore = [](void *) {};
        rops.plan = [](void *, uint8_t, uint32_t *restart) -> uint32_t { *restart = 10; return 1; };
        rops.replay = [](void *, uint32_t *n) -> IOReturn { *n = 0; return kIOReturnSuccess; };
        rops.cxAccessible = [](void *c) -> bool { return static_cast<ColdHarness *>(c)->cxAccessibleVal; };

        A830PowerConfig pcfg{};
        pcfg.drainUs = drainUs;
        A830RecoveryConfig rcfg{};
        rcfg.enabled = true;
        rcfg.replay = true;
        CHECK(power.init(pcfg, io, env, pops) == kIOReturnSuccess);
        CHECK(rec.init(rcfg, io, env, pops, rops, &power) == kIOReturnSuccess);
        power.start(2, 2);
    }

    unsigned count(const std::string &name) const
    {
        unsigned n = 0;
        for (const auto &c : calls) if (c == name) ++n;
        return n;
    }
};

void testColdRestartFlow()
{
    ColdHarness h;

    /* 1. gmuForceOff fails -> single cold CX collapse -> cxPowerOn/smmuRestore/cxTimerSeed/gmuStart(cxLost=true). */
    h.setup();
    h.forceOffResult = kIOReturnTimeout;
    CHECK(h.rec.recover(A830FaultGmuWatchdog, 0) == kIOReturnSuccess);
    CHECK(!h.rec.lost() && h.power.cxOn() && h.lastGmuStartCxLost);
    CHECK(h.count("gmuForceOff") == 1);
    CHECK(h.count("prepareCxCollapse") == 1 && h.count("cxPowerOff") == 1);
    CHECK(h.count("cxPowerOn") == 1 && h.count("smmuRestore") == 1 && h.count("cxTimerSeed") == 1);

    /* 2. !cxAccessible(): skips capture GMU MMIO reads & gmuForceOff, does single cold CX collapse -> succeeds. */
    h.setup();
    h.cxAccessibleVal = false;
    CHECK(h.rec.recover(A830FaultGmu, 0) == kIOReturnSuccess);
    CHECK(!h.rec.lost() && h.power.cxOn() && h.lastGmuStartCxLost);
    CHECK(h.gmuReads == 0 && h.count("gmuForceOff") == 0);
    CHECK(h.count("prepareCxCollapse") == 1 && h.count("cxPowerOff") == 1 && h.count("cxPowerOn") == 1);

    /* 3. CX still on (Sm8750GpuOffCxStillOn): aborts cleanly without cxPowerOn or retry -> final loss. */
    h.setup();
    h.forceOffResult = kIOReturnTimeout;
    h.cxPowerOffWarnings = Sm8750GpuOffCxStillOn;
    CHECK(h.rec.recover(A830FaultGmu, 0) == kIOReturnNotReady);
    CHECK(h.rec.lost() && !h.rec.safeOff());
    CHECK(h.count("prepareCxCollapse") == 1 && h.count("cxPowerOff") == 1 && h.count("cxPowerOn") == 0);

    /* 4. Register/table access held across beginRecovery drain -> refuse reset and declare lost. */
    h.setup(20);
    CHECK(h.power.accessBegin(false));
    CHECK(h.power.registerAccessInProgress());
    CHECK(h.rec.recover(A830FaultHang, 0) == kIOReturnTimeout);
    h.power.accessEnd(false);
    CHECK(h.rec.lost());
    CHECK(h.count("prepareCxCollapse") == 0 && h.count("cxPowerOff") == 0 && h.count("cpStart") == 0);

    std::puts("PASS: single cold CX collapse recovery, !cxAccessible path, StillOn abort, register-access drain guard");
}

} // namespace

int main()
{
    testSm8750PowerOffRejectsAllOnes();
    testGmuCollapseGxForCxOff();
    testColdRestartFlow();
    return 0;
}
