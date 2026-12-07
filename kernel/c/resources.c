// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Linux subsystem registration: platform_profile, hwmon, and input keymap.
 */
#include "predator.h"

static const struct key_entry predator_keymap[] = {
	{ KE_KEY, 0x01, { KEY_WLAN } },
	{ KE_KEY, 0x03, { KEY_WLAN } },
	{ KE_KEY, 0x04, { KEY_WLAN } },
	{ KE_KEY, 0x12, { KEY_BLUETOOTH } },
	{ KE_KEY, 0x21, { KEY_PROG1 } },
	{ KE_KEY, 0x22, { KEY_PROG2 } },
	{ KE_KEY, 0x23, { KEY_PROG3 } },
	{ KE_KEY, 0x24, { KEY_PROG4 } },
	{ KE_KEY, 0x27, { KEY_HELP } },
	{ KE_KEY, 0x29, { KEY_PROG3 } },
	{ KE_IGNORE, 0x41, { KEY_MUTE } },
	{ KE_IGNORE, 0x42, { KEY_PREVIOUSSONG } },
	{ KE_IGNORE, 0x4d, { KEY_PREVIOUSSONG } },
	{ KE_IGNORE, 0x43, { KEY_NEXTSONG } },
	{ KE_IGNORE, 0x4e, { KEY_NEXTSONG } },
	{ KE_IGNORE, 0x44, { KEY_PLAYPAUSE } },
	{ KE_IGNORE, 0x4f, { KEY_PLAYPAUSE } },
	{ KE_IGNORE, 0x45, { KEY_STOP } },
	{ KE_IGNORE, 0x50, { KEY_STOP } },
	{ KE_IGNORE, 0x48, { KEY_VOLUMEUP } },
	{ KE_IGNORE, 0x49, { KEY_VOLUMEDOWN } },
	{ KE_IGNORE, 0x4a, { KEY_VOLUMEDOWN } },
	{ KE_KEY, 0x61, { KEY_UNKNOWN } },
	{ KE_IGNORE, 0x62, { KEY_BRIGHTNESSUP } },
	{ KE_IGNORE, 0x63, { KEY_BRIGHTNESSDOWN } },
	{ KE_KEY, 0x64, { KEY_SWITCHVIDEOMODE } },
	{ KE_IGNORE, 0x81, { KEY_SLEEP } },
	{ KE_KEY, 0x82, { KEY_TOUCHPAD_TOGGLE } },
	{ KE_IGNORE, 0x84, { KEY_KBDILLUMTOGGLE } },
	{ KE_KEY, KEY_TOUCHPAD_ON, { KEY_TOUCHPAD_ON } },
	{ KE_KEY, KEY_TOUCHPAD_OFF, { KEY_TOUCHPAD_OFF } },
	{ KE_IGNORE, 0x83, { KEY_TOUCHPAD_TOGGLE } },
	{ KE_KEY, 0x85, { KEY_TOUCHPAD_TOGGLE } },
	{ KE_KEY, 0x86, { KEY_WLAN } },
	{ KE_KEY, 0x87, { KEY_POWER } },
	{ KE_END, 0 }
};

static int profile_probe(void *drvdata, unsigned long *choices)
{
	*choices = READ_ONCE(predator_profile_choices);
	return 0;
}

static int profile_get(struct device *dev, enum platform_profile_option *val)
{
	u8 profile;
	int ret;

	if (!atomic_read(&predator_ready))
		return -ENODEV;
	if (!mutex_trylock(&predator_state_lock))
		return -EBUSY;
	if (!predator_state.ready) {
		mutex_unlock(&predator_state_lock);
		return -ENODEV;
	}
	ret = predator_get_profile(&predator_state, &profile);
	mutex_unlock(&predator_state_lock);
	if (ret < 0)
		return ret;

	switch (profile) {
	case 6: *val = PLATFORM_PROFILE_LOW_POWER; return 0;
	case 0: *val = PLATFORM_PROFILE_QUIET; return 0;
	case 1: *val = PLATFORM_PROFILE_BALANCED; return 0;
	case 4: *val = PLATFORM_PROFILE_BALANCED_PERFORMANCE; return 0;
	case 5: *val = PLATFORM_PROFILE_PERFORMANCE; return 0;
	default: return -EOPNOTSUPP;
	}
}

static int profile_set(struct device *dev, enum platform_profile_option val)
{
	u8 profile;
	int ret;

	switch (val) {
	case PLATFORM_PROFILE_LOW_POWER: profile = 6; break;
	case PLATFORM_PROFILE_QUIET: profile = 0; break;
	case PLATFORM_PROFILE_BALANCED: profile = 1; break;
	case PLATFORM_PROFILE_BALANCED_PERFORMANCE: profile = 4; break;
	case PLATFORM_PROFILE_PERFORMANCE: profile = 5; break;
	default: return -EOPNOTSUPP;
	}

	if (!atomic_read(&predator_ready))
		return -ENODEV;
	if (!mutex_trylock(&predator_state_lock))
		return -EBUSY;
	if (!predator_state.ready) {
		mutex_unlock(&predator_state_lock);
		return -ENODEV;
	}
	ret = predator_set_profile(&predator_state, profile);
	mutex_unlock(&predator_state_lock);
	return ret;
}

static const struct platform_profile_ops predator_profile_ops = {
	.probe = profile_probe,
	.profile_get = profile_get,
	.profile_set = profile_set,
};

static int hwmon_sensor(enum hwmon_sensor_types type, int channel, u8 *sensor)
{
	if (type == hwmon_temp) {
		if (channel == 0) { *sensor = 1; return 0; }
		if (channel == 1) { *sensor = 10; return 0; }
		if (channel == 2) { *sensor = 3; return 0; }
	} else if (type == hwmon_fan) {
		if (channel == 0) { *sensor = 2; return 0; }
		if (channel == 1) { *sensor = 6; return 0; }
	}
	return -EOPNOTSUPP;
}

static umode_t predator_hwmon_visible(const void *data, enum hwmon_sensor_types type,
				      u32 attr, int channel)
{
	u8 sensor;

	if (hwmon_sensor(type, channel, &sensor) < 0)
		return 0;
	if (READ_ONCE(*(const u64 *)data) & BIT_ULL(sensor - 1))
		return 0444;
	return 0;
}

static int predator_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
			       u32 attr, int channel, long *val)
{
	u8 sensor;
	int reading, ret;

	if (hwmon_sensor(type, channel, &sensor) < 0)
		return -EOPNOTSUPP;
	if (!atomic_read(&predator_ready))
		return -ENODEV;
	if (!mutex_trylock(&predator_state_lock))
		return -EBUSY;
	if (!predator_state.ready) {
		mutex_unlock(&predator_state_lock);
		return -ENODEV;
	}
	ret = predator_read_temperature(&predator_state, sensor, &reading);
	mutex_unlock(&predator_state_lock);
	if (ret < 0)
		return ret;
	*val = (long)reading * (type == hwmon_temp ? 1000L : 1L);
	return 0;
}

static const struct hwmon_ops predator_hwmon_ops = {
	.is_visible = predator_hwmon_visible,
	.read = predator_hwmon_read,
};

static const struct hwmon_channel_info * const predator_hwmon_info[] = {
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT, HWMON_T_INPUT, HWMON_T_INPUT),
	HWMON_CHANNEL_INFO(fan, HWMON_F_INPUT, HWMON_F_INPUT),
	NULL
};

static const struct hwmon_chip_info predator_hwmon_chip = {
	.ops = &predator_hwmon_ops,
	.info = predator_hwmon_info,
};

void predator_report_hotkey(struct predator_state *s, u32 scancode)
{
	if (s->input)
		sparse_keymap_report_event(s->input, scancode, 1, true);
}

int predator_register_resources(struct predator_state *s)
{
	struct device *parent = &s->platform->dev;
	int attempt, ret;
	u64 sysinfo;

	for (attempt = 0; attempt < 3; attempt++) {
		u8 raw;

		if (predator_misc_get(s, 10, &raw) == 0) {
			unsigned long choices;
			u8 maximum, previous;

			predator_profile_choices_compute(raw, &choices, &maximum, &previous);
			if (choices != 0) {
				struct device *pprof;

				WRITE_ONCE(predator_profile_choices, choices);
				pprof = platform_profile_register(parent, "acer-wmi", NULL,
								  &predator_profile_ops);
				if (!IS_ERR(pprof)) {
					u8 cur;

					s->supported_profiles = raw;
					s->maximum_profile = maximum;
					s->previous_profile = previous;
					if (predator_misc_get(s, 11, &cur) == 0 &&
					    predator_valid_profile_id(cur)) {
						s->current_profile = cur;
						s->has_current_profile = true;
					}
					s->profile_device = pprof;
					break;
				}
			}
		}
		if (attempt < 2)
			msleep(10);
	}
	if (!s->profile_device)
		return -EIO;

	ret = predator_sysfs_create(s);
	if (ret < 0)
		return ret;

	if (predator_system_info_get(s, 0, &sysinfo) == 0) {
		s->supported_sensors = (sysinfo >> 24) & 0xffffULL;
		WRITE_ONCE(predator_supported_sensors, s->supported_sensors);
		if (s->supported_sensors != 0) {
			struct device *hwmon;

			hwmon = hwmon_device_register_with_info(parent, "acer",
								&predator_supported_sensors,
								&predator_hwmon_chip,
								NULL);
			if (IS_ERR(hwmon))
				return PTR_ERR(hwmon);
			s->hwmon = hwmon;
		}
	}

	if (predator_keyboard_get(s, &s->keyboard) == 0)
		s->keyboard_valid = true;

	if (s->endpoints[EP_EVENTS]) {
		struct input_dev *in = input_allocate_device();

		if (!in)
			return -ENOMEM;
		in->name = "Predator PHN16-71 hotkeys";
		in->phys = "wmi/input0";
		in->id.bustype = BUS_HOST;
		ret = sparse_keymap_setup(in, predator_keymap, NULL);
		if (ret < 0) {
			input_free_device(in);
			return ret;
		}
		ret = input_register_device(in);
		if (ret < 0) {
			input_free_device(in);
			return ret;
		}
		s->input = in;
	}
	return 0;
}

void predator_unregister_resources(struct predator_state *s)
{
	s->ready = false;
	s->has_current_profile = false;
	predator_sysfs_remove(s);
	if (s->input) {
		input_unregister_device(s->input);
		s->input = NULL;
	}
	if (s->hwmon) {
		hwmon_device_unregister(s->hwmon);
		s->hwmon = NULL;
	}
	if (s->profile_device) {
		platform_profile_remove(s->profile_device);
		s->profile_device = NULL;
	}
}
