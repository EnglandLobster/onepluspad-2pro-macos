// SPDX-License-Identifier: BSD-2-Clause-Patent
// Interrupt-driven UFS async submission and completion queue.
// Separates slot allocation (UfsSlotPool) from the host submission/completion queue backend
// (UfsSdbQueue for legacy single-doorbell mode; MCQ replaces only the queue backend).
#pragma once
#include <stdint.h>

enum : uint32_t {
  kUfsIrqUtrcs = 0x1U,             // IS/IE bit 0: UTP Transfer Request Completion Status
  kUfsIrqFatal = 0x71880U,         // INT_FATAL_ERRORS (Linux include/ufs/ufshci.h)
  kUfsIrqEnableMask = kUfsIrqUtrcs | kUfsIrqFatal,
  kUfsScsiTimeoutUs = 30000000U,   // 30 s, matching Linux SD_TIMEOUT
  kUfsOcsInvalid = 0x0FU,          // OCS_INVALID_COMMAND_STATUS (Linux include/ufs/ufshci.h)
  kUfsMaxSlots = 32U,
};

enum : int {
  kUfsAsyncOk = 0,
  kUfsAsyncIoError = -1,
  kUfsAsyncTimeout = -2,
  kUfsAsyncFatal = -3,
};

// Slot allocator independent of SDB vs MCQ transport.
// When count > 1, slot (count - 1) is reserved for the panic path and never handed out
// by the normal pool (31 concurrent data slots + 1 panic slot on a 32-slot controller).
struct UfsSlotPool {
  unsigned count = 1;
  unsigned panicSlot = 0;
  uint32_t poolMask = 1;
  uint32_t freeMask = 1;
  uint32_t busy = 0;
  uint32_t peak = 0;
  uint64_t waits = 0;

  void init (unsigned slotCount)
  {
    count = slotCount < 1 ? 1 : slotCount > kUfsMaxSlots ? kUfsMaxSlots : slotCount;
    panicSlot = count - 1;
    poolMask = count > 1 ? ((1U << (count - 1)) - 1U) : 1U;
    freeMask = poolMask;
    busy = 0;
    peak = 0;
    waits = 0;
  }

  unsigned poolCount () const { return count > 1 ? count - 1 : 1; }
  unsigned allocPanic () const { return panicSlot; }
  bool isIdle () const { return freeMask == poolMask && busy == 0; }
  unsigned freeCount () const { return static_cast<unsigned> (__builtin_popcount (freeMask)); }

  // Non-blocking allocation from the normal pool. Returns -1 when held or exhausted.
  int tryAlloc (bool held = false)
  {
    if (held || !freeMask) return -1;
    const unsigned idx = static_cast<unsigned> (__builtin_ctz (freeMask));
    freeMask &= ~(1U << idx);
    if (++busy > peak) peak = busy;
    return static_cast<int> (idx);
  }

  // Atomic all-or-nothing batch allocation of `wanted` normal slots.
  bool tryAllocBatch (unsigned wanted, unsigned *outSlots, bool held = false)
  {
    if (held || !wanted || wanted > poolCount () || freeCount () < wanted) return false;
    for (unsigned i = 0; i < wanted; ++i) {
      const unsigned idx = static_cast<unsigned> (__builtin_ctz (freeMask));
      freeMask &= ~(1U << idx);
      outSlots[i] = idx;
    }
    busy += wanted;
    if (busy > peak) peak = busy;
    return true;
  }

  bool free (unsigned slot)
  {
    if (slot >= kUfsMaxSlots) return false;
    const uint32_t bit = 1U << slot;
    if (!(poolMask & bit) || (freeMask & bit)) return false;
    freeMask |= bit;
    if (busy) --busy;
    return true;
  }
};

// Legacy Single-DoorBell (SDB) queue backend for UFSHCI.
// Mmio supplies: uint32_t read32(unsigned offset) (ordered with a read barrier, matching Linux readl/__iormb),
// void write32(unsigned offset, uint32_t value).
template <class Mmio>
struct UfsSdbQueue {
  Mmio &mmio;

  void submit (uint32_t entry) { mmio.write32 (0x58, 1U << entry); }
  uint32_t readInterruptStatus () { return mmio.read32 (0x20); }
  void ackTransferCompletion () { mmio.write32 (0x20, kUfsIrqUtrcs); }
  void enableInterrupts () { mmio.write32 (0x24, kUfsIrqEnableMask); }
  void maskInterrupts () { mmio.write32 (0x24, 0); }
  uint32_t completedMask (uint32_t outstanding) { return outstanding & ~mmio.read32 (0x58); }
};

using UfsAsyncCallback = void (*) (void *ctx, int status, uint32_t ocs, bool live);

struct UfsAsyncCompletion {
  unsigned slot = 0;
  uint32_t ocs = 15;
  int status = kUfsAsyncIoError;
  bool live = false;
  uint64_t reapTick = 0;
  UfsAsyncCallback callback = nullptr;
  void *ctx = nullptr;
};

// Manages up to kUfsMaxSlots in-flight asynchronous UFS commands.
// Supports two completion modes without altering transport or quarantine semantics:
//   - Callback mode (submit): reaped in primary IRQ, invoked in deferred delivery thread(s).
//   - Direct-wait mode (submitDirect): reaped in primary IRQ and wakes the waiting thread
//     directly via port.wakeDirect() with zero thread_call hop.
// Timeout watchdog is lazy one-shot: armed when needed (outside lockIrq) and never cancelled
// on the hot completion path; when it fires with no active slots it simply disarms.
//
// Port:
//   void lockIrq();
//   void unlockIrq();
//   uint64_t now();
//   uint32_t readOcs(unsigned slot);
//   void wakeDirect(unsigned slot, int status, uint32_t ocs, bool live);
//   void scheduleDelivery(unsigned count);
//   void armTimeout(uint64_t deadline);
//   void cancelTimeout();
//   void lockTimeout();
//   void unlockTimeout();
template <class Queue, class Port>
class UfsAsyncEngine {
  struct SlotState {
    bool active = false;
    bool directWait = false;
    uint32_t entry = 0;
    uint32_t bit = 0;
    uint64_t submitTick = 0;
    uint64_t deadline = 0;
    UfsAsyncCallback callback = nullptr;
    void *ctx = nullptr;
  };

  struct DirectWakeItem {
    unsigned slot = 0;
    int status = kUfsAsyncIoError;
    uint32_t ocs = kUfsOcsInvalid;
    bool live = false;
  };

  static constexpr unsigned kReadyCap = 64;

  Queue &queue;
  Port &port;
  unsigned maxSlots = kUfsMaxSlots;
  uint32_t outstanding = 0;
  uint64_t armedDeadline = 0;
  bool poisoned = false;
  int8_t entryToSlot[32];
  SlotState slots[kUfsMaxSlots];
  UfsAsyncCompletion ready[kReadyCap];
  unsigned readyHead = 0, readyTail = 0;

  void pushReadyLocked (const UfsAsyncCompletion &item)
  {
    const unsigned next = (readyTail + 1U) % kReadyCap;
    if (next == readyHead) return;
    ready[readyTail] = item;
    readyTail = next;
  }

  uint64_t nextEarliestLocked () const
  {
    uint64_t earliest = 0;
    for (unsigned s = 0; s < maxSlots; ++s) {
      if (!slots[s].active) continue;
      if (!earliest || slots[s].deadline < earliest) earliest = slots[s].deadline;
    }
    return earliest;
  }

  bool submitInternal (unsigned slot, uint32_t entry, uint64_t deadline, bool directWait,
                       UfsAsyncCallback cb, void *ctx)
  {
    if (slot >= maxSlots || entry >= 32 || !deadline || (!directWait && !cb)) return false;
    const uint64_t nowTick = port.now ();
    port.lockIrq ();
    if (poisoned || slots[slot].active || (outstanding & (1U << entry))) {
      port.unlockIrq ();
      return false;
    }
    const uint32_t bit = 1U << entry;
    slots[slot] = { true, directWait, entry, bit, nowTick, deadline, cb, ctx };
    entryToSlot[entry] = static_cast<int8_t> (slot);
    __atomic_store_n (&outstanding, outstanding | bit, __ATOMIC_RELEASE);
    queue.submit (entry);
    const bool needArm = !armedDeadline || deadline < armedDeadline;
    port.unlockIrq ();
    if (needArm) {
      port.lockTimeout ();
      uint64_t armTarget = 0;
      port.lockIrq ();
      if (!poisoned) {
        const uint64_t earliest = nextEarliestLocked ();
        if (earliest && (!armedDeadline || earliest < armedDeadline)) {
          armedDeadline = earliest;
          armTarget = earliest;
        }
      }
      port.unlockIrq ();
      if (armTarget) port.armTimeout (armTarget);
      port.unlockTimeout ();
    }
    return true;
  }

public:
  uint64_t irqCount = 0;
  uint64_t completions = 0;
  uint64_t timeouts = 0;
  uint64_t fatalCount = 0;
  uint64_t devTicks = 0;
  uint64_t irq2cbTicks = 0;
  uint64_t irq2cbCount = 0;

  UfsAsyncEngine (Queue &q, Port &p) : queue (q), port (p) { reset (kUfsMaxSlots); }

  void reset (unsigned slotCount)
  {
    maxSlots = slotCount < 1 ? 1 : slotCount > kUfsMaxSlots ? kUfsMaxSlots : slotCount;
    __atomic_store_n (&outstanding, 0U, __ATOMIC_RELEASE);
    armedDeadline = 0;
    __atomic_store_n (&poisoned, false, __ATOMIC_RELEASE);
    readyHead = 0;
    readyTail = 0;
    for (unsigned i = 0; i < 32; ++i) entryToSlot[i] = -1;
    for (unsigned s = 0; s < kUfsMaxSlots; ++s) slots[s] = {};
    irqCount = completions = timeouts = fatalCount = 0;
    devTicks = irq2cbTicks = irq2cbCount = 0;
  }

  bool isPoisoned () const { return __atomic_load_n (&poisoned, __ATOMIC_ACQUIRE); }
  uint32_t outstandingMask () const { return __atomic_load_n (&outstanding, __ATOMIC_ACQUIRE); }

  // Cancel any armed timeout (suspend / stop only; never needed on hot completion path).
  void disarmTimeout ()
  {
    port.lockTimeout ();
    port.cancelTimeout ();
    uint64_t rearmDeadline = 0;
    port.lockIrq ();
    if (poisoned) {
      armedDeadline = 0;
    } else {
      rearmDeadline = nextEarliestLocked ();
      armedDeadline = rearmDeadline;
    }
    port.unlockIrq ();
    if (rearmDeadline) port.armTimeout (rearmDeadline);
    port.unlockTimeout ();
  }

  // Non-blocking callback submit: rings doorbell and delivers via deferred thread_call(s).
  bool submit (unsigned slot, uint32_t entry, uint64_t deadline, UfsAsyncCallback cb, void *ctx)
  {
    return submitInternal (slot, entry, deadline, false, cb, ctx);
  }

  // Non-blocking direct-wait submit: rings doorbell and wakes the waiter directly from IRQ.
  bool submitDirect (unsigned slot, uint32_t entry, uint64_t deadline)
  {
    return submitInternal (slot, entry, deadline, true, nullptr, nullptr);
  }

  // Primary interrupt handler (matching Linux ufshcd_intr / ufshcd_transfer_req_compl).
  // Reaps completed doorbell bits, wakes direct waiters inline, and schedules deferred
  // delivery for callback slots outside lockIrq.
  unsigned handleInterrupt ()
  {
    unsigned reaped = 0;
    unsigned cbCount = 0;
    DirectWakeItem wakes[kUfsMaxSlots];
    unsigned wakeCount = 0;

    port.lockIrq ();
    const uint64_t reapTick = port.now ();
    ++irqCount;
    if (poisoned) {
      queue.maskInterrupts ();
      port.unlockIrq ();
      return 0;
    }
    for (unsigned loops = 0; loops < maxSlots; ++loops) {
      const uint32_t is = queue.readInterruptStatus () & kUfsIrqEnableMask;
      if (!is) break;
      if (is & kUfsIrqFatal) {
        // Preserve fatal IS bits as diagnostic evidence; mask IE to deassert level line.
        queue.maskInterrupts ();
        __atomic_store_n (&poisoned, true, __ATOMIC_RELEASE);
        ++fatalCount;
        uint32_t failMask = outstanding;
        __atomic_store_n (&outstanding, 0U, __ATOMIC_RELEASE);
        while (failMask) {
          const unsigned entry = static_cast<unsigned> (__builtin_ctz (failMask));
          failMask &= failMask - 1U;
          const int s = entryToSlot[entry];
          if (s < 0 || !slots[s].active) continue;
          SlotState st = slots[s];
          slots[s].active = false;
          entryToSlot[entry] = -1;
          if (st.directWait) {
            wakes[wakeCount++] = { static_cast<unsigned> (s), kUfsAsyncFatal, kUfsOcsInvalid, true };
          } else {
            pushReadyLocked ({ static_cast<unsigned> (s), kUfsOcsInvalid, kUfsAsyncFatal, true, reapTick, st.callback, st.ctx });
            ++cbCount;
          }
          ++reaped;
        }
        break;
      }
      if (is & kUfsIrqUtrcs) {
        queue.ackTransferCompletion ();
        uint32_t done = queue.completedMask (outstanding);
        __atomic_store_n (&outstanding, outstanding & ~done, __ATOMIC_RELEASE);
        while (done) {
          const unsigned entry = static_cast<unsigned> (__builtin_ctz (done));
          done &= done - 1U;
          const int s = entryToSlot[entry];
          if (s < 0 || !slots[s].active) continue;
          SlotState st = slots[s];
          slots[s].active = false;
          entryToSlot[entry] = -1;
          uint32_t ocs = port.readOcs (static_cast<unsigned> (s));
          if (ocs == kUfsOcsInvalid) {
            // Re-read after barrier before declaring an I/O error on a write-combined UTRD page.
            ocs = port.readOcs (static_cast<unsigned> (s));
          }
          const int status = ocs == 0 ? kUfsAsyncOk : kUfsAsyncIoError;
          if (reapTick > st.submitTick) {
            __atomic_fetch_add (&devTicks, reapTick - st.submitTick, __ATOMIC_RELAXED);
          }
          if (st.directWait) {
            wakes[wakeCount++] = { static_cast<unsigned> (s), status, ocs, false };
          } else {
            pushReadyLocked ({ static_cast<unsigned> (s), ocs, status, false, reapTick, st.callback, st.ctx });
            ++cbCount;
          }
          __atomic_fetch_add (&completions, 1ULL, __ATOMIC_RELAXED);
          ++reaped;
        }
      }
    }
    port.unlockIrq ();

    for (unsigned i = 0; i < wakeCount; ++i) {
      port.wakeDirect (wakes[i].slot, wakes[i].status, wakes[i].ocs, wakes[i].live);
    }
    if (cbCount) port.scheduleDelivery (cbCount);
    return reaped;
  }

  // Deferred delivery context: invokes completion callbacks outside primary IRQ context.
  // Safe for multiple concurrent delivery threads to drain in parallel.
  unsigned drainCompletions ()
  {
    unsigned delivered = 0;
    for (;;) {
      port.lockIrq ();
      if (readyHead == readyTail) {
        port.unlockIrq ();
        break;
      }
      UfsAsyncCompletion item = ready[readyHead];
      readyHead = (readyHead + 1U) % kReadyCap;
      port.unlockIrq ();
      const uint64_t nowTick = port.now ();
      if (item.reapTick && nowTick > item.reapTick) {
        __atomic_fetch_add (&irq2cbTicks, nowTick - item.reapTick, __ATOMIC_RELAXED);
        __atomic_fetch_add (&irq2cbCount, 1ULL, __ATOMIC_RELAXED);
      }
      if (item.callback) item.callback (item.ctx, item.status, item.ocs, item.live);
      ++delivered;
    }
    return delivered;
  }

  // Timeout watchdog callback (lazy one-shot; never periodic polling).
  // Without UTMRL task-management abort (QUERY TASK / ABORT TASK) and full controller
  // reset+replay, UTRLCLR alone cannot stop a device-side task and reusing the tag would
  // race stale DATA IN/RESPONSE onto a new command. Quarantine the transport on any timeout
  // and fail all in-flight commands immediately with live=true so no tag or DMA buffer is reused.
  unsigned checkTimeouts (uint64_t now)
  {
    UfsAsyncCompletion failedCbs[kUfsMaxSlots];
    DirectWakeItem failedDirect[kUfsMaxSlots];
    unsigned cbCount = 0;
    unsigned directCount = 0;
    uint64_t rearmDeadline = 0;
    bool needCancel = false;

    port.lockTimeout ();
    port.lockIrq ();
    if (poisoned) {
      armedDeadline = 0;
      port.unlockIrq ();
      port.unlockTimeout ();
      return 0;
    }
    bool anyExpired = false;
    for (unsigned s = 0; s < maxSlots; ++s) {
      if (slots[s].active && now >= slots[s].deadline) {
        anyExpired = true;
        break;
      }
    }
    if (!anyExpired) {
      armedDeadline = nextEarliestLocked ();
      rearmDeadline = armedDeadline;
      port.unlockIrq ();
      if (rearmDeadline) port.armTimeout (rearmDeadline);
      port.unlockTimeout ();
      return 0;
    }

    queue.maskInterrupts ();
    __atomic_store_n (&poisoned, true, __ATOMIC_RELEASE);
    ++timeouts;
    __atomic_store_n (&outstanding, 0U, __ATOMIC_RELEASE);
    if (armedDeadline) {
      armedDeadline = 0;
      needCancel = true;
    }
    for (unsigned s = 0; s < maxSlots; ++s) {
      if (!slots[s].active) continue;
      SlotState st = slots[s];
      slots[s].active = false;
      if (st.entry < 32) entryToSlot[st.entry] = -1;
      const int status = now >= st.deadline ? kUfsAsyncTimeout : kUfsAsyncFatal;
      if (st.directWait) {
        failedDirect[directCount++] = { s, status, kUfsOcsInvalid, true };
      } else {
        failedCbs[cbCount++] = { s, kUfsOcsInvalid, status, true, 0, st.callback, st.ctx };
      }
    }
    port.unlockIrq ();

    if (needCancel) port.cancelTimeout ();
    port.unlockTimeout ();
    for (unsigned i = 0; i < directCount; ++i) {
      port.wakeDirect (failedDirect[i].slot, failedDirect[i].status, failedDirect[i].ocs, failedDirect[i].live);
    }
    for (unsigned i = 0; i < cbCount; ++i) {
      if (failedCbs[i].callback) failedCbs[i].callback (failedCbs[i].ctx, failedCbs[i].status, failedCbs[i].ocs, failedCbs[i].live);
    }
    return directCount + cbCount;
  }
};
