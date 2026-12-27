/*
 * Stick settings without a cable, on the central. The Atlas app sends a line
 * of text over the raw-HID connection it already has (USB or Bluetooth), the
 * same lines as on the serial link of tp_curve.c:
 *
 *   host -> device  [0x54 'T', half, text...]   half 0 = this half, 1 = the other
 *                   "name value", "save", "reset", or "?" (this half only);
 *                   "stat" and "stat 0" for the link test, "boot" for an update
 *   device -> host  [0x54 'T', half, text...]   "P,name,value*1000", "OK,save",
 *                   "H,<stored|defaults>", "E"
 *
 * For the other half the value travels on over the split as a behavior call
 * (tp_set.c there). That half cannot answer, so its values cannot be read
 * back this way. No keystroke is ever sent.
 *
 * On a dongle both halves are on the other side of the radio. The dongle keeps
 * its own copy of what it passed on to the left half, and answers "?" from it;
 * the two values for clicking ("direct", "mlms") it uses itself (tp_mode.c).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/reboot.h>
#if IS_ENABLED(CONFIG_RETENTION_BOOT_MODE)
#include <zephyr/retention/bootmode.h>
#endif
#include <raw_hid/events.h>
#include <zmk/behavior.h>
#include <zmk/event_manager.h>
#include <zmk/split/central.h>
#include "tp_params.h"

#define MSG 0x54
#define SET_DEV "tpset" /* the behavior on the other half; at most 8 letters */
#define CMD_SAVE 0xFF
#define CMD_RESET 0xFE

/* where the halves sit on the split: the keyboard's own left half is this one */
#if IS_ENABLED(CONFIG_ATLAS_TP_CURVE)
#define SRC_RIGHT 0
#else
/* a dongle on the ESB split: a half is addressed by its peripheral id */
#define SRC_LEFT 1
#define SRC_RIGHT 2
#endif

K_MSGQ_DEFINE(remote_rx, CONFIG_RAW_HID_REPORT_SIZE, 8, 1);
static uint8_t tx[CONFIG_RAW_HID_REPORT_SIZE]; /* persistent: the event carries a pointer */

static K_SEM_DEFINE(tx_done, 0, 1);

static void tx_work_fn(struct k_work *work)
{
	raise_raw_hid_sent_event((struct raw_hid_sent_event){.data = tx, .length = sizeof(tx)});
	k_sem_give(&tx_done);
}
static K_WORK_DEFINE(tx_work, tx_work_fn);

static void reply(uint8_t half, const char *text)
{
	memset(tx, 0, sizeof(tx));
	tx[0] = MSG;
	tx[1] = half;
	strncpy((char *)&tx[2], text, sizeof(tx) - 3);
	/* send from the system work queue, as the layer reports do: the transports' handlers need its stack */
	k_work_submit(&tx_work);
	k_sem_take(&tx_done, K_MSEC(200));
	k_msleep(12); /* one report at a time: the transport may still be reading the buffer */
}

static int send_on(uint8_t source, uint32_t what, uint32_t value)
{
	struct zmk_behavior_binding binding = {.behavior_dev = SET_DEV, .param1 = what, .param2 = value};
	struct zmk_behavior_binding_event event = {.position = 0, .timestamp = k_uptime_get()};

	return zmk_split_central_invoke_behavior(source, &binding, event, true);
}

/* Pass a value on to the half that has the stick. Nothing to do for this half's own. */
static int other_half(uint8_t half, uint32_t what, uint32_t value)
{
#if IS_ENABLED(CONFIG_ATLAS_TP_CURVE)
	return half ? send_on(SRC_RIGHT, what, value) : 0;
#else
	int err = send_on(half ? SRC_RIGHT : SRC_LEFT, what, value);

	return half ? err : 0; /* the left half's values are also kept here */
#endif
}

static void handle(uint8_t half, char *line)
{
	char out[30];
	char *arg = strchr(line, ' ');
	bool own = half == 0;

	if (arg) {
		*arg++ = 0;
	}
	if (!strcmp(line, "save") || !strcmp(line, "reset")) {
		bool save = line[0] == 's';
		int err = own ? atlas_tp_store(save) : 0;

		err = other_half(half, save ? CMD_SAVE : CMD_RESET, 0) || err;

		snprintf(out, sizeof(out), "%s,%s", err ? "E" : "OK", line);
		reply(half, out);
	} else if (!strcmp(line, "stat")) {
#if IS_ENABLED(CONFIG_ATLAS_TP_MODE)
		/* link test: "stat 0" starts counting anew, "stat" reads both sticks */
		if (arg) {
			atlas_tp_stat_reset();
			reply(half, "OK,stat");
			return;
		}
		for (int side = 0; side < 2; side++) {
			uint32_t v[5];

			atlas_tp_stat(side, v);
			snprintf(out, sizeof(out), "N,%d,%u,%u,%u,%u,%u", side, v[0], v[1], v[2], v[3], v[4]);
			reply(half, out);
		}
#endif
	} else if (!strcmp(line, "boot")) {
		/* Restart into the bootloader, so an update needs no reset button. */
		reply(half, "OK,boot");
		k_msleep(100);
#if IS_ENABLED(CONFIG_RETENTION_BOOT_MODE)
		bootmode_set(BOOT_MODE_TYPE_BOOTLOADER);
		sys_reboot(SYS_REBOOT_WARM);
#else
		sys_reboot(0x57);
#endif
	} else if (!strcmp(line, "?")) {
		if (!own) {
			reply(half, "E,?");
			return;
		}
		reply(half, atlas_tp_stored() ? "H,stored" : "H,defaults");
		for (int i = 0; i < atlas_tp_count(); i++) {
			snprintf(out, sizeof(out), "P,%s,%d", atlas_tp_name(i),
				 (int)lroundf(atlas_tp_get(i) * 1000));
			reply(half, out);
		}
	} else if (arg) {
		float val = strtof(arg, NULL);

		for (int i = 0; i < atlas_tp_count(); i++) {
			if (strcmp(line, atlas_tp_name(i)) || !isfinite(val) || val < 0) {
				continue;
			}
			if ((own && !atlas_tp_set(i, val)) ||
			    other_half(half, i, (uint32_t)lroundf(val * 1000)) != 0) {
				break;
			}
			snprintf(out, sizeof(out), "P,%s,%d", line, (int)lroundf(val * 1000));
			reply(half, out);
			return;
		}
		reply(half, "E");
	}
}

static void remote_thread(void *a, void *b, void *c)
{
	uint8_t msg[CONFIG_RAW_HID_REPORT_SIZE + 1];

	for (;;) {
		k_msgq_get(&remote_rx, msg, K_FOREVER);
		msg[CONFIG_RAW_HID_REPORT_SIZE] = 0;
		handle(msg[1] ? 1 : 0, (char *)&msg[2]);
	}
}
K_THREAD_DEFINE(tp_remote, 3072, remote_thread, NULL, NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO, 0, 0);

static int remote_listener(const zmk_event_t *eh)
{
	const struct raw_hid_received_event *rx = as_raw_hid_received_event(eh);

	if (rx && rx->length >= 3 && rx->data[0] == MSG) {
		uint8_t msg[CONFIG_RAW_HID_REPORT_SIZE] = {0};

		memcpy(msg, rx->data, MIN(rx->length, sizeof(msg)));
		k_msgq_put(&remote_rx, msg, K_NO_WAIT);
	}
	return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(tp_remote_rx, remote_listener);
ZMK_SUBSCRIPTION(tp_remote_rx, raw_hid_received_event);
