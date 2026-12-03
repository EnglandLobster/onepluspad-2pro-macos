// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "ChargePolicy.h"
#include "UsbcPan.h"
#include <assert.h>
#include <initializer_list>
#include <stdio.h>
using namespace erhaipower;
struct Test {
    PbmState b; ChargePolicy p; ChargeInput i; uint64_t now=1;
    Test() {
        erhai_battery_init(&b);
        i.known=i.online=i.pd=i.fixed9=i.contractKnown=i.voltageKnown=i.inputKnown=i.enableKnown=i.enabled=true;
        i.sdp=false; i.sourceUA=5000000; i.contractUA=3000000; i.contractMV=5000;
        i.currentMaxUA=3000000; i.hardwareUA=3000000; i.inputUA=1500000; i.capacity=5000; i.voltageUV=5000000;
        i.voltageSample=i.inputSample=i.enableSample=i.contractSample=1;
    }
    void tick(){p.tick(b,i,now++);}
    void input(uint32_t ua){i.inputUA=ua;++i.inputSample;}
    void voltage(uint32_t uv){i.voltageUV=uv;++i.voltageSample;}
    void contract(uint32_t mv,uint32_t ua){i.contractMV=mv;i.contractUA=ua;++i.contractSample;}
    void enabled(bool value){i.enabled=value;++i.enableSample;}
    void source(int32_t usbType,bool pd,bool fresh) {
        const uint32_t pdos[]={(100u<<10)|300u,(180u<<10)|500u};
        i.contractKnown=fresh;
        i.classifySource(usbType,pd,pdos,2);
    }
    void readInput(uint32_t ua) {
        // Walk the codec's post-SET refresh through its ICL GET.
        for (unsigned j=0; j<PbmFields; ++j) {
            const unsigned field=b.cursor;
            uint8_t reply[24];
            assert(pagani_bm_next(&b,reply)==24);
            assert(pbat_le32(reply+8)==PBM_OP_BATTERY_GET || pbat_le32(reply+8)==PBM_OP_USB_GET);
            pbat_put32(reply+12,pbat_le32(reply+16));
            pbat_put32(reply+16,field==PbmUsbInputLimit?ua:0);
            const int result=erhai_battery_receive(&b,reply,24);
            assert(result==PbmAnswer || result==PbmCycleDone);
            if (field==PbmUsbInputLimit) {
                assert(pagani_bm_has(&b,field));
                input(b.value[field]);
                return;
            }
        }
        assert(false);
    }
    void ack(unsigned op,unsigned property,uint32_t value,int error=0) {
        uint8_t wire[24],reply[24]={};
        assert(pagani_bm_next(&b,wire)==24);
        assert(pbat_le32(wire+8)==op && pbat_le32(wire+16)==property && pbat_le32(wire+20)==value);
        pbat_put32(reply,PBM_OWNER);pbat_put32(reply+4,1);pbat_put32(reply+8,op);
        pbat_put32(reply+12,property);pbat_put32(reply+20,uint32_t(error));
        assert(erhai_battery_receive(&b,reply,24)==PbmSetDone);
        tick();
    }
    void limit9() {
        tick(); assert(p.pending==ChargePolicy::InputFor9);
        ack(PBM_OP_USB_SET,5,500000); assert(p.stage==ChargePolicy::CheckLimit9);
    }
    void wait9() {
        limit9();
        tick(); assert(!b.queued); // ACK alone is not the input limit readback.
        readInput(500000);tick();tick();
        ack(PBM_OP_BATTERY_SET,25,9000); assert(p.stage==ChargePolicy::Wait9);
    }
    void nine() {
        wait9();
        voltage(9000000);tick();assert(!b.queued); // 9V without its matching RDO is insufficient.
        contract(9000,2000000);tick();tick();
        ack(PBM_OP_USB_SET,5,2000000);input(2000000);tick();assert(p.stage==ChargePolicy::Active);
    }
    void limit5() {
        tick(); // Recover selects Limit5.
        if(p.stage==ChargePolicy::Limit5)tick();
        assert(p.pending==ChargePolicy::InputFor5);
        ack(PBM_OP_USB_SET,5,500000); assert(p.stage==ChargePolicy::CheckLimit5);
    }
    void wait5(int error=0) {
        limit5();
        tick();assert(!b.queued);
        readInput(500000);tick();tick();
        ack(PBM_OP_BATTERY_SET,25,5000,error);
        assert(p.stage==ChargePolicy::Wait5);tick();assert(!b.queued);
    }
    void recover(uint32_t restore=1500000,bool ack5Error=false) {
        wait5(ack5Error?-60:0);
        voltage(5000000);tick();assert(!b.queued); // Still the old 9V RDO.
        contract(5000,1000000);tick();tick();
        ack(PBM_OP_USB_SET,5,restore<1000000?restore:1000000);
        assert(p.stage==ChargePolicy::CheckRestore);
        readInput(restore<1000000?restore:1000000);tick();
        assert(!p.ownsInput && !p.ownsVoltage && !p.restoreFailed);
    }
};
int main() {
    { Test t;t.source(1,true,true);assert(!t.i.sdp && t.i.fixed9);t.nine(); }
    for (bool fresh : {false,true}) {
        Test t;
        // Advertised PDOs alone cannot override SDP, including during PD refresh.
        for (bool pd : {false,true}) {
            if (fresh && pd) continue;
            t.source(1,pd,fresh);t.p.limit=80;t.i.capacity=9000;
            assert(t.i.sdp && !t.i.fixed9 && ChargePolicy::budget(t.i)==0);
            for(unsigned j=0;j<20;++j) t.tick();
            assert(!t.b.queued && !t.b.sets_sent && !t.p.ownsInput && !t.p.ownsVoltage);
        }
    }
    { Test t;t.input(500000);t.limit9();
      t.tick();assert(t.p.stage==ChargePolicy::CheckLimit9 && !t.b.queued);
      t.readInput(500000);t.tick();assert(t.p.stage==ChargePolicy::Request9 && !t.b.queued);
      t.tick();assert(t.p.pending==ChargePolicy::Select9); } // An unchanged value still needs a new GET.
    enum Loss { Budget, Contract, Status };
    for (bool waitingFor9 : {false,true}) {
        for (auto loss : {Budget,Contract,Status}) {
            Test t;t.source(1,true,true);
            if (waitingFor9) t.wait9(); else t.limit9();
            const auto waiting=t.p.stage;
            if (loss==Budget) t.i.contractUA=0;
            else t.source(1,true,false);
            t.i.known=loss!=Status;
            t.now=t.p.voltageDeadline-1;t.tick();
            assert(t.p.stage==waiting && !t.b.queued);
            t.tick();assert(t.p.stage==ChargePolicy::Recover && t.p.failed && !t.b.queued);
            t.tick();assert(t.p.ownsInput && t.p.ownsVoltage==waitingFor9 && !t.b.queued);
            t.i.known=true;t.source(1,true,true);t.contract(5000,1000000);t.voltage(5000000);
            t.tick();assert(t.p.stage==ChargePolicy::RestoreInput && !t.p.ownsVoltage);
            t.tick();t.ack(PBM_OP_USB_SET,5,1000000);t.readInput(1000000);t.tick();
            assert(t.p.stage==ChargePolicy::Idle && !t.p.ownsInput && t.p.failed);
        }
    }
    { Test t;t.source(1,true,true);t.wait9();
      t.source(1,true,false);t.i.known=false;t.tick();assert(t.p.stage==ChargePolicy::Wait9 && !t.b.queued);
      t.i.known=true;t.source(1,true,true);t.contract(9000,2000000);t.voltage(9000000);
      t.tick();t.tick();t.ack(PBM_OP_USB_SET,5,2000000);assert(t.p.stage==ChargePolicy::Active); }
    { Test t;t.i.fixed9=false;t.tick();assert(!t.b.queued); }
    { Test t;t.i.hardwareUA=0;t.tick();assert(!t.b.queued); }
    { Test t;t.nine();t.p.stop=true;t.tick();t.recover(); }
    { Test t;t.nine();t.contract(9000,1000000);t.tick();
      t.ack(PBM_OP_USB_SET,5,1000000);t.input(1000000);t.tick();
      assert(t.p.stage==ChargePolicy::Active && t.p.requestedUA==1000000 && !t.b.queued);
      t.contract(9000,5000000);t.tick();t.ack(PBM_OP_USB_SET,5,3000000);
      assert(t.p.stage==ChargePolicy::Active); } // A valid 9V contract changes ICL directly, respecting the board HAL maximum.
    { Test t;t.nine();t.voltage(11000000);t.tick();t.recover(); } // Active voltage fault, not just initial Wait9.
    { Test t;t.nine();t.p.stop=true;t.tick();t.recover(1500000,true); } // A lost SET ACK can be resolved by fresh 5V readback.
    { Test t;t.tick();t.ack(PBM_OP_USB_SET,5,500000);t.input(500000);t.tick();t.tick();
      t.ack(PBM_OP_BATTERY_SET,25,9000);t.now+=15000;t.tick();assert(t.p.stage==ChargePolicy::Recover && t.p.failed);
      t.voltage(9000000);t.contract(9000,3000000);t.recover();t.tick();assert(!t.b.queued); } // No blind renegotiation.
    { Test t;t.tick();t.ack(PBM_OP_USB_SET,5,500000,7);assert(t.p.stage==ChargePolicy::RestoreInput);
      t.tick();t.ack(PBM_OP_USB_SET,5,1500000);t.input(1500000);t.tick();t.tick();assert(!t.b.queued); } // Explicit first-set failure.
    { Test t;t.nine();t.p.transportReset();erhai_battery_init(&t.b);
      t.i.inputSample=t.i.enableSample=t.i.voltageSample=t.i.contractSample=1;
      t.tick();assert(t.p.stage==ChargePolicy::Limit5 && t.p.ownsInput);t.recover(); } // New generation retains ownership.
    { Test t;t.nine();t.i.online=false;t.tick();t.i.online=true;t.i.sdp=true;t.i.pd=false;
      t.input(900000);t.voltage(5000000);t.enabled(true);t.tick();
      assert(!t.b.queued && !t.p.ownsInput && t.p.stage==ChargePolicy::Idle); } // Firmware changed ICL: ownership ends on SDP.
    { Test t;t.nine();t.p.transportReset();erhai_battery_init(&t.b);t.i.sdp=true;t.i.pd=false;
      t.i.inputSample=t.i.voltageSample=t.i.enableSample=1;t.i.voltageUV=5000000;
      t.tick();assert(!t.b.queued && t.p.ownsInput && !t.p.ownsVoltage); } // Same ICL is ambiguous: keep intent, no SDP writes.
    { Test t;t.nine();t.p.limit=80;t.i.capacity=8000;t.tick();
      t.ack(PBM_OP_BATTERY_SET,24,0);t.enabled(false);t.tick();assert(t.p.held);
      t.i.capacity=7600;t.tick();assert(!t.b.queued);
      t.i.capacity=7500;t.tick();t.ack(PBM_OP_BATTERY_SET,24,1);assert(t.p.ownsCharge);t.enabled(true);t.tick();assert(!t.p.ownsCharge);
      t.p.limit=0;t.i.capacity=9500;t.tick();assert(!t.b.queued); }
    { Test t;t.nine();t.p.limit=80;t.i.capacity=8000;t.tick();t.ack(PBM_OP_BATTERY_SET,24,0);t.enabled(false);t.tick();
      t.p.transportReset();erhai_battery_init(&t.b);t.p.limit=0;t.i.sdp=true;t.i.pd=false;t.i.inputSample=t.i.enableSample=t.i.voltageSample=1;
      t.i.voltageUV=5000000;t.tick();assert(t.p.pending==ChargePolicy::ResumeCharge);
      t.ack(PBM_OP_BATTERY_SET,24,1);assert(t.p.ownsCharge);t.enabled(true);t.tick();assert(!t.b.queued && !t.p.held && !t.p.ownsCharge); } // Stop hold survives transport loss, no SDP ICL/PDO.
    for (auto waiting : {ChargePolicy::CheckLimit5,ChargePolicy::Wait5,ChargePolicy::CheckRestore}) {
        Test t;t.nine();t.p.stop=true;t.tick();
        if (waiting==ChargePolicy::CheckLimit5) t.limit5();
        else {
            t.wait5(9);
            if (waiting==ChargePolicy::CheckRestore) {
                t.contract(5000,1000000);t.voltage(5000000);t.tick();t.tick();
                t.ack(PBM_OP_USB_SET,5,1000000);
            }
        }
        assert(t.p.stage==waiting);
        t.source(1,true,false);t.i.known=false;
        t.now=t.p.voltageDeadline;t.tick();
        assert(t.p.stage==ChargePolicy::Fault && t.p.restoreFailed && t.p.ownsInput);
        assert(t.p.ownsVoltage==(waiting!=ChargePolicy::CheckRestore) && !t.b.queued);
        t.i.known=true;t.source(1,true,true);t.tick();assert(!t.b.queued); // No blind retry.
    }
    { Test t;t.nine();t.p.stop=true;t.tick();t.wait5();
      t.source(1,false,false);t.voltage(5000000);t.tick();
      assert(t.p.stage==ChargePolicy::RestoreInput && !t.p.ownsVoltage && t.p.ownsInput);
      t.tick();assert(!t.b.queued);
      t.source(1,true,true);t.contract(5000,1000000);t.tick();
      t.ack(PBM_OP_USB_SET,5,1000000);t.readInput(1000000);t.tick();assert(!t.p.ownsInput); }
    { Test t;t.tick();t.ack(PBM_OP_USB_SET,5,500000);t.input(500000);t.tick();t.tick();
      t.ack(PBM_OP_BATTERY_SET,25,9000,7);
      assert(t.p.stage==ChargePolicy::Limit5 && t.p.ownsVoltage && !t.b.queued);
      t.recover(); } // Failed 9V ACK cannot reuse the cached pre-request 5V measurement.
    { Test t;t.nine();t.p.limit=80;t.i.capacity=8000;t.tick();t.ack(PBM_OP_BATTERY_SET,24,0);
      t.enabled(true);t.tick();t.tick();assert(!t.b.queued && t.p.chargeFailed && !t.p.ownsCharge); }
    { Test t;t.nine();t.p.limit=80;t.i.capacity=8000;t.tick();t.ack(PBM_OP_BATTERY_SET,24,0,-60);
      t.enabled(false);t.tick();t.p.stop=true;t.tick();
      assert(t.p.pending==ChargePolicy::ResumeCharge);t.ack(PBM_OP_BATTERY_SET,24,1);
      assert(t.p.ownsCharge);t.enabled(true);t.tick();assert(!t.p.ownsCharge); }
    { Test t;t.tick();t.p.transportReset();erhai_battery_init(&t.b);t.input(500000);t.tick();
      assert(t.p.ownsInput && t.p.stage==ChargePolicy::RestoreInput);
      t.tick();t.ack(PBM_OP_USB_SET,5,1500000);t.input(1500000);t.tick();assert(!t.p.ownsInput); }
    UsbcPanState pan={1,0,0,0};uint8_t wire[32]={};assert(usbc_pan_next(&pan,wire)==24);
    pbat_put32(wire,USBC_PAN_OWNER);pbat_put32(wire+4,2);pbat_put32(wire+8,0x16);assert(usbc_pan_receive(&pan,wire,32)==UsbcPanNotified);
    puts("PASS: fixed-PD ACK/readback, contract limits, rollback, transport ownership, SDP and 80/75 control");
}
