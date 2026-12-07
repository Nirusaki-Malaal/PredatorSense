// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Sysfs attributes for predator_sense and four_zoned_kb.
 */
#include "predator.h"

static ssize_t sysfs_read_attr(struct predator_state *s, const char *name, char *buf, int *ret_out)
{
	ssize_t len = 0;
	int ret = -EOPNOTSUPP;

	if (strcmp(name, "boot_animation_sound") == 0) {
		u64 val;

		ret = predator_wmi_number64(s, EP_GAMING, 23, 6, &val);
		if (ret == 0)
			len = sysfs_emit(buf, "%u\n", val == 0x100 ? 1 : 0);
	} else if (strcmp(name, "backlight_timeout") == 0) {
		bool en;

		ret = predator_timeout_get(s, &en);
		if (ret == 0)
			len = sysfs_emit(buf, "%u\n", en ? 1 : 0);
	} else if (strcmp(name, "usb_charging") == 0) {
		u32 val;

		ret = predator_usb_get(s, &val);
		if (ret == 0)
			len = sysfs_emit(buf, "%u\n", val);
	} else if (strcmp(name, "battery_limiter") == 0) {
		bool en;

		ret = predator_battery_get(s, false, &en);
		if (ret == 0)
			len = sysfs_emit(buf, "%u\n", en ? 1 : 0);
	} else if (strcmp(name, "battery_calibration") == 0) {
		bool en;

		ret = predator_battery_get(s, true, &en);
		if (ret == 0)
			len = sysfs_emit(buf, "%u\n", en ? 1 : 0);
	} else if (strcmp(name, "fan_speed") == 0) {
		ret = 0;
		len = sysfs_emit(buf, "%d,%d\n", s->cpu_speed, s->gpu_speed);
	} else if (strcmp(name, "thermal_fan_mode") == 0) {
		const char *m = (s->fan_mode == FAN_MODE_FIXED) ? "fixed" :
				(s->fan_mode == FAN_MODE_CURVE) ? "curve" : "auto";
		ret = 0;
		len = sysfs_emit(buf, "%s\n", m);
	} else if (strcmp(name, "fan_curve_profile") == 0) {
		const char *p = (s->curve_profile == CURVE_AGGRESSIVE) ? "aggressive" :
				(s->curve_profile == CURVE_CUSTOM) ? "custom" : "conservative";
		ret = 0;
		len = sysfs_emit(buf, "%s\n", p);
	} else if (strcmp(name, "fan_curve_points") == 0) {
		size_t i;

		ret = 0;
		for (i = 0; i < s->point_count; i++) {
			len += sysfs_emit_at(buf, (int)len, "%s%d:%d:%d",
					     i ? "," : "",
					     s->curve_points[i].temperature,
					     s->curve_points[i].cpu,
					     s->curve_points[i].gpu);
		}
		len += sysfs_emit_at(buf, (int)len, "\n");
	} else if (strcmp(name, "lcd_override") == 0) {
		u64 val;

		ret = predator_wmi_number64(s, EP_GAMING, 3, 0, &val);
		if (ret == 0) {
			int en = (val == 0x1000001000000ULL) ? 1 :
				 (val == 0x1000000ULL) ? 0 : -1;
			len = sysfs_emit(buf, "%d\n", en);
		}
	} else if (strcmp(name, "four_zone_mode") == 0) {
		u8 le[8];
		struct wmi_buffer out;

		put_unaligned_le64(1, le);
		ret = predator_wmi_invoke(s, EP_GAMING, 21, le, sizeof(le), &out, 16);
		if (ret == 0) {
			const u8 *b = out.data;

			if (b[0] != 0)
				ret = -EIO;
			else
				len = sysfs_emit(buf, "%u,%u,%u,%u,%u,%u,%u\n",
						 b[1], b[2], b[3], b[5], b[6], b[7], b[8]);
			kfree(out.data);
		}
	} else if (strcmp(name, "per_zone_mode") == 0) {
		struct keyboard_state kb;

		ret = predator_keyboard_get(s, &kb);
		if (ret == 0)
			len = sysfs_emit(buf, "%06llx,%06llx,%06llx,%06llx,%d\n",
					 kb.colors[0], kb.colors[1],
					 kb.colors[2], kb.colors[3],
					 kb.zone_brightness);
	}

	*ret_out = ret;
	return len;
}

static int sysfs_write_attr(struct predator_state *s, const char *name, const char *buf, size_t len)
{
	int ret = -EOPNOTSUPP;

	if (strcmp(name, "boot_animation_sound") == 0) {
		bool en;
		u64 dummy;

		ret = predator_parse_bool(buf, len, &en);
		if (ret == 0)
			ret = predator_wmi_number64(s, EP_GAMING, 22, en ? 0x106 : 6, &dummy);
	} else if (strcmp(name, "backlight_timeout") == 0) {
		bool en;

		ret = predator_parse_bool(buf, len, &en);
		if (ret == 0)
			ret = predator_timeout_set(s, en);
	} else if (strcmp(name, "usb_charging") == 0) {
		u32 val;

		ret = predator_parse_u32(buf, len, &val);
		if (ret == 0)
			ret = predator_usb_set(s, val);
	} else if (strcmp(name, "battery_limiter") == 0) {
		bool en;

		ret = predator_parse_bool(buf, len, &en);
		if (ret == 0)
			ret = predator_battery_set(s, false, en);
	} else if (strcmp(name, "battery_calibration") == 0) {
		bool en;

		ret = predator_parse_bool(buf, len, &en);
		if (ret == 0)
			ret = predator_battery_set(s, true, en);
	} else if (strcmp(name, "fan_speed") == 0) {
		u32 sp[2];

		ret = predator_parse_csv_u32(buf, len, sp, 2);
		if (ret == 0 && (sp[0] > 100 || sp[1] > 100))
			ret = -EINVAL;
		if (ret == 0) {
			enum fan_mode mode = (sp[0] == 0 && sp[1] == 0) ? FAN_MODE_AUTO : FAN_MODE_FIXED;

			ret = predator_write_fans(s, (int)sp[0], (int)sp[1]);
			if (ret == 0) {
				s->fan_mode = mode;
				predator_reset_hysteresis(s);
			}
		}
	} else if (strcmp(name, "thermal_fan_mode") == 0) {
		enum fan_mode prev = s->fan_mode;
		enum fan_mode mode;

		if (len == 4 && memcmp(buf, "auto", 4) == 0) {
			mode = FAN_MODE_AUTO;
			ret = 0;
		} else if (len == 5 && memcmp(buf, "fixed", 5) == 0) {
			mode = FAN_MODE_FIXED;
			ret = 0;
		} else if (len == 5 && memcmp(buf, "curve", 5) == 0) {
			mode = FAN_MODE_CURVE;
			ret = 0;
		} else {
			ret = -EINVAL;
		}
		if (ret == 0) {
			s->fan_mode = mode;
			ret = predator_apply_fan_policy(s);
			if (ret < 0)
				s->fan_mode = prev;
		}
	} else if (strcmp(name, "fan_curve_profile") == 0) {
		if (len == 12 && memcmp(buf, "conservative", 12) == 0) {
			s->curve_profile = CURVE_CONSERVATIVE;
			ret = 0;
		} else if (len == 10 && memcmp(buf, "aggressive", 10) == 0) {
			s->curve_profile = CURVE_AGGRESSIVE;
			ret = 0;
		} else if (len == 6 && memcmp(buf, "custom", 6) == 0) {
			s->curve_profile = CURVE_CUSTOM;
			ret = 0;
		} else {
			ret = -EINVAL;
		}
		if (ret == 0 && s->fan_mode == FAN_MODE_CURVE)
			predator_reset_hysteresis(s);
	} else if (strcmp(name, "fan_curve_points") == 0) {
		struct curve_point pts[MAX_POINTS];
		size_t n = 0;

		ret = predator_parse_curve_points(buf, len, pts, &n);
		if (ret == 0) {
			memcpy(s->curve_points, pts, sizeof(pts));
			s->point_count = n;
			predator_reset_hysteresis(s);
		}
	} else if (strcmp(name, "lcd_override") == 0) {
		bool en;
		u64 dummy;

		ret = predator_parse_bool(buf, len, &en);
		if (ret == 0)
			ret = predator_wmi_number64(s, EP_GAMING, 1,
						    en ? 0x1000000000010ULL : 0x10ULL, &dummy);
	} else if (strcmp(name, "four_zone_mode") == 0) {
		u8 bytes[16];

		ret = predator_parse_effect(buf, len, bytes);
		if (ret == 0) {
			struct keyboard_state kb = s->keyboard;

			kb.per_zone = false;
			kb.mode = bytes[0];
			kb.speed = bytes[1];
			kb.brightness = bytes[2];
			kb.direction = bytes[4];
			kb.red = bytes[5];
			kb.green = bytes[6];
			kb.blue = bytes[7];
			ret = predator_keyboard_set(s, kb);
		}
	} else if (strcmp(name, "per_zone_mode") == 0) {
		u64 colors[4];
		u8 bright = 0;

		ret = predator_parse_zones(buf, len, colors, &bright);
		if (ret == 0) {
			struct keyboard_state kb = s->keyboard;
			int idx;

			kb.per_zone = true;
			kb.zone_brightness = bright;
			for (idx = 0; idx < 4; idx++)
				kb.colors[idx] = colors[idx];
			ret = predator_keyboard_set(s, kb);
		}
	}
	return ret;
}

static ssize_t predator_sysfs_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	int ret;
	ssize_t len;

	if (!atomic_read(&predator_ready))
		return -ENODEV;
	if (!mutex_trylock(&predator_state_lock))
		return -EBUSY;
	if (!predator_state.ready) {
		mutex_unlock(&predator_state_lock);
		return -ENODEV;
	}
	len = sysfs_read_attr(&predator_state, attr->attr.name, buf, &ret);
	mutex_unlock(&predator_state_lock);
	return ret < 0 ? ret : len;
}

static ssize_t predator_sysfs_store(struct device *dev, struct device_attribute *attr,
				      const char *buf, size_t count)
{
	size_t len = count;
	int ret;

	if (count == 0 || count > 256)
		return -EINVAL;
	if (buf[len - 1] == '\n')
		len--;

	if (!atomic_read(&predator_ready))
		return -ENODEV;
	if (!mutex_trylock(&predator_state_lock))
		return -EBUSY;
	if (!predator_state.ready) {
		mutex_unlock(&predator_state_lock);
		return -ENODEV;
	}
	ret = sysfs_write_attr(&predator_state, attr->attr.name, buf, len);
	mutex_unlock(&predator_state_lock);
	return ret < 0 ? ret : (ssize_t)count;
}

#define PREDATOR_ATTR(_name) \
	static struct device_attribute dev_attr_##_name = \
		__ATTR(_name, 0644, predator_sysfs_show, predator_sysfs_store)

PREDATOR_ATTR(boot_animation_sound);
PREDATOR_ATTR(backlight_timeout);
PREDATOR_ATTR(usb_charging);
PREDATOR_ATTR(battery_limiter);
PREDATOR_ATTR(battery_calibration);
PREDATOR_ATTR(fan_speed);
PREDATOR_ATTR(thermal_fan_mode);
PREDATOR_ATTR(fan_curve_profile);
PREDATOR_ATTR(fan_curve_points);
PREDATOR_ATTR(lcd_override);
PREDATOR_ATTR(four_zone_mode);
PREDATOR_ATTR(per_zone_mode);

static struct attribute *predator_attrs[] = {
	&dev_attr_boot_animation_sound.attr,
	&dev_attr_backlight_timeout.attr,
	&dev_attr_usb_charging.attr,
	&dev_attr_battery_limiter.attr,
	&dev_attr_battery_calibration.attr,
	&dev_attr_fan_speed.attr,
	&dev_attr_thermal_fan_mode.attr,
	&dev_attr_fan_curve_profile.attr,
	&dev_attr_fan_curve_points.attr,
	&dev_attr_lcd_override.attr,
	NULL
};

static struct attribute *keyboard_attrs[] = {
	&dev_attr_four_zone_mode.attr,
	&dev_attr_per_zone_mode.attr,
	NULL
};

static const struct attribute_group predator_group = {
	.name = "predator_sense",
	.attrs = predator_attrs,
};

static const struct attribute_group keyboard_group = {
	.name = "four_zoned_kb",
	.attrs = keyboard_attrs,
};

int predator_sysfs_create(struct predator_state *s)
{
	struct kobject *kobj = &s->platform->dev.kobj;
	int ret;

	ret = sysfs_create_group(kobj, &predator_group);
	if (ret < 0)
		return ret;
	s->groups |= BIT(0);

	ret = sysfs_create_group(kobj, &keyboard_group);
	if (ret < 0)
		return ret;
	s->groups |= BIT(1);
	return 0;
}

void predator_sysfs_remove(struct predator_state *s)
{
	struct kobject *kobj = s->platform ? &s->platform->dev.kobj : NULL;

	if (kobj) {
		if (s->groups & BIT(1))
			sysfs_remove_group(kobj, &keyboard_group);
		if (s->groups & BIT(0))
			sysfs_remove_group(kobj, &predator_group);
	}
	s->groups = 0;
}
