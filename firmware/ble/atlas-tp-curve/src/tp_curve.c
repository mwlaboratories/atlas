/*
 * Trackpoint force -> pointer motion.
 *
 * zero (once, at boot) -> smoothing -> round deadzone -> speed curve
 * -> brake on release -> whole pixels, remainder carried.
 *
 * With a pressure channel (io-channels) the stick is also a button:
 * a tap is a click, pressing down holds the button for dragging.
 */
#define DT_DRV_COMPAT atlas_tp_curve

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/sys/reboot.h>
#if IS_ENABLED(CONFIG_RETENTION_BOOT_MODE)
#include <zephyr/retention/bootmode.h>
#endif
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>
#include <zephyr/input/input_analog_axis_hires.h>

#define SKIP 16  /* samples ignored after power-up */
#define CAL  64  /* samples averaged for the zero */

/* Forces in ADC counts, speeds in pointer counts per second, times in ms. */
static struct params {
	float mode;  /* 0 = plain linear (v4), 1 = curve, 2 = points */
	float lin;   /* mode 0: counts per (count/s) */
	float fc;    /* smoothing cutoff at rest, Hz */
	float beta;  /* extra Hz per (million counts/s) of force change */
	float don;   /* force to start moving */
	float doff;  /* force below which it stops */
	float k;     /* force at half of vmax */
	float g;     /* steepness */
	float s0;    /* slow linear part: speed at force k */
	float vmax;
	float brake; /* ms of look-ahead while the force drops */
	float boost; /* ms of look-ahead while the force rises */
	float hold;  /* ms after a stop in which the opposite direction is ignored */
	/* mode 2: speed v[i] at force f[i], straight lines on a log-log scale.
	 * After IBM's TrackPoint: a slow, nearly flat part for aiming, then steep. */
	float f[6], v[6];
	/* pressure: 0/1, uV, ms, counts per sample, counts, uV, uV per 1000 counts, ms, uV, ms, factor, ms, ms */
	float tap, ztap, tdur, slew, fon, zhold, xt, hms, zrel, rms, hgain, kms, kwait;
	float az, azt; /* re-zero when the force stays within az counts for azt ms; az 0 = off */
};

#define DEFAULTS { \
	/* tuned on the left half with the 3D-printed extender; after a hard push up \
	 * to ~16000 counts stay behind, so doff sits just above that */ \
	.mode = 2, .lin = 200, .fc = 6, .beta = 10, .don = 26000, .doff = 18000, \
	.k = 250000, .g = 1.9f, .s0 = 150, .vmax = 3000, .brake = 35, .boost = 8, .hold = 60, \
	/* found with an aiming test on the left stick, preferred blind over mode 1 */ \
	.f = {18000, 30000, 79500, 300000, 500000, 700000}, \
	.v = {6.1f, 16.9f, 34.6f, 740, 1004, 3594}, \
	/* from a recorded session on the left stick: 12 of 12 taps and 4 of 4 presses \
	 * found, none while steering, nudging or typing */ \
	.tap = 1, .ztap = 80, .tdur = 110, .slew = 80000, .fon = 40000, .zhold = 100, .xt = 0.3f, \
	.hms = 40, .zrel = 50, .rms = 60, .hgain = 0.35f, .kms = 100, .kwait = 40, \
	.az = 20000, .azt = 3000, \
}

static struct params P = DEFAULTS;

static const struct { const char *name; float *v; } names[] = {
	{"mode", &P.mode}, {"lin", &P.lin}, {"fc", &P.fc}, {"beta", &P.beta},
	{"don", &P.don}, {"doff", &P.doff}, {"k", &P.k}, {"g", &P.g}, {"s0", &P.s0},
	{"vmax", &P.vmax}, {"brake", &P.brake}, {"boost", &P.boost}, {"hold", &P.hold},
	{"f0", &P.f[0]}, {"f1", &P.f[1]}, {"f2", &P.f[2]}, {"f3", &P.f[3]}, {"f4", &P.f[4]}, {"f5", &P.f[5]},
	{"v0", &P.v[0]}, {"v1", &P.v[1]}, {"v2", &P.v[2]}, {"v3", &P.v[3]}, {"v4", &P.v[4]}, {"v5", &P.v[5]},
	{"tap", &P.tap}, {"ztap", &P.ztap}, {"tdur", &P.tdur}, {"slew", &P.slew}, {"fon", &P.fon},
	{"zhold", &P.zhold}, {"xt", &P.xt}, {"hms", &P.hms}, {"zrel", &P.zrel}, {"rms", &P.rms},
	{"hgain", &P.hgain}, {"kms", &P.kms}, {"kwait", &P.kwait}, {"az", &P.az}, {"azt", &P.azt},
};

struct telemetry { uint32_t ms; int32_t x, y; int16_t dx, dy; int32_t z; uint8_t flags; };

/*
 * Values set with the tuning tool are kept in flash, per half: no two sticks
 * are the same. A firmware without the tool's serial link still loads them.
 */
#define STORE_VER 1
#define STORE_KEY "atlas_tp/p"
struct stored { uint32_t ver; float v[ARRAY_SIZE(names)]; };
static bool stored_used;

static bool value_ok(int i, float val)
{
	/* no value may reach a division as zero */
	return isfinite(val) && val >= 0 &&
	       !((names[i].v == &P.k || names[i].v == &P.lin) && val < 1);
}

#if IS_ENABLED(CONFIG_SETTINGS)
static int stored_set(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg)
{
	static struct stored st;

	if (strcmp(name, "p") || len != sizeof(st) ||
	    read_cb(cb_arg, &st, sizeof(st)) != sizeof(st) || st.ver != STORE_VER) {
		return 0; /* from another version: keep the defaults */
	}
	for (int i = 0; i < ARRAY_SIZE(names); i++) {
		if (value_ok(i, st.v[i])) {
			*names[i].v = st.v[i];
		}
	}
	stored_used = true;
	return 0;
}
SETTINGS_STATIC_HANDLER_DEFINE(atlas_tp, "atlas_tp", NULL, stored_set, NULL, NULL);
#endif

static const struct device *const source = DEVICE_DT_GET(DT_INST_PHANDLE(0, source));
static const struct device *self;

static struct {
	int n;
	int64_t sum[2];
	float zero[2];
	int32_t raw[2];
	float f[2];     /* smoothed force: x, y */
	float dm;       /* smoothed change of |f|, counts/s */
	float acc[2];
	float dir[2];   /* last direction of movement */
	bool moving;
	uint32_t t_us, stop_ms;
} S;

#ifdef CONFIG_ATLAS_TP_CURVE_LAB
K_MSGQ_DEFINE(tele_q, sizeof(struct telemetry), 32, 4);
static atomic_t log_on;
#endif

#if DT_INST_NODE_HAS_PROP(0, io_channels)
/*
 * Downward pressure. The stick is fed with a constant current, so pressing on
 * it changes the voltage across it. AIN2 sits at half of that voltage; here it
 * is read against ground with the internal 2.048 V reference (against
 * REFP0/REFN0 it would cancel out). Raw counts, 2^23 = full scale.
 *
 * Tap:   the sideways force jumps within one sample, with a pressure peak in
 *        that sample or the two before (a quick start of steering has the jump
 *        but not the pressure), and is gone again within tdur. The pointer
 *        is held still from the jump itself, so a tap does not move it.
 * Press: pressure, less a share of the sideways force (pushing sideways also
 *        raises it), stays above zhold. Button down until the stick is let go.
 *        The harder the press, the slower the pointer.
 * Keys:  for a moment after a key press the stick is ignored.
 */
#define HAS_Z 1
#define UV (2.048e6f / 8388608.0f)

#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/keymap.h>

static const struct adc_dt_spec zch = ADC_DT_SPEC_INST_GET(0);
static volatile uint32_t key_ms, key_prev_ms;
static volatile bool key_seen;

static struct {
	int ncal;
	int64_t sum;
	int32_t raw;
	float base, noise, prev_f, prev_z, prev_z2;
	bool ev, ev_typing, pend, pend_tap, down, btn, p_on, r_on, rel_on;
	uint32_t ev_t0, ev_last, pend_due, p_since, r_since, rel_since, down_ms, idle_since, click_up;
	float ev_peak;
} T = {.noise = 15};

/* Typing only: on the mouse and scroll layers the keys are mouse buttons. */
static int key_listener(const zmk_event_t *eh)
{
	const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);

	bool typing_layer = true;

#if !IS_ENABLED(CONFIG_ZMK_SPLIT) || IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
	typing_layer = zmk_keymap_highest_layer_active() < 5;
#endif
	if (ev && ev->state && typing_layer) {
		key_prev_ms = key_ms;
		key_ms = k_uptime_get_32();
		key_seen = true;
	}
	return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(tp_curve_keys, key_listener);
ZMK_SUBSCRIPTION(tp_curve_keys, zmk_position_state_changed);

static int32_t read_z(void)
{
	int32_t buf = 0;
	struct adc_sequence seq = {.buffer = &buf, .buffer_size = sizeof(buf)};

	if (adc_channel_setup_dt(&zch) < 0) {
		return 0;
	}
	adc_sequence_init_dt(&zch, &seq);
	if (adc_read(zch.dev, &seq) < 0) {
		return 0;
	}
	return buf;
}

static void button(bool on)
{
	if (T.btn != on) {
		T.btn = on;
		input_report_key(self, INPUT_BTN_0, on, true, K_NO_WAIT);
	}
}

/* true: no pointer movement for this sample. gain: pointer speed factor. */
static bool z_step(float x, float y, uint32_t ms, float *gain)
{
	int32_t raw = T.raw;

	*gain = 1;
	if (T.ncal < CAL) {
		T.sum += raw;
		if (++T.ncal == CAL) {
			T.base = (float)(T.sum / CAL);
		}
		return false;
	}

	float z = (raw - T.base) * UV, F = hypotf(x, y);
	float zt = fmaxf(P.ztap, 5 * T.noise), zc = z - P.xt * F * 0.001f;
	float dF = F - T.prev_f, pz = fmaxf(T.prev_z, T.prev_z2);
	/* in a run of keys ignore the stick longer than after a single one */
	float guard = P.kms * (key_ms - key_prev_ms < 700 ? 1.5f : 0.6f);
	bool typing = key_seen && ms - key_ms < (uint32_t)guard;
	bool mute = typing;

	T.prev_f = F;
	T.prev_z2 = T.prev_z;
	T.prev_z = z;

	if (T.click_up && ms >= T.click_up) {
		T.click_up = 0;
		if (!T.down) {
			button(false);
		}
	}
	if (T.pend && typing) {
		T.pend = false; /* it was a key press that shook the stick */
	}
	if (T.pend && ms >= T.pend_due) {
		T.pend = false;
		if (T.pend_tap && !T.down) {
			button(true);
			T.click_up = ms + 30;
		}
	}

	if (!T.ev && !T.down && F < P.fon && z < zt) {
		T.noise += (fabsf(z) - T.noise) * 0.01f; /* the tap threshold rises with the noise */
		if (fabsf(z) < 60 && F < P.fon / 2) {
			T.base += (raw - T.base) * 0.002f; /* slow drift */
		}
	}

	if (!T.ev && !T.down && dF > P.slew && fmaxf(z, pz) >= zt) {
		T.ev = true;
		T.ev_typing = typing;
		T.ev_t0 = T.ev_last = ms;
		T.ev_peak = fmaxf(z, pz);
	}
	if (T.ev) {
		bool active = F > P.fon || z > zt;

		T.ev_peak = fmaxf(T.ev_peak, z);
		if (active) {
			T.ev_last = ms;
		}
		if (!active && ms - T.ev_last >= 25) {
			T.ev = false;
			if (!T.ev_typing && !typing) {
				T.pend = true;
				T.pend_tap = T.ev_peak >= zt && T.ev_last - T.ev_t0 + 10 <= (uint32_t)P.tdur;
				T.pend_due = ms + (uint32_t)P.kwait;
			}
		} else if (ms - T.ev_t0 > (uint32_t)P.tdur) {
			T.ev = false; /* too long for a tap: carry on */
		}
		return true;
	}

	if (!T.down) {
		if (zc > P.zhold) {
			if (!T.p_on) {
				T.p_on = true;
				T.p_since = ms;
			}
			if (ms - T.p_since >= (uint32_t)P.hms && !typing) {
				T.down = true;
				T.rel_on = false;
				T.down_ms = T.idle_since = ms;
				button(true);
			}
		} else {
			T.p_on = false;
		}
		/* hold still while the press builds up, so it lands where it was aimed */
		if (zc > 0.7f * P.zhold) {
			if (!T.r_on) {
				T.r_on = true;
				T.r_since = ms;
			}
			if (ms - T.r_since < 100) {
				mute = true;
			}
		} else {
			T.r_on = false;
		}
	} else {
		bool rest = F < P.fon;

		if (!rest) {
			T.idle_since = ms;
		}
		if (zc < P.zrel && rest) {
			if (!T.rel_on) {
				T.rel_on = true;
				T.rel_since = ms;
			}
		} else {
			T.rel_on = false;
		}
		/* let go, or 10 s down without steering: then the zero has drifted */
		if ((T.rel_on && ms - T.rel_since >= (uint32_t)P.rms) || ms - T.idle_since > 10000) {
			if (!T.rel_on) {
				T.base = raw;
			}
			T.down = T.p_on = T.r_on = T.rel_on = false;
			button(false);
		}
	}

	float knee = fmaxf(P.zhold, 60.0f);

	if (zc > knee) {
		*gain = CLAMP(knee / zc, P.hgain, 1.0f);
	}
	return mute || T.pend;
}
#endif

static float lp(float fc, float dt)
{
	float w = 6.2832f * fc * dt;

	return w / (1.0f + w);
}

static float curve_speed(float m)
{
	float n = m / P.k;
	float p = powf(n, P.g);

	return P.s0 * n + P.vmax * p / (1.0f + p);
}

static float points_speed(float m)
{
	int i = 0;

	if (m >= P.f[5]) {
		return P.v[5];
	}
	if (m <= P.f[0]) {
		return P.v[0];
	}
	while (i < 4 && m > P.f[i + 1]) {
		i++;
	}

	float f0 = fmaxf(P.f[i], 1.0f), f1 = fmaxf(P.f[i + 1], f0 * 1.001f);
	float v0 = fmaxf(P.v[i], 0.1f), v1 = fmaxf(P.v[i + 1], 0.1f);
	float a = CLAMP(logf(m / f0) / logf(f1 / f0), 0.0f, 1.0f);

	return v0 * expf(a * logf(v1 / v0));
}

static void step(float x, float y, float dt, uint32_t ms, float v[2])
{
	v[0] = v[1] = 0;

	if (P.mode < 0.5f) {
		float in[2] = {x, y};

		for (int i = 0; i < 2; i++) {
			float a = fabsf(in[i]) - 20000.0f;

			v[i] = a > 0 ? copysignf(a / P.lin, in[i]) : 0;
		}
		S.moving = false;
		S.f[0] = x;
		S.f[1] = y;
		S.dm = 0;
		return;
	}

	float m0 = hypotf(S.f[0], S.f[1]);
	float ex = x - S.f[0], ey = y - S.f[1];
	/* a fast change opens the filter: no lag when it matters */
	float a = lp(P.fc + P.beta * hypotf(ex, ey) * 1e-6f / 0.02f, dt);

	S.f[0] += a * ex;
	S.f[1] += a * ey;

	float m = hypotf(S.f[0], S.f[1]);

	S.dm += lp(12.0f, dt) * ((m - m0) / dt - S.dm);

	if (S.moving ? m < P.doff : m < P.don) {
		if (S.moving) {
			S.moving = false;
			S.stop_ms = ms;
		}
		S.acc[0] = S.acc[1] = 0;
		return;
	}

	float ux = S.f[0] / m, uy = S.f[1] / m;

	if (!S.moving) {
		if (S.stop_ms && ms - S.stop_ms < (uint32_t)P.hold &&
		    ux * S.dir[0] + uy * S.dir[1] < 0) {
			return;
		}
		S.moving = true;
	}
	S.dir[0] = ux;
	S.dir[1] = uy;

	float ahead = m + S.dm * (S.dm < 0 ? P.brake : P.boost) * 0.001f;

	ahead = CLAMP(ahead, 0.0f, 2.0f * m);

	float s = 0;

	if (ahead > P.doff) {
		s = P.mode > 1.5f ? points_speed(ahead) : curve_speed(ahead - P.doff);
	}

	v[0] = s * ux;
	v[1] = s * uy;
}

/*
 * The zero is taken at boot, and a touch at that moment or a slow drift leaves
 * a rest force that makes the pointer creep. A hand never holds the stick this
 * still: when the force stays within az counts for azt ms, that is the new zero.
 */
static void auto_zero(uint32_t ms, bool busy)
{
	static struct {
		float mn[2], mx[2], sum[2];
		int n;
		uint32_t t0;
	} A;

	if (busy || P.az < 1 || hypotf(S.f[0], S.f[1]) > 80000.0f) {
		A.n = 0;
		return;
	}
	if (!A.n) {
		for (int i = 0; i < 2; i++) {
			A.mn[i] = A.mx[i] = S.f[i];
			A.sum[i] = 0;
		}
		A.t0 = ms;
	}
	for (int i = 0; i < 2; i++) {
		A.mn[i] = fminf(A.mn[i], S.f[i]);
		A.mx[i] = fmaxf(A.mx[i], S.f[i]);
		A.sum[i] += S.f[i];
	}
	A.n++;
	if (A.mx[0] - A.mn[0] > P.az || A.mx[1] - A.mn[1] > P.az) {
		A.n = 0;
		return;
	}
	if (ms - A.t0 >= (uint32_t)P.azt) {
		for (int i = 0; i < 2; i++) {
			float m = A.sum[i] / A.n;

			S.zero[1 - i] += m; /* f[0] is x = raw[1], f[1] is y = raw[0] */
			S.f[i] -= m;
		}
		A.n = 0;
	}
}

/* Called from the sampling thread for every axis, with that driver's lock held. */
static void raw_cb(const struct device *dev, int ch, int32_t raw)
{
	if (ch > 1) {
		return;
	}
	S.raw[ch] = raw;
	if (ch != 1) {
		return;
	}

	if (S.n < SKIP + CAL) {
		if (S.n++ >= SKIP) {
			S.sum[0] += S.raw[0];
			S.sum[1] += S.raw[1];
		}
		if (S.n == SKIP + CAL) {
			S.zero[0] = (float)(S.sum[0] / CAL);
			S.zero[1] = (float)(S.sum[1] / CAL);
			S.t_us = k_cyc_to_us_floor32(k_cycle_get_32());
		}
		return;
	}

	uint32_t us = k_cyc_to_us_floor32(k_cycle_get_32()), ms = k_uptime_get_32();
	static uint32_t last_ms;
	float dt = (ms - last_ms) > 1000 ? 0.008f : (us - S.t_us) * 1e-6f;
	float x = S.raw[1] - S.zero[1], y = S.raw[0] - S.zero[0], v[2];

	S.t_us = us;
	last_ms = ms;
	dt = CLAMP(dt, 0.001f, 0.05f);
	step(x, y, dt, ms, v);

	bool busy = false;
	uint8_t flags = 0; /* 1 button, 2 held, 4 judging a tap, 8 pointer held still */
	ARG_UNUSED(flags);

#ifdef HAS_Z
	busy = T.down || T.ev;
#endif
	auto_zero(ms, busy);

#ifdef HAS_Z
	bool want_z = P.tap > 0.5f;

#ifdef CONFIG_ATLAS_TP_CURVE_LAB
	want_z = want_z || atomic_get(&log_on);
#endif
	if (want_z) {
		float gain;

		/* the axis driver sets its own channels up again before each read */
		T.raw = read_z();
		if (P.tap > 0.5f) {
			if (z_step(x, y, ms, &gain)) {
				flags |= 8;
				v[0] = v[1] = 0;
				S.acc[0] = S.acc[1] = 0;
			} else {
				v[0] *= gain;
				v[1] *= gain;
			}
			flags |= T.btn | T.down << 1 | (T.ev || T.pend) << 2;
		}
	}
#endif

	S.acc[0] += v[0] * dt;
	S.acc[1] += v[1] * dt;
	int dx = (int)S.acc[0], dy = (int)S.acc[1];

	S.acc[0] -= dx;
	S.acc[1] -= dy;
	if (dx || dy) {
		if (dx) {
			input_report_rel(self, INPUT_REL_X, dx, dy == 0, K_NO_WAIT);
		}
		if (dy) {
			input_report_rel(self, INPUT_REL_Y, dy, true, K_NO_WAIT);
		}
	}

#ifdef CONFIG_ATLAS_TP_CURVE_LAB
	if (atomic_get(&log_on)) {
		struct telemetry t = {ms, (int32_t)x, (int32_t)y, dx, dy, 0, flags};

#ifdef HAS_Z
		t.z = T.raw;
#endif

		k_msgq_put(&tele_q, &t, K_NO_WAIT);
	}
#endif
}

#ifdef CONFIG_ATLAS_TP_CURVE_LAB
static const struct device *const uart = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
K_MSGQ_DEFINE(rx_q, 1, 128, 1);

static void uart_cb(const struct device *dev, void *user)
{
	uint8_t c;

	while (uart_irq_update(dev) && uart_irq_rx_ready(dev)) {
		while (uart_fifo_read(dev, &c, 1) == 1) {
			k_msgq_put(&rx_q, &c, K_NO_WAIT);
		}
	}
}

static void put(const char *s, int len)
{
	uint32_t dtr = 0;

	uart_line_ctrl_get(uart, UART_LINE_CTRL_DTR, &dtr);
	for (int tries = 0; dtr && len > 0 && tries < 20; tries++) {
		int n = uart_fifo_fill(uart, (const uint8_t *)s, len);

		if (n > 0) {
			s += n;
			len -= n;
		} else {
			k_msleep(1);
		}
	}
}

static void command(char *line)
{
	char out[64];
	char *arg = strchr(line, ' ');
	float val = 0;

	if (arg) {
		*arg++ = 0;
		val = strtof(arg, NULL);
	}
	if (!strcmp(line, "log")) {
		atomic_set(&log_on, val > 0);
	} else if (!strcmp(line, "boot")) {
		/* Restart into the bootloader, so an update needs no reset button. */
		put(out, snprintf(out, sizeof(out), "OK,boot\n"));
		k_msleep(100);
#if IS_ENABLED(CONFIG_RETENTION_BOOT_MODE)
		bootmode_set(BOOT_MODE_TYPE_BOOTLOADER);
		sys_reboot(SYS_REBOOT_WARM);
#else
		sys_reboot(0x57); /* the bootloader's "stay in UF2 mode" mark */
#endif
	} else if (!strcmp(line, "save") || !strcmp(line, "reset")) {
		int err = -ENOTSUP;

#if IS_ENABLED(CONFIG_SETTINGS)
		if (line[0] == 's') {
			static struct stored st;

			st.ver = STORE_VER;
			for (int i = 0; i < ARRAY_SIZE(names); i++) {
				st.v[i] = *names[i].v;
			}
			err = settings_save_one(STORE_KEY, &st, sizeof(st));
		} else {
			static const struct params def = DEFAULTS;

			err = settings_delete(STORE_KEY);
			P = def;
		}
#endif
		stored_used = !err && line[0] == 's';
		put(out, snprintf(out, sizeof(out), "%s,%s\n", err ? "E" : "OK", line));
	} else if (!strcmp(line, "?")) {
		put(out, snprintf(out, sizeof(out), "H,%s,%s\n",
				  IS_ENABLED(CONFIG_SHIELD_ATLAS_RIGHT) ? "right" : "left",
				  stored_used ? "stored" : "defaults"));
		put(out, snprintf(out, sizeof(out), "Z,%d,%d,%d\n", S.n >= SKIP + CAL,
				  (int)S.zero[1], (int)S.zero[0]));
		for (int i = 0; i < ARRAY_SIZE(names); i++) {
			put(out, snprintf(out, sizeof(out), "P,%s,%d\n", names[i].name,
					  (int)lroundf(*names[i].v * 1000)));
		}
	} else {
		for (int i = 0; i < ARRAY_SIZE(names); i++) {
			if (arg && !strcmp(line, names[i].name) && value_ok(i, val)) {
				*names[i].v = val;
				put(out, snprintf(out, sizeof(out), "P,%s,%d\n", names[i].name,
						  (int)lroundf(val * 1000)));
			}
		}
	}
}

static void lab_thread(void *a, void *b, void *c)
{
	char line[40], out[96], ch;
	int n = 0;
	struct telemetry t;

	uart_irq_callback_user_data_set(uart, uart_cb, NULL);
	uart_irq_rx_enable(uart);
	while (true) {
		if (k_msgq_get(&tele_q, &t, K_MSEC(20)) == 0) {
			put(out, snprintf(out, sizeof(out), "S,%u,%d,%d,%d,%d,%d,%d\n", t.ms, (int)t.x,
					  (int)t.y, t.dx, t.dy, (int)t.z, t.flags));
		}
		while (k_msgq_get(&rx_q, &ch, K_NO_WAIT) == 0) {
			if (ch == '\n' || ch == '\r') {
				line[n] = 0;
				if (n) {
					command(line);
				}
				n = 0;
			} else if (n < sizeof(line) - 1) {
				line[n++] = ch;
			}
		}
	}
}
K_THREAD_DEFINE(tp_lab, 3072, lab_thread, NULL, NULL, NULL, 10, 0, 2000);
#endif

static int tp_curve_init(const struct device *dev)
{
	self = dev;
	if (!device_is_ready(source)) {
		return -ENODEV;
	}
	analog_axis_hires_set_raw_data_cb(source, raw_cb);
	return 0;
}

BUILD_ASSERT(CONFIG_INPUT_INIT_PRIORITY < 95);
DEVICE_DT_INST_DEFINE(0, tp_curve_init, NULL, NULL, NULL, POST_KERNEL, 95, NULL);
