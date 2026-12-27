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

#include "tp_params.h"
#define P atlas_tp_p

struct telemetry { uint32_t ms; int32_t x, y; int16_t dx, dy; int32_t z; uint8_t flags; uint16_t seq; uint32_t us; };

static const struct device *const source = DEVICE_DT_GET(DT_INST_PHANDLE(0, source));
static const struct device *self;

static struct {
	int n;
	int64_t sum[2];
	float zero[2];
	int32_t raw[2];
	float f[2];     /* smoothed force: x, y */
	float dm;       /* smoothed change of |f|, counts/s */
	float residual; /* previous raw magnitude minus filtered magnitude */
	float acc[2];
	float dir[2];   /* last direction of movement */
	bool moving;
	uint32_t t_us, stop_ms;
} S;

#ifdef CONFIG_ATLAS_TP_CURVE_LAB
K_MSGQ_DEFINE(tele_q, sizeof(struct telemetry), 64, 4);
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
	uint32_t anchor, onset, release;
	bool rising, falling;
	float pressure[5], forces[5];
	unsigned sample_i, count;
	float base, noise, prev_f, prev_z, prev_z2;
	bool ev_fired;
	uint8_t ev_n;
	float ev_fpk;
	bool ev, ev_typing, pend, pend_tap, down, btn, p_on, r_on, rel_on, rewind;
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
	float zt = fmaxf(P.ztap, P.nz * T.noise), zc = 0;
	float lateral = 0;
	for (unsigned i = 0; i < T.count; i++) lateral += T.forces[i];
	/* A tap starts with a jolt. Check steering before that edge. */
	bool quiet = lateral < 120000 * T.count;
	T.forces[T.sample_i] = F;
	T.pressure[T.sample_i] = z - P.xt * F * 0.001f;
	T.sample_i = (T.sample_i + 1) % 5;
	if (T.count < 5) T.count++;
	lateral = 0;
	for (unsigned i = 0; i < T.count; i++) {
		lateral += T.forces[i];
		zc += T.pressure[i];
	}
	zc /= T.count;
	bool can = lateral < 120000 * T.count && F < 120000;
	float raw_zc = z - P.xt * F * 0.001f;
	if (!T.down && !T.r_on) {
		if (!T.rising) T.onset = ms;
		T.rising = can && raw_zc > P.zhold * 0.35f;
	}
	if (T.down && !T.rel_on) {
		if (!T.falling) T.release = ms;
		T.falling = F < P.fon && raw_zc < P.zrel;
	}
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

	if (!T.ev && !T.down && quiet && dF > P.slew && fmaxf(z, pz) >= zt) {
		T.ev = true;
		T.ev_typing = typing;
		T.ev_t0 = T.ev_last = ms;
		T.ev_peak = fmaxf(z, pz);
		T.ev_n = 0;
		T.ev_fpk = F;
		T.ev_fired = false;
	}
	if (T.ev) {
		bool active = F > P.fon || z > zt;

		T.ev_peak = fmaxf(T.ev_peak, z);
		/*
		 * A tap is a jolt: the sideways force shoots up and is mostly gone two
		 * samples later, while a movement that starts with a jolt keeps its
		 * force. So a clear tap is clicked right there, not after it has ended.
		 * Not near a key press: a key shakes the stick the same way.
		 */
		if (T.ev_n < 3) {
			T.ev_n++;
			if (T.ev_n <= 2) {
				T.ev_fpk = fmaxf(T.ev_fpk, F);
			}
			if (P.fast > 0.5f && !T.ev_fired && T.ev_n >= 2 && !T.ev_typing && !typing &&
			    !(key_seen && ms - key_ms < 300) && T.ev_peak >= P.fz * zt &&
			    F < P.fr * T.ev_fpk) {
				T.ev_fired = true;
				button(true);
				T.click_up = ms + 30;
			}
		}
		if (active) {
			T.ev_last = ms;
		}
		if (!active && ms - T.ev_last >= 25) {
			T.ev = false;
			if (!T.ev_typing && !typing) {
				T.pend = !T.ev_fired;
				T.pend_tap = T.ev_peak >= zt && T.ev_last - T.ev_t0 + 10 <= (uint32_t)P.tdur;
				T.pend_due = ms + (uint32_t)P.kwait;
			}
		} else if (ms - T.ev_t0 > (uint32_t)P.tdur) {
			T.ev = false; /* too long for a tap: carry on */
		}
		return true;
	}

	if (!T.down) {
		if (zc > P.zhold && (can || T.p_on)) {
			if (!T.p_on) {
				T.p_on = true;
				T.p_since = ms;
			}
			if (ms - T.p_since >= (uint32_t)P.hms && !typing) {
				T.down = true;
				T.rel_on = false;
				T.down_ms = T.idle_since = ms;
				T.rewind = true; /* the button goes down after the pointer is put back */
			}
		} else {
			T.p_on = false;
		}
		/* hold still while the press builds up, so it lands where it was aimed */
		if (zc > 0.5f * P.zhold && (can || T.r_on)) {
			if (!T.r_on) {
				T.r_on = true;
				T.r_since = ms;
				T.anchor = T.rising ? T.onset : ms;
			}
			if (zc > P.zhold || ms - T.r_since < 400) {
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
			mute = true;
			if (!T.rel_on) {
				mute = true;
				T.anchor = T.falling ? T.release : ms;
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
				T.anchor = ms;
			}
			T.down = T.p_on = T.r_on = T.rel_on = false;
			T.rising = T.falling = false;
			T.rewind = mute = true;
		}
	}

	float knee = fmaxf(P.zhold, 60.0f);

	if (zc > knee && (can || T.down)) {
		*gain = CLAMP(knee / zc, P.hgain, 1.0f);
	}
	return mute || T.pend;
}
#endif

/*
 * One movement of the pointer. Over a radio every event is a packet of its
 * own, so there (CONFIG_ATLAS_TP_PACK) both axes travel as one event and the
 * receiving side takes them apart again (tp_unpack.c): half the packets, and
 * the two axes of one movement can no longer arrive apart or one without the
 * other.
 */
static void emit(int dx, int dy)
{
	if (IS_ENABLED(CONFIG_ATLAS_TP_PACK)) {
		input_report(self, INPUT_EV_REL, INPUT_REL_MISC,
			     (int32_t)(((uint32_t)(uint16_t)(int16_t)dy << 16) | (uint16_t)(int16_t)dx),
			     true, K_NO_WAIT);
		return;
	}
	if (dx) {
		input_report_rel(self, INPUT_REL_X, dx, dy == 0, K_NO_WAIT);
	}
	if (dy) {
		input_report_rel(self, INPUT_REL_Y, dy, true, K_NO_WAIT);
	}
}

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

/* The six points are joined by a smooth line that never overshoots them (a monotone cubic,
 * on logarithmic axes), so speed builds up without a kink at any point. */
/*
 * The speed for a push from a curve type and its settings: the formula itself,
 * so the line is exactly the type's own shape at every push.
 */
static float type_speed(float m)
{
	/* Rutledge & Selker, INTERACT '90, Fig. 1. Approximate knots in
	 * thousandths of force scale and cruise speed. Atlas keeps its
	 * calibrated dead band and bounds the off-graph part of the tail. */
	if ((int)(P.ct + 0.5f) == 9) {
		static const uint16_t knots[][2] = {
			{320, 125}, {550, 540}, {590, 650}, {620, 740}, {670, 875},
			{720, 975}, {760, 985}, {940, 1000}, {975, 1220}, {1040, 1600}
		};
		float x = m / fmaxf(P.c1, 1.0f);
		/* Separate fine control from the travel scale. */
		float low = CLAMP(P.c3, 2.0f, fmaxf(2.0f, P.c2 * 0.125f));
		if (x <= 320) {
			float rise = x <= 270 ? 0.38f * (x - 190) / 80 :
					     0.38f + 0.62f * (x - 270) / 50;
			float fine = x < 105 ? 0.95f * x / 105 :
					     0.95f + 0.05f * fminf(1.0f, (x - 105) / 85);
			return fmaxf(2.0f, low * fine +
				     fmaxf(0, rise) * (P.c2 * 0.125f - low));
		}
		/* Keep some control beyond the initial high-speed rise. */
		float gain = 1600 + 0.5f * (x - 1040);
		for (int i = 1; i < ARRAY_SIZE(knots); i++) {
			if (x <= knots[i][0]) {
				float t = (x - knots[i-1][0]) / (knots[i][0] - knots[i-1][0]);
				gain = knots[i-1][1] + t * (knots[i][1] - knots[i-1][1]);
				break;
			}
		}
		return CLAMP(P.c2 * gain * 0.001f, 2.0f, 12000.0f);
	}
	/* Type 7: c1/c2 in counts/s, c3 in thousands of ADC counts.
	 * A small positive slope preserves control beyond the transition. */
	if ((int)(P.ct + 0.5f) == 7) {
		float low = fmaxf(2, P.c1), high = fmaxf(low, P.c2);
		float u = m / (1000 * fmaxf(1, P.c3));
		float t = CLAMP((u - 0.55f) / 0.9f, 0.0f, 1.0f);
		return low * (0.65f + 0.35f * u) + (high - low) * t * t * (3 - 2 * t);
	}
	float x = fmaxf(m / 13186.0f, 1.0f), s = 1, a = P.c1, b = P.c2, c = P.c3, d = P.c4;

	switch ((int)(P.ct + 0.5f)) {
	case 8: { /* Progressive: offset quadratic with a smooth gain limit.
		   * Speed continues to rise at the high end. */
		float o = fmaxf(x - b, 0.0f);
		float extra = a * o * o / x;
		float u = extra / fmaxf(c - 1.0f, 0.01f);
		float u2 = u * u;
		s = 1.0f + extra / sqrtf(sqrtf(1.0f + u2 * u2));
		break;
	}
	case 1: { /* Synchronous: sync speed, motivity, gamma, smooth */
		float g = c * logf(x / fmaxf(a, 0.01f)), mot = fmaxf(b, 1.0f);

		if (d < 0.01f) {
			s = g > 0 ? mot : 1 / mot;
		} else {
			float k = 0.5f / d, e = powf(tanhf(powf(fabsf(g), k)), 1 / k);

			s = powf(mot, g < 0 ? -e : e);
		}
		break;
	}
	case 2: { /* Linear: acceleration, offset, cap */
		float o = fmaxf(x - b, 0);

		s = fminf(c, 1 + a * o * o / x);
		break;
	}
	case 3: { /* Classic: acceleration, exponent, offset, cap */
		float o = fmaxf(x - c, 0);

		s = fminf(d, 1 + powf(a * o, b - 1) * o / x);
		break;
	}
	case 4: /* Power: scale, exponent, output offset, cap */
		s = fminf(d, fmaxf(powf(a * x, b), c));
		break;
	case 5: /* Natural: decay rate, offset, limit */
		s = 1 + (c - 1) * (1 - expf(-a * fmaxf(x - b, 0)));
		break;
	default: /* Jump: input, output, smooth */
		s = 1 + (b - 1) / (1 + expf(-(x - a) / (0.05f + 2.5f * c)));
		break;
	}
	return CLAMP(P.cv * x * P.cm * s, 2.0f, 12000.0f);
}

static float points_speed(float m)
{
	float x[6], y[6], d[5], t[6];
	int i = 0;

	if (m >= P.f[5]) {
		/* past the last point the speed keeps growing with the push, along the
		 * last stretch of the line but no steeper than 1.5, up to three times */
		float rise = logf(fmaxf(P.v[5], 0.1f) / fmaxf(P.v[4], 0.1f)) /
			     fmaxf(logf(fmaxf(P.f[5], 2.0f) / fmaxf(P.f[4], 1.0f)), 0.01f);

		return P.v[5] * fminf(powf(m / fmaxf(P.f[5], 1.0f), CLAMP(rise, 0.0f, 1.5f)), 3.0f);
	}
	if (m <= P.f[0]) {
		return P.v[0];
	}
	for (int k = 0; k < 6; k++) {
		float f = fmaxf(P.f[k], 1.0f);

		x[k] = logf(k ? fmaxf(f, expf(x[k - 1]) * 1.001f) : f);
		y[k] = logf(fmaxf(P.v[k], 0.1f));
	}
	for (int k = 0; k < 5; k++) {
		d[k] = (y[k + 1] - y[k]) / (x[k + 1] - x[k]);
	}
	t[0] = d[0];
	t[5] = d[4];
	for (int k = 1; k < 5; k++) {
		if (d[k - 1] * d[k] <= 0) {
			t[k] = 0;
		} else {
			float a = x[k] - x[k - 1], b = x[k + 1] - x[k];

			t[k] = 3 * (a + b) / ((a + 2 * b) / d[k - 1] + (2 * a + b) / d[k]);
		}
	}
	for (int k = 0; k < 6; k += 5) { /* the two ends: no steeper than three times their piece */
		float dk = d[k ? 4 : 0];

		if (fabsf(t[k]) > 3 * fabsf(dk)) {
			t[k] = 3 * dk;
		}
	}

	float lm = logf(m);

	while (i < 4 && lm > x[i + 1]) {
		i++;
	}

	float h = x[i + 1] - x[i], u = CLAMP((lm - x[i]) / h, 0.0f, 1.0f), u2 = u * u, u3 = u2 * u;

	return expf((2 * u3 - 3 * u2 + 1) * y[i] + (u3 - 2 * u2 + u) * h * t[i] +
		    (-2 * u3 + 3 * u2) * y[i + 1] + (u3 - u2) * h * t[i + 1]);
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
		S.residual = 0;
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
	float residual = hypotf(x, y) - m;
	float recent = 0.5f * (residual + S.residual);
	S.residual = residual;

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

	float horizon = S.dm < 0 ? P.brake : P.boost;
	float ahead = m + S.dm * horizon * 0.001f;
	if (P.mode > 2.5f) {
		/* Two independent cues: short trend and filter lag. Use less
		 * prediction for micro-movements. Never extrapolate direction. */
		float gain = horizon / (S.dm < 0 ? 21.0f : 18.0f);
		float lead = gain * (0.006f * S.dm + 1.5f * recent);
		ahead = m + CLAMP(lead, -m, 0.40f * m) * fminf(m / 70000.0f, 1.0f);
	}

	ahead = CLAMP(ahead, 0.0f, 2.0f * m);

	float s = 0;

	if (ahead > P.doff) {
		s = P.mode > 1.5f ? (P.ct > 0.5f ? type_speed(ahead) : points_speed(ahead)) : curve_speed(ahead - P.doff);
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

#ifdef HAS_Z
	/*
	 * Pressing down shoves the stick sideways before the press is known for
	 * what it is. When it takes hold, the pointer is first put back where it
	 * stood a moment before, and only then does the button go down: a small
	 * thing that was aimed at is still under the pointer.
	 */
	static struct { uint32_t ms; int16_t dx, dy; } trail[32];
	static uint8_t trail_i;

	if (T.rewind) {
		int bx = 0, by = 0;

		for (int i = 0; i < ARRAY_SIZE(trail); i++) {
			if (trail[i].ms && P.rew > 0 && ms - trail[i].ms <= ms - T.anchor) {
				bx += trail[i].dx;
				by += trail[i].dy;
			}
			trail[i].ms = 0;
		}
		if (bx || by) {
			emit(-bx, -by);
		}
		button(T.down);
		T.rewind = false;
	}
#endif

	S.acc[0] += v[0] * dt;
	S.acc[1] += v[1] * dt;
	int dx = (int)S.acc[0], dy = (int)S.acc[1];

	S.acc[0] -= dx;
	S.acc[1] -= dy;
#ifdef HAS_Z
	if (!T.rewind && (dx || dy)) {
		trail[trail_i].ms = ms ? ms : 1;
		trail[trail_i].dx = dx;
		trail[trail_i].dy = dy;
		trail_i = (trail_i + 1) % ARRAY_SIZE(trail);
	}
#endif
	if (dx || dy) {
		emit(dx, dy);
	}

#ifdef CONFIG_ATLAS_TP_CURVE_LAB
	if (atomic_get(&log_on)) {
		static uint16_t seq;
		/* seq counts every round, so the reader sees a dropped line; us is the round's own time */
		struct telemetry t = {ms, (int32_t)x, (int32_t)y, dx, dy, 0, flags, seq++, us};

#ifdef HAS_Z
		t.z = T.raw;
		if (key_seen && ms - key_ms < 100) {
			t.flags |= 16; /* a key went down on this half just now: when, never which */
		}
#endif

		k_msgq_put(&tele_q, &t, K_NO_WAIT);
	}
#endif
}

/*
 * Link test: for a number of seconds, send what a moving stick sends (both
 * axes, 125 times a second), one count up and one count down in turn so the
 * pointer stays where it is. The receiving side counts what arrives.
 */
static atomic_t burst_left;
static bool burst_up;

static void burst_work_fn(struct k_work *work)
{
	int v = (burst_up = !burst_up) ? 1 : -1;

	emit(v, v);
}
static K_WORK_DEFINE(burst_work, burst_work_fn);

static void burst_tick(struct k_timer *timer)
{
	if (atomic_dec(&burst_left) <= 0) {
		k_timer_stop(timer);
		return;
	}
	k_work_submit(&burst_work);
}
static K_TIMER_DEFINE(burst_timer, burst_tick, NULL);

void atlas_tp_burst(int seconds)
{
	atomic_set(&burst_left, CLAMP(seconds, 0, 120) * 125);
	k_timer_start(&burst_timer, K_MSEC(8), K_MSEC(8));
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
	} else if (!strcmp(line, "burst")) {
		atlas_tp_burst((int)val);
		put(out, snprintf(out, sizeof(out), "OK,burst\n"));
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
		int err = atlas_tp_store(line[0] == 's');

		put(out, snprintf(out, sizeof(out), "%s,%s\n", err ? "E" : "OK", line));
	} else if (!strcmp(line, "?")) {
		put(out, snprintf(out, sizeof(out), "H,%s,%s%s\n",
				  IS_ENABLED(CONFIG_SHIELD_ATLAS_RIGHT) ? "right" : "left",
				  atlas_tp_stored() ? "stored" : "defaults",
				  atlas_tp_dirty() ? ",live" : ""));
		put(out, snprintf(out, sizeof(out), "P,plateau,1000\n"));
		put(out, snprintf(out, sizeof(out), "P,progressive,1000\n"));
		put(out, snprintf(out, sizeof(out), "P,ibm90,2000\n"));
		put(out, snprintf(out, sizeof(out), "Z,%d,%d,%d\n", S.n >= SKIP + CAL,
				  (int)S.zero[1], (int)S.zero[0]));
		for (int i = 0; i < atlas_tp_count(); i++) {
			put(out, snprintf(out, sizeof(out), "P,%s,%d\n", atlas_tp_name(i),
					  (int)lroundf(atlas_tp_get(i) * 1000)));
		}
	} else {
		for (int i = 0; i < atlas_tp_count(); i++) {
			if (arg && !strcmp(line, atlas_tp_name(i)) && atlas_tp_set(i, val)) {
				put(out, snprintf(out, sizeof(out), "P,%s,%d\n", atlas_tp_name(i),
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
			put(out, snprintf(out, sizeof(out), "S,%u,%d,%d,%d,%d,%d,%d,%u,%u\n", t.ms, (int)t.x,
					  (int)t.y, t.dx, t.dy, (int)t.z, t.flags, t.seq, (unsigned int)t.us));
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
