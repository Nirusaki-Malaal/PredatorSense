/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Internal declarations for the portable C fallback driver (Acer Predator PHN16-71).
 */
#ifndef PREDATOR_C_DRIVER_H
#define PREDATOR_C_DRIVER_H

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/dmi.h>
#include <linux/wmi.h>
#include <linux/platform_device.h>
#include <linux/platform_profile.h>
#include <linux/input.h>
#include <linux/input/sparse-keymap.h>
#include <linux/hwmon.h>
#include <linux/kthread.h>
#include <linux/timekeeping.h>
#include <linux/device/bus.h>
#include <linux/string.h>
#include <linux/ctype.h>
#include <linux/limits.h>
#include <linux/version.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
#include <linux/unaligned.h>
#else
#include <asm/unaligned.h>
#endif

#define DRIVER_VERSION "0.6.1"

enum predator_endpoint {
	EP_ACTION = 0,
	EP_GAMING = 1,
	EP_BATTERY = 2,
	EP_EVENTS = 3,
	EP_COUNT = 4,
};

#define MAX_POINTS 8
#define CURVE_INTERVAL_NS (5ULL * 1000000000ULL)
#define EVENT_QUEUE_SIZE 32

enum fan_mode {
	FAN_MODE_AUTO = 0,
	FAN_MODE_FIXED = 1,
	FAN_MODE_CURVE = 2,
};

enum curve_profile {
	CURVE_CONSERVATIVE = 0,
	CURVE_AGGRESSIVE = 1,
	CURVE_CUSTOM = 2,
};

struct curve_point {
	int temperature;
	int cpu;
	int gpu;
};

struct hysteresis {
	int last_temperature;
	int last_speed;
};

struct thermal_state {
	int cpu_fan_speed;
	int gpu_fan_speed;
	int thermal_profile;
	int backlight_timeout;
	int fan_mode;
	int fan_curve_profile;
	int custom_fan_curve_points;
	struct curve_point custom_fan_curve[MAX_POINTS];
};

struct keyboard_state {
	bool per_zone;
	u8 mode;
	u8 speed;
	u8 brightness;
	u8 direction;
	u8 red;
	u8 green;
	u8 blue;
	u64 colors[4];
	int zone_brightness;
};

struct predator_state {
	struct wmi_device *endpoints[EP_COUNT];
	bool ready;
	bool suspended;
	struct platform_device *platform;
	struct input_dev *input;
	struct device *profile_device;
	struct device *hwmon;
	u64 supported_sensors;
	u8 groups;
	enum fan_mode fan_mode;
	enum curve_profile curve_profile;
	struct curve_point curve_points[MAX_POINTS];
	size_t point_count;
	int cpu_speed;
	int gpu_speed;
	struct hysteresis cpu_hyst;
	struct hysteresis gpu_hyst;
	u8 maximum_profile;
	u8 previous_profile;
	u8 supported_profiles;
	bool has_current_profile;
	u8 current_profile;
	struct thermal_state power_states[2];
	struct keyboard_state keyboard;
	bool keyboard_valid;
};

extern bool cycle_gaming_thermal_profile;
extern struct mutex predator_state_lock;
extern struct predator_state predator_state;
extern atomic_t predator_ready;
extern atomic_t predator_initializing;
extern struct completion predator_wake;
extern unsigned long predator_profile_choices;
extern u64 predator_supported_sensors;

/* policy.c */
extern const struct curve_point predator_default_points[MAX_POINTS];
void predator_reset_hysteresis(struct predator_state *s);
void predator_thermal_state_init(struct thermal_state *ts, bool on_ac);
bool predator_valid_points(const struct curve_point *pts, size_t n);
int predator_custom_speed(int temp, bool cpu, const struct curve_point *pts, size_t n);
int predator_policy_fan_speed(int temp, bool cpu, enum curve_profile prof,
			      const struct curve_point *pts, size_t n);
int predator_hyst_apply(struct hysteresis *h, int temp, int target);
int predator_next_profile(u8 cur, bool on_ac, bool cycle, u8 maximum, u8 previous, u8 *out);
void predator_profile_choices_compute(u8 raw, unsigned long *choices, u8 *maximum, u8 *previous);
int predator_parse_u32(const char *s, size_t len, u32 *out);
int predator_parse_bool(const char *s, size_t len, bool *out);
int predator_parse_csv_u32(const char *s, size_t len, u32 *out, size_t count);
int predator_parse_effect(const char *s, size_t len, u8 out[16]);
int predator_parse_zones(const char *s, size_t len, u64 colors[4], u8 *brightness);
int predator_parse_curve_points(const char *s, size_t len, struct curve_point pts[MAX_POINTS],
				size_t *count_out);

/* transport.c */
void predator_queue_reset(void);
bool predator_queue_push(u64 val);
bool predator_queue_pop(u64 *out);
int predator_wmi_invoke(struct predator_state *s, int kind, u32 method,
			const void *in_buf, size_t in_len,
			struct wmi_buffer *out, size_t min_len);
int predator_wmi_procedure(struct predator_state *s, int kind, u32 method,
			   const void *in_buf, size_t in_len);
int predator_wmi_reply_u64(const struct wmi_buffer *out, u64 *val);
int predator_wmi_number64(struct predator_state *s, int kind, u32 method,
			  u64 in_val, u64 *out_val);
int predator_wmi_number32(struct predator_state *s, int kind, u32 method,
			  u32 in_val, u64 *out_val);
int predator_misc_get(struct predator_state *s, u8 setting, u8 *val);
int predator_misc_set(struct predator_state *s, u8 setting, u8 val);
int predator_system_info_get(struct predator_state *s, u32 cmd, u64 *out);

/* gaming.c */
bool predator_valid_profile_id(u8 p);
int predator_on_ac(struct predator_state *s, bool *ac);
int predator_write_fans(struct predator_state *s, int cpu, int gpu);
int predator_read_temperature(struct predator_state *s, u8 sensor, int *temp);
int predator_curve_tick(struct predator_state *s);
int predator_apply_fan_policy(struct predator_state *s);
int predator_get_profile(struct predator_state *s, u8 *profile);
int predator_set_profile(struct predator_state *s, u8 profile);
int predator_cycle_profile(struct predator_state *s);
int predator_battery_get(struct predator_state *s, bool calibration, bool *enabled);
int predator_battery_set(struct predator_state *s, bool calibration, bool enabled);
int predator_timeout_get(struct predator_state *s, bool *enabled);
int predator_timeout_set(struct predator_state *s, bool enabled);
int predator_usb_get(struct predator_state *s, u32 *val);
int predator_usb_set(struct predator_state *s, u32 val);
bool predator_keyboard_valid(const struct keyboard_state *kb);
int predator_keyboard_get(struct predator_state *s, struct keyboard_state *kb);
int predator_keyboard_set(struct predator_state *s, struct keyboard_state kb);
int predator_save_power_snapshot(struct predator_state *s, size_t idx);
int predator_restore_power_snapshot(struct predator_state *s, size_t idx);

/* sysfs.c */
int predator_sysfs_create(struct predator_state *s);
void predator_sysfs_remove(struct predator_state *s);

/* resources.c */
int predator_register_resources(struct predator_state *s);
void predator_unregister_resources(struct predator_state *s);
void predator_report_hotkey(struct predator_state *s, u32 scancode);

/* events.c */
int predator_handle_event(struct predator_state *s, u64 raw);
int predator_worker(void *arg);
void predator_notify(struct wmi_device *wdev, const struct wmi_buffer *data);

#endif /* PREDATOR_C_DRIVER_H */
