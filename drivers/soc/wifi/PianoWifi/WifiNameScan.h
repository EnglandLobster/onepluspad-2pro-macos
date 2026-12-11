// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifi level 7: the menu's scan for a name. A SCAN_REQ that names a network the scan list does not name
// (WifiApple80211.h scanAskNeedsProbe: "Join Other Network" with a network that hides its name) cannot be answered from the
// list: such an access point answers only a probe request that carries its name. Linux sends a scan that names a network as
// an active scan with that name in the start command's name list (ath12k mac.c ath12k_mac_initiate_hw_scan: num_ssids and
// ssid[], the probe's elements as extraie; wmi.c ath12k_wmi_send_scan_start_cmd). Here the names go out as level 7's own
// directed scans do (WifiSta.h planDirected): the 5 GHz channels the station may transmit on, then the 2.4 GHz ones, each with
// its band's rates. The answers name the list's nameless entries (WifiWmi.h scanAdd), and the owner publishes the list once
// both scans ended. Portable: the owner (PianoWifi.cpp nameScanTurn) steps it with a clock, sends what it plans and hands it
// the scan events. Host tests: tests/sta_host.cpp.
#pragma once
#include "WifiSta.h"

namespace pianowifi {

struct NameScan {
  uint8_t ssid[kSsidMax] = {};
  uint32_t ssidLength = 0;
  uint32_t kind = 0;      // the scan now: 1 the 5 GHz channels, 2 the 2.4 GHz ones; 0 none
  uint32_t scanId = 0;    // the running scan's identifier: kNameScanId and the next one in turn, so a late event ends nothing
  uint32_t count = 0;     // scans sent since the boot
  bool sent = false, done = false;
  uint64_t sentAt = 0;
  uint32_t ran = 0, refused = 0, late = 0;   // of this ask's scans: ended, refused at their start, out of time
};

enum NameScanStep : uint32_t { kNameScanIdle = 0, kNameScanSend, kNameScanWait, kNameScanOver };

inline bool nameScanActive(const NameScan &n) { return n.kind != 0; }

inline void nameScanBegin(NameScan &n, const uint8_t *ssid, uint32_t length)
{
  n.ssidLength = length <= kSsidMax ? length : kSsidMax;
  for (uint32_t i = 0; i < kSsidMax; ++i) n.ssid[i] = i < n.ssidLength ? ssid[i] : 0;
  n.kind = 1;
  n.sent = n.done = false;
  n.ran = n.refused = n.late = 0;
}

// The ask is over (both scans, or a stop): the name, the owner's environment, does not stay.
inline void nameScanEnd(NameScan &n)
{
  for (uint32_t i = 0; i < kSsidMax; ++i) n.ssid[i] = 0;
  n.ssidLength = 0;
  n.kind = 0;
  n.sent = n.done = false;
}

// One turn. kNameScanSend: `req` is the next scan (the owner sends it and calls nameScanSent, or calls again on the next turn
// while the transport is busy); kNameScanWait: the running scan's end is awaited, for `waitMs` at most (level 7's own scans'
// deadline); kNameScanOver: both bands are done, and the machine is idle again.
inline NameScanStep nameScanRun(NameScan &n, const ChanList *chanList, uint32_t vdevId, uint32_t waitMs, uint64_t nowMs,
                                WmiScanRequest &req)
{
  if (!n.kind) return kNameScanIdle;
  if (n.sent) {
    if (!n.done && nowMs <= n.sentAt + waitMs) return kNameScanWait;
    if (!n.done) ++n.late;
    n.sent = false;
    ++n.kind;
  }
  for (; n.kind <= 2; ++n.kind) {
    renew(req);
    if (stadetail::planDirected(req, chanList, n.kind, n.ssid, n.ssidLength) != n.kind) continue;   // no channel of that band
    req.scanId = kNameScanId + (n.count & 1u);
    req.requestorId = kWmiScanRequestorId;
    req.vdevId = vdevId;
    return kNameScanSend;
  }
  nameScanEnd(n);
  return kNameScanOver;
}

inline void nameScanSent(NameScan &n, const WmiScanRequest &req, uint64_t nowMs)
{
  n.scanId = req.scanId;
  n.sent = true;
  n.done = false;
  n.sentAt = nowMs;
  ++n.count;
}

// The owner could not send the planned scan (the command was refused): that band counts as refused, the next one follows.
inline void nameScanNotSent(NameScan &n)
{
  ++n.refused;
  ++n.kind;
}

// A scan event: true when it is one of this machine's identifiers (taken here; only the running scan's ends it).
inline bool nameScanEvent(NameScan &n, const WmiScanEvent &ev)
{
  if (ev.scanId != kNameScanId && ev.scanId != kNameScanId + 1) return false;
  if (!n.kind || !n.sent || n.done || ev.scanId != n.scanId) return true;
  if (ev.type & kWmiScanEvStartFailed) {
    ++n.refused;
    n.done = true;
  } else if (ev.type & kWmiScanEvCompleted) {
    ++n.ran;
    n.done = true;
  } else if (ev.type & kWmiScanEvDequeued) {
    n.done = true;   // taken off the firmware's queue without running
  }
  return true;
}

}  // namespace pianowifi
