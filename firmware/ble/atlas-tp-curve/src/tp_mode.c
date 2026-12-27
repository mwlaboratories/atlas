/*
 * How the sticks click and scroll, on the central. One instance serves both
 * sticks; the parameter says which: 0 = this half's stick, 1 = the other half's.
 *
 * Mouse layer (the default): moving a stick switches on the mouse layer until
 * a moment after the last movement, and there the thumb keys are the buttons.
 *
 * Direct (value "direct" = 1 in tp_curve.c): no mouse layer, so the thumb keys
 * always stay what they are. A tap or press on the left stick is the left
 * button, on the right stick the right button ("direct" = 2 swaps them). Pushing both sticks up or down
 * together scrolls.
 */
#define DT_DRV_COMPAT atlas_tp_mode

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <drivers/input_processor.h>
#include <zephyr/device.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/keymap.h>

#define MOUSE_LAYER 5
#define PRIOR_IDLE_MS 150 /* not in the middle of typing: a bump must not turn space into a click */
#define FRESH_MS 100      /* both sticks count as pushed together within this time */
#define AFTER_SCROLL_MS 150 /* no pointer movement this long after two-stick scrolling ends */
#define SCROLL_DIV 6      /* pointer counts per scroll step, own stick; the other arrives halved */

#include "tp_params.h"

static volatile uint32_t key_ms;
static volatile bool key_seen;
static volatile bool coasting;

static int key_listener(const zmk_event_t *eh)
{
	const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);

	if (ev && ev->state) {
		key_ms = k_uptime_get_32();
		key_seen = true;
		coasting = false; /* any key stops a scroll that is running on */
	}
	return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(tp_mode_keys, key_listener);
ZMK_SUBSCRIPTION(tp_mode_keys, zmk_position_state_changed);

/* ---- mouse layer ---- */
static bool layer_on;

static void layer_on_work(struct k_work *work)
{
	zmk_keymap_layer_activate(MOUSE_LAYER, false);
}
static void layer_off_work(struct k_work *work)
{
	layer_on = false;
	zmk_keymap_layer_deactivate(MOUSE_LAYER, false);
}
static K_WORK_DEFINE(on_work, layer_on_work);
static K_WORK_DELAYABLE_DEFINE(off_work, layer_off_work);

static void mouse_layer_touch(void)
{
	if (!layer_on) {
		if (key_seen && k_uptime_get_32() - key_ms < PRIOR_IDLE_MS) {
			return;
		}
		layer_on = true;
		k_work_submit(&on_work);
	}
	k_work_reschedule(&off_work, K_MSEC(atlas_tp_layer_ms()));
}

/* ---- direct: both sticks pushed the same way, up or down, scroll ---- */
static struct side { int32_t x, y; uint32_t ms; int32_t rest; } S[2];
static bool scrolling, scroll_ended;
static uint32_t scroll_end_ms;

static void side_add(struct side *s, uint16_t code, int32_t value, uint32_t now)
{
	uint32_t dt = now - s->ms;

	/* what the stick did lately: older movement fades out in about 80 ms */
	if (dt >= 80) {
		s->x = s->y = 0;
	} else if (dt) {
		s->x -= s->x * (int32_t)dt / 80;
		s->y -= s->y * (int32_t)dt / 80;
	}
	s->ms = now;
	if (code == INPUT_REL_X) {
		s->x += value;
	} else {
		s->y += value;
	}
}

static bool together(uint32_t now)
{
	for (int i = 0; i < 2; i++) {
		int32_t ax = abs(S[i].x), ay = abs(S[i].y);

		if (now - S[i].ms > FRESH_MS) {
			return false;
		}
		/* to start: clearly up or down on both; to go on: still mostly so */
		if (scrolling ? ay < ax : (ay < 2 * ax || ay < 4)) {
			return false;
		}
	}
	return (S[0].y > 0) == (S[1].y > 0);
}

/*
 * ---- link statistics: how evenly a stick's reports arrive ----
 * Counted per stick on complete reports (sync), for the link test of
 * tp_curve.c. Gaps of half a second and more are pauses, not part of a run.
 */
#define GAP_BINS 128
static struct stat { uint32_t n, last, max; uint16_t gap[GAP_BINS]; } T[2];

void atlas_tp_stat_reset(void)
{
	memset(T, 0, sizeof(T));
}

/* reports, then the gap in ms that 50, 99 and 99.9 % stay under, and the longest */
void atlas_tp_stat(int side, uint32_t out[5])
{
	const struct stat *s = &T[side ? 1 : 0];
	static const uint16_t per_mille[3] = {500, 990, 999};
	uint32_t total = 0, seen = 0;

	for (int i = 0; i < GAP_BINS; i++) {
		total += s->gap[i];
	}
	out[0] = s->n;
	out[4] = s->max;
	for (int p = 0, i = 0; p < 3; p++) {
		uint32_t want = (total * per_mille[p] + 999) / 1000;

		while (i < GAP_BINS - 1 && seen + s->gap[i] < want) {
			seen += s->gap[i++];
		}
		out[1 + p] = total ? i : 0;
	}
}

/* Called where a stick's reports come in: before anything can drop them (typing guard). */
void atlas_tp_stat_add(int side)
{
	struct stat *s = &T[side];
	uint32_t now = k_uptime_get_32(), gap = now - s->last;

	if (s->n && gap < 500) {
		s->gap[MIN(gap, GAP_BINS - 1)]++;
		s->max = MAX(s->max, gap);
	}
	s->last = now;
	s->n++;
}

/*
 * ---- direct: scrolling runs on after both sticks are let go ----
 * Like a flick on a touchpad: the speed the scroll had fades out. Any key,
 * click or new stick movement stops it. The steps are reported on the device
 * named in inertia-device, so they take the same road as the stick's own.
 */
#define COAST_TICK_MS 10
#define COAST_END_MS 40     /* no stick movement for this long while scrolling: let go */
#define COAST_START 80.0f   /* steps per second: slower than this was a stop, not a flick */
#define COAST_STOP 20.0f
#define SPEED_MS 120.0f     /* the scroll speed is taken over about this long */

#if DT_INST_NODE_HAS_PROP(0, inertia_device)
static const struct device *const wheel_dev = DEVICE_DT_GET(DT_INST_PHANDLE(0, inertia_device));
#else
static const struct device *const wheel_dev;
#endif

static float speed_sum, coast_v, coast_rest;
static uint32_t speed_ms;

static void speed_add(int32_t steps, uint32_t now)
{
	speed_sum = speed_sum * expf(-(float)(now - speed_ms) / SPEED_MS) + steps;
	speed_ms = now;
}

static void coast_work_fn(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(coast_work, coast_work_fn);

static void coast_work_fn(struct k_work *work)
{
	uint32_t tau = atlas_tp_inertia_ms();

	if (!coasting || !tau) {
		coasting = false;
		return;
	}
	coast_v *= expf(-(float)COAST_TICK_MS / tau);
	coast_rest += coast_v * COAST_TICK_MS / 1000.0f;

	int32_t steps = (int32_t)coast_rest;

	coast_rest -= steps;
	if (steps) {
		input_report_rel(wheel_dev, INPUT_REL_WHEEL, steps, true, K_NO_WAIT);
	}
	if (fabsf(coast_v) < COAST_STOP) {
		coasting = false;
		return;
	}
	k_work_schedule(&coast_work, K_MSEC(COAST_TICK_MS));
}

static void coast_stop(void)
{
	coasting = false;
}

/* both sticks went quiet while scrolling */
static void scroll_end_work_fn(struct k_work *work)
{
	float v = speed_sum / (SPEED_MS / 1000.0f);

	if (!scrolling) {
		return;
	}
	scrolling = false;
	scroll_end_ms = k_uptime_get_32();
	scroll_ended = true;
	if (wheel_dev && atlas_tp_inertia_ms() && fabsf(v) >= COAST_START) {
		coast_v = v;
		coast_rest = 0;
		coasting = true;
		k_work_schedule(&coast_work, K_MSEC(COAST_TICK_MS));
	}
}
static K_WORK_DELAYABLE_DEFINE(scroll_end_work, scroll_end_work_fn);

static int mode_handle_event(const struct device *dev, struct input_event *event, uint32_t side,
			     uint32_t unused, struct zmk_input_processor_state *state)
{
	side = side ? 1 : 0;
	if (event->sync && !IS_ENABLED(CONFIG_ATLAS_TP_UNPACK)) {
		atlas_tp_stat_add(side);
	}
	if (!atlas_tp_direct()) {
		scrolling = false;
		if (event->type == INPUT_EV_REL) {
			mouse_layer_touch();
		}
		return ZMK_INPUT_PROC_CONTINUE;
	}
	if (event->type == INPUT_EV_KEY) {
		/* one stick is the left button, the other the right; which is which can be swapped */
		coast_stop();
		if ((side != 0) != atlas_tp_swap() && event->code == INPUT_BTN_0) {
			event->code = INPUT_BTN_1;
		}
		return ZMK_INPUT_PROC_CONTINUE;
	}
	if (event->type != INPUT_EV_REL ||
	    (event->code != INPUT_REL_X && event->code != INPUT_REL_Y)) {
		return ZMK_INPUT_PROC_CONTINUE;
	}

	uint32_t now = k_uptime_get_32();

	bool was = scrolling;

	side_add(&S[side], event->code, event->value, now);
	scrolling = together(now);
	if (!scrolling) {
		S[side].rest = 0;
		if (was) {
			/* one stick went on alone: a stop, nothing to run on */
			k_work_cancel_delayable(&scroll_end_work);
			scroll_end_ms = now;
			scroll_ended = true;
		}
		/* the sticks are never let go at the same instant: what the slower one
		 * still sends just after scrolling must not move the pointer */
		if (scroll_ended && now - scroll_end_ms < AFTER_SCROLL_MS) {
			return ZMK_INPUT_PROC_STOP;
		}
		scroll_ended = false;
		coast_stop();
		return ZMK_INPUT_PROC_CONTINUE;
	}
	coast_stop();
	if (!was) {
		speed_sum = 0;
		speed_ms = now;
	}
	k_work_reschedule(&scroll_end_work, K_MSEC(COAST_END_MS));
	if (event->code == INPUT_REL_X) {
		return ZMK_INPUT_PROC_STOP;
	}

	int32_t div = side ? SCROLL_DIV / 2 : SCROLL_DIV;
	int32_t sum = S[side].rest + event->value, steps = sum / div;

	S[side].rest = sum - steps * div;
	if (!steps) {
		return ZMK_INPUT_PROC_STOP;
	}
	speed_add(steps, now);
	event->code = INPUT_REL_WHEEL;
	event->value = steps;
	return ZMK_INPUT_PROC_CONTINUE;
}

static const struct zmk_input_processor_driver_api mode_api = {
	.handle_event = mode_handle_event,
};

/* after the device the scroll steps are reported on */
DEVICE_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL, 96, &mode_api);
