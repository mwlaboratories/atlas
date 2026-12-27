/*
 * How the sticks click and scroll, on the central. One instance serves both
 * sticks; the parameter says which: 0 = this half's stick, 1 = the other half's.
 *
 * Mouse layer (the default): moving a stick switches on the mouse layer until
 * a moment after the last movement, and there the thumb keys are the buttons.
 *
 * Direct (value "direct" = 1 in tp_curve.c): no mouse layer, so the thumb keys
 * always stay what they are. A tap or press on the left stick is the left
 * button, on the right stick the right button ("direct" = 2 swaps them).
 * Pushing both sticks the same way scrolls in that direction, up and down or
 * sideways, and runs on for a moment after letting go.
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
#define PAN_SIGN (-1)      /* sideways, the picture goes with the sticks, as it does up and down */
#define SCROLL_DIV 6      /* pointer counts per scroll step */

#include "tp_params.h"
#include "tp_scroll.h"

static volatile uint32_t key_ms;
static volatile bool key_seen;
static volatile bool coasting;
static volatile bool coast_blocked;

static int key_listener(const zmk_event_t *eh)
{
	const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);

	if (ev && ev->state) {
		key_ms = k_uptime_get_32();
		key_seen = true;
		coasting = false; /* any key stops a scroll that is running on */
		coast_blocked = true;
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

/* ---- direct: both sticks pushed the same way scroll, in that direction ---- */
static struct side { int32_t x, y; uint32_t ms; int32_t rest[2]; } S[2];
static bool scrolling, scroll_ended;
static bool held[2]; /* this stick's own button is down */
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
		if (now - S[i].ms > FRESH_MS) {
			return false;
		}
	}

	int64_t dot = (int64_t)S[0].x * S[1].x + (int64_t)S[0].y * S[1].y;
	int64_t a2 = (int64_t)S[0].x * S[0].x + (int64_t)S[0].y * S[0].y;
	int64_t b2 = (int64_t)S[1].x * S[1].x + (int64_t)S[1].y * S[1].y;

	if (dot <= 0) {
		return false; /* apart, or against each other */
	}
	if (scrolling) {
		return true; /* to go on: still roughly the same way */
	}
	/* Compare the last reports, not the two onset times. A later finger
	 * can join an ongoing push, but not a stale stroke on the other side. */
	if (now - S[0].ms > 48 || now - S[1].ms > 48) {
		return false;
	}
	/* Strong lead: the follower may be lighter and up to 60 degrees off.
	 * For two light touches still require a clear common direction. */
	if (a2 >= 64 || b2 >= 64) {
		return a2 >= 9 && b2 >= 9 && 4 * dot * dot >= a2 * b2;
	}
	return a2 >= 16 && b2 >= 16 && 2 * dot * dot >= a2 * b2;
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
 * Inertia survives pointing. A key, click or fresh scroll stops it.
 * The steps are reported on the device
 * named in inertia-device, so they take the same road as the stick's own.
 */
#define COAST_TICK_MS 8
#define PEAK_HOLD_MS 64
#define COAST_END_MS 40     /* no stick movement for this long while scrolling: let go */
#define COAST_START 80.0f   /* steps per second: slower than this was a stop, not a flick */
#define COAST_STOP 20.0f

#if DT_INST_NODE_HAS_PROP(0, inertia_device)
static const struct device *const wheel_dev = DEVICE_DT_GET(DT_INST_PHANDLE(0, inertia_device));
#else
static const struct device *const wheel_dev;
#endif

static float coast_v[2], coast_rest[2]; /* 0 = up and down, 1 = sideways */
static struct tp_swipe swipe;
static uint32_t last_scroll_ms, peak_ms, glide_ms;
static int32_t delivered[2];
/* The input thread and the delayed release callback share gesture state. */
static K_MUTEX_DEFINE(scroll_lock);

static void coast_work_fn(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(coast_work, coast_work_fn);

/* A fast launch from rest can be the first finger of a scroll. Only defer
 * that burst, never an established pointer stroke, fine aim, or dragging.
 * An unpaired burst catches up over a few reports instead of one jump. */
#define JOIN_MS 49
#define REPEAT_JOIN_MS 73
#define ANCHOR_MS 112
#define START_IDLE_MS 120
static struct {
	bool active;
	uint32_t began, last, due, window;
	int32_t sent[2], pending[2];
	int parts;
} start;

static void pointer_work_fn(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(pointer_work, pointer_work_fn);

static void clear_start(void)
{
	if (start.parts) {
		k_work_cancel_delayable(&pointer_work);
	}
	memset(&start, 0, sizeof(start));
}

/* Internal relative codes distinguish replay from fresh stick input. Both
 * central builds deliver these through the input thread, after scroll_lock. */
static void replay_pointer(int32_t x, int32_t y)
{
	if (x) {
		input_report_rel(wheel_dev, INPUT_REL_RX, x, !y, K_NO_WAIT);
	}
	if (y) {
		input_report_rel(wheel_dev, INPUT_REL_RY, y, true, K_NO_WAIT);
	}
}

static void pointer_work_fn(struct k_work *work)
{
	k_mutex_lock(&scroll_lock, K_FOREVER);
	uint32_t now = k_uptime_get_32();
	if (start.parts && (int32_t)(now - start.due) >= 0) {
		int32_t step[2];
		for (int i = 0; i < 2; i++) {
			step[i] = start.pending[i] / start.parts;
			start.pending[i] -= step[i];
			start.sent[i] += step[i];
		}
		replay_pointer(step[0], step[1]);
		if (--start.parts) {
			start.due = now + COAST_TICK_MS;
			k_work_reschedule(&pointer_work, K_MSEC(COAST_TICK_MS));
		}
	}
	k_mutex_unlock(&scroll_lock);
}

static bool wait_for_partner(uint32_t now, int axis, int32_t v)
{
	if (!wheel_dev) {
		return false;
	}
	if (!start.active || now - start.last >= START_IDLE_MS) {
		clear_start();
		start.active = true;
		start.began = now;
		start.window = coasting ? REPEAT_JOIN_MS : JOIN_MS;
	}
	start.last = now;
	uint32_t age = now - start.began;
	if (age > ANCHOR_MS) {
		return false;
	}
	if (age < start.window && (start.parts || abs(v) >= 10 ||
	    (abs(v) >= 4 && abs(start.sent[axis] + v) >= (coasting ? 6 : 16)))) {
		if (!start.parts) {
			start.parts = 4;
			start.due = start.began + start.window;
			k_work_reschedule(&pointer_work, K_MSEC(start.window - age));
		}
		start.pending[axis] += v;
		return true;
	}
	start.sent[axis] += v;
	return false;
}

static void join_scroll(uint32_t now)
{
	/* A late partner can arrive after part of the launch was sent. Restore
	 * just this onset, never a fixed slice of a longer aiming movement. */
	if (start.active && now - start.began <= ANCHOR_MS) {
		replay_pointer(-start.sent[0], -start.sent[1]);
	}
	clear_start();
}

/* The glide starts during the swipe. Count the wheel steps that already
 * reached the host and supply only the shortfall. No delayed relaunch. */
static void follow_swipe(int axis, int32_t steps, uint32_t now)
{
	if (!wheel_dev || !atlas_tp_inertia_ms() || coast_blocked) {
		return;
	}
	swipe_add(&swipe, axis, steps, now);
	if (!steps) {
		return;
	}
	float v[2];
	swipe_speed(&swipe, v);
	float speed = hypotf(v[0], v[1]);

	if (coasting && steps * coast_v[axis] < 0 &&
	    fabsf(coast_v[axis]) > 0.5f * hypotf(coast_v[0], coast_v[1])) {
		/* Do not fight an intentional reversal. */
		coasting = false;
		swipe_reset(&swipe, now);
		swipe_add(&swipe, axis, steps, now);
		return;
	}
	if (coasting) {
		delivered[axis] += steps;
	}
	if (speed < COAST_START || (coasting && speed < hypotf(coast_v[0], coast_v[1]))) {
		return;
	}
	if (!coasting) {
		coast_rest[0] = coast_rest[1] = 0;
		delivered[0] = delivered[1] = 0;
		glide_ms = now;
		coasting = true;
		k_work_reschedule(&coast_work, K_MSEC(COAST_TICK_MS));
	}
	peak_ms = now;
	coast_v[0] = v[0];
	coast_v[1] = v[1];
}

static void coast_work_fn(struct k_work *work)
{
	k_mutex_lock(&scroll_lock, K_FOREVER);
	uint32_t tau = atlas_tp_inertia_ms();
	if (!coasting || coast_blocked || !tau || !atlas_tp_direct()) {
		coasting = false;
		k_mutex_unlock(&scroll_lock);
		return;
	}
	uint32_t now = k_uptime_get_32();
	uint32_t dt = MIN(now - glide_ms, 2 * COAST_TICK_MS);
	glide_ms = now;
	float decay = now - peak_ms > PEAK_HOLD_MS ? expf(-(float)dt / tau) : 1.0f;
	int32_t steps[2];

	for (int i = 0; i < 2; i++) {
		coast_v[i] *= decay;
		float delta = coast_v[i] * dt / 1000.0f;
		coast_rest[i] += delta - delivered[i];
		delivered[i] = 0;
		/* Carry at most a quarter tick of excess. Never send a compensating
		 * step in reverse when two radio reports arrived together. */
		if (coast_rest[i] * delta <= 0) {
			coast_rest[i] = copysignf(fminf(0.25f * fabsf(delta), fabsf(coast_rest[i])), -delta);
			steps[i] = 0;
		} else {
			steps[i] = (int32_t)coast_rest[i];
			coast_rest[i] -= steps[i];
		}
	}
	if (hypotf(coast_v[0], coast_v[1]) < COAST_STOP) {
		coasting = false;
	} else {
		k_work_schedule(&coast_work, K_MSEC(COAST_TICK_MS));
	}
	k_mutex_unlock(&scroll_lock);
	if (steps[1]) {
		input_report_rel(wheel_dev, INPUT_REL_HWHEEL, steps[1], steps[0] == 0, K_NO_WAIT);
	}
	if (steps[0]) {
		input_report_rel(wheel_dev, INPUT_REL_WHEEL, steps[0], true, K_NO_WAIT);
	}
}

static void finish_scroll(uint32_t now)
{
	if (!scrolling) {
		return;
	}
	scrolling = false;
	scroll_end_ms = now;
	scroll_ended = true;
	memset(S, 0, sizeof(S));
}
static void scroll_end_work_fn(struct k_work *work)
{
	k_mutex_lock(&scroll_lock, K_FOREVER);
	uint32_t now = k_uptime_get_32();
	if (now - last_scroll_ms >= COAST_END_MS) {
		finish_scroll(now);
	}
	k_mutex_unlock(&scroll_lock);
}
static K_WORK_DELAYABLE_DEFINE(scroll_end_work, scroll_end_work_fn);

static int process_event(struct input_event *event, uint32_t side)
{
	/* Restore the axes of our delayed pointer reports without feeding the
	 * same counts through gesture recognition a second time. */
	if (event->type == INPUT_EV_REL &&
	    (event->code == INPUT_REL_RX || event->code == INPUT_REL_RY)) {
		event->code = event->code == INPUT_REL_RX ? INPUT_REL_X : INPUT_REL_Y;
		return ZMK_INPUT_PROC_CONTINUE;
	}
	side = side ? 1 : 0;
	if (event->sync && !IS_ENABLED(CONFIG_ATLAS_TP_UNPACK)) {
		atlas_tp_stat_add(side);
	}
	if (!atlas_tp_direct()) {
		if (start.active) {
			clear_start();
		}
		scrolling = false;
		if (event->type == INPUT_EV_REL) {
			mouse_layer_touch();
		}
		return ZMK_INPUT_PROC_CONTINUE;
	}
	if (event->type == INPUT_EV_KEY) {
		clear_start();
		finish_scroll(k_uptime_get_32());
		memset(S, 0, sizeof(S));
		scroll_ended = false;
		/* one stick is the left button, the other the right; which is which can be swapped */
		coasting = false;
		coast_blocked = true;
		if (event->code == INPUT_BTN_0) {
			held[side] = event->value != 0;
		}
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

	/* Button transitions clear both histories. No gesture may straddle a drag. */
	if (held[0] || held[1]) {
		return ZMK_INPUT_PROC_CONTINUE;
	}
	side_add(&S[side], event->code, event->value, now);
	if (!together(now)) {
		S[side].rest[0] = S[side].rest[1] = 0;
		if (scrolling) {
			/* Uneven release can leave one stick sending pointer deltas. */
			k_work_cancel_delayable(&scroll_end_work);
			finish_scroll(now);
		}
		/* the sticks are never let go at the same instant: what the slower one
		 * still sends just after scrolling must not move the pointer */
		if (scroll_ended && now - scroll_end_ms < AFTER_SCROLL_MS) {
			return ZMK_INPUT_PROC_STOP;
		}
		scroll_ended = false;
		if (wait_for_partner(now, event->code == INPUT_REL_Y, event->value)) {
			return ZMK_INPUT_PROC_STOP;
		}
		/* If Y gets buffered, do not leave a partial X in the listener. */
		if (start.active && now - start.began < start.window) {
			event->sync = true;
		}
		return ZMK_INPUT_PROC_CONTINUE;
	}
	if (!scrolling) {
		join_scroll(now);
		coasting = false;
		scrolling = true;
		coast_blocked = false;
		swipe_reset(&swipe, now);
	}
	last_scroll_ms = now;
	k_work_reschedule(&scroll_end_work, K_MSEC(COAST_END_MS));
	int axis = event->code == INPUT_REL_X;
	int32_t div = SCROLL_DIV;
	int32_t sum = S[side].rest[axis] + event->value, steps = sum / div;

	S[side].rest[axis] = sum - steps * div;
	follow_swipe(axis, axis ? steps * PAN_SIGN : steps, now);
	if (!steps) {
		return ZMK_INPUT_PROC_STOP;
	}
	if (axis) {
		steps *= PAN_SIGN;
	}
	event->code = axis ? INPUT_REL_HWHEEL : INPUT_REL_WHEEL;
	event->value = steps;
	return ZMK_INPUT_PROC_CONTINUE;
}

static int mode_handle_event(const struct device *dev, struct input_event *event, uint32_t side,
			     uint32_t unused, struct zmk_input_processor_state *state)
{
	k_mutex_lock(&scroll_lock, K_FOREVER);
	int result = process_event(event, side);
	k_mutex_unlock(&scroll_lock);
	return result;
}

static const struct zmk_input_processor_driver_api mode_api = {
	.handle_event = mode_handle_event,
};

/* after the device the scroll steps are reported on */
DEVICE_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL, 96, &mode_api);
