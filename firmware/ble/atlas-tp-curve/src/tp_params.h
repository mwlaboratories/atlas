/* The stick values, shared by the curve (tp_curve.c) and the code that sets them. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Forces in ADC counts, speeds in pointer counts per second, times in ms. */
struct params {
	float mode;  /* 0 plain linear, 1 curve, 2 points/type, 3 points/type with bounded prediction */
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
	/* early tap: 1 = click as soon as the push of a tap falls away again, instead of after it has ended.
	 * fz: the pressure has to reach this many times the tap threshold; fr: the sideways force has to
	 * drop below this share of its peak within three samples */
	float fast, fz, fr;
	float nz;    /* the tap threshold is at least this many times the pressure noise at rest */
	float rew;   /* positive enables return to the press or release onset */
	/* The speed curve as a type with its own settings, worked out here from the formula, no points.
	 * ct: 0 = the six points above, 1 Synchronous, 2 Linear, 3 Classic, 4 Power, 5 Natural, 6 Jump.
	 * 7 Two Plateau (absolute speed), 8 Progressive, 9 IBM 1990 approximation
	 * (c1 force scale in thousands, c2 cruise and c3 fine counts/s). Types 1-6 and 8 use x = force / 13186.
	 * Except for type 7, speed = cv * x * cm * sensitivity(x). c1..c4 are the type's
	 * settings in its own order (Jump: input, output, smooth). */
	float ct, cm, cv, c1, c2, c3, c4;
	float az, azt; /* re-zero when the force stays within az counts for azt ms; az 0 = off */
	/* central only: 0 = moving a stick switches on the mouse layer, 1 = the sticks click
	 * themselves (tp_mode.c). New values go at the end: stored settings are read by position. */
	float direct;
	float mlms; /* central only: ms the mouse layer stays on after the last movement */
	float inert; /* central only: two-stick scrolling runs on after letting go, fading in about this many ms; 0 = off */
};

extern struct params atlas_tp_p;

bool atlas_tp_direct(void);
bool atlas_tp_swap(void);
uint32_t atlas_tp_layer_ms(void);
uint32_t atlas_tp_inertia_ms(void);
int atlas_tp_store(bool save);
int atlas_tp_count(void);
const char *atlas_tp_name(int i);
float atlas_tp_get(int i);
bool atlas_tp_set(int i, float val);
bool atlas_tp_stored(void);
bool atlas_tp_dirty(void);

/* link test (tp_curve.c sends, tp_mode.c counts) */
void atlas_tp_burst(int seconds);
void atlas_tp_stat_reset(void);
void atlas_tp_stat_add(int side);
void atlas_tp_stat(int side, uint32_t out[5]);
