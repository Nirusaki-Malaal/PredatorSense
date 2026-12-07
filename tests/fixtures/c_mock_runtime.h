/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef PREDATOR_C_MOCK_RUNTIME_H
#define PREDATOR_C_MOCK_RUNTIME_H

#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <time.h>
#include <ctype.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;
typedef unsigned short umode_t;
typedef long ssize_t;

#define BIT(nr) (1UL << (nr))
#define BIT_ULL(nr) (1ULL << (nr))
#define PAGE_SIZE 4096
#ifndef U32_MAX
#define U32_MAX UINT32_MAX
#endif

#define READ_ONCE(x) (*(const volatile typeof(x) *)&(x))
#define WRITE_ONCE(x, val) do { *(volatile typeof(x) *)&(x) = (val); } while (0)

/* Unaligned helpers */
#define LINUX_VERSION_CODE 0x070300
#define KERNEL_VERSION(a, b, c) (((a) << 16) + ((b) << 8) + (c))

static inline u32 get_unaligned_le32(const void *p)
{
	const u8 *b = (const u8 *)p;
	return (u32)b[0] | ((u32)b[1] << 8) | ((u32)b[2] << 16) | ((u32)b[3] << 24);
}

static inline u64 get_unaligned_le64(const void *p)
{
	const u8 *b = (const u8 *)p;
	return (u64)b[0] | ((u64)b[1] << 8) | ((u64)b[2] << 16) | ((u64)b[3] << 24) |
	       ((u64)b[4] << 32) | ((u64)b[5] << 40) | ((u64)b[6] << 48) | ((u64)b[7] << 56);
}

static inline void put_unaligned_le32(u32 v, void *p)
{
	u8 *b = (u8 *)p;
	b[0] = (u8)v;
	b[1] = (u8)(v >> 8);
	b[2] = (u8)(v >> 16);
	b[3] = (u8)(v >> 24);
}

static inline void put_unaligned_le64(u64 v, void *p)
{
	u8 *b = (u8 *)p;
	b[0] = (u8)v;
	b[1] = (u8)(v >> 8);
	b[2] = (u8)(v >> 16);
	b[3] = (u8)(v >> 24);
	b[4] = (u8)(v >> 32);
	b[5] = (u8)(v >> 40);
	b[6] = (u8)(v >> 48);
	b[7] = (u8)(v >> 56);
}

static inline u64 be64_to_cpu(u64 v)
{
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	return __builtin_bswap64(v);
#else
	return v;
#endif
}

/* Error pointer helpers */
#define MAX_ERRNO 4095
#define ERR_PTR(err) ((void *)(intptr_t)(err))
#define PTR_ERR(ptr) ((long)(intptr_t)(ptr))
#define IS_ERR(ptr) ((unsigned long)(uintptr_t)(ptr) >= (unsigned long)(-(MAX_ERRNO)))

/* Atomics */
typedef _Atomic int atomic_t;
#define ATOMIC_INIT(i) (i)
static inline int atomic_read(const atomic_t *v) { return atomic_load_explicit((atomic_t *)v, memory_order_acquire); }
static inline void atomic_set(atomic_t *v, int i) { atomic_store_explicit(v, i, memory_order_release); }

/* Mutex */
struct mutex {
	pthread_mutex_t m;
};
#define DEFINE_MUTEX(name) struct mutex name = { .m = PTHREAD_MUTEX_INITIALIZER }
static inline void mutex_lock(struct mutex *lock) { pthread_mutex_lock(&lock->m); }
static inline int mutex_trylock(struct mutex *lock) { return pthread_mutex_trylock(&lock->m) == 0 ? 1 : 0; }
static inline void mutex_unlock(struct mutex *lock) { pthread_mutex_unlock(&lock->m); }

/* Spinlock */
typedef struct {
	pthread_mutex_t m;
} spinlock_t;
#define DEFINE_SPINLOCK(name) spinlock_t name = { .m = PTHREAD_MUTEX_INITIALIZER }
#define spin_lock_irqsave(lock, flags) do { (void)(flags); pthread_mutex_lock(&(lock)->m); } while (0)
#define spin_unlock_irqrestore(lock, flags) do { (void)(flags); pthread_mutex_unlock(&(lock)->m); } while (0)

/* Completion */
struct completion {
	pthread_mutex_t m;
	pthread_cond_t c;
	bool done_all;
	unsigned int count;
};
void init_completion(struct completion *x);
void complete(struct completion *x);
void complete_all(struct completion *x);
unsigned long wait_for_completion_timeout(struct completion *x, unsigned long timeout_jiffies);
static inline unsigned long msecs_to_jiffies(unsigned int m) { return m ? m : 1; }

/* Logging */
#define pr_info(fmt, ...) ((void)0)
#define pr_warn(fmt, ...) ((void)0)

/* Allocation */
void *mock_kmalloc(size_t sz);
void mock_kfree(const void *p);
#define kfree(p) mock_kfree(p)

/* Delays & time */
static inline void msleep(unsigned int msecs) { (void)msecs; }
u64 ktime_get_mono_fast_ns(void);

/* Kthread */
struct task_struct {
	pthread_t tid;
	_Atomic bool should_stop;
	int (*fn)(void *);
	void *arg;
};
struct task_struct *kthread_run(int (*threadfn)(void *data), void *data, const char *namefmt, ...);
bool kthread_should_stop(void);
int kthread_stop(struct task_struct *k);

/* Sysfs / Device */
struct kobject {
	int dummy;
};
struct device {
	struct kobject kobj;
	const char *name;
};
struct device_driver {
	const char *name;
	int probe_type;
	const struct dev_pm_ops *pm;
};
struct dev_pm_ops {
	int (*suspend)(struct device *dev);
	int (*freeze)(struct device *dev);
	int (*poweroff)(struct device *dev);
	int (*resume)(struct device *dev);
	int (*thaw)(struct device *dev);
	int (*restore)(struct device *dev);
};
struct platform_driver {
	struct device_driver driver;
};
struct platform_device {
	struct device dev;
};
#define PROBE_FORCE_SYNCHRONOUS 1
void get_device(struct device *dev);
void put_device(struct device *dev);
extern int platform_bus_type;
struct device *bus_find_device_by_name(int *bus, struct device *start, const char *name);
int platform_driver_register(struct platform_driver *drv);
void platform_driver_unregister(struct platform_driver *drv);
struct platform_device *platform_device_alloc(const char *name, int id);
int platform_device_add(struct platform_device *pdev);
void platform_device_put(struct platform_device *pdev);
void platform_device_unregister(struct platform_device *pdev);

#define DMI_SYS_VENDOR 0
#define DMI_PRODUCT_NAME 1
const char *dmi_get_system_info(int field);
struct attribute {
	const char *name;
	umode_t mode;
};
struct device_attribute {
	struct attribute attr;
	ssize_t (*show)(struct device *dev, struct device_attribute *attr, char *buf);
	ssize_t (*store)(struct device *dev, struct device_attribute *attr, const char *buf, size_t count);
};
#define __ATTR(_name, _mode, _show, _store) { \
	.attr = { .name = #_name, .mode = _mode }, \
	.show = _show, \
	.store = _store, \
}
struct attribute_group {
	const char *name;
	struct attribute **attrs;
};
int sysfs_create_group(struct kobject *kobj, const struct attribute_group *grp);
void sysfs_remove_group(struct kobject *kobj, const struct attribute_group *grp);
int sysfs_emit(char *buf, const char *fmt, ...);
int sysfs_emit_at(char *buf, int at, const char *fmt, ...);

/* WMI */
struct wmi_buffer {
	size_t length;
	void *data;
};
struct wmi_device {
	struct device dev;
	int kind_hint;
};
struct wmi_device_id {
	char guid_string[37];
	const void *context;
};
struct wmi_driver {
	struct device_driver driver;
	const struct wmi_device_id *id_table;
	size_t min_event_size;
	bool no_singleton;
	int (*probe)(struct wmi_device *wdev, const void *context);
	void (*remove)(struct wmi_device *wdev);
	void (*notify_new)(struct wmi_device *wdev, const struct wmi_buffer *data);
};
int wmi_driver_register(struct wmi_driver *drv);
void wmi_driver_unregister(struct wmi_driver *drv);
int wmidev_invoke_method(struct wmi_device *wdev, u8 instance, u32 method_id,
			 const struct wmi_buffer *in, struct wmi_buffer *out, size_t min_len);
int wmidev_invoke_procedure(struct wmi_device *wdev, u8 instance, u32 method_id,
			    const struct wmi_buffer *in);

/* Platform profile */
enum platform_profile_option {
	PLATFORM_PROFILE_LOW_POWER,
	PLATFORM_PROFILE_QUIET,
	PLATFORM_PROFILE_BALANCED,
	PLATFORM_PROFILE_BALANCED_PERFORMANCE,
	PLATFORM_PROFILE_PERFORMANCE,
};
struct platform_profile_ops {
	int (*probe)(void *drvdata, unsigned long *choices);
	int (*profile_get)(struct device *dev, enum platform_profile_option *profile);
	int (*profile_set)(struct device *dev, enum platform_profile_option profile);
};
struct device *platform_profile_register(struct device *dev, const char *name,
					 void *drvdata, const struct platform_profile_ops *ops);
void platform_profile_remove(struct device *dev);
void platform_profile_notify(struct device *dev);

/* Hwmon */
enum hwmon_sensor_types {
	hwmon_temp,
	hwmon_fan,
};
#define HWMON_T_INPUT BIT(0)
#define HWMON_F_INPUT BIT(0)
struct hwmon_channel_info {
	enum hwmon_sensor_types type;
	const u32 *config;
};
#define HWMON_CHANNEL_INFO(stype, ...) \
	(&(const struct hwmon_channel_info){ \
		.type = hwmon_##stype, \
		.config = (const u32[]){ __VA_ARGS__, 0 } \
	})
struct hwmon_ops {
	umode_t (*is_visible)(const void *drvdata, enum hwmon_sensor_types type, u32 attr, int channel);
	int (*read)(struct device *dev, enum hwmon_sensor_types type, u32 attr, int channel, long *val);
};
struct hwmon_chip_info {
	const struct hwmon_ops *ops;
	const struct hwmon_channel_info * const *info;
};
struct device *hwmon_device_register_with_info(struct device *dev, const char *name,
					       void *drvdata, const struct hwmon_chip_info *info,
					       void *extra);
void hwmon_device_unregister(struct device *dev);

/* Input / sparse keymap */
#define BUS_HOST 0x19
#define KE_END 0
#define KE_KEY 1
#define KE_IGNORE 4
#define KEY_POWER 116
#define KEY_MUTE 113
#define KEY_VOLUMEDOWN 114
#define KEY_VOLUMEUP 115
#define KEY_HELP 138
#define KEY_SLEEP 142
#define KEY_PROG1 148
#define KEY_PROG2 149
#define KEY_PROG3 202
#define KEY_PROG4 203
#define KEY_NEXTSONG 163
#define KEY_PLAYPAUSE 164
#define KEY_PREVIOUSSONG 165
#define KEY_STOP 128
#define KEY_BRIGHTNESSDOWN 224
#define KEY_BRIGHTNESSUP 225
#define KEY_KBDILLUMTOGGLE 228
#define KEY_SWITCHVIDEOMODE 227
#define KEY_WLAN 238
#define KEY_BLUETOOTH 237
#define KEY_UNKNOWN 240
#define KEY_TOUCHPAD_TOGGLE 530
#define KEY_TOUCHPAD_ON 531
#define KEY_TOUCHPAD_OFF 532

struct key_entry {
	int type;
	u32 code;
	union {
		u16 keycode;
	};
};
struct input_id {
	u16 bustype;
};
struct input_dev {
	const char *name;
	const char *phys;
	struct input_id id;
};
struct input_dev *input_allocate_device(void);
void input_free_device(struct input_dev *dev);
int input_register_device(struct input_dev *dev);
void input_unregister_device(struct input_dev *dev);
int sparse_keymap_setup(struct input_dev *dev, const struct key_entry *keymap,
			int (*setup)(struct input_dev *, struct key_entry *));
bool sparse_keymap_report_event(struct input_dev *dev, unsigned int code,
				unsigned int value, bool autorelease);

/* Unused module macros */
#define module_param(name, type, perm)
#define MODULE_PARM_DESC(name, desc)
#define MODULE_DEVICE_TABLE(type, name)
#define MODULE_LICENSE(x)
#define MODULE_AUTHOR(x)
#define MODULE_DESCRIPTION(x)
#define MODULE_VERSION(x)
#define __init
#define __exit
#define module_init(x)
#define module_exit(x)

/* Mock inspection/control API for tests */
struct mock_wmi_call {
	int kind;
	u32 method;
	u8 in_bytes[32];
	size_t in_len;
};

struct mock_hw_state {
	u8 supported_profiles_mask;
	u8 current_profile;
	bool on_ac;
	u64 supported_sensors;
	int cpu_temp;
	int gpu_temp;
	int sys_temp;
	int cpu_rpm;
	int gpu_rpm;
	bool boot_sound;
	bool backlight_timeout;
	u32 usb_charging;
	bool battery_limiter;
	bool battery_calibration;
	bool lcd_override;
	u8 kb_mode;
	u8 kb_speed;
	u8 kb_brightness;
	u8 kb_direction;
	u8 kb_r, kb_g, kb_b;
	u32 kb_zones[4];

	/* Fault injection */
	int inject_wmi_err;
	int inject_proc_err;
	int inject_cpu_temp_err;
	int inject_gpu_temp_err;
	bool inject_short_reply;
	bool inject_null_reply;
	bool inject_bad_status;
	bool inject_bad_kb_read;
	int inject_profile_reg_err;
	int inject_sysfs_err_group;
	int inject_hwmon_reg_err;
	int inject_input_alloc_err;
	int inject_keymap_err;
	int inject_input_reg_err;
	const char *dmi_vendor;
	const char *dmi_product;
	bool existing_acer_wmi;
	int inject_skip_ep_mask;
	int inject_plat_drv_err;
	int inject_pdev_alloc_err;
	int inject_pdev_add_err;
	int dev_refcount;
	int pdev_live;
	int wmi_drivers_live;
	int plat_drivers_live;

	/* Counters & logs */
	_Atomic int alloc_count;
	_Atomic int free_count;
	int profile_notify_count;
	int hotkey_count;
	u32 last_hotkey;
	int sysfs_groups_created;
	int sysfs_groups_removed;
	int input_freed;
	int input_unregistered;
	int hwmon_unregistered;
	int profile_removed;
	const struct attribute_group *registered_groups[4];
	int num_registered_groups;
	const struct platform_profile_ops *profile_ops;
	const struct hwmon_chip_info *hwmon_info;
	void *hwmon_drvdata;

	struct mock_wmi_call calls[256];
	int call_count;
};

extern struct mock_hw_state g_mock;
void mock_reset(void);
struct device_attribute *mock_find_attr(const char *group_name, const char *attr_name);

#endif
