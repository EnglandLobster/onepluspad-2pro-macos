// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for ErhaiPower -> PianoUsbHost event-driven UCSI wakeups.
#include <cstdio>
#include "ChargerDomain.h"
#include "UsbcWake.h"

namespace {

using namespace erhaipower;

static int gFailures = 0;

static void check(bool cond, const char *msg)
{
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++gFailures;
    }
}

static void testUcsiWakeTracker()
{
    UsbcWakeTracker tracker;
    UsbcWakeKey k{};
    k.ready = true;
    k.valid = true;
    k.pd = 1;
    k.generation = 1;
    k.ucsiVersion = 0x0200;
    k.connector = 1;
    k.statusBytes = 9;
    k.status[2] = 0x01;  // connected

    check(tracker.observe(k), "first UCSI observation triggers wake");
    check(!tracker.observe(k), "steady-state identical observation does not trigger wake");

    // Periodic contractRefresh refreshes timestamps/seq in ErhaiPower without changing status bytes;
    // UsbcWakeKey omits updated_ms so steady state stays quiet.
    check(!tracker.observe(k), "identical status after refresh stays quiet");

    k.status[2] = 0x00;  // unplugged
    check(tracker.observe(k), "unplug status change triggers immediate wake");
    check(!tracker.observe(k), "steady-state unplugged stays quiet");

    k.status[4] = 0x10;  // RDO / power role change
    check(tracker.observe(k), "status byte transition triggers immediate wake");

    k.valid = false;
    check(tracker.observe(k), "fresh-to-stale or quarantine transition triggers wake");

    k.generation = 2;
    check(tracker.observe(k), "DSP generation change triggers wake");

    k.ready = false;
    check(tracker.observe(k), "channel down triggers wake");
}

static void testUsbcWakeSlot()
{
    UsbcWakeSlot slot;
    int wakeCount = 0;
    auto cb = [](void *ctx) { ++(*static_cast<int *>(ctx)); };

    slot.notify();
    check(wakeCount == 0, "notify before attach is a no-op");

    check(!slot.attach(nullptr, &wakeCount), "null wake callback rejected");
    check(slot.attach(cb, &wakeCount), "first CAS attach succeeds");
    check(!slot.attach(cb, &wakeCount), "second CAS attach refused");

    slot.notify();
    slot.notify();
    check(wakeCount == 2, "notify invokes callback with attached context");
}

static void testCommittedPresence()
{
    PianoChargeContract c;
    piano_contract_init(&c);
    piano_contract_link(&c, 1);
    c.initialized = 1;
    uint32_t presence = 0, detach = 0;
    bool connected = false;
    bool restartBeforeCommit = false;
    PianoChargerDomain pd{};
    piano_charger_domain_update(&pd, SERVREG_STATE_UP);
    uint32_t framePd = 1;
    uint64_t now = 1;
    const auto receive = [&](uint32_t cci, uint32_t flags) {
        uint8_t frame[64] = {};
        piano_contract_put32(frame, PIANO_CONTRACT_OWNER);
        piano_contract_put32(frame + 4, 1);
        piano_contract_put32(frame + 8, PIANO_CONTRACT_READ);
        frame[13] = 1; // UCSI 1.x
        piano_contract_put32(frame + 16, cci);
        piano_contract_put32(frame + 28, flags);
        c.in_flight = PIANO_CONTRACT_READ;
        const uint32_t seq = c.seq;
        piano_contract_receive(&c, now, frame, sizeof frame);
        if (UsbcPresence::committed(c, seq, now)) {
            if (restartBeforeCommit) {
                piano_charger_domain_update(&pd, SERVREG_STATE_DOWN);
                piano_charger_domain_update(&pd, SERVREG_STATE_UP);
            }
            struct Update { uint32_t &presence; bool connected; } update{presence, bool(c.connected)};
            piano_charger_domain_commit(&pd, framePd, [](void *ctx) {
                auto &u = *static_cast<Update *>(ctx);
                u.presence = UsbcPresence::update(u.presence, u.connected);
            }, &update);
        }
        ++now;
    };
    const auto status = [&](uint32_t flags) {
        c.stage = PianoContractStatus;
        c.command = 0x12; // GET_CONNECTOR_STATUS
        receive((1u << 31) | (9u << 8), flags);
        receive(1u << 29, 0); // ACK_COMPLETE commits the reply
    };
    constexpr uint32_t attached = 1u << 19; // connector present, partner type 0
    status(attached);
    check(UsbcPresence::read(presence, &detach, &connected) && connected && detach == 0, "partner 0 attaches");
    piano_contract_refresh(&c);
    now += 5000;
    c.stage = PianoContractNotifyRead;
    receive(0, 0); // authorization changes, but no new connector sample
    check(UsbcPresence::read(presence, &detach, &connected) && connected && detach == 0, "refresh leaves attached");
    piano_contract_link(&c, 0);
    check(UsbcPresence::read(presence, &detach, &connected) && connected && detach == 0, "DSP loss is not detach");
    piano_contract_link(&c, 1);
    c.initialized = 1;
    c.stage = PianoContractStatus;
    c.command = 0x12;
    receive((1u << 31) | (9u << 8), 0);
    uint32_t generation;
    piano_charger_domain_update(&pd, SERVREG_STATE_DOWN);
    check(piano_charger_domain_read(&pd, &generation) == SERVREG_STATE_DOWN && generation == framePd, "down retains generation");
    piano_charger_domain_update(&pd, SERVREG_STATE_UP);
    check(piano_charger_domain_read(&pd, &generation) == SERVREG_STATE_UP && generation == framePd + 1, "up advances generation atomically");
    receive(1u << 29, 0); // old-generation ACK on the still-open GLINK channel
    check(UsbcPresence::read(presence, &detach, &connected) && connected && detach == 0, "obsolete PD ACK leaves attached");
    framePd = generation;
    restartBeforeCommit = true;
    status(0);
    restartBeforeCommit = false;
    check(UsbcPresence::read(presence, &detach, &connected) && connected && detach == 0, "PD changed after ACK accept, before publication");
    piano_charger_domain_read(&pd, &framePd);
    status(0);
    status(0);
    check(UsbcPresence::read(presence, &detach, &connected) && !connected && detach == 1, "only a real empty edge counts");
    status(attached | (1u << 29)); // DFP after the empty status in the same inbox drain
    check(UsbcPresence::read(presence, &detach, &connected) && connected && detach == 1, "coalesced attach preserves detach");
}

}  // namespace

int main()
{
    testUcsiWakeTracker();
    testUsbcWakeSlot();
    testCommittedPresence();
    if (gFailures) return 1;
    std::printf("usb-host-lpm-ucsi: ok\n");
    return 0;
}
