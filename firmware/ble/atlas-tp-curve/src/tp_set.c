/*
 * One stick setting, set from the other half: the central passes on what the
 * Atlas app sent it without a cable (tp_remote.c) as a call to this behavior.
 * param1 = the number of the value in tp_curve.c, or 0xFF = save, 0xFE = reset;
 * param2 = the value times 1000.
 */
#define DT_DRV_COMPAT atlas_behavior_tp_set

#include <drivers/behavior.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zmk/behavior.h>

#include "tp_params.h"

static bool store_save;

static void store_work_fn(struct k_work *work)
{
	atlas_tp_store(store_save);
}
static K_WORK_DEFINE(store_work, store_work_fn);

static int set_pressed(struct zmk_behavior_binding *binding, struct zmk_behavior_binding_event event)
{
	if (binding->param1 == 0xFF || binding->param1 == 0xFE) {
		store_save = binding->param1 == 0xFF;
		k_work_submit(&store_work); /* writing flash does not belong in the radio's thread */
	} else {
		atlas_tp_set((int)binding->param1, (float)binding->param2 / 1000.0f);
	}
	return ZMK_BEHAVIOR_OPAQUE;
}

static int set_released(struct zmk_behavior_binding *binding, struct zmk_behavior_binding_event event)
{
	return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api set_api = {
	.binding_pressed = set_pressed,
	.binding_released = set_released,
};

BEHAVIOR_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
			&set_api);
