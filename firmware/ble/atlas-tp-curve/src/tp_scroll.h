/* Wheel steps from both sticks. Keep the fastest sustained part of the last
 * swipe, including its direction. All times are unsigned uptime milliseconds. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define SWIPE_BIN_MS 8
#define SWIPE_BINS 6

struct tp_swipe {
	uint32_t start;
	int32_t step[SWIPE_BINS][2];
	unsigned int head;
};

static inline void swipe_reset(struct tp_swipe *s, uint32_t now)
{
	memset(s, 0, sizeof(*s));
	s->start = now;
}

static inline void swipe_add(struct tp_swipe *s, unsigned int axis, int32_t steps, uint32_t now)
{
	if (now - s->start >= SWIPE_BIN_MS * SWIPE_BINS) {
		swipe_reset(s, now);
	}
	while (now - s->start >= SWIPE_BIN_MS) {
		s->start += SWIPE_BIN_MS;
		s->head = (s->head + 1) % SWIPE_BINS;
		s->step[s->head][0] = s->step[s->head][1] = 0;
	}
	s->step[s->head][axis] += steps;
}

/* Only a sustained velocity arms the glide. The running envelope in
 * tp_mode keeps the peak while these bins empty on release. */
static inline void swipe_speed(const struct tp_swipe *s, float v[2])
{
	int32_t sum[2] = {0};
	int active = 0;
	for (int i = 0; i < SWIPE_BINS; i++) {
		const int32_t *p = s->step[i];
		active += p[0] || p[1];
		sum[0] += p[0];
		sum[1] += p[1];
	}
	for (int i = 0; i < 2; i++) {
		v[i] = active >= 2 ? sum[i] * (1000.0f / (SWIPE_BINS * SWIPE_BIN_MS)) : 0;
	}
}
