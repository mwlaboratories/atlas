/* The stick values, shared by the curve (tp_curve.c) and the code that sets them. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Forces in ADC counts, speeds in pointer counts per second, times in ms. */
struct params {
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

/* link test (tp_curve.c sends, tp_mode.c counts) */
void atlas_tp_burst(int seconds);
void atlas_tp_stat_reset(void);
void atlas_tp_stat_add(int side);
void atlas_tp_stat(int side, uint32_t out[5]);
