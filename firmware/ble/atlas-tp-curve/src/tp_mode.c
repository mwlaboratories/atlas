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

#include <stdlib.h>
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
#define SCROLL_DIV 6      /* pointer counts per scroll step, own stick; the other arrives halved */

#include "tp_params.h"

static volatile uint32_t key_ms;
static volatile bool key_seen;

static int key_listener(const zmk_event_t *eh)
{
	const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);

	if (ev && ev->state) {
		key_ms = k_uptime_get_32();
		key_seen = true;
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
static bool scrolling;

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

static int mode_handle_event(const struct device *dev, struct input_event *event, uint32_t side,
			     uint32_t unused, struct zmk_input_processor_state *state)
{
	side = side ? 1 : 0;
	if (!atlas_tp_direct()) {
		scrolling = false;
		if (event->type == INPUT_EV_REL) {
			mouse_layer_touch();
		}
		return ZMK_INPUT_PROC_CONTINUE;
	}
	if (event->type == INPUT_EV_KEY) {
		/* one stick is the left button, the other the right; which is which can be swapped */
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

	side_add(&S[side], event->code, event->value, now);
	scrolling = together(now);
	if (!scrolling) {
		S[side].rest = 0;
		return ZMK_INPUT_PROC_CONTINUE;
	}
	if (event->code == INPUT_REL_X) {
		return ZMK_INPUT_PROC_STOP;
	}

	int32_t div = side ? SCROLL_DIV / 2 : SCROLL_DIV;
	int32_t sum = S[side].rest + event->value, steps = sum / div;

	S[side].rest = sum - steps * div;
	if (!steps) {
		return ZMK_INPUT_PROC_STOP;
	}
	event->code = INPUT_REL_WHEEL;
	event->value = steps;
	return ZMK_INPUT_PROC_CONTINUE;
}

static const struct zmk_input_processor_driver_api mode_api = {
	.handle_event = mode_handle_event,
};

DEVICE_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
		      &mode_api);
