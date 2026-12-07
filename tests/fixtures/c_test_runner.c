/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "c_mock_runtime.h"
#include "../../kernel/c/predator.h"

/* Include driver.c directly so static init/exit/pm/wmi callbacks are exercised */
#include "../../kernel/c/driver.c"

static struct platform_device test_pdev;
static struct wmi_device test_eps[EP_COUNT];

#define ASSERT(cond) do { \
	if (!(cond)) { \
		fprintf(stderr, "ASSERTION FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
		exit(1); \
	} \
} while (0)

static void setup_driver_state(void)
{
	int i;
	mock_reset();
	memset(&predator_state, 0, sizeof(predator_state));
	predator_state.fan_mode = FAN_MODE_AUTO;
	predator_state.curve_profile = CURVE_CONSERVATIVE;
	memcpy(predator_state.curve_points, predator_default_points, sizeof(predator_default_points));
	predator_state.point_count = 5;
	predator_reset_hysteresis(&predator_state);
	predator_state.maximum_profile = 5;
	predator_state.previous_profile = 1;
	predator_thermal_state_init(&predator_state.power_states[0], false);
	predator_thermal_state_init(&predator_state.power_states[1], true);
	predator_state.keyboard.brightness = 100;
	predator_state.keyboard.zone_brightness = 100;
	predator_state.platform = &test_pdev;
	for (i = 0; i < EP_COUNT; i++) {
		test_eps[i].kind_hint = i;
		predator_state.endpoints[i] = &test_eps[i];
	}
	predator_queue_reset();
	init_completion(&predator_wake);
	ASSERT(predator_register_resources(&predator_state) == 0);
	predator_state.ready = true;
	atomic_set(&predator_ready, 1);
	atomic_set(&predator_initializing, 0);
}

static void teardown_driver_state(void)
{
	atomic_set(&predator_ready, 0);
	mutex_lock(&predator_state_lock);
	predator_unregister_resources(&predator_state);
	predator_state.platform = NULL;
	mutex_unlock(&predator_state_lock);
	ASSERT(atomic_load(&g_mock.alloc_count) == atomic_load(&g_mock.free_count));
}

static void test_parsers_and_bounds(void)
{
	u32 u = 0, arr[3];
	bool b = false;
	u8 eff[16];
	u64 zones[4];
	u8 br = 0;
	struct curve_point pts[MAX_POINTS];
	size_t n = 0;
	char long_str[300];

	/* parse_u32 */
	ASSERT(predator_parse_u32(NULL, 0, &u) == -EINVAL);
	ASSERT(predator_parse_u32("", 0, &u) == -EINVAL);
	ASSERT(predator_parse_u32("0", 1, &u) == 0 && u == 0);
	ASSERT(predator_parse_u32("4294967295", 10, &u) == 0 && u == 4294967295U);
	ASSERT(predator_parse_u32("4294967296", 10, &u) == -EINVAL);
	ASSERT(predator_parse_u32("99999999999999999999", 20, &u) == -EINVAL);
	ASSERT(predator_parse_u32("-1", 2, &u) == -EINVAL);
	ASSERT(predator_parse_u32("+1", 2, &u) == -EINVAL);
	ASSERT(predator_parse_u32("12a", 3, &u) == -EINVAL);
	memset(long_str, '1', sizeof(long_str) - 1);
	long_str[sizeof(long_str) - 1] = 0;
	ASSERT(predator_parse_u32(long_str, 299, &u) == -EINVAL);

	/* parse_bool */
	ASSERT(predator_parse_bool("0", 1, &b) == 0 && !b);
	ASSERT(predator_parse_bool("1", 1, &b) == 0 && b);
	ASSERT(predator_parse_bool("2", 1, &b) == -EINVAL);
	ASSERT(predator_parse_bool("", 0, &b) == -EINVAL);
	ASSERT(predator_parse_bool("01", 2, &b) == -EINVAL);
	ASSERT(predator_parse_bool(NULL, 1, &b) == -EINVAL);

	/* parse_csv_u32 */
	ASSERT(predator_parse_csv_u32("10,20,30", 8, arr, 3) == 0 && arr[0] == 10 && arr[2] == 30);
	ASSERT(predator_parse_csv_u32("10,20", 5, arr, 3) == -EINVAL);
	ASSERT(predator_parse_csv_u32("10,20,30,40", 11, arr, 3) == -EINVAL);
	ASSERT(predator_parse_csv_u32("10,20,30,", 9, arr, 3) == -EINVAL);
	ASSERT(predator_parse_csv_u32(",10,20", 6, arr, 3) == -EINVAL);
	ASSERT(predator_parse_csv_u32("10,,30", 6, arr, 3) == -EINVAL);

	/* parse_effect */
	ASSERT(predator_parse_effect("0,0,80,0,255,128,64", 19, eff) == 0);
	ASSERT(eff[0] == 0 && eff[1] == 0 && eff[2] == 80 && eff[3] == 0 &&
	       eff[4] == 0 && eff[5] == 255 && eff[6] == 128 && eff[7] == 64 &&
	       eff[8] == 3 && eff[9] == 1);
	ASSERT(predator_parse_effect("3,2,80,0,1,2,3", 14, eff) == -EINVAL);
	ASSERT(predator_parse_effect("4,2,80,0,1,2,3", 14, eff) == -EINVAL);
	ASSERT(predator_parse_effect("3,2,80,1,1,2,3", 14, eff) == 0);
	ASSERT(predator_parse_effect("8,0,80,0,1,2,3", 14, eff) == -EINVAL);
	ASSERT(predator_parse_effect("0,10,80,0,1,2,3", 15, eff) == -EINVAL);
	ASSERT(predator_parse_effect("0,0,101,0,1,2,3", 15, eff) == -EINVAL);
	ASSERT(predator_parse_effect("0,0,80,3,1,2,3", 14, eff) == -EINVAL);
	ASSERT(predator_parse_effect("0,0,80,0,256,2,3", 16, eff) == -EINVAL);

	/* parse_zones */
	ASSERT(predator_parse_zones("ff0080,00FF00,0000ff,ffffff,70", 30, zones, &br) == 0);
	ASSERT(zones[0] == 0xff0080 && zones[1] == 0x00ff00 && zones[2] == 0x0000ff && zones[3] == 0xffffff && br == 70);
	ASSERT(predator_parse_zones("ff00zz,000000,000000,000000,100", 31, zones, &br) == -EINVAL);
	ASSERT(predator_parse_zones("ff008,000000,000000,000000,100", 30, zones, &br) == -EINVAL);
	ASSERT(predator_parse_zones("ff00800,000000,000000,000000,100", 32, zones, &br) == -EINVAL);
	ASSERT(predator_parse_zones("ff0080,000000,000000,000000,101", 31, zones, &br) == -EINVAL);
	ASSERT(predator_parse_zones("ff0080,000000,000000,000000,", 28, zones, &br) == -EINVAL);
	ASSERT(predator_parse_zones("ff0080,000000,000000,000000", 27, zones, &br) == -EINVAL);

	/* parse_curve_points */
	ASSERT(predator_parse_curve_points("40:10:10,90:100:100", 19, pts, &n) == 0 && n == 2);
	ASSERT(predator_parse_curve_points("40:10:10", 8, pts, &n) == -EINVAL);
	ASSERT(predator_parse_curve_points("30:0:0,40:10:10,50:20:20,60:30:30,70:40:40,80:60:60,90:80:80,100:100:100", 71, pts, &n) == 0 && n == 8);
	ASSERT(predator_parse_curve_points("30:0:0,40:10:10,50:20:20,60:30:30,70:40:40,80:60:60,90:80:80,95:90:90,100:100:100", 80, pts, &n) == -EINVAL);
	ASSERT(predator_parse_curve_points("60:20:20,60:30:30", 17, pts, &n) == -EINVAL);
	ASSERT(predator_parse_curve_points("70:20:20,60:30:30", 17, pts, &n) == -EINVAL);
	ASSERT(predator_parse_curve_points("29:20:20,60:30:30", 17, pts, &n) == -EINVAL);
	ASSERT(predator_parse_curve_points("60:20:20,101:30:30", 18, pts, &n) == -EINVAL);
	ASSERT(predator_parse_curve_points("60:101:20,80:30:30", 18, pts, &n) == -EINVAL);
	ASSERT(predator_parse_curve_points("60:20:20:1,80:30:30", 19, pts, &n) == -EINVAL);
	ASSERT(predator_parse_curve_points("60:20,80:30:30", 14, pts, &n) == -EINVAL);
	ASSERT(predator_parse_curve_points("60::20,80:30:30", 15, pts, &n) == -EINVAL);
}

static void test_sysfs_and_fuzz(void)
{
	const char *attrs_pred[] = {
		"boot_animation_sound", "backlight_timeout", "usb_charging",
		"battery_limiter", "battery_calibration", "fan_speed",
		"thermal_fan_mode", "fan_curve_profile", "fan_curve_points",
		"lcd_override"
	};
	const char *attrs_kb[] = { "four_zone_mode", "per_zone_mode" };
	char buf[PAGE_SIZE];
	struct device_attribute *a;
	int i;

	setup_driver_state();

	/* Roundtrip all 12 sysfs attributes */
	a = mock_find_attr("predator_sense", "boot_animation_sound");
	ASSERT(a && a->store(&test_pdev.dev, a, "1\n", 2) == 2);
	ASSERT(a->show(&test_pdev.dev, a, buf) > 0 && strcmp(buf, "1\n") == 0);
	ASSERT(a->store(&test_pdev.dev, a, "0", 1) == 1);
	ASSERT(a->show(&test_pdev.dev, a, buf) > 0 && strcmp(buf, "0\n") == 0);

	a = mock_find_attr("predator_sense", "backlight_timeout");
	ASSERT(a && a->store(&test_pdev.dev, a, "0\n", 2) == 2);
	ASSERT(a->show(&test_pdev.dev, a, buf) > 0 && strcmp(buf, "0\n") == 0);

	a = mock_find_attr("predator_sense", "usb_charging");
	ASSERT(a && a->store(&test_pdev.dev, a, "20\n", 3) == 3);
	ASSERT(a->show(&test_pdev.dev, a, buf) > 0 && strcmp(buf, "20\n") == 0);
	ASSERT(a->store(&test_pdev.dev, a, "15\n", 3) == -EINVAL);

	a = mock_find_attr("predator_sense", "battery_limiter");
	ASSERT(a && a->store(&test_pdev.dev, a, "1\n", 2) == 2);
	ASSERT(a->show(&test_pdev.dev, a, buf) > 0 && strcmp(buf, "1\n") == 0);

	a = mock_find_attr("predator_sense", "battery_calibration");
	ASSERT(a && a->store(&test_pdev.dev, a, "1\n", 2) == 2);
	ASSERT(a->show(&test_pdev.dev, a, buf) > 0 && strcmp(buf, "1\n") == 0);

	a = mock_find_attr("predator_sense", "fan_speed");
	ASSERT(a && a->store(&test_pdev.dev, a, "45,60\n", 6) == 6);
	ASSERT(a->show(&test_pdev.dev, a, buf) > 0 && strcmp(buf, "45,60\n") == 0);
	ASSERT(a->store(&test_pdev.dev, a, "101,0\n", 6) == -EINVAL);

	a = mock_find_attr("predator_sense", "thermal_fan_mode");
	ASSERT(a && a->store(&test_pdev.dev, a, "curve\n", 6) == 6);
	ASSERT(a->show(&test_pdev.dev, a, buf) > 0 && strcmp(buf, "curve\n") == 0);

	/* Fault injection: rollback thermal_fan_mode when WMI procedure fails */
	g_mock.inject_proc_err = -EIO;
	ASSERT(a->store(&test_pdev.dev, a, "auto\n", 5) == -EIO);
	g_mock.inject_proc_err = 0;
	ASSERT(a->show(&test_pdev.dev, a, buf) > 0 && strcmp(buf, "curve\n") == 0);

	a = mock_find_attr("predator_sense", "fan_curve_profile");
	ASSERT(a && a->store(&test_pdev.dev, a, "custom\n", 7) == 7);
	ASSERT(a->show(&test_pdev.dev, a, buf) > 0 && strcmp(buf, "custom\n") == 0);

	a = mock_find_attr("predator_sense", "fan_curve_points");
	ASSERT(a && a->store(&test_pdev.dev, a, "50:20:25,80:85:90\n", 18) == 18);
	ASSERT(a->show(&test_pdev.dev, a, buf) > 0 && strcmp(buf, "50:20:25,80:85:90\n") == 0);

	a = mock_find_attr("predator_sense", "lcd_override");
	ASSERT(a && a->store(&test_pdev.dev, a, "1\n", 2) == 2);
	ASSERT(a->show(&test_pdev.dev, a, buf) > 0 && strcmp(buf, "1\n") == 0);

	a = mock_find_attr("four_zoned_kb", "four_zone_mode");
	ASSERT(a && a->store(&test_pdev.dev, a, "2,5,90,0,0,0,0\n", 15) == 15);
	ASSERT(a->show(&test_pdev.dev, a, buf) > 0 && strcmp(buf, "2,5,90,0,0,0,0\n") == 0);

	a = mock_find_attr("four_zoned_kb", "per_zone_mode");
	ASSERT(a && a->store(&test_pdev.dev, a, "112233,445566,778899,aabbcc,85\n", 31) == 31);
	ASSERT(a->show(&test_pdev.dev, a, buf) > 0);

	/* Length bounds: 0 and 257 must be rejected */
	ASSERT(a->store(&test_pdev.dev, a, "", 0) == -EINVAL);
	char oversized[258];
	memset(oversized, 'a', sizeof(oversized));
	ASSERT(a->store(&test_pdev.dev, a, oversized, 257) == -EINVAL);

	/* Locking / readiness guards */
	atomic_set(&predator_ready, 0);
	ASSERT(a->show(&test_pdev.dev, a, buf) == -ENODEV);
	ASSERT(a->store(&test_pdev.dev, a, "0", 1) == -ENODEV);
	atomic_set(&predator_ready, 1);

	mutex_lock(&predator_state_lock);
	ASSERT(a->show(&test_pdev.dev, a, buf) == -EBUSY);
	ASSERT(a->store(&test_pdev.dev, a, "0", 1) == -EBUSY);
	mutex_unlock(&predator_state_lock);

	/* WMI failure modes must never leak allocated buffers */
	g_mock.inject_wmi_err = -EIO;
	ASSERT(mock_find_attr("predator_sense", "battery_limiter")->show(&test_pdev.dev,
		mock_find_attr("predator_sense", "battery_limiter"), buf) == -EIO);
	g_mock.inject_wmi_err = 0;

	g_mock.inject_short_reply = true;
	ASSERT(mock_find_attr("predator_sense", "battery_limiter")->show(&test_pdev.dev,
		mock_find_attr("predator_sense", "battery_limiter"), buf) == -EIO);
	g_mock.inject_short_reply = false;

	g_mock.inject_null_reply = true;
	ASSERT(mock_find_attr("predator_sense", "battery_limiter")->show(&test_pdev.dev,
		mock_find_attr("predator_sense", "battery_limiter"), buf) == -EIO);
	g_mock.inject_null_reply = false;

	g_mock.inject_bad_status = true;
	ASSERT(mock_find_attr("predator_sense", "battery_limiter")->store(&test_pdev.dev,
		mock_find_attr("predator_sense", "battery_limiter"), "1", 1) == -EIO);
	g_mock.inject_bad_status = false;

	g_mock.inject_bad_kb_read = true;
	ASSERT(mock_find_attr("four_zoned_kb", "four_zone_mode")->show(&test_pdev.dev,
		mock_find_attr("four_zoned_kb", "four_zone_mode"), buf) == -EIO);
	g_mock.inject_bad_kb_read = false;

	/* Randomized fuzzing across all 12 attributes (2400 cases) */
	srand(0x12345678);
	for (i = 0; i < 2400; i++) {
		char fuzzed[256];
		size_t flen = (size_t)(rand() % 256);
		size_t j;
		const char *palette = "0123456789abcdefABCDEF,:-\n xyz\x7f\x01";
		size_t plen = strlen(palette);
		for (j = 0; j < flen; j++)
			fuzzed[j] = palette[(size_t)rand() % plen];

		if (i % 12 < 10) {
			struct device_attribute *attr = mock_find_attr("predator_sense", attrs_pred[i % 12]);
			(void)attr->store(&test_pdev.dev, attr, fuzzed, flen);
		} else {
			struct device_attribute *attr = mock_find_attr("four_zoned_kb", attrs_kb[(i % 12) - 10]);
			(void)attr->store(&test_pdev.dev, attr, fuzzed, flen);
		}
	}

	teardown_driver_state();
}

static void test_gaming_turbo_hysteresis_and_snapshots(void)
{
	enum platform_profile_option opt;
	unsigned long choices = 0;
	long val = 0;
	int i;

	setup_driver_state();

	/* Turbo preserves auto/fixed/curve */
	ASSERT(predator_set_profile(&predator_state, 5) == 0);
	ASSERT(predator_state.fan_mode == FAN_MODE_AUTO);
	ASSERT(predator_write_fans(&predator_state, 65, 70) == 0);
	predator_state.fan_mode = FAN_MODE_FIXED;
	ASSERT(predator_set_profile(&predator_state, 5) == 0);
	ASSERT(predator_state.cpu_speed == 65 && predator_state.gpu_speed == 70);

	/* Curve tick: failed write_fans must NOT advance hysteresis */
	predator_state.fan_mode = FAN_MODE_CURVE;
	predator_state.curve_profile = CURVE_CONSERVATIVE;
	predator_reset_hysteresis(&predator_state);
	g_mock.cpu_temp = 80;
	g_mock.gpu_temp = 80;
	g_mock.inject_proc_err = -EIO;
	ASSERT(predator_curve_tick(&predator_state) == -EIO);
	ASSERT(predator_state.cpu_hyst.last_speed == -1);
	ASSERT(predator_state.gpu_hyst.last_speed == -1);
	g_mock.inject_proc_err = 0;
	ASSERT(predator_curve_tick(&predator_state) == 0);
	ASSERT(predator_state.cpu_speed == 80 && predator_state.gpu_speed == 80);

	/* Single sensor failure falls back to the healthy sensor; both fail -> 100,100 */
	g_mock.inject_cpu_temp_err = 1;
	g_mock.gpu_temp = 90;
	ASSERT(predator_curve_tick(&predator_state) == 0);
	ASSERT(predator_state.cpu_speed == 100 && predator_state.gpu_speed == 100);
	g_mock.inject_gpu_temp_err = 1;
	ASSERT(predator_curve_tick(&predator_state) == 0);
	ASSERT(predator_state.cpu_speed == 100 && predator_state.gpu_speed == 100);
	g_mock.inject_cpu_temp_err = 0;
	g_mock.inject_gpu_temp_err = 0;

	/* cycle_profile skipping missing profile bits on AC & battery */
	predator_state.supported_profiles = (u8)(BIT(0) | BIT(5) | BIT(6)); /* 1 and 4 missing */
	g_mock.current_profile = 0;
	predator_state.has_current_profile = false;
	ASSERT(predator_cycle_profile(&predator_state) == 0);
	ASSERT(predator_state.current_profile == 5);
	ASSERT(g_mock.profile_notify_count == 1);

	g_mock.on_ac = false;
	ASSERT(g_mock.profile_ops->profile_set(&test_pdev.dev, PLATFORM_PROFILE_PERFORMANCE) == -EOPNOTSUPP);
	ASSERT(g_mock.profile_ops->profile_set(&test_pdev.dev, PLATFORM_PROFILE_LOW_POWER) == 0);
	ASSERT(g_mock.profile_ops->profile_get(&test_pdev.dev, &opt) == 0 && opt == PLATFORM_PROFILE_LOW_POWER);
	ASSERT(g_mock.profile_ops->probe(NULL, &choices) == 0 && choices != 0);
	g_mock.on_ac = true;

	/* Hwmon visibility & reads */
	ASSERT(g_mock.hwmon_info->ops->is_visible(g_mock.hwmon_drvdata, hwmon_temp, 0, 0) == 0444);
	ASSERT(g_mock.hwmon_info->ops->is_visible(g_mock.hwmon_drvdata, hwmon_temp, 0, 99) == 0);
	ASSERT(g_mock.hwmon_info->ops->read(&test_pdev.dev, hwmon_temp, 0, 0, &val) == 0 && val == g_mock.cpu_temp * 1000L);
	ASSERT(g_mock.hwmon_info->ops->read(&test_pdev.dev, hwmon_fan, 0, 0, &val) == 0 && val == g_mock.cpu_rpm);

	/* Power snapshots & bounds */
	ASSERT(predator_save_power_snapshot(&predator_state, 2) == -EINVAL);
	ASSERT(predator_restore_power_snapshot(&predator_state, 2) == -EINVAL);
	ASSERT(predator_save_power_snapshot(&predator_state, 1) == 0);
	predator_state.power_states[0].custom_fan_curve_points = 9;
	ASSERT(predator_restore_power_snapshot(&predator_state, 0) == -EINVAL);
	predator_thermal_state_init(&predator_state.power_states[0], false);
	ASSERT(predator_restore_power_snapshot(&predator_state, 1) == 0);

	/* Events */
	ASSERT(predator_handle_event(&predator_state, 0x0000000000002101ULL) == 0);
	ASSERT(g_mock.hotkey_count == 1 && g_mock.last_hotkey == 0x21);
	ASSERT(predator_handle_event(&predator_state, 0x0000000000000407ULL) == 0);
	ASSERT(predator_handle_event(&predator_state, 0x000000000000010bULL) == 0);
	ASSERT(g_mock.battery_calibration == true);
	ASSERT(predator_handle_event(&predator_state, 0x0000000000000999ULL) == 0);

	/* Queue wraparound & full rejection */
	predator_queue_reset();
	for (i = 0; i < EVENT_QUEUE_SIZE; i++)
		ASSERT(predator_queue_push((u64)i));
	ASSERT(!predator_queue_push(999));
	for (i = 0; i < EVENT_QUEUE_SIZE; i++) {
		u64 v = 0;
		ASSERT(predator_queue_pop(&v) && v == (u64)i);
	}
	{
		u64 v = 0;
		ASSERT(!predator_queue_pop(&v));
	}

	teardown_driver_state();
}

static void test_resource_partial_failures(void)
{
	int i;

	/* Test cleanup after failure at each step of register_resources */
	for (i = 0; i < 5; i++) {
		int k;
		mock_reset();
		memset(&predator_state, 0, sizeof(predator_state));
		predator_state.fan_mode = FAN_MODE_AUTO;
		predator_state.curve_profile = CURVE_CONSERVATIVE;
		memcpy(predator_state.curve_points, predator_default_points, sizeof(predator_default_points));
		predator_state.point_count = 5;
		predator_state.platform = &test_pdev;
		for (k = 0; k < EP_COUNT; k++) {
			test_eps[k].kind_hint = k;
			predator_state.endpoints[k] = &test_eps[k];
		}

		if (i == 0) g_mock.inject_sysfs_err_group = 2;
		else if (i == 1) g_mock.inject_hwmon_reg_err = -ENOMEM;
		else if (i == 2) g_mock.inject_input_alloc_err = 1;
		else if (i == 3) g_mock.inject_keymap_err = -EINVAL;
		else if (i == 4) g_mock.inject_input_reg_err = -EIO;

		ASSERT(predator_register_resources(&predator_state) < 0);
		predator_unregister_resources(&predator_state);
		ASSERT(g_mock.sysfs_groups_created == g_mock.sysfs_groups_removed);
		ASSERT(g_mock.profile_removed == 1);
		ASSERT(atomic_load(&g_mock.alloc_count) == atomic_load(&g_mock.free_count));
		if (i >= 3)
			ASSERT(g_mock.input_freed == 1);
	}
}

static void *producer_thread(void *arg)
{
	int id = (int)(intptr_t)arg;
	int i;
	for (i = 0; i < 400; i++) {
		u8 payload[8] = { 1, (u8)(0x21 + (id % 3)), 0, 0, 0, 0, 0, 0 };
		struct wmi_buffer buf = { .length = 8, .data = payload };
		predator_notify(&test_eps[EP_EVENTS], &buf);
		if (i % 20 == 0) {
			/* Edge cases: NULL and short buffers */
			struct wmi_buffer short_buf = { .length = 4, .data = payload };
			predator_notify(&test_eps[EP_EVENTS], NULL);
			predator_notify(&test_eps[EP_EVENTS], &short_buf);
		}
	}
	return NULL;
}

static void *sysfs_race_thread(void *arg)
{
	char buf[PAGE_SIZE];
	struct device_attribute *fan = mock_find_attr("predator_sense", "fan_speed");
	struct device_attribute *mode = mock_find_attr("predator_sense", "thermal_fan_mode");
	int i;
	(void)arg;
	for (i = 0; i < 200; i++) {
		enum platform_profile_option opt;
		long val;
		(void)fan->show(&test_pdev.dev, fan, buf);
		(void)mode->store(&test_pdev.dev, mode, (i % 2) ? "curve" : "auto", (i % 2) ? 5 : 4);
		(void)g_mock.profile_ops->profile_get(&test_pdev.dev, &opt);
		(void)g_mock.hwmon_info->ops->read(&test_pdev.dev, hwmon_temp, 0, 0, &val);
	}
	return NULL;
}

static void test_concurrency(void)
{
	struct task_struct *worker;
	pthread_t prod[4], sys[2];
	int i;

	setup_driver_state();
	worker = kthread_run(predator_worker, NULL, "predator-events");
	ASSERT(!IS_ERR(worker));

	for (i = 0; i < 4; i++)
		ASSERT(pthread_create(&prod[i], NULL, producer_thread, (void *)(intptr_t)i) == 0);
	for (i = 0; i < 2; i++)
		ASSERT(pthread_create(&sys[i], NULL, sysfs_race_thread, NULL) == 0);

	for (i = 0; i < 4; i++)
		pthread_join(prod[i], NULL);
	for (i = 0; i < 2; i++)
		pthread_join(sys[i], NULL);

	atomic_set(&predator_ready, 0);
	complete_all(&predator_wake);
	kthread_stop(worker);
	teardown_driver_state();
}

static void dump_policy_parity(void)
{
	enum curve_profile profiles[3] = { CURVE_CONSERVATIVE, CURVE_AGGRESSIVE, CURVE_CUSTOM };
	int p, t, c;
	int h_temps[] = { 90, 89, 88, 87, 86, 83, 80, 70, 69, 65, 60, 55, 54, 65, 75, 90 };
	struct hysteresis h = { .last_temperature = INT_MIN, .last_speed = -1 };
	size_t i;

	for (p = 0; p < 3; p++) {
		for (t = -20; t <= 140; t++) {
			for (c = 0; c <= 1; c++) {
				printf("%d,%d,%d,%d\n", p, t, c,
				       predator_policy_fan_speed(t, c != 0, profiles[p],
								 predator_default_points, 5));
			}
		}
	}
	for (i = 0; i < sizeof(h_temps) / sizeof(h_temps[0]); i++) {
		int target = predator_policy_fan_speed(h_temps[i], true, CURVE_CONSERVATIVE,
						       predator_default_points, 5);
		printf("h,%d\n", predator_hyst_apply(&h, h_temps[i], target));
	}
	for (i = 0; i < 256; i++) {
		unsigned long choices = 0;
		u8 maxp = 0, prevp = 0;
		predator_profile_choices_compute((u8)i, &choices, &maxp, &prevp);
		printf("c,%zu,%lu,%u,%u\n", i, choices, maxp, prevp);
	}
}

static void test_driver_lifecycle(void)
{
	struct device_attribute *a;
	char buf[PAGE_SIZE];

	/* 1. Unsupported DMI model / vendor must return -ENODEV cleanly */
	mock_reset();
	g_mock.dmi_vendor = "Other";
	ASSERT(predator_init() == -ENODEV);
	ASSERT(g_mock.dev_refcount == 0 && g_mock.pdev_live == 0);

	mock_reset();
	g_mock.dmi_product = "Nitro AN16-71";
	ASSERT(predator_init() == -ENODEV);

	mock_reset();
	g_mock.dmi_vendor = NULL;
	ASSERT(predator_init() == -ENODEV);

	/* 2. Existing acer-wmi device must return -EBUSY and balance put_device */
	mock_reset();
	g_mock.existing_acer_wmi = true;
	ASSERT(predator_init() == -EBUSY);
	ASSERT(g_mock.dev_refcount == 0);

	/* 3. Missing WMI endpoints / bad init reply / platform errors unwind cleanly */
	mock_reset();
	g_mock.inject_skip_ep_mask = (1 << EP_GAMING);
	ASSERT(predator_init() == -ENODEV);
	ASSERT(g_mock.dev_refcount == 0 && g_mock.wmi_drivers_live == 0);

	mock_reset();
	g_mock.inject_skip_ep_mask = (1 << EP_EVENTS);
	ASSERT(predator_init() == -ENODEV);
	ASSERT(g_mock.dev_refcount == 0 && g_mock.wmi_drivers_live == 0);

	mock_reset();
	g_mock.inject_plat_drv_err = -ENOMEM;
	ASSERT(predator_init() == -ENOMEM);
	ASSERT(g_mock.dev_refcount == 0 && g_mock.wmi_drivers_live == 0 && g_mock.plat_drivers_live == 0);

	mock_reset();
	g_mock.inject_pdev_alloc_err = 1;
	ASSERT(predator_init() == -ENOMEM);
	ASSERT(g_mock.dev_refcount == 0 && g_mock.wmi_drivers_live == 0 && g_mock.plat_drivers_live == 0 && g_mock.pdev_live == 0);

	mock_reset();
	g_mock.inject_pdev_add_err = -EIO;
	ASSERT(predator_init() == -EIO);
	ASSERT(g_mock.dev_refcount == 0 && g_mock.wmi_drivers_live == 0 && g_mock.plat_drivers_live == 0 && g_mock.pdev_live == 0);

	mock_reset();
	g_mock.inject_hwmon_reg_err = -ENOMEM;
	ASSERT(predator_init() == -ENOMEM);
	ASSERT(g_mock.dev_refcount == 0 && g_mock.wmi_drivers_live == 0 && g_mock.plat_drivers_live == 0 && g_mock.pdev_live == 0);
	ASSERT(g_mock.sysfs_groups_created == g_mock.sysfs_groups_removed);
	ASSERT(g_mock.profile_removed == 1);

	/* 4. Full init -> sysfs/keyboard -> suspend -> resume -> exit */
	mock_reset();
	ASSERT(predator_init() == 0);
	ASSERT(g_mock.dev_refcount == 4 && g_mock.wmi_drivers_live == 2 && g_mock.plat_drivers_live == 1 && g_mock.pdev_live == 1);
	a = mock_find_attr("four_zoned_kb", "four_zone_mode");
	ASSERT(a != NULL);
	{
		ssize_t wret = -EBUSY, rret = -EBUSY;
		int tries;
		for (tries = 0; tries < 50 && wret == -EBUSY; tries++) {
			wret = a->store(&predator_state.platform->dev, a, "2,5,90,0,0,0,0\n", 15);
			if (wret == -EBUSY) {
				struct timespec ts = { .tv_nsec = 1000000 };
				nanosleep(&ts, NULL);
			}
		}
		ASSERT(wret == 15);
		for (tries = 0; tries < 50 && rret == -EBUSY; tries++) {
			rret = a->show(&predator_state.platform->dev, a, buf);
			if (rret == -EBUSY) {
				struct timespec ts = { .tv_nsec = 1000000 };
				nanosleep(&ts, NULL);
			}
		}
		ASSERT(rret > 0 && strcmp(buf, "2,5,90,0,0,0,0\n") == 0);
	}
	ASSERT(predator_suspend(&predator_state.platform->dev) == 0);
	ASSERT(predator_state.suspended == true);
	ASSERT(predator_resume(&predator_state.platform->dev) == 0);
	ASSERT(predator_state.suspended == false);
	predator_exit();
	ASSERT(g_mock.dev_refcount == 0 && g_mock.wmi_drivers_live == 0 && g_mock.plat_drivers_live == 0 && g_mock.pdev_live == 0);
	ASSERT(g_mock.sysfs_groups_created == g_mock.sysfs_groups_removed);
	ASSERT(atomic_load(&g_mock.alloc_count) == atomic_load(&g_mock.free_count));
}

int main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "--parity") == 0) {
		dump_policy_parity();
		return 0;
	}
	test_parsers_and_bounds();
	test_sysfs_and_fuzz();
	test_gaming_turbo_hysteresis_and_snapshots();
	test_resource_partial_failures();
	test_concurrency();
	test_driver_lifecycle();
	printf("C modular driver intensive tests passed (parsers, 2400x fuzz, sysfs, fault-injection, unwinding, concurrency, driver lifecycle)\n");
	return 0;
}
