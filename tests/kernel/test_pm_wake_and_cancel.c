/* SPDX-License-Identifier: APSL-2.0 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "piano_pm_policy.h"
#include "piano_s2idle_policy.h"

static void
test_pon_known_and_kbd_latch_wake(void)
{
	struct piano_pm_wake b;

	/* 1. Missing PON observer (pon_present=false): power and volume-down disarmed. */
	piano_pm_wake_arm(&b, PIANO_SRC_POWER | PIANO_SRC_VOLUME_DOWN, false, false, 0u,
	    true, 1u, true, 0u, false, 0u);
	assert(b.src == 0u);

	/* 2. Present PON with failed baseline read (pon_ok=false): stays armed, first good sample sets baseline without waking. */
	piano_pm_wake_arm(&b, PIANO_SRC_POWER | PIANO_SRC_VOLUME_DOWN, true, false, 0u,
	    true, 1u, true, 0u, false, 0u);
	assert(!b.pon_known && b.src == (PIANO_SRC_POWER | PIANO_SRC_VOLUME_DOWN));
	assert(piano_pm_wake_check(&b, false, 0xc0u, 0u, 0u, false, 0u) == 0 && !b.pon_known);
	assert(piano_pm_wake_check(&b, true, 0xc0u, 0u, 0u, false, 0u) == 0 && b.pon_known);
	assert(piano_pm_wake_check(&b, true, 0xc0u, 0u, 0u, false, 0u) == 0);
	assert(piano_pm_wake_check(&b, true, 0u, 0u, 0u, false, 0u) == 0);
	assert(piano_pm_wake_check(&b, true, 0x80u, 0u, 0u, false, 0u) == PIANO_PM_WAKE_POWER_KEY);

	/* 3. Keyboard wake stays armed when cover open and RAW_STATUS set; firmware clears latch externally. */
	piano_pm_wake_arm(&b, PIANO_SRC_KEYBOARD, true, true, 0u,
	    true, 1u, true, PIANO_TLMM_RAW_STATUS, false, 0u);
	assert((b.src & PIANO_SRC_KEYBOARD) != 0u);
	assert(piano_pm_wake_check(&b, true, 0u, 1u, 1u, false, 0u) == PIANO_PM_WAKE_KEYBOARD);
}

static void
test_lid_reopen_cancel_and_consume(void)
{
	struct piano_cancel c;
	memset(&c, 0, sizeof(c));

	/* 1. Lid sleep reopened while window open cancels EVEN when optional driver veto is off. */
	piano_cancel_open(&c, 1u, true, true);
	piano_cancel_lid_opened(&c);
	assert(piano_cancel_pending(&c));
	assert(strcmp(c.who, "lid") == 0);
	assert(piano_cancel_consume(&c, false) && c.window == PIANO_WINDOW_SHUT && c.total == 1u);
	assert(!piano_cancel_consume(&c, true) && c.total == 1u);
	piano_cancel_close(&c);

	/* 2. Non-lid sleep is NOT cancelled by lid reopen. */
	piano_cancel_open(&c, 2u, true, false);
	piano_cancel_lid_opened(&c);
	assert(!piano_cancel_pending(&c));
	assert(!piano_cancel_consume(&c, false) && c.window == PIANO_WINDOW_OPEN);
	assert(!piano_cancel_consume(&c, true) && c.window == PIANO_WINDOW_SHUT && c.total == 1u);
	piano_cancel_close(&c);

	/* 3. Driver veto during park is consumed only at freeze boundary. */
	piano_cancel_open(&c, 3u, true, false);
	assert(!piano_cancel_consume(&c, false) && c.window == PIANO_WINDOW_OPEN);
	assert(piano_cancel_request(&c, true, "PianoA830", "busy") == PIANO_CANCEL_TAKEN);
	assert(piano_cancel_pending(&c));
	assert(piano_cancel_consume(&c, true) && c.window == PIANO_WINDOW_SHUT && c.total == 2u);
	assert(!piano_cancel_consume(&c, true) && c.total == 2u);
	piano_cancel_close(&c);
}

/* The suspend's RTC alarm: the 10 s feed while the watchdog is on, the final wake of piano-sleep-max first if sooner. */
static void
test_rtc_feed_and_final_wake(void)
{
	/* piano-sleep-max=60 from second 1000, the watchdog on: feeds at 1010..1050, then the final wake at 1060. */
	assert(piano_s2idle_rtc_target(1000u, 1060u, true, 10u) == 1010u);
	assert(piano_s2idle_rtc_target(1055u, 1060u, true, 10u) == 1060u);
	assert(piano_s2idle_rtc_is_feed(1010u, 1060u, true));
	assert(!piano_s2idle_rtc_is_feed(1060u, 1060u, true));
	assert(!piano_s2idle_rtc_is_feed(1061u, 1060u, true));
	/* No piano-sleep-max (the installed system): feeds only, never a final wake. */
	assert(piano_s2idle_rtc_target(1000u, 0u, true, 10u) == 1010u);
	assert(piano_s2idle_rtc_is_feed(5000u, 0u, true));
	/* The watchdog off: the final wake only, or nothing to arm. */
	assert(piano_s2idle_rtc_target(1000u, 1060u, false, 10u) == 1060u);
	assert(piano_s2idle_rtc_target(1000u, 0u, false, 10u) == 0u);
	assert(!piano_s2idle_rtc_is_feed(1010u, 1060u, false));
}

int
main(void)
{
	test_pon_known_and_kbd_latch_wake();
	test_lid_reopen_cancel_and_consume();
	test_rtc_feed_and_final_wake();
	puts("test_pm_wake_and_cancel: OK");
	return 0;
}
