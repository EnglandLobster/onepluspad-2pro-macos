// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8750 TLMM summary-SPI (SPI 208) GPIO interrupt helper building on PianoIrq.h:
// adds optional INTR_CFG wakeup_enable (bit 7 -> PDC, gated on hardware bit 6
// wakeup_present per Linux drivers/pinctrl/qcom/pinctrl-msm.c and pinctrl-sm8750.c)
// and board-aware reserved-pin checks while keeping the PianoTlmmIrq Shared ABI.
#pragma once
#include <PianoIrq.h>

namespace sm8750tlmm {
namespace {

using pianoirq::tlmm::Trigger;

// Linux drivers/pinctrl/qcom/pinctrl-msm.c (msm_gpio_irq_reqres) and
// pinctrl-sm8750.c: INTR_CFG bit 7 (kCfgWakeupEnable) forwards edges to PDC
// only when bit 6 (kCfgWakeupPresent) is set on the pin; keep bit 7 clear when
// disabled/masked so a masked pin never wakes PDC.
constexpr uint32_t intrCfg(uint32_t found, Trigger t, bool enable, bool wakeupEnable = false)
{
    const uint32_t base = pianoirq::tlmm::intrCfg(found, t, enable);
    const bool wake = enable && wakeupEnable && (found & pianoirq::tlmm::kCfgWakeupPresent);
    return wake ? (base | pianoirq::tlmm::kCfgWakeupEnable) : base;
}

inline bool isReservedGpio(unsigned gpio)
{
    return pianoirq::tlmm::reserved(gpio);
}

#ifdef KERNEL
inline pianoirq::tlmm::Shared *shared(const char *who, char *why, size_t whySize)
{
    using namespace pianoirq;
    using namespace pianoirq::tlmm;
    IOService *resources = IOService::getResourceService();
    if (!resources) {
        snprintf(why, whySize, "no IOResources");
        return nullptr;
    }
    for (unsigned attempt = 0;; ++attempt) {
        if (OSData *d = OSDynamicCast(OSData, resources->getProperty(kResource))) {
            Shared *s = d->getLength() == sizeof(Shared)
                            ? static_cast<Shared *>(const_cast<void *>(d->getBytesNoCopy()))
                            : nullptr;
            if (!s || s->magic != kMagic || s->version != kVersion) {
                snprintf(why, whySize, "%s has another layout", kResource);
                return nullptr;
            }
            return s;
        }
        if (attempt) {
            if (attempt > 300) {
                snprintf(why, whySize, "INTID %u is taken but %s never appeared", intid(kSpiTlmmSummary), kResource);
                return nullptr;
            }
            // PianoIrq.h shared(): wait up to 300 * 10 ms for a concurrent SPI 208 owner to publish PianoTlmmIrq.
            IOSleep(10);
            continue;
        }
        Shared zero = {};
        OSData *d = OSData::withBytes(&zero, sizeof zero);
        if (!d) {
            snprintf(why, whySize, "no memory");
            return nullptr;
        }
        Shared *s = static_cast<Shared *>(const_cast<void *>(d->getBytesNoCopy()));
        s->magic = kMagic;
        s->version = kVersion;
        s->intid = intid(kSpiTlmmSummary);
        strlcpy(s->owner, who, sizeof s->owner);
        Owner &o = owner();
        if (!o.va) o.va = mapDevice(kBase, kBytes);
        if (!o.va) {
            d->release();
            snprintf(why, whySize, "the TLMM block does not map");
            return nullptr;
        }
        for (unsigned g = 0; g < kGpios && !s->foreign; ++g)
            if (!isReservedGpio(g) && foreignEnabled(rd32(o.va + g * kStride + kIntrCfg))) s->foreign = g + 1;
        if (resources->getProperty(kResource)) {
            d->release();
            continue;
        }
        if (s->foreign) {
            s->state = kStateRefused;
        } else {
            const IOReturn r = o.line.attach(s->intid, false, summaryHandler, s);
            if (r == kIOReturnExclusiveAccess) {
                d->release();
                continue;
            }
            s->state = r == kIOReturnSuccess ? kStateUp : kStateRefused;
            if (r != kIOReturnSuccess) snprintf(why, whySize, "armcpu_spi_attach(%u): %#x", s->intid, r);
        }
        IOService::publishResource(kResource, d);
        d->release();
        return s;
    }
}

struct Pin {
    pianoirq::tlmm::Shared *s;
    unsigned slot, gpio;
    uintptr_t page;
    uint32_t armed, masked;
    bool ok;

    bool live() const { return ok && s->state == pianoirq::tlmm::kStateUp; }
    uint32_t gen() const { return ok ? pianoirq::generation(&s->gen[slot]) : 0; }
    bool latched() const { return pianoirq::rd32(page + pianoirq::tlmm::kIntrStatus) & 1; }
    void clear()
    {
        pianoirq::wr32(page + pianoirq::tlmm::kIntrStatus, 0);
        pianoirq::dsb();
    }
    void arm()
    {
        pianoirq::wr32(page + pianoirq::tlmm::kIntrCfg, armed);
        pianoirq::dsb();
    }
    void mask()
    {
        pianoirq::wr32(page + pianoirq::tlmm::kIntrCfg, masked);
        pianoirq::dsb();
    }
    bool wait(uint32_t seen, uint32_t ms) { return ok && pianoirq::waitFor(&s->gen[slot], seen, ms); }
    void latchOnly(uintptr_t pageVa, Trigger t, bool wakeupEnable = false)
    {
        page = pageVa;
        const uint32_t found = pianoirq::rd32(pageVa + pianoirq::tlmm::kIntrCfg);
        masked = intrCfg(found, t, false, wakeupEnable);
        armed = intrCfg(found, t, true, wakeupEnable);
        mask();
        clear();
    }
    bool open(const char *who, unsigned gpioValue, uintptr_t pageVa, Trigger t, char *why, size_t whySize,
              bool wakeupEnable = false)
    {
        using namespace pianoirq::tlmm;
        ok = false;
        gpio = gpioValue;
        if (whySize) why[0] = 0;
        latchOnly(pageVa, t, wakeupEnable);
        if (gpio >= kGpios || isReservedGpio(gpio)) {
            snprintf(why, whySize, "gpio%u is not the HLOS's", gpio);
            return false;
        }
        s = shared(who, why, whySize);
        if (!s) return false;
        if (s->state != kStateUp) {
            if (s->foreign)
                snprintf(why, whySize, "gpio%u is enabled to the apps processor by someone else: the summary line stays off",
                         s->foreign - 1);
            else if (!why[0])
                snprintf(why, whySize, "the summary line is %s",
                         s->state == kStateStorm ? "disabled (storm)" : "not attached");
            return false;
        }
        for (unsigned i = 0; i < kSlots; ++i) {
            const uint32_t bit = 1u << i, before = __atomic_fetch_or(&s->claimed, bit, __ATOMIC_ACQ_REL);
            if (before & bit) continue;
            slot = i;
            s->masked[i] = masked;
            __atomic_store_n(&s->gpio1[i], gpio + 1, __ATOMIC_RELEASE);
            ok = true;
            return true;
        }
        snprintf(why, whySize, "no free slot (%u in use)", kSlots);
        return false;
    }
};
#endif  // KERNEL

}  // namespace
}  // namespace sm8750tlmm
