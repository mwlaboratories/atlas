/*
 * Typing guard for a stick on the other half.
 *
 * Each half ignores its own stick for a moment after one of its own keys. The
 * right half cannot see the left half's keys, so the central does that part
 * here, on what arrives over the split: while typing, pointer movement and
 * clicks from that stick are dropped. The parameter is the time in ms; in a
 * run of keys it counts 1.5 times, after a single key 0.6 times (as in
 * tp_curve.c).
 */
#define DT_DRV_COMPAT atlas_tp_guard

#include <drivers/input_processor.h>
#include <zephyr/device.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/keymap.h>

static volatile uint32_t key_ms, key_prev_ms;
static volatile bool key_seen;
static bool swallowed;

/* Typing only: on the mouse and scroll layers the keys are mouse buttons. */
static int key_listener(const zmk_event_t *eh)
{
	const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);

	if (ev && ev->state && zmk_keymap_highest_layer_active() < 5) {
		key_prev_ms = key_ms;
		key_ms = k_uptime_get_32();
		key_seen = true;
	}
	return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(tp_guard_keys, key_listener);
ZMK_SUBSCRIPTION(tp_guard_keys, zmk_position_state_changed);

static int guard_handle_event(const struct device *dev, struct input_event *event, uint32_t ms,
			      uint32_t unused, struct zmk_input_processor_state *state)
{
	uint32_t guard = key_ms - key_prev_ms < 700 ? ms * 3 / 2 : ms * 3 / 5;
	bool typing = key_seen && k_uptime_get_32() - key_ms < guard;

	if (event->type == INPUT_EV_REL) {
		return typing ? ZMK_INPUT_PROC_STOP : ZMK_INPUT_PROC_CONTINUE;
	}
	if (event->type == INPUT_EV_KEY) {
		if (event->value) {
			swallowed = typing;
		}
		if (swallowed) {
			swallowed = event->value; /* the release goes with its press */
			return ZMK_INPUT_PROC_STOP;
		}
	}
	return ZMK_INPUT_PROC_CONTINUE;
}

static const struct zmk_input_processor_driver_api guard_api = {
	.handle_event = guard_handle_event,
};

DEVICE_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
		      &guard_api);
