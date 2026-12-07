// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Gaming, thermal, battery, USB, and 4-zone RGB firmware operations.
 */
#include "predator.h"

bool predator_valid_profile_id(u8 p)
{
	return p == 0 || p == 1 || p == 4 || p == 5 || p == 6;
}

int predator_on_ac(struct predator_state *s, bool *ac)
{
	u64 val;
	int ret = predator_wmi_number64(s, EP_GAMING, 5, 2, &val);

	if (ret < 0)
		return ret;
	*ac = (val != 0);
	return 0;
}

static int set_fan_behavior(struct predator_state *s, u64 cmd)
{
	u8 le[8];

	put_unaligned_le64(cmd, le);
	return predator_wmi_procedure(s, EP_GAMING, 14, le, sizeof(le));
}

static int set_single_fan_speed(struct predator_state *s, int speed, u64 index)
{
	u64 payload = (((u64)speed * 25600ULL / 100ULL) & 0xff00ULL) + index;
	u8 le[8];

	put_unaligned_le64(payload, le);
	return predator_wmi_procedure(s, EP_GAMING, 16, le, sizeof(le));
}

int predator_write_fans(struct predator_state *s, int cpu, int gpu)
{
	int ret;

	if (cpu < 0 || cpu > 100 || gpu < 0 || gpu > 100)
		return -EINVAL;

	if (cpu == 0 && gpu == 0) {
		ret = set_fan_behavior(s, 0x410009);
	} else if (cpu == 100 && gpu == 100) {
		ret = set_fan_behavior(s, 0x820009);
	} else if (cpu == 0) {
		ret = set_fan_behavior(s, 0x10001);
		if (!ret)
			ret = set_fan_behavior(s, 0xc00008);
		if (!ret)
			ret = set_single_fan_speed(s, gpu, 4);
	} else if (gpu == 0) {
		ret = set_fan_behavior(s, 0x400008);
		if (!ret)
			ret = set_fan_behavior(s, 0x30001);
		if (!ret)
			ret = set_single_fan_speed(s, cpu, 1);
	} else {
		ret = set_fan_behavior(s, 0xc30009);
		if (!ret)
			ret = set_single_fan_speed(s, cpu, 1);
		if (!ret)
			ret = set_single_fan_speed(s, gpu, 4);
	}
	if (ret < 0)
		return ret;

	s->cpu_speed = cpu;
	s->gpu_speed = gpu;
	return 0;
}

int predator_read_temperature(struct predator_state *s, u8 sensor, int *temp)
{
	u64 res;
	int ret = predator_system_info_get(s, 1U | ((u32)sensor << 8), &res);

	if (ret < 0)
		return ret;
	*temp = (int)((res >> 8) & 0xffff);
	return 0;
}

int predator_curve_tick(struct predator_state *s)
{
	int cpu_t, gpu_t, ret_c, ret_g;
	int cpu_target, gpu_target, cpu_speed, gpu_speed;
	struct hysteresis prev_cpu, prev_gpu;
	int ret;

	if (s->suspended || s->fan_mode != FAN_MODE_CURVE)
		return 0;

	ret_c = predator_read_temperature(s, 1, &cpu_t);
	ret_g = predator_read_temperature(s, 10, &gpu_t);
	if (ret_c < 0 && ret_g < 0)
		return predator_write_fans(s, 100, 100);
	if (ret_c < 0)
		cpu_t = gpu_t;
	if (ret_g < 0)
		gpu_t = cpu_t;

	cpu_target = predator_policy_fan_speed(cpu_t, true, s->curve_profile,
					       s->curve_points, s->point_count);
	gpu_target = predator_policy_fan_speed(gpu_t, false, s->curve_profile,
					       s->curve_points, s->point_count);
	prev_cpu = s->cpu_hyst;
	prev_gpu = s->gpu_hyst;
	cpu_speed = predator_hyst_apply(&s->cpu_hyst, cpu_t, cpu_target);
	gpu_speed = predator_hyst_apply(&s->gpu_hyst, gpu_t, gpu_target);

	ret = predator_write_fans(s, cpu_speed, gpu_speed);
	if (ret < 0) {
		s->cpu_hyst = prev_cpu;
		s->gpu_hyst = prev_gpu;
		return ret;
	}
	return 0;
}

int predator_apply_fan_policy(struct predator_state *s)
{
	predator_reset_hysteresis(s);
	switch (s->fan_mode) {
	case FAN_MODE_AUTO:
		return predator_write_fans(s, 0, 0);
	case FAN_MODE_FIXED:
		return predator_write_fans(s, s->cpu_speed, s->gpu_speed);
	case FAN_MODE_CURVE:
		return predator_curve_tick(s);
	}
	return 0;
}

int predator_get_profile(struct predator_state *s, u8 *profile)
{
	u8 p;
	int ret;

	if (s->has_current_profile) {
		*profile = s->current_profile;
		return 0;
	}
	ret = predator_misc_get(s, 11, &p);
	if (ret < 0)
		return ret;
	if (predator_valid_profile_id(p)) {
		s->current_profile = p;
		s->has_current_profile = true;
	}
	*profile = p;
	return 0;
}

int predator_set_profile(struct predator_state *s, u8 profile)
{
	bool ac;
	int ret;

	if (!predator_valid_profile_id(profile))
		return -EINVAL;
	ret = predator_on_ac(s, &ac);
	if (ret < 0)
		return ret;
	if (!ac && (profile == 0 || profile == 4 || profile == 5))
		return -EOPNOTSUPP;
	ret = predator_misc_set(s, 11, profile);
	if (ret < 0)
		return ret;
	s->current_profile = profile;
	s->has_current_profile = true;
	if (profile != s->maximum_profile)
		s->previous_profile = profile;
	return predator_apply_fan_policy(s);
}

int predator_cycle_profile(struct predator_state *s)
{
	u8 cur, next;
	bool ac;
	int ret, i;

	ret = predator_misc_get(s, 11, &cur);
	if (ret < 0)
		return ret;
	ret = predator_on_ac(s, &ac);
	if (ret < 0)
		return ret;
	ret = predator_next_profile(cur, ac, READ_ONCE(cycle_gaming_thermal_profile),
				    s->maximum_profile, s->previous_profile, &next);
	if (ret < 0)
		return ret;

	if (!(s->supported_profiles & BIT(next))) {
		u8 cand = next;
		bool found = false;

		for (i = 0; i < 5; i++) {
			switch (cand) {
			case 6: cand = 0; break;
			case 0: cand = 1; break;
			case 1: cand = 4; break;
			case 4: cand = 5; break;
			default: cand = 6; break;
			}
			if ((s->supported_profiles & BIT(cand)) &&
			    (ac || cand == 1 || cand == 6)) {
				next = cand;
				found = true;
				break;
			}
		}
		if (!found)
			return -EOPNOTSUPP;
	}

	ret = predator_set_profile(s, next);
	if (ret < 0)
		return ret;
	pr_info("Mode key changed firmware profile to %u\n", next);
	if (s->profile_device)
		platform_profile_notify(s->profile_device);
	return 0;
}

int predator_battery_get(struct predator_state *s, bool calibration, bool *enabled)
{
	static const u8 req[4] = { 1, 1, 0, 0 };
	struct wmi_buffer out;
	int ret = predator_wmi_invoke(s, EP_BATTERY, 20, req, sizeof(req), &out, 8);

	if (ret < 0)
		return ret;
	*enabled = (((const u8 *)out.data)[calibration ? 4 : 3] != 0);
	kfree(out.data);
	return 0;
}

int predator_battery_set(struct predator_state *s, bool calibration, bool enabled)
{
	u8 req[8] = { 1, calibration ? 2 : 1, enabled ? 1 : 0, 0, 0, 0, 0, 0 };
	struct wmi_buffer out;
	int ret = predator_wmi_invoke(s, EP_BATTERY, 21, req, sizeof(req), &out, 2);
	const u8 *b;

	if (ret < 0)
		return ret;
	b = out.data;
	if (b[0] != 0 || b[1] != 0)
		ret = -EIO;
	kfree(out.data);
	return ret;
}

int predator_timeout_get(struct predator_state *s, bool *enabled)
{
	u64 val;
	int ret = predator_wmi_number64(s, EP_ACTION, 2, 0x88401, &val);

	if (ret < 0)
		return ret;
	if (val == 0x1e0000080000ULL)
		*enabled = true;
	else if (val == 0x80000ULL)
		*enabled = false;
	else
		return -ERANGE;
	return 0;
}

int predator_timeout_set(struct predator_state *s, bool enabled)
{
	u64 dummy;

	return predator_wmi_number64(s, EP_ACTION, 1,
				     enabled ? 0x1e0000088402ULL : 0x88402ULL, &dummy);
}

int predator_usb_get(struct predator_state *s, u32 *val)
{
	u64 raw;
	int ret = predator_wmi_number64(s, EP_ACTION, 2, 4, &raw);

	if (ret < 0)
		return ret;
	switch (raw) {
	case 663296: *val = 0; return 0;
	case 659200: *val = 10; return 0;
	case 1314560: *val = 20; return 0;
	case 1969920: *val = 30; return 0;
	default: return -ERANGE;
	}
}

int predator_usb_set(struct predator_state *s, u32 val)
{
	u64 in, dummy;

	switch (val) {
	case 0: in = 663300; break;
	case 10: in = 659204; break;
	case 20: in = 1314564; break;
	case 30: in = 1969924; break;
	default: return -EINVAL;
	}
	return predator_wmi_number64(s, EP_ACTION, 1, in, &dummy);
}

bool predator_keyboard_valid(const struct keyboard_state *kb)
{
	int i;

	if (kb->mode > 7 || kb->speed > 9 || kb->brightness > 100 ||
	    kb->direction > 2 || kb->zone_brightness < 0 || kb->zone_brightness > 100)
		return false;
	for (i = 0; i < 4; i++) {
		if (kb->colors[i] > 0xffffff)
			return false;
	}
	return true;
}

static int keyboard_effect_get(struct predator_state *s, struct keyboard_state *kb)
{
	u8 le[8];
	struct wmi_buffer out;
	const u8 *b;
	int ret;

	put_unaligned_le64(1, le);
	ret = predator_wmi_invoke(s, EP_GAMING, 21, le, sizeof(le), &out, 16);
	if (ret < 0)
		return ret;
	b = out.data;
	if (b[0] != 0) {
		kfree(out.data);
		return -EIO;
	}
	*kb = s->keyboard;
	kb->mode = b[1];
	kb->speed = b[2];
	kb->brightness = b[3];
	kb->direction = b[5];
	kb->red = b[6];
	kb->green = b[7];
	kb->blue = b[8];
	kb->zone_brightness = b[3];
	kfree(out.data);
	return predator_keyboard_valid(kb) ? 0 : -EIO;
}

int predator_keyboard_get(struct predator_state *s, struct keyboard_state *kb)
{
	static const u64 zones[4] = { 1, 2, 4, 8 };
	int i, ret;

	ret = keyboard_effect_get(s, kb);
	if (ret < 0)
		return ret;
	for (i = 0; i < 4; i++) {
		u64 color;

		ret = predator_wmi_number64(s, EP_GAMING, 7, zones[i], &color);
		if (ret < 0)
			return ret;
		kb->colors[i] = (be64_to_cpu(color) >> 32) & 0xffffffULL;
	}
	return predator_keyboard_valid(kb) ? 0 : -EIO;
}

static int effect_write(struct predator_state *s, const struct keyboard_state *kb)
{
	u8 bytes[16] = {
		kb->mode, kb->speed, kb->brightness, 0,
		kb->direction, kb->red, kb->green, kb->blue,
		3, 1, 0, 0, 0, 0, 0, 0,
	};
	struct wmi_buffer out;
	u64 status;
	int ret = predator_wmi_invoke(s, EP_GAMING, 20, bytes, sizeof(bytes), &out, 4);

	if (ret < 0)
		return ret;
	ret = predator_wmi_reply_u64(&out, &status);
	kfree(out.data);
	if (ret < 0)
		return ret;
	return status == 0 ? 0 : -EIO;
}

static int write_zone_colors(struct predator_state *s, const u64 colors[4])
{
	int i, ret;

	for (i = 0; i < 4; i++) {
		u8 bytes[4] = {
			(u8)(1U << i),
			(u8)(colors[i] >> 16),
			(u8)(colors[i] >> 8),
			(u8)colors[i],
		};
		ret = predator_wmi_procedure(s, EP_GAMING, 6, bytes, sizeof(bytes));
		if (ret < 0)
			return ret;
	}
	return 0;
}

int predator_keyboard_set(struct predator_state *s, struct keyboard_state kb)
{
	int i, ret;

	if (!predator_keyboard_valid(&kb))
		return -EINVAL;
	if (kb.per_zone) {
		struct keyboard_state st = kb;

		st.mode = 0;
		st.speed = 0;
		st.direction = 0;
		st.red = 0;
		st.green = 0;
		st.blue = 0;
		st.brightness = (u8)kb.zone_brightness;
		ret = effect_write(s, &st);
		if (ret < 0)
			return ret;
		ret = write_zone_colors(s, kb.colors);
		if (ret < 0)
			return ret;
	} else {
		switch (kb.mode) {
		case 0:
		case 1:
			kb.speed = 0;
			kb.direction = 0;
			break;
		case 2:
			kb.red = 0;
			kb.green = 0;
			kb.blue = 0;
			kb.direction = 0;
			break;
		case 3:
			kb.red = 0;
			kb.green = 0;
			kb.blue = 0;
			break;
		case 4:
			break;
		default:
			kb.direction = 0;
			break;
		}
		ret = effect_write(s, &kb);
		if (ret < 0)
			return ret;
		if (kb.mode == 0) {
			u64 color = ((u64)kb.red << 16) |
				    ((u64)kb.green << 8) | (u64)kb.blue;

			for (i = 0; i < 4; i++)
				kb.colors[i] = color;
			ret = write_zone_colors(s, kb.colors);
			if (ret < 0)
				return ret;
		}
	}
	s->keyboard = kb;
	s->keyboard_valid = true;
	return 0;
}

int predator_save_power_snapshot(struct predator_state *s, size_t idx)
{
	struct thermal_state snap;
	u8 cur;
	bool timeout;
	int ret;

	if (idx >= 2)
		return -EINVAL;
	snap = s->power_states[idx];
	ret = predator_misc_get(s, 11, &cur);
	if (ret < 0)
		return ret;
	if (predator_valid_profile_id(cur)) {
		s->current_profile = cur;
		s->has_current_profile = true;
	}
	snap.thermal_profile = cur;
	if (predator_timeout_get(s, &timeout) == 0)
		snap.backlight_timeout = timeout ? 1 : 0;
	snap.cpu_fan_speed = s->cpu_speed;
	snap.gpu_fan_speed = s->gpu_speed;
	snap.fan_mode = s->fan_mode;
	snap.fan_curve_profile = s->curve_profile;
	snap.custom_fan_curve_points = (int)s->point_count;
	memcpy(snap.custom_fan_curve, s->curve_points, sizeof(snap.custom_fan_curve));
	s->power_states[idx] = snap;
	return 0;
}

int predator_restore_power_snapshot(struct predator_state *s, size_t idx)
{
	const struct thermal_state *snap;
	int ret;

	if (idx >= 2)
		return -EINVAL;
	snap = &s->power_states[idx];
	if (snap->cpu_fan_speed < 0 || snap->cpu_fan_speed > 100 ||
	    snap->gpu_fan_speed < 0 || snap->gpu_fan_speed > 100 ||
	    !predator_valid_profile_id((u8)snap->thermal_profile) ||
	    (snap->backlight_timeout != 0 && snap->backlight_timeout != 1) ||
	    snap->fan_mode < 0 || snap->fan_mode > 2 ||
	    snap->fan_curve_profile < 0 || snap->fan_curve_profile > 2 ||
	    snap->custom_fan_curve_points < 2 || snap->custom_fan_curve_points > MAX_POINTS ||
	    !predator_valid_points(snap->custom_fan_curve, (size_t)snap->custom_fan_curve_points))
		return -EINVAL;

	s->has_current_profile = false;
	ret = predator_misc_set(s, 11, (u8)snap->thermal_profile);
	if (ret < 0)
		return ret;
	s->current_profile = (u8)snap->thermal_profile;
	s->has_current_profile = true;
	(void)predator_timeout_set(s, snap->backlight_timeout != 0);
	s->cpu_speed = snap->cpu_fan_speed;
	s->gpu_speed = snap->gpu_fan_speed;
	s->fan_mode = (snap->fan_mode == 1) ? FAN_MODE_FIXED :
		      (snap->fan_mode == 2) ? FAN_MODE_CURVE : FAN_MODE_AUTO;
	s->curve_profile = (snap->fan_curve_profile == 1) ? CURVE_AGGRESSIVE :
			   (snap->fan_curve_profile == 2) ? CURVE_CUSTOM : CURVE_CONSERVATIVE;
	s->point_count = (size_t)snap->custom_fan_curve_points;
	memcpy(s->curve_points, snap->custom_fan_curve, sizeof(s->curve_points));
	ret = predator_apply_fan_policy(s);
	if (s->profile_device)
		platform_profile_notify(s->profile_device);
	return ret;
}
