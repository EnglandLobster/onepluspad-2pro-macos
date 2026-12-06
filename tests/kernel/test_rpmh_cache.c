// SPDX-License-Identifier: APSL-2.0
// Host test for unified SM8750 RPMh cmd-db parsing, sleep/wake cache, ADSP handover gating, and VCD TCS packing.

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "piano_rpmh.h"

struct synthetic_cmddb {
	struct piano_cmddb_header hdr;
	struct piano_cmddb_entry  arcs[8];
	struct piano_cmddb_entry  bcms[24];
	uint8_t                   aux[24 * 8];
};

static void
set_name8(uint8_t dst[8], const char *s)
{
	memset(dst, 0, 8);
	for (size_t i = 0; i < 8 && s[i] != '\0'; i++) {
		dst[i] = (uint8_t)s[i];
	}
}

static uint32_t
plan_count_addr(const struct piano_rpmh_tcs_batch batches[2], uint32_t addr, uint32_t *out_data, bool *out_resp)
{
	uint32_t hits = 0u;
	for (uint32_t b = 0; b < 2u; b++) {
		for (uint32_t c = 0; c < batches[b].count; c++) {
			if (batches[b].cmds[c].addr == addr) {
				if (out_data) *out_data = batches[b].cmds[c].data;
				if (out_resp) *out_resp = batches[b].resp_req[c];
				hits++;
			}
		}
	}
	return hits;
}

static void
test_cmddb_arc_keepalive_and_handover(void)
{
	struct synthetic_cmddb db;
	memset(&db, 0, sizeof(db));
	db.hdr.version = 1u;
	db.hdr.magic[0] = 0xdbu;
	db.hdr.magic[1] = 0x30u;
	db.hdr.magic[2] = 0x03u;
	db.hdr.magic[3] = 0x0cu;

	const char *arc_names[] = { "cx.lvl", "xo.lvl", "nsp2.lvl", "lcx.lvl", "lmx.lvl", "mxa.lvl" };
	db.hdr.header[0].slv_id = PIANO_CMD_DB_SLV_ARC;
	db.hdr.header[0].header_offset = (uint16_t)(offsetof(struct synthetic_cmddb, arcs) - sizeof(struct piano_cmddb_header));
	db.hdr.header[0].cnt = 6u;
	for (uint32_t i = 0; i < 6u; i++) {
		set_name8(db.arcs[i].id, arc_names[i]);
		db.arcs[i].addr = 0x30000u + i * 4u;
	}

	const char *bcm_names[] = { "CN0", "MC0", "QUP0", "QUP1", "QUP2", "SH0", "SN0", "SN2" };
	const uint8_t bcm_vcds[] = { 1u, 0u, 2u, 2u, 3u, 4u, 5u, 6u };
	db.hdr.header[1].slv_id = PIANO_CMD_DB_SLV_BCM;
	db.hdr.header[1].header_offset = (uint16_t)(offsetof(struct synthetic_cmddb, bcms) - sizeof(struct piano_cmddb_header));
	db.hdr.header[1].data_offset = (uint16_t)(offsetof(struct synthetic_cmddb, aux) - sizeof(struct piano_cmddb_header));
	db.hdr.header[1].cnt = 8u;
	for (uint32_t i = 0; i < 8u; i++) {
		set_name8(db.bcms[i].id, bcm_names[i]);
		db.bcms[i].addr = 0x50000u + i * 4u;
		db.bcms[i].len = 8u;
		db.bcms[i].offset = (uint16_t)(i * 8u);
		db.aux[i * 8u + 6u] = bcm_vcds[i];
	}

	struct piano_rpmh_cache cache;
	memset(&cache, 0, sizeof(cache));
	assert(piano_rpmh_seed_from_cmddb(&cache, &db, sizeof(db)));

	struct piano_rpmh_flush_plan plan;
	assert(piano_rpmh_plan_flush(&cache, 16u, &plan) == KERN_SUCCESS);

	uint32_t data = 0u;
	bool resp = false;
	/* cx.lvl, xo.lvl, nsp2.lvl withdrawn to 0; lcx/lmx blocked before kHandover; mxa excluded. */
	assert(plan_count_addr(plan.sleep, 0x30000u, &data, &resp) == 1u && data == 0u && !resp);
	assert(plan_count_addr(plan.sleep, 0x30004u, &data, &resp) == 1u && data == 0u && !resp);
	assert(plan_count_addr(plan.sleep, 0x30008u, &data, &resp) == 1u && data == 0u && !resp);
	assert(plan_count_addr(plan.sleep, 0x3000Cu, NULL, NULL) == 0u); /* lcx */
	assert(plan_count_addr(plan.sleep, 0x30010u, NULL, NULL) == 0u); /* lmx */
	assert(plan_count_addr(plan.sleep, 0x30014u, NULL, NULL) == 0u); /* mxa excluded */

	/* Keepalive BCMs: SN0 (0x50018) sleep=0 valid=0, wake=1 valid=1; SN2 (0x5001C) not keepalive. */
	assert(plan_count_addr(plan.sleep, 0x50018u, &data, &resp) == 1u &&
	    (data & ~PIANO_BCM_COMMIT_BIT) == 0u && !resp);
	assert(plan_count_addr(plan.wake, 0x50018u, &data, &resp) == 1u &&
	    (data & PIANO_BCM_COMMIT_BIT) != 0u && (data & 0x3FFFu) == 1u && resp);
	assert(plan_count_addr(plan.sleep, 0x5001Cu, NULL, NULL) == 0u);

	/* After ADSP handover, lcx.lvl and lmx.lvl withdraw on sleep. */
	piano_rpmh_mark_adsp_handover(&cache);
	assert(piano_rpmh_plan_flush(&cache, 16u, &plan) == KERN_SUCCESS);
	assert(plan_count_addr(plan.sleep, 0x3000Cu, &data, NULL) == 1u && data == 0u);
	assert(plan_count_addr(plan.sleep, 0x30010u, &data, NULL) == 1u && data == 0u);
	assert(plan_count_addr(plan.sleep, 0x30014u, NULL, NULL) == 0u);
}

static void
test_vcd_no_split_across_tcs(void)
{
	/* Place 14 VCD=1 BCMs and 4 VCD=2 BCMs -> total 18 > 16; VCD=2 must move intact to TCS 1. */
	struct synthetic_cmddb db;
	memset(&db, 0, sizeof(db));
	db.hdr.version = 1u;
	db.hdr.magic[0] = 0xdbu;
	db.hdr.magic[1] = 0x30u;
	db.hdr.magic[2] = 0x03u;
	db.hdr.magic[3] = 0x0cu;
	db.hdr.header[0].slv_id = PIANO_CMD_DB_SLV_BCM;
	db.hdr.header[0].header_offset = (uint16_t)(offsetof(struct synthetic_cmddb, bcms) - sizeof(struct piano_cmddb_header));
	db.hdr.header[0].data_offset = (uint16_t)(offsetof(struct synthetic_cmddb, aux) - sizeof(struct piano_cmddb_header));
	db.hdr.header[0].cnt = 18u;
	for (uint32_t i = 0; i < 18u; i++) {
		char name[8];
		snprintf(name, sizeof(name), "B%02u", i);
		set_name8(db.bcms[i].id, name);
		db.bcms[i].addr = 0x50100u + i * 4u;
		db.bcms[i].len = 8u;
		db.bcms[i].offset = (uint16_t)(i * 8u);
		db.aux[i * 8u + 6u] = (i < 14u) ? 1u : 2u;
	}

	struct piano_rpmh_cache cache;
	memset(&cache, 0, sizeof(cache));
	assert(piano_rpmh_seed_from_cmddb(&cache, &db, sizeof(db)));
	for (uint32_t i = 0; i < 18u; i++) {
		assert(piano_rpmh_cache_update(&cache, PIANO_RPMH_STATE_ACTIVE, 0x50100u + i * 4u,
		    PIANO_BCM_TCS_CMD(0u, 1u, 10u, 10u)));
		assert(piano_rpmh_cache_update(&cache, PIANO_RPMH_STATE_SLEEP, 0x50100u + i * 4u, 0u));
	}

	struct piano_rpmh_flush_plan plan;
	assert(piano_rpmh_plan_flush(&cache, 16u, &plan) == KERN_SUCCESS);
	assert(plan.sleep[0].count == 14u);
	assert(plan.sleep[1].count == 4u);
	assert((plan.sleep[0].cmds[13].data & PIANO_BCM_COMMIT_BIT) != 0u);
	assert((plan.sleep[1].cmds[3].data & PIANO_BCM_COMMIT_BIT) != 0u);
	assert((plan.sleep[1].cmds[0].data & PIANO_BCM_COMMIT_BIT) == 0u);
	assert(plan.wake[0].count == 14u);
	assert(plan.wake[1].count == 4u);
	assert(plan.wake[0].resp_req[0] && !plan.sleep[0].resp_req[0]);
}

struct fake_tcs {
	uint32_t control;
	uint32_t status;
	uint32_t cmd_enable;
	uint32_t msgid[PIANO_RPMH_MAX_NCPT];
	uint32_t addr[PIANO_RPMH_MAX_NCPT];
	uint32_t data[PIANO_RPMH_MAX_NCPT];
	uint32_t cmd_status[PIANO_RPMH_MAX_NCPT];
	uint32_t trigger_delay_us;
	uint32_t armed_elapsed_us;
	bool     armed;
	bool     never_complete;
};

struct fake_rsc {
	uint32_t        irq_enable;
	uint32_t        raw_irq_pending;
	uint32_t        write_count;
	struct fake_tcs tcs[PIANO_RPMH_ACTIVE_TCS_CNT];
};

static void
fake_rsc_init(struct fake_rsc *r)
{
	memset(r, 0, sizeof(*r));
	for (uint32_t t = 0u; t < PIANO_RPMH_ACTIVE_TCS_CNT; t++) {
		r->tcs[t].status = 1u;
	}
}

static uint32_t
fake_rsc_rd32(void *ctx, uint32_t off)
{
	const struct fake_rsc *r = (const struct fake_rsc *)ctx;
	if (off == PIANO_RPMH_TCS_OFFSET + PIANO_RSC_IRQ_ENABLE) {
		return r->irq_enable;
	}
	if (off == PIANO_RPMH_TCS_OFFSET + PIANO_RSC_IRQ_STATUS) {
		return r->raw_irq_pending & r->irq_enable;
	}
	for (uint32_t t = 0u; t < PIANO_RPMH_ACTIVE_TCS_CNT; t++) {
		if (off == piano_rpmh_tcs_off(t, PIANO_RSC_TCS_CONTROL)) {
			return r->tcs[t].control;
		}
		if (off == piano_rpmh_tcs_off(t, PIANO_RSC_TCS_STATUS)) {
			return r->tcs[t].status;
		}
		if (off == piano_rpmh_tcs_off(t, PIANO_RSC_TCS_CMD_ENABLE)) {
			return r->tcs[t].cmd_enable;
		}
		for (uint32_t c = 0u; c < PIANO_RPMH_MAX_NCPT; c++) {
			if (off == piano_rpmh_tcs_cmd_off(t, c, PIANO_RSC_TCS_CMD_MSGID)) {
				return r->tcs[t].msgid[c];
			}
			if (off == piano_rpmh_tcs_cmd_off(t, c, PIANO_RSC_TCS_CMD_ADDR)) {
				return r->tcs[t].addr[c];
			}
			if (off == piano_rpmh_tcs_cmd_off(t, c, PIANO_RSC_TCS_CMD_DATA)) {
				return r->tcs[t].data[c];
			}
			if (off == piano_rpmh_tcs_cmd_off(t, c, PIANO_RSC_TCS_CMD_STATUS)) {
				return r->tcs[t].cmd_status[c];
			}
		}
	}
	assert(false && "unexpected register read offset");
	return 0u;
}

static void
fake_rsc_wr32(void *ctx, uint32_t off, uint32_t val)
{
	struct fake_rsc *r = (struct fake_rsc *)ctx;
	r->write_count++;
	if (off == PIANO_RPMH_TCS_OFFSET + PIANO_RSC_IRQ_ENABLE) {
		r->irq_enable = val;
		return;
	}
	if (off == PIANO_RPMH_TCS_OFFSET + PIANO_RSC_IRQ_CLEAR) {
		for (uint32_t t = 0u; t < PIANO_RPMH_ACTIVE_TCS_CNT; t++) {
			if ((val & (1u << t)) != 0u) {
				assert(r->tcs[t].control == 0u);
				assert(r->tcs[t].cmd_enable == 0u);
			}
		}
		r->raw_irq_pending &= ~val;
		return;
	}
	for (uint32_t t = 0u; t < PIANO_RPMH_ACTIVE_TCS_CNT; t++) {
		assert(off != piano_rpmh_tcs_off(t, 0x20u)); /* Never touch CMD_WAIT_FOR_CMPL. */
		if (off == piano_rpmh_tcs_off(t, PIANO_RSC_TCS_CONTROL)) {
			const uint32_t old = r->tcs[t].control;
			if ((old & PIANO_RSC_TCS_AMC_ENABLE) != 0u &&
			    (val & PIANO_RSC_TCS_AMC_ENABLE) == 0u) {
				assert((old & PIANO_RSC_TCS_AMC_TRIGGER) == 0u);
				assert((val & PIANO_RSC_TCS_AMC_TRIGGER) == 0u);
			}
			r->tcs[t].control = val;
			if ((val & PIANO_RSC_TCS_AMC_TRIGGER) != 0u) {
				assert((val & PIANO_RSC_TCS_AMC_ENABLE) != 0u);
				assert(r->tcs[t].cmd_enable != 0u);
				r->tcs[t].armed = true;
				r->tcs[t].status = 0u;
				r->tcs[t].armed_elapsed_us = 0u;
			}
			return;
		}
		if (off == piano_rpmh_tcs_off(t, PIANO_RSC_TCS_CMD_ENABLE)) {
			if (val == 0u) {
				assert((r->tcs[t].control & (PIANO_RSC_TCS_AMC_TRIGGER | PIANO_RSC_TCS_AMC_ENABLE)) == 0u);
				assert(!r->tcs[t].armed);
			}
			r->tcs[t].cmd_enable = val;
			return;
		}
		for (uint32_t c = 0u; c < PIANO_RPMH_MAX_NCPT; c++) {
			if (off == piano_rpmh_tcs_cmd_off(t, c, PIANO_RSC_TCS_CMD_MSGID)) {
				r->tcs[t].msgid[c] = val;
				return;
			}
			if (off == piano_rpmh_tcs_cmd_off(t, c, PIANO_RSC_TCS_CMD_ADDR)) {
				r->tcs[t].addr[c] = val;
				return;
			}
			if (off == piano_rpmh_tcs_cmd_off(t, c, PIANO_RSC_TCS_CMD_DATA)) {
				r->tcs[t].data[c] = val;
				return;
			}
		}
	}
	assert(false && "unexpected register write offset");
}

static void
fake_rsc_delay_us(void *ctx, uint32_t us)
{
	struct fake_rsc *r = (struct fake_rsc *)ctx;
	for (uint32_t t = 0u; t < PIANO_RPMH_ACTIVE_TCS_CNT; t++) {
		if (!r->tcs[t].armed) {
			continue;
		}
		r->tcs[t].armed_elapsed_us += us;
		if (!r->tcs[t].never_complete &&
		    r->tcs[t].armed_elapsed_us >= r->tcs[t].trigger_delay_us) {
			r->tcs[t].armed = false;
			r->tcs[t].status = 1u;
			r->raw_irq_pending |= (1u << t);
			for (uint32_t c = 0u; c < PIANO_RPMH_MAX_NCPT; c++) {
				if ((r->tcs[t].cmd_enable & (1u << c)) != 0u) {
					r->tcs[t].cmd_status[c] = 0x00010101u;
				}
			}
		}
	}
}

static void
test_amc_ignores_stale_cmd_status_and_orders_cleanup(void)
{
	struct fake_rsc rsc;
	fake_rsc_init(&rsc);
	for (uint32_t c = 0u; c < 3u; c++) {
		rsc.tcs[0].cmd_status[c] = PIANO_RSC_CMD_STATUS_COMPL | 0x101u;
	}
	rsc.tcs[0].trigger_delay_us = 30u;

	const struct piano_rpmh_io io = {
		.rd32 = fake_rsc_rd32,
		.wr32 = fake_rsc_wr32,
		.delay_us = fake_rsc_delay_us,
		.ctx = &rsc,
	};
	bool stuck[PIANO_RPMH_ACTIVE_TCS_CNT] = { false, false, false };
	const struct piano_rpmh_cmd ddr_cmds[3] = {
		{ 0x50008u, PIANO_BCM_TCS_CMD(0u, 1u, 100u, 100u), 1u },
		{ 0x50004u, PIANO_BCM_TCS_CMD(0u, 1u, 100u, 100u), 1u },
		{ 0x50000u, PIANO_BCM_TCS_CMD(1u, 1u, 0u, 1u),     1u },
	};
	struct piano_rpmh_tx_diag diag = { 0 };
	assert(piano_rpmh_amc_send_chunk(&io, stuck, ddr_cmds, 3u, &diag) == KERN_SUCCESS);
	assert(diag.tcs == 0u && diag.waited_us == 30u);
	assert(diag.rb_addr == ddr_cmds[0].addr && diag.rb_data == ddr_cmds[0].data);
	assert(rsc.tcs[0].control == 0u && rsc.tcs[0].cmd_enable == 0u);
	assert(rsc.irq_enable == 0u && rsc.raw_irq_pending == 0u);

	/* Second write on the same TCS still sees stale CMD_STATUS=0x10101 and must wait for IRQ. */
	const struct piano_rpmh_cmd mm1_cmd = { 0x5002Cu, PIANO_BCM_TCS_CMD(1u, 1u, 0u, 1u), 1u };
	memset(&diag, 0, sizeof(diag));
	assert(piano_rpmh_amc_send_chunk(&io, stuck, &mm1_cmd, 1u, &diag) == KERN_SUCCESS);
	assert(diag.tcs == 0u && diag.waited_us == 30u);
	assert(diag.rb_addr == mm1_cmd.addr && diag.rb_data == mm1_cmd.data);
	assert(rsc.tcs[0].control == 0u && rsc.tcs[0].cmd_enable == 0u);
}

static void
test_amc_skips_pending_irq_and_preserves_other_irq_bits(void)
{
	struct fake_rsc rsc;
	fake_rsc_init(&rsc);
	/* TCS 0: visible pending IRQ; TCS 1: masked pending IRQ; TCS 2: already enabled by another owner. */
	rsc.irq_enable = (1u << 0) | (1u << 2);
	rsc.raw_irq_pending = (1u << 0) | (1u << 1);
	rsc.tcs[2].trigger_delay_us = 20u;

	const struct piano_rpmh_io io = {
		.rd32 = fake_rsc_rd32,
		.wr32 = fake_rsc_wr32,
		.delay_us = fake_rsc_delay_us,
		.ctx = &rsc,
	};
	bool stuck[PIANO_RPMH_ACTIVE_TCS_CNT] = { false, false, false };
	const struct piano_rpmh_cmd cmd = { 0x30080u, 6u, 1u };
	struct piano_rpmh_tx_diag diag = { 0 };
	assert(piano_rpmh_amc_send_chunk(&io, stuck, &cmd, 1u, &diag) == KERN_SUCCESS);
	assert(diag.tcs == 2u && diag.waited_us == 20u);
	assert(rsc.irq_enable == ((1u << 0) | (1u << 2)));
	assert(rsc.raw_irq_pending == ((1u << 0) | (1u << 1)));
}

static void
test_amc_timeout_marks_stuck_and_preserves_inflight_state(void)
{
	struct fake_rsc rsc;
	fake_rsc_init(&rsc);
	rsc.tcs[0].never_complete = true;
	rsc.tcs[1].trigger_delay_us = 10u;

	const struct piano_rpmh_io io = {
		.rd32 = fake_rsc_rd32,
		.wr32 = fake_rsc_wr32,
		.delay_us = fake_rsc_delay_us,
		.ctx = &rsc,
	};
	bool stuck[PIANO_RPMH_ACTIVE_TCS_CNT] = { false, false, false };
	const struct piano_rpmh_cmd cmd = { 0x300A0u, 3u, 1u };
	struct piano_rpmh_tx_diag diag = { 0 };
	assert(piano_rpmh_amc_send_chunk(&io, stuck, &cmd, 1u, &diag) == KERN_OPERATION_TIMED_OUT);
	assert(stuck[0] && !stuck[1] && !stuck[2]);
	assert(rsc.tcs[0].control == (PIANO_RSC_TCS_AMC_ENABLE | PIANO_RSC_TCS_AMC_TRIGGER));
	assert(rsc.tcs[0].cmd_enable == 1u);
	assert(rsc.irq_enable == 0u);

	memset(&diag, 0, sizeof(diag));
	assert(piano_rpmh_amc_send_chunk(&io, stuck, &cmd, 1u, &diag) == KERN_SUCCESS);
	assert(diag.tcs == 1u && diag.waited_us == 10u);
}

int
main(void)
{
	/* Linux drivers/soc/qcom/rpmh-rsc.c: DRV_NCPT_SHIFT = 27. */
	uint32_t cfg = (16u << 27) | (3u << 20);
	assert(((cfg >> PIANO_RSC_NCPT_SHIFT) & PIANO_RSC_NCPT_MASK) == 16u);
	test_cmddb_arc_keepalive_and_handover();
	test_vcd_no_split_across_tcs();
	test_amc_ignores_stale_cmd_status_and_orders_cleanup();
	test_amc_skips_pending_irq_and_preserves_other_irq_bits();
	test_amc_timeout_marks_stuck_and_preserves_inflight_state();
	puts("test_rpmh_cache: OK");
	return 0;
}
