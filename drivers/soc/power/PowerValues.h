// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
namespace erhaipower {
// Active charging path reported from Supply::Path (values match Supply::Path).
enum ChargePath : uint8_t { PathBase = 0, PathFixed9 = 1, PathPump = 2, PathPps = 3, PathQc9 = 4 };
// What the charge model knows: its full decision, the enable the firmware
// took, and the raised input when it is in use.
struct ChargeView {
    bool supervised = false, full = false, enabled = true, raised = false;
    uint32_t mv = 0, ma = 0;
    // Once the model has decided on the USB fields its view of the source
    // stands: online through a pump source's reset (VBUS gone for about a
    // second) until 3 s without power, and charging while it holds.
    bool modelKnown = false, online = false, holding = false;
    // The charge pumps hold the input (a SUPERVOOC or a PPS session): the
    // firmware's charge status does not see their charge. What they draw,
    // 0 before they deliver, and the adapter's rating (a SUPERVOOC model's,
    // or the PPS APDO's highest voltage times the source limit), 0 when not
    // known.
    bool pump = false;
    uint32_t pumpMv = 0, pumpMa = 0, pumpW = 0;
    ChargePath path = PathBase;
    bool svooc = false;     // the adapter answered SUPERVOOC during this attachment
};
struct PowerValues {
    int64_t percent, fullMah, designMah, rawMah, voltageMv;
    int amperageMa;
    bool valid, online, charging, full, contractKnown;
    unsigned toEmpty, toFull;
    uint32_t mv, ma, watts;
    const char *description;
    // Live measurements for Apple's PowerTelemetryData dictionary:
    // SystemVoltageIn (mV), SystemCurrentIn (mA), SystemPowerIn (mW),
    // BatteryPower (mW, signed: charging positive, discharging negative),
    // SystemLoad (mW, input minus battery, clamped at 0).
    uint32_t systemVoltageInMv, systemCurrentInMa;
    uint64_t systemPowerInMw, systemLoadMw;
    int64_t batteryPowerMw;
};
// Convert ADSP BATT_TTE_AVG / BATT_TTF_AVG (seconds, negative = unavailable;
// Linux drivers/power/supply/qcom_battmgr.c, BatteryBattmgr.c) to macOS
// AvgTimeToEmpty / AvgTimeToFull minutes (65535 = unknown, max 65534).
inline unsigned firmwareMinutes(bool has, int32_t seconds) {
    if (!has || seconds <= 0) return 65535;
    const uint64_t m = (uint64_t(seconds) + 30u) / 60u;
    return m == 0 ? 1u : m > 65534u ? 65534u : unsigned(m);
}

// The low battery, as macOS acts on it. powerd warns at 10 % and again at 2 % (kSocThresholdEarly and
// kSocThresholdFinal in PowerManagement's pmconfigd/BatteryTimeRemaining.m, publish_IOPSBatteryGetWarningLevel), and
// only while the battery's ExternalConnected is false. The emergency sleep is the battery driver's to start: Apple's
// AppleSmartBattery sets AtCriticalLevel and sends kIOPMPowerEmergency to IOPMrootDomain, which sleeps whatever holds
// the system awake (AppleSmartBattery.cpp, kAtCriticalLevelCmd; IOPMrootDomain::handlePowerNotification). Its
// critical level comes from the SMC; here it is 2 %, with powerd's last warning: this pack cut out under load on a
// computer port and read 1 % at rest afterwards (2026-12-05), so 1 % is not reliably seen before it does. UPower on
// Linux acts at 2 % as well (PercentageAction).
constexpr int64_t kWarnPercent = 10, kCriticalPercent = 2;
// A source online that does not carry the load: the battery discharges and nothing charges it, for this long. Long
// enough to pass a charger's negotiation and a pump source's reset.
constexpr uint64_t kDrainSettleMs = 30000;
struct Reserve {
    bool draining = false;    // a source is online, nothing charges and the battery discharges
    uint64_t drainSince = 0;
    bool drawn = false;       // reported as running on the battery although a source is online
};
struct ReserveView {
    bool external;    // ExternalConnected: the source powers the system
    bool warn;        // AtWarnLevel
    bool critical;    // AtCriticalLevel: time for the emergency sleep
    unsigned remaining;   // TimeRemaining: to full while charging, to empty on the battery
};
// Like a Mac whose adapter cannot keep up, ExternalConnected stays true while the source is only weak. Once the
// battery is down to powerd's first warning and the source still does not carry the load, the system runs on the
// battery: ExternalConnected turns false (AppleRawExternalConnected stays true, as for a Mac whose inflow is off), so
// powerd warns and applies its battery settings, until the source charges or goes. The critical level holds on any
// source that does not carry the load, a weak one included.
inline ReserveView reserve(Reserve &r, const PowerValues &p, uint64_t now) {
    const bool draining = p.online && !p.charging && p.amperageMa < 0;
    if (draining && !r.draining) r.drainSince = now;
    r.draining = draining;
    const bool settled = draining && now - r.drainSince >= kDrainSettleMs;
    if (!p.online || p.charging) r.drawn = false;
    else if (settled && p.percent <= kWarnPercent) r.drawn = true;
    ReserveView v;
    v.external = p.online && !r.drawn;
    v.warn = !v.external && p.percent <= kWarnPercent;
    v.critical = p.percent <= kCriticalPercent && (!p.online || settled);
    v.remaining = p.charging ? p.toFull : v.external ? 65535 : p.toEmpty;
    return v;
}
}
