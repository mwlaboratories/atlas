/*
 * Trackpoint force -> pointer motion.
 *
 * zero (once, at boot) -> smoothing -> round deadzone -> speed curve
 * -> brake on release -> whole pixels, remainder carried.
 */
#define DT_DRV_COMPAT atlas_tp_curve

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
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
} P = {
	/* tuned on the left half with the 3D-printed extender; after a hard push up
	 * to ~16000 counts stay behind, so doff sits just above that */
	.mode = 2, .lin = 200, .fc = 6, .beta = 10, .don = 26000, .doff = 18000,
	.k = 250000, .g = 1.9f, .s0 = 150, .vmax = 3000, .brake = 35, .boost = 8, .hold = 60,
	/* found with an aiming test on the left stick, preferred blind over mode 1 */
	.f = {18000, 30000, 79500, 300000, 500000, 700000},
	.v = {6.1f, 16.9f, 34.6f, 740, 1004, 3594},
};

static const struct { const char *name; float *v; } names[] = {
	{"mode", &P.mode}, {"lin", &P.lin}, {"fc", &P.fc}, {"beta", &P.beta},
	{"don", &P.don}, {"doff", &P.doff}, {"k", &P.k}, {"g", &P.g}, {"s0", &P.s0},
	{"vmax", &P.vmax}, {"brake", &P.brake}, {"boost", &P.boost}, {"hold", &P.hold},
	{"f0", &P.f[0]}, {"f1", &P.f[1]}, {"f2", &P.f[2]}, {"f3", &P.f[3]}, {"f4", &P.f[4]}, {"f5", &P.f[5]},
	{"v0", &P.v[0]}, {"v1", &P.v[1]}, {"v2", &P.v[2]}, {"v3", &P.v[3]}, {"v4", &P.v[4]}, {"v5", &P.v[5]},
};

struct telemetry { uint32_t ms; int32_t x, y; int16_t dx, dy; };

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
		struct telemetry t = {ms, (int32_t)x, (int32_t)y, dx, dy};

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
	} else if (!strcmp(line, "?")) {
		put(out, snprintf(out, sizeof(out), "Z,%d,%d,%d\n", S.n >= SKIP + CAL,
				  (int)S.zero[1], (int)S.zero[0]));
		for (int i = 0; i < ARRAY_SIZE(names); i++) {
			put(out, snprintf(out, sizeof(out), "P,%s,%d\n", names[i].name,
					  (int)lroundf(*names[i].v * 1000)));
		}
	} else {
		for (int i = 0; i < ARRAY_SIZE(names); i++) {
			/* no value may reach a division as zero */
			if (arg && !strcmp(line, names[i].name) && isfinite(val) && val >= 0 &&
			    !((names[i].v == &P.k || names[i].v == &P.lin) && val < 1)) {
				*names[i].v = val;
				put(out, snprintf(out, sizeof(out), "P,%s,%d\n", names[i].name,
						  (int)lroundf(val * 1000)));
			}
		}
	}
}

static void lab_thread(void *a, void *b, void *c)
{
	char line[40], out[64], ch;
	int n = 0;
	struct telemetry t;

	uart_irq_callback_user_data_set(uart, uart_cb, NULL);
	uart_irq_rx_enable(uart);
	while (true) {
		if (k_msgq_get(&tele_q, &t, K_MSEC(20)) == 0) {
			put(out, snprintf(out, sizeof(out), "S,%u,%d,%d,%d,%d\n", t.ms, (int)t.x,
					  (int)t.y, t.dx, t.dy));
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
K_THREAD_DEFINE(tp_lab, 2048, lab_thread, NULL, NULL, NULL, 10, 0, 2000);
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
