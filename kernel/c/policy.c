// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Pure thermal policy and protocol input parsers.
 */
#include "predator.h"

const struct curve_point predator_default_points[MAX_POINTS] = {
	{ 55, 0, 0 },
	{ 65, 35, 35 },
	{ 75, 55, 60 },
	{ 85, 80, 85 },
	{ 90, 100, 100 },
	{ 0, 0, 0 },
	{ 0, 0, 0 },
	{ 0, 0, 0 },
};

void predator_reset_hysteresis(struct predator_state *s)
{
	s->cpu_hyst.last_temperature = INT_MIN;
	s->cpu_hyst.last_speed = -1;
	s->gpu_hyst.last_temperature = INT_MIN;
	s->gpu_hyst.last_speed = -1;
}

void predator_thermal_state_init(struct thermal_state *ts, bool on_ac)
{
	ts->cpu_fan_speed = 0;
	ts->gpu_fan_speed = 0;
	ts->thermal_profile = on_ac ? 1 : 6;
	ts->backlight_timeout = 1;
	ts->fan_mode = 0;
	ts->fan_curve_profile = 0;
	ts->custom_fan_curve_points = 5;
	memcpy(ts->custom_fan_curve, predator_default_points, sizeof(predator_default_points));
}

bool predator_valid_points(const struct curve_point *pts, size_t n)
{
	size_t i;

	if (n < 2 || n > MAX_POINTS)
		return false;
	for (i = 0; i < n; i++) {
		if (pts[i].temperature < 30 || pts[i].temperature > 100 ||
		    pts[i].cpu < 0 || pts[i].cpu > 100 ||
		    pts[i].gpu < 0 || pts[i].gpu > 100)
			return false;
		if (i > 0 && pts[i - 1].temperature >= pts[i].temperature)
			return false;
	}
	return true;
}

int predator_custom_speed(int temp, bool cpu, const struct curve_point *pts, size_t n)
{
	size_t i;

	if (n == 0)
		return 0;
	if (temp <= pts[0].temperature)
		return cpu ? pts[0].cpu : pts[0].gpu;
	for (i = 0; i + 1 < n; i++) {
		if (temp <= pts[i + 1].temperature) {
			int before = cpu ? pts[i].cpu : pts[i].gpu;
			int after = cpu ? pts[i + 1].cpu : pts[i + 1].gpu;
			int span = pts[i + 1].temperature - pts[i].temperature;

			if (span <= 0)
				return after;
			return before + (after - before) * (temp - pts[i].temperature) / span;
		}
	}
	return cpu ? pts[n - 1].cpu : pts[n - 1].gpu;
}

int predator_policy_fan_speed(int temp, bool cpu, enum curve_profile prof,
			      const struct curve_point *pts, size_t n)
{
	if (prof == CURVE_CUSTOM)
		return predator_custom_speed(temp, cpu, pts, n);
	if (prof == CURVE_AGGRESSIVE) {
		if (temp < 55)
			return 0;
		if (temp < 65)
			return 40;
		if (temp < 75)
			return 60;
		if (temp < 85)
			return 80;
		return 100;
	}
	if (temp < 60)
		return 0;
	if (temp < 65)
		return 35;
	if (temp < 75)
		return 50;
	if (temp < 80)
		return 65;
	if (temp < 90)
		return 80;
	return 100;
}

int predator_hyst_apply(struct hysteresis *h, int temp, int target)
{
	int speed;

	if (h->last_speed < 0 || temp >= 90 || target >= h->last_speed) {
		speed = target;
	} else if (h->last_temperature != INT_MIN && temp > h->last_temperature - 3) {
		speed = h->last_speed;
	} else {
		int stepped = h->last_speed - 15;

		speed = target > stepped ? target : stepped;
	}
	h->last_temperature = temp;
	h->last_speed = speed;
	return speed;
}

int predator_next_profile(u8 cur, bool on_ac, bool cycle, u8 maximum, u8 previous, u8 *out)
{
	if (!on_ac) {
		*out = (cur == 6) ? 1 : 6;
		return 0;
	}
	switch (cur) {
	case 5:
		*out = cycle ? 0 : previous;
		return 0;
	case 4:
		*out = (maximum == cur) ? previous : maximum;
		return 0;
	case 1:
		*out = cycle ? 4 : maximum;
		return 0;
	case 0:
		*out = cycle ? 1 : maximum;
		return 0;
	case 6:
		*out = cycle ? 0 : maximum;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

void predator_profile_choices_compute(u8 raw, unsigned long *choices, u8 *maximum, u8 *previous)
{
	static const u8 fw_ids[5] = { 6, 0, 1, 4, 5 };
	static const u8 plat_ids[5] = { 0, 2, 3, 4, 5 };
	bool has_prev = false;
	int i;

	*choices = 0;
	*maximum = 6;
	*previous = 6;
	for (i = 0; i < 5; i++) {
		u8 fw = fw_ids[i];
		u8 plat = plat_ids[i];

		if (raw & BIT(fw)) {
			*choices |= BIT(plat);
			*maximum = fw;
			if ((fw != 4 && fw != 5) || !has_prev) {
				*previous = fw;
				has_prev = true;
			}
		}
	}
}

int predator_parse_u32(const char *s, size_t len, u32 *out)
{
	u64 v = 0;
	size_t i;

	if (!s || len == 0)
		return -EINVAL;
	for (i = 0; i < len; i++) {
		if (!isdigit((unsigned char)s[i]))
			return -EINVAL;
		v = v * 10 + (u64)(s[i] - '0');
		if (v > U32_MAX)
			return -EINVAL;
	}
	*out = (u32)v;
	return 0;
}

int predator_parse_bool(const char *s, size_t len, bool *out)
{
	if (!s || len != 1)
		return -EINVAL;
	if (s[0] == '0') {
		*out = false;
		return 0;
	}
	if (s[0] == '1') {
		*out = true;
		return 0;
	}
	return -EINVAL;
}

int predator_parse_csv_u32(const char *s, size_t len, u32 *out, size_t count)
{
	size_t idx = 0, start = 0, i;

	if (!s)
		return -EINVAL;
	for (i = 0; i <= len; i++) {
		if (i == len || s[i] == ',') {
			if (idx >= count)
				return -EINVAL;
			if (predator_parse_u32(s + start, i - start, &out[idx]) < 0)
				return -EINVAL;
			idx++;
			start = i + 1;
		}
	}
	return idx == count ? 0 : -EINVAL;
}

int predator_parse_effect(const char *s, size_t len, u8 out[16])
{
	u32 n[7];

	if (predator_parse_csv_u32(s, len, n, 7) < 0)
		return -EINVAL;
	if (n[0] > 7 || n[1] > 9 || n[2] > 100 || n[3] > 2 ||
	    n[4] > 255 || n[5] > 255 || n[6] > 255 ||
	    ((n[0] == 3 || n[0] == 4) && n[3] == 0))
		return -EINVAL;

	out[0] = (u8)n[0];
	out[1] = (u8)n[1];
	out[2] = (u8)n[2];
	out[3] = 0;
	out[4] = (u8)n[3];
	out[5] = (u8)n[4];
	out[6] = (u8)n[5];
	out[7] = (u8)n[6];
	out[8] = 3;
	out[9] = 1;
	memset(out + 10, 0, 6);
	return 0;
}

static int hex_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

int predator_parse_zones(const char *s, size_t len, u64 colors[4], u8 *brightness)
{
	const char *tok = s;
	size_t rem = len;
	u32 bright = 0;
	int idx;

	if (!s)
		return -EINVAL;
	for (idx = 0; idx < 4; idx++) {
		const char *comma = memchr(tok, ',', rem);
		size_t tlen = comma ? (size_t)(comma - tok) : rem;
		u64 cval = 0;
		int j;

		if (!comma || tlen != 6)
			return -EINVAL;
		for (j = 0; j < 6; j++) {
			int d = hex_nibble(tok[j]);

			if (d < 0)
				return -EINVAL;
			cval = (cval << 4) | (u64)d;
		}
		colors[idx] = cval;
		rem -= tlen + 1;
		tok = comma + 1;
	}
	if (predator_parse_u32(tok, rem, &bright) < 0 || bright > 100)
		return -EINVAL;
	*brightness = (u8)bright;
	return 0;
}

int predator_parse_curve_points(const char *s, size_t len, struct curve_point pts[MAX_POINTS],
				size_t *count_out)
{
	struct curve_point parsed[MAX_POINTS];
	size_t n = 0, start = 0, i;

	if (!s)
		return -EINVAL;
	memset(parsed, 0, sizeof(parsed));
	for (i = 0; i <= len; i++) {
		if (i == len || s[i] == ',') {
			const char *tok = s + start;
			size_t tlen = i - start;
			const char *c1, *c2;
			u32 t, c, g;

			if (n == MAX_POINTS)
				return -EINVAL;
			c1 = memchr(tok, ':', tlen);
			if (!c1)
				return -EINVAL;
			c2 = memchr(c1 + 1, ':', (size_t)((tok + tlen) - (c1 + 1)));
			if (!c2 || memchr(c2 + 1, ':', (size_t)((tok + tlen) - (c2 + 1))))
				return -EINVAL;
			if (predator_parse_u32(tok, (size_t)(c1 - tok), &t) < 0 ||
			    predator_parse_u32(c1 + 1, (size_t)(c2 - (c1 + 1)), &c) < 0 ||
			    predator_parse_u32(c2 + 1, (size_t)((tok + tlen) - (c2 + 1)), &g) < 0)
				return -EINVAL;
			parsed[n].temperature = (int)t;
			parsed[n].cpu = (int)c;
			parsed[n].gpu = (int)g;
			n++;
			start = i + 1;
		}
	}
	if (!predator_valid_points(parsed, n))
		return -EINVAL;
	memcpy(pts, parsed, sizeof(parsed));
	*count_out = n;
	return 0;
}
