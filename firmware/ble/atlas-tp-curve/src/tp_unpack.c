/*
 * The receiving side of CONFIG_ATLAS_TP_PACK (tp_curve.c): a stick on the
 * other side of a radio sends both axes of a movement as one event. This
 * device listens to what arrives over the split and reports it again as the
 * usual X and Y, so everything after it sees an ordinary pointing device.
 * Anything else (the stick's button) passes through unchanged.
 */
#define DT_DRV_COMPAT atlas_tp_unpack

#include <zephyr/device.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include "tp_params.h"

static void unpack(const struct device *self, struct input_event *evt, int side)
{
	if (evt->sync && IS_ENABLED(CONFIG_ATLAS_TP_MODE)) {
		atlas_tp_stat_add(side);
	}
	if (evt->type != INPUT_EV_REL || evt->code != INPUT_REL_MISC) {
		input_report(self, evt->type, evt->code, evt->value, evt->sync, K_NO_WAIT);
		return;
	}

	int16_t dx = (int16_t)(evt->value & 0xFFFF), dy = (int16_t)((uint32_t)evt->value >> 16);

	if (dx) {
		input_report_rel(self, INPUT_REL_X, dx, dy == 0, K_NO_WAIT);
	}
	if (dy) {
		input_report_rel(self, INPUT_REL_Y, dy, true, K_NO_WAIT);
	}
}

#define UNPACK_INST(n)                                                                             \
	DEVICE_DT_INST_DEFINE(n, NULL, NULL, NULL, NULL, POST_KERNEL, 95, NULL);                   \
	static void unpack_cb_##n(struct input_event *evt, void *user_data)                        \
	{                                                                                          \
		/* the second stick is the right half's: ESB peripheral 2 */                       \
		unpack(DEVICE_DT_INST_GET(n), evt, DT_REG_ADDR(DT_INST_PHANDLE(n, source)) == 2);  \
	}                                                                                          \
	INPUT_CALLBACK_DEFINE(DEVICE_DT_GET(DT_INST_PHANDLE(n, source)), unpack_cb_##n, NULL);

DT_INST_FOREACH_STATUS_OKAY(UNPACK_INST)
