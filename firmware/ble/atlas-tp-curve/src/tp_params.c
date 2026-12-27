/*
 * The stick values: their names, the built-in ones, and keeping them in flash.
 * On a half they steer the curve (tp_curve.c). A dongle has no stick of its own:
 * it uses the two values for clicking (tp_mode.c) and remembers what it passed
 * on to the left half.
 */
#include <math.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>
#include "tp_params.h"

#define P atlas_tp_p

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
	.az = 20000, .azt = 3000, .direct = 0, .mlms = 1000, .inert = 350, \
	/* on a recorded session of both sticks: 18 of 22 taps clicked early, about 95 ms sooner, \
	 * and none of the movements that started with a jolt */ \
	.fast = 1, .fz = 1.25f, .fr = 0.45f, \
	/* was 5: in a session of 140 taps a quarter stayed under the threshold that gave, all light taps */ \
	.nz = 3, \
	.rew = 150, \
	.ct = 0, .cm = 1, .cv = 6.1f, .c1 = 12, .c2 = 15, .c3 = 0.5f, .c4 = 0, \
}

struct params atlas_tp_p = DEFAULTS;

static const struct { const char *name; float *v; } names[] = {
	{"mode", &P.mode}, {"lin", &P.lin}, {"fc", &P.fc}, {"beta", &P.beta},
	{"don", &P.don}, {"doff", &P.doff}, {"k", &P.k}, {"g", &P.g}, {"s0", &P.s0},
	{"vmax", &P.vmax}, {"brake", &P.brake}, {"boost", &P.boost}, {"hold", &P.hold},
	{"f0", &P.f[0]}, {"f1", &P.f[1]}, {"f2", &P.f[2]}, {"f3", &P.f[3]}, {"f4", &P.f[4]}, {"f5", &P.f[5]},
	{"v0", &P.v[0]}, {"v1", &P.v[1]}, {"v2", &P.v[2]}, {"v3", &P.v[3]}, {"v4", &P.v[4]}, {"v5", &P.v[5]},
	{"tap", &P.tap}, {"ztap", &P.ztap}, {"tdur", &P.tdur}, {"slew", &P.slew}, {"fon", &P.fon},
	{"zhold", &P.zhold}, {"xt", &P.xt}, {"hms", &P.hms}, {"zrel", &P.zrel}, {"rms", &P.rms},
	{"hgain", &P.hgain}, {"kms", &P.kms}, {"kwait", &P.kwait}, {"az", &P.az}, {"azt", &P.azt},
	{"direct", &P.direct}, {"mlms", &P.mlms}, {"inert", &P.inert},
	{"fast", &P.fast}, {"fz", &P.fz}, {"fr", &P.fr}, {"nz", &P.nz}, {"rew", &P.rew},
	{"ct", &P.ct}, {"cm", &P.cm}, {"cv", &P.cv}, {"c1", &P.c1}, {"c2", &P.c2}, {"c3", &P.c3}, {"c4", &P.c4},
};

bool atlas_tp_direct(void)
{
	return P.direct > 0.5f;
}

/* direct = 2: the same, with the buttons swapped (right stick = left button) */
bool atlas_tp_swap(void)
{
	return P.direct > 1.5f;
}

uint32_t atlas_tp_inertia_ms(void)
{
	return P.inert < 1.0f ? 0 : (uint32_t)CLAMP(P.inert, 50.0f, 2000.0f);
}

uint32_t atlas_tp_layer_ms(void)
{
	return (uint32_t)CLAMP(P.mlms, 100.0f, 10000.0f);
}

/*
 * Values set with the tuning tool are kept in flash, per half: no two sticks
 * are the same. A firmware without the tool's serial link still loads them.
 */
#define STORE_VER 1
#define STORE_KEY "atlas_tp/p"
struct stored { uint32_t ver; float v[ARRAY_SIZE(names)]; };
static bool stored_used;
static struct params kept = DEFAULTS;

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

	/* a firmware with fewer values stored a shorter list: take what is there */
	if (strcmp(name, "p") || len > sizeof(st) || len < sizeof(st.ver) + sizeof(float) ||
	    read_cb(cb_arg, &st, len) != len || st.ver != STORE_VER) {
		return 0; /* from another version: keep the defaults */
	}
	for (int i = 0; i < (len - sizeof(st.ver)) / sizeof(float); i++) {
		if (value_ok(i, st.v[i])) {
			*names[i].v = st.v[i];
		}
	}
	kept = P;
	stored_used = true;
	return 0;
}
SETTINGS_STATIC_HANDLER_DEFINE(atlas_tp, "atlas_tp", NULL, stored_set, NULL, NULL);
#endif

/* Keep the values across power cycles (save), or go back to the built-in ones. */
int atlas_tp_store(bool save)
{
	int err = -ENOTSUP;

#if IS_ENABLED(CONFIG_SETTINGS)
	if (save) {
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
	if (!err) {
		kept = P;
		stored_used = save;
	}
	return err;
}

/* The same values by number, for the wireless way in (tp_remote.c, tp_set.c). */
int atlas_tp_count(void)
{
	return ARRAY_SIZE(names);
}
const char *atlas_tp_name(int i)
{
	return i >= 0 && i < ARRAY_SIZE(names) ? names[i].name : NULL;
}
float atlas_tp_get(int i)
{
	return i >= 0 && i < ARRAY_SIZE(names) ? *names[i].v : 0;
}
bool atlas_tp_set(int i, float val)
{
	if (i < 0 || i >= ARRAY_SIZE(names) || !value_ok(i, val)) {
		return false;
	}
	*names[i].v = val;
	return true;
}
bool atlas_tp_stored(void)
{
	return stored_used;
}
bool atlas_tp_dirty(void)
{
	return memcmp(&kept, &P, sizeof(P)) != 0;
}
