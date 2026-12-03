// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPLUS ABI and fixed-PD sequence: linux-sm8750@658c139dd9f3,
// qcom_battmgr.c. Its 3 A ceiling is the PM8550 HAL usb_icl[] maximum.
#pragma once
#include "BatteryWire.h"
namespace erhaipower {
struct ChargeInput {
    bool known=false, online=false, sdp=true, pd=false, fixed9=false;
    bool contractKnown=false, voltageKnown=false, inputKnown=false, enableKnown=false, enabled=false;
    uint32_t sourceUA=0, contractUA=0, contractMV=0, currentMaxUA=0, inputUA=0, capacity=0, voltageUV=0;
    uint32_t hardwareUA=0; // Board HAL input-current ceiling, supplied by board.toml.
    uint32_t voltageSample=0, inputSample=0, enableSample=0, contractSample=0;
    void classifySource(int32_t usbType,bool pdMode,const uint32_t *pdos,unsigned count) {
        pd=pdMode;
        // Only a verified PD contract can override the battmgr's SDP report.
        sdp=usbType==1 && !(contractKnown && pd);
        fixed9=false; sourceUA=0;
        if (!contractKnown || !pd) return;
        for (unsigned j=0; j<count; ++j) {
            uint32_t pdo=pdos[j];
            if (!(pdo >> 30) && ((pdo >> 10) & 1023)==180 && (pdo & 1023)) {
                fixed9=true; sourceUA=(pdo & 1023)*10000;
            }
        }
    }
};
struct ChargePolicy {
    enum Stage { Idle, Request9, Wait9, RaiseInput, Active, Return5, RestoreInput,
                 Limit9, CheckLimit9, Limit5, CheckLimit5, Wait5, CheckRestore, Recover, Fault } stage=Idle;
    enum Setter { None, InputFor9, Select9, InputActive, InputFor5, Select5, InputRestore,
                  PauseCharge, ResumeCharge } pending=None;
    static constexpr uint32_t transitionUA=500000;
    static constexpr uint64_t transitionMS=15000; // Same fixed-PDO configuration bound as the board's Linux driver.
    uint32_t savedInput=0, requestedUA=0, lastInput=0, appliedInput=0, pendingValue=0, done=0;
    uint32_t inputMark=0, voltageMark=0, contractMark=0, enableMark=0;
    bool ownsInput=false, ownsVoltage=false, ownsCharge=false, held=false, stop=false;
    bool failed=false, restoreFailed=false, chargeFailed=false, recheckInput=false, recheckEnable=false;
    bool wasOnline=false;
    unsigned limit=0, previousLimit=0, failedChargeValue=0;
    int expectedEnable=-1;
    uint64_t voltageDeadline=0;
    static bool validLimit(unsigned n) { return n==0 || n==80; }
    static uint32_t lower(uint32_t a,uint32_t b) { return a<b?a:b; }
    static bool voltage9(const ChargeInput &i) { return i.voltageKnown && i.voltageUV>=7500000 && i.voltageUV<10000000; }
    static bool voltage5(const ChargeInput &i) { return i.voltageKnown && i.voltageUV>=4000000 && i.voltageUV<6000000; }
    static uint32_t budget(const ChargeInput &i) {
        if (!i.known || !i.online || i.sdp) return 0;
        return lower(i.pd ? (i.contractKnown ? i.contractUA : 0) : i.currentMaxUA,i.hardwareUA);
    }
    static bool contract9(const ChargeInput &i) { return i.pd && i.contractKnown && i.contractMV==9000 && i.fixed9; }
    void transportReset() {
        // A lost ACK does not prove the write was ignored. Drop the old wire
        // transaction, retain ownership, and inspect the new service's readback.
        pending=None; recheckInput=ownsInput; recheckEnable=ownsCharge;
        inputMark=voltageMark=contractMark=enableMark=0;
        chargeFailed=false; failed=false; expectedEnable=-1;
        stage=(ownsInput || ownsVoltage)?Recover:Idle;
    }
    void slept(uint64_t ms) { if (voltageDeadline) voltageDeadline+=ms; }
    bool issue(PbmState &b,Setter kind,uint32_t value,const ChargeInput &i,uint64_t now) {
        if (pending!=None || pagani_bm_busy(&b) || b.queued) return false;
        const bool input=kind==InputFor9 || kind==InputActive || kind==InputFor5 || kind==InputRestore;
        const bool charge=kind==PauseCharge || kind==ResumeCharge;
        const unsigned op=input?PBM_OP_USB_SET:PBM_OP_BATTERY_SET, property=input?5:charge?24:25;
        if (pagani_bm_set(&b,op,property,value,unsigned(kind))) return false;
        pending=kind; pendingValue=value; done=b.last_set_done;
        if (input) { lastInput=value; inputMark=i.inputSample; ownsInput=true; }
        if (charge) { enableMark=i.enableSample; ownsCharge=true; expectedEnable=int(value); }
        if (kind==InputActive) requestedUA=value;
        if (kind==Select9) ownsVoltage=true;
        if (!charge) voltageDeadline=now+transitionMS;
        if (kind==Select9 || kind==Select5) { voltageMark=i.voltageSample; contractMark=i.contractSample; }
        return true;
    }
    void consume(PbmState &b) {
        const Setter kind=pending;
        const bool input=kind==InputFor9 || kind==InputActive || kind==InputFor5 || kind==InputRestore;
        const bool charge=kind==PauseCharge || kind==ResumeCharge;
        const bool match=b.last_set.tag==unsigned(kind) && b.last_set.value==pendingValue &&
            b.last_set.opcode==(input?PBM_OP_USB_SET:PBM_OP_BATTERY_SET) && b.last_set.property==(input?5:charge?24:25);
        pending=None;
        if (!match || b.last_set_result) {
            if (charge) { chargeFailed=true; failedChargeValue=pendingValue; recheckEnable=true; return; }
            failed=true;
            if (kind==InputFor5) { restoreFailed=true; stage=CheckLimit5; }
            else if (kind==Select5) { restoreFailed=true; stage=Wait5; }
            else if (kind==InputRestore) { restoreFailed=true; stage=CheckRestore; }
            else stage=Recover;
            return;
        }
        if (input) appliedInput=pendingValue;
        switch (kind) {
        case InputFor9: stage=CheckLimit9; break;
        case Select9: stage=Wait9; break;
        case InputActive: stage=Active; break;
        case InputFor5: stage=CheckLimit5; break;
        case Select5: stage=Wait5; break;
        case InputRestore: stage=CheckRestore; break;
        case PauseCharge: recheckEnable=true; break;
        case ResumeCharge: recheckEnable=true; break;
        default: break;
        }
    }
    void tick(PbmState &b,const ChargeInput &i,uint64_t now) {
        if (pending!=None) { if (b.last_set_done==done) return; consume(b); }
        if (limit!=previousLimit) { chargeFailed=false; previousLimit=limit; }
        if (i.known && wasOnline && !i.online) {
            // Removal cancels the old voltage contract. An ICL/charge vote may
            // persist in firmware and must be observed on the next attachment.
            ownsVoltage=false; recheckInput=ownsInput; recheckEnable=ownsCharge;
            inputMark=i.inputSample; enableMark=i.enableSample;
            failed=false; chargeFailed=false; stage=ownsInput?Recover:Idle;
        }
        if (i.known) wasOnline=i.online;
        const bool online=i.known && i.online;
        if (recheckInput && online && i.inputKnown && i.inputSample!=inputMark) {
            if (i.inputUA!=lastInput && i.inputUA!=appliedInput) ownsInput=false;
            recheckInput=false;
        }
        if (i.known && ownsCharge && i.enableKnown && i.enableSample!=enableMark) {
            held=!i.enabled;
            if (expectedEnable>=0 && i.enabled!=(expectedEnable!=0)) {
                chargeFailed=true; failedChargeValue=unsigned(expectedEnable);
            }
            expectedEnable=-1;
            if (i.enabled) ownsCharge=false;
            recheckEnable=false;
        }
        const bool wantHold=limit==80 && online && i.pd && !i.sdp && !stop &&
            (held?i.capacity>7500:i.capacity>=8000);
        // Restoring our own disabled charger is allowed on an SDP. No PDO or
        // input-current write is ever allowed there, even during recovery.
        if (i.known && ownsCharge && !wantHold && i.enableKnown && !recheckEnable && !(chargeFailed && failedChargeValue==1)) {
            if (i.enabled && i.enableSample!=enableMark) { ownsCharge=false; held=false; }
            else if (!i.enabled && i.enableSample!=enableMark && issue(b,ResumeCharge,1,i,now)) return;
        }
        const uint32_t available=budget(i);
        const bool ready=available && i.voltageKnown && i.inputKnown && !recheckInput;
        const bool at5=online && voltage5(i) && (!i.pd || (i.contractKnown && i.contractMV==5000));
        const bool read5=at5 && i.voltageSample!=voltageMark && (!i.pd || i.contractSample!=contractMark);
        const bool expired=now>=voltageDeadline;
        // Stale observations block writes, while in-progress transitions still have a deadline.
        if ((stage==Active || stage==Limit9 || stage==CheckLimit9 || stage==Request9 || stage==Wait9 || stage==RaiseInput) &&
            (stop || (i.known && (!i.pd || (i.contractKnown && !i.fixed9) ||
                (stage==Active && (!contract9(i) || !voltage9(i))))))) stage=Recover;
        switch (stage) {
        case Idle:
            if (!ready) break;
            if (ownsInput || ownsVoltage) { stage=Recover; break; }
            if (!stop && !failed && i.pd && i.contractKnown && i.fixed9 && i.sourceUA && i.inputUA) {
                savedInput=i.inputUA; appliedInput=0;
                requestedUA=lower(i.sourceUA,i.hardwareUA); stage=Limit9;
                issue(b,InputFor9,lower(available,transitionUA),i,now);
            }
            break;
        case Limit9:
            if (ready) issue(b,InputFor9,lower(available,transitionUA),i,now);
            break;
        case CheckLimit9:
            if (ready && i.inputSample!=inputMark && i.inputUA==lastInput) stage=Request9;
            else if (expired) { failed=true; stage=Recover; }
            break;
        case Request9:
            if (ready && i.inputUA==lastInput && lastInput<=available && issue(b,Select9,9000,i,now)) break;
            if (expired) { failed=true; stage=Recover; }
            break;
        case Wait9:
            if (ready && i.voltageSample!=voltageMark && i.contractSample!=contractMark && contract9(i) && voltage9(i)) {
                requestedUA=lower(i.sourceUA,available); stage=RaiseInput;
            } else if (expired) { failed=true; stage=Recover; }
            break;
        case RaiseInput:
            if (ready && contract9(i) && voltage9(i)) issue(b,InputActive,lower(i.sourceUA,available),i,now);
            else if (ready || expired) { failed=true; stage=Recover; }
            break;
        case Active:
            if (ready && requestedUA!=lower(i.sourceUA,available)) issue(b,InputActive,lower(i.sourceUA,available),i,now);
            break;
        case Recover:
            if (read5) ownsVoltage=false;
            if (!ownsInput && !ownsVoltage) { stage=Idle; restoreFailed=false; break; }
            if (!ready) break;
            if (!ownsVoltage && at5) {
                stage=RestoreInput;
            } else if (i.pd) {
                if (!ownsInput) { savedInput=i.inputUA; appliedInput=0; }
                stage=Limit5;
            }
            break;
        case Limit5:
            if (ready && i.pd) issue(b,InputFor5,lower(available,transitionUA),i,now);
            else if (read5) { ownsVoltage=false; stage=RestoreInput; }
            break;
        case CheckLimit5:
            if (online && i.inputKnown && i.inputSample!=inputMark && i.inputUA==lastInput) stage=Return5;
            else if (expired) { restoreFailed=true; stage=Fault; }
            break;
        case Return5:
            if (ready && i.pd && i.inputUA==lastInput && lastInput<=available && issue(b,Select5,5000,i,now)) break;
            if (!i.pd && read5) { ownsVoltage=false; stage=RestoreInput; }
            else if (expired) { restoreFailed=true; stage=Fault; }
            break;
        case Wait5:
            if (read5) {
                ownsVoltage=false; stage=RestoreInput;
            } else if (expired) { restoreFailed=true; stage=Fault; }
            break;
        case RestoreInput:
            if (ready && at5) issue(b,InputRestore,lower(savedInput,available),i,now);
            else if (ready) stage=Recover;
            break;
        case CheckRestore:
            if (online && i.inputKnown && i.inputSample!=inputMark && i.inputUA==lastInput) {
                ownsInput=false; appliedInput=0; stage=Idle; restoreFailed=false;
            } else if (expired) { restoreFailed=true; stage=Fault; }
            break;
        case Fault: break; // New transport/attachment observations can reconcile; no blind retry.
        }
        if (ready && pending==None && wantHold && !ownsCharge && i.enableKnown && i.enabled && !(chargeFailed && failedChargeValue==0))
            issue(b,PauseCharge,0,i,now);
    }
};
}
