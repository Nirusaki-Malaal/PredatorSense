/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "c_mock_runtime.h"

struct mock_hw_state g_mock;
static pthread_mutex_t mock_lock = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local bool tls_should_stop;

void mock_reset(void)
{
	pthread_mutex_lock(&mock_lock);
	memset(&g_mock, 0, sizeof(g_mock));
	g_mock.dmi_vendor = "Acer";
	g_mock.dmi_product = "Predator PHN16-71";
	g_mock.supported_profiles_mask = 0x73; /* bits 0,1,4,5,6 */
	g_mock.current_profile = 1;
	g_mock.on_ac = true;
	g_mock.supported_sensors = BIT_ULL(0) | BIT_ULL(1) | BIT_ULL(2) | BIT_ULL(5) | BIT_ULL(9);
	g_mock.cpu_temp = 65;
	g_mock.gpu_temp = 60;
	g_mock.sys_temp = 45;
	g_mock.cpu_rpm = 2200;
	g_mock.gpu_rpm = 2100;
	g_mock.backlight_timeout = true;
	g_mock.kb_brightness = 100;
	g_mock.kb_zones[0] = 0xff0000;
	g_mock.kb_zones[1] = 0x00ff00;
	g_mock.kb_zones[2] = 0x0000ff;
	g_mock.kb_zones[3] = 0xffffff;
	pthread_mutex_unlock(&mock_lock);
}

void *mock_kmalloc(size_t sz)
{
	void *p = malloc(sz ? sz : 1);
	if (p)
		atomic_fetch_add(&g_mock.alloc_count, 1);
	return p;
}

void mock_kfree(const void *p)
{
	if (!p)
		return;
	atomic_fetch_add(&g_mock.free_count, 1);
	free((void *)p);
}

void init_completion(struct completion *x)
{
	pthread_mutex_init(&x->m, NULL);
	pthread_cond_init(&x->c, NULL);
	x->done_all = false;
	x->count = 0;
}

void complete(struct completion *x)
{
	pthread_mutex_lock(&x->m);
	x->count++;
	pthread_cond_signal(&x->c);
	pthread_mutex_unlock(&x->m);
}

void complete_all(struct completion *x)
{
	pthread_mutex_lock(&x->m);
	x->done_all = true;
	pthread_cond_broadcast(&x->c);
	pthread_mutex_unlock(&x->m);
}

unsigned long wait_for_completion_timeout(struct completion *x, unsigned long timeout_ms)
{
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
	ts.tv_sec += (time_t)(timeout_ms / 1000) + ts.tv_nsec / 1000000000L;
	ts.tv_nsec %= 1000000000L;

	pthread_mutex_lock(&x->m);
	while (!x->done_all && x->count == 0) {
		if (pthread_cond_timedwait(&x->c, &x->m, &ts) == ETIMEDOUT)
			break;
	}
	if (x->count > 0 && !x->done_all)
		x->count--;
	pthread_mutex_unlock(&x->m);
	return 1;
}

u64 ktime_get_mono_fast_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (u64)ts.tv_sec * 1000000000ULL + (u64)ts.tv_nsec;
}

struct kthread_wrap {
	struct task_struct *task;
};

static void *kthread_trampoline(void *arg)
{
	struct task_struct *k = (struct task_struct *)arg;
	tls_should_stop = false;
	k->fn(k->arg);
	return NULL;
}

static struct task_struct *active_task;

struct task_struct *kthread_run(int (*threadfn)(void *data), void *data, const char *namefmt, ...)
{
	struct task_struct *k = calloc(1, sizeof(*k));
	(void)namefmt;
	if (!k)
		return ERR_PTR(-ENOMEM);
	k->fn = threadfn;
	k->arg = data;
	atomic_store(&k->should_stop, false);
	active_task = k;
	if (pthread_create(&k->tid, NULL, kthread_trampoline, k) != 0) {
		free(k);
		active_task = NULL;
		return ERR_PTR(-ENOMEM);
	}
	return k;
}

bool kthread_should_stop(void)
{
	return active_task ? atomic_load(&active_task->should_stop) : tls_should_stop;
}

int kthread_stop(struct task_struct *k)
{
	atomic_store(&k->should_stop, true);
	pthread_join(k->tid, NULL);
	active_task = NULL;
	free(k);
	return 0;
}

int sysfs_create_group(struct kobject *kobj, const struct attribute_group *grp)
{
	int err = 0;
	(void)kobj;
	pthread_mutex_lock(&mock_lock);
	if (g_mock.inject_sysfs_err_group &&
	    g_mock.sysfs_groups_created + 1 == g_mock.inject_sysfs_err_group) {
		err = -ENOMEM;
	} else {
		g_mock.sysfs_groups_created++;
		if (g_mock.num_registered_groups < 4)
			g_mock.registered_groups[g_mock.num_registered_groups++] = grp;
	}
	pthread_mutex_unlock(&mock_lock);
	return err;
}

void sysfs_remove_group(struct kobject *kobj, const struct attribute_group *grp)
{
	(void)kobj;
	(void)grp;
	pthread_mutex_lock(&mock_lock);
	g_mock.sysfs_groups_removed++;
	pthread_mutex_unlock(&mock_lock);
}

int sysfs_emit(char *buf, const char *fmt, ...)
{
	va_list ap;
	int n;
	va_start(ap, fmt);
	n = vsnprintf(buf, PAGE_SIZE, fmt, ap);
	va_end(ap);
	return n < 0 ? 0 : (n >= PAGE_SIZE ? PAGE_SIZE - 1 : n);
}

int sysfs_emit_at(char *buf, int at, const char *fmt, ...)
{
	va_list ap;
	int n;
	if (at < 0 || at >= PAGE_SIZE)
		return 0;
	va_start(ap, fmt);
	n = vsnprintf(buf + at, (size_t)(PAGE_SIZE - at), fmt, ap);
	va_end(ap);
	if (n < 0)
		return 0;
	if (at + n >= PAGE_SIZE)
		return PAGE_SIZE - 1 - at;
	return n;
}

struct device_attribute *mock_find_attr(const char *group_name, const char *attr_name)
{
	int g;
	for (g = 0; g < g_mock.num_registered_groups; g++) {
		const struct attribute_group *grp = g_mock.registered_groups[g];
		int i;
		if (!grp || strcmp(grp->name, group_name) != 0)
			continue;
		for (i = 0; grp->attrs[i]; i++) {
			if (strcmp(grp->attrs[i]->name, attr_name) == 0)
				return (struct device_attribute *)grp->attrs[i];
		}
	}
	return NULL;
}

static void record_call(int kind, u32 method, const struct wmi_buffer *in)
{
	if (g_mock.call_count < 256) {
		struct mock_wmi_call *c = &g_mock.calls[g_mock.call_count++];
		c->kind = kind;
		c->method = method;
		c->in_len = in->length < 32 ? in->length : 32;
		if (in->data && c->in_len)
			memcpy(c->in_bytes, in->data, c->in_len);
	}
}

int wmidev_invoke_procedure(struct wmi_device *wdev, u8 instance, u32 method_id,
			    const struct wmi_buffer *in)
{
	int err;
	(void)instance;
	pthread_mutex_lock(&mock_lock);
	record_call(wdev->kind_hint, method_id, in);
	err = g_mock.inject_proc_err;
	pthread_mutex_unlock(&mock_lock);
	return err;
}

int wmidev_invoke_method(struct wmi_device *wdev, u8 instance, u32 method_id,
			 const struct wmi_buffer *in, struct wmi_buffer *out, size_t min_len)
{
	u8 *buf;
	u64 in64 = 0;
	u32 in32 = 0;
	size_t alloc_len = 16;
	int kind = wdev->kind_hint;
	(void)instance;
	(void)min_len;

	pthread_mutex_lock(&mock_lock);
	record_call(kind, method_id, in);

	if (g_mock.inject_wmi_err < 0) {
		int err = g_mock.inject_wmi_err;
		/* Still simulate Linux WMI allocating nothing or freeing cleanly */
		pthread_mutex_unlock(&mock_lock);
		return err;
	}
	if (g_mock.inject_null_reply) {
		out->data = NULL;
		out->length = 0;
		pthread_mutex_unlock(&mock_lock);
		return 0;
	}
	if (in->data && in->length >= 8)
		in64 = get_unaligned_le64(in->data);
	if (in->data && in->length >= 4)
		in32 = get_unaligned_le32(in->data);

	buf = mock_kmalloc(alloc_len);
	memset(buf, 0, alloc_len);

	if (kind == 0 /* EP_ACTION */) {
		if (method_id == 2 && in64 == 0x88401ULL) {
			put_unaligned_le64(g_mock.backlight_timeout ? 0x1e0000080000ULL : 0x80000ULL, buf);
		} else if (method_id == 1 && (in64 == 0x1e0000088402ULL || in64 == 0x88402ULL)) {
			g_mock.backlight_timeout = (in64 == 0x1e0000088402ULL);
		} else if (method_id == 2 && in64 == 4) {
			u64 raw = 663296;
			if (g_mock.usb_charging == 10) raw = 659200;
			else if (g_mock.usb_charging == 20) raw = 1314560;
			else if (g_mock.usb_charging == 30) raw = 1969920;
			put_unaligned_le64(raw, buf);
		} else if (method_id == 1) {
			if (in64 == 663300) g_mock.usb_charging = 0;
			else if (in64 == 659204) g_mock.usb_charging = 10;
			else if (in64 == 1314564) g_mock.usb_charging = 20;
			else if (in64 == 1969924) g_mock.usb_charging = 30;
		}
	} else if (kind == 1 /* EP_GAMING */) {
		if (method_id == 23 && in32 == 10) {
			put_unaligned_le64((u64)g_mock.supported_profiles_mask << 8, buf);
		} else if (method_id == 23 && in32 == 11) {
			put_unaligned_le64((u64)g_mock.current_profile << 8, buf);
		} else if (method_id == 23 && in32 == 6) {
			put_unaligned_le64(g_mock.boot_sound ? 0x100 : 0, buf);
		} else if (method_id == 22) {
			u8 setting = (u8)(in64 & 0xff);
			u8 val = (u8)((in64 >> 8) & 0xff);
			if (setting == 11)
				g_mock.current_profile = val;
			else if (setting == 6)
				g_mock.boot_sound = (val != 0);
			if (g_mock.inject_bad_status)
				buf[0] = 1;
		} else if (method_id == 5 && in64 == 2) {
			put_unaligned_le64(g_mock.on_ac ? 1 : 0, buf);
		} else if (method_id == 5 && in64 == 0) {
			put_unaligned_le64(g_mock.supported_sensors << 24, buf);
		} else if (method_id == 5 && (in64 & 0xff) == 1) {
			u8 sensor = (u8)((in64 >> 8) & 0xff);
			int reading = 0;
			if (sensor == 1) {
				if (g_mock.inject_cpu_temp_err) buf[0] = 1;
				else reading = g_mock.cpu_temp;
			} else if (sensor == 10) {
				if (g_mock.inject_gpu_temp_err) buf[0] = 1;
				else reading = g_mock.gpu_temp;
			} else if (sensor == 3) {
				reading = g_mock.sys_temp;
			} else if (sensor == 2) {
				reading = g_mock.cpu_rpm;
			} else if (sensor == 6) {
				reading = g_mock.gpu_rpm;
			}
			put_unaligned_le64((u64)(reading & 0xffff) << 8, buf + 0);
			if ((sensor == 1 && g_mock.inject_cpu_temp_err) ||
			    (sensor == 10 && g_mock.inject_gpu_temp_err))
				buf[0] = 1;
		} else if (method_id == 3 && in64 == 0) {
			put_unaligned_le64(g_mock.lcd_override ? 0x1000001000000ULL : 0x1000000ULL, buf);
		} else if (method_id == 1) {
			g_mock.lcd_override = (in64 == 0x1000000000010ULL);
		} else if (method_id == 21) {
			buf[0] = g_mock.inject_bad_kb_read ? 1 : 0;
			buf[1] = g_mock.kb_mode;
			buf[2] = g_mock.kb_speed;
			buf[3] = g_mock.kb_brightness;
			buf[5] = g_mock.kb_direction;
			buf[6] = g_mock.kb_r;
			buf[7] = g_mock.kb_g;
			buf[8] = g_mock.kb_b;
		} else if (method_id == 20 && in->data && in->length >= 8) {
			const u8 *req = (const u8 *)in->data;
			g_mock.kb_mode = req[0];
			g_mock.kb_speed = req[1];
			g_mock.kb_brightness = req[2];
			g_mock.kb_direction = req[4];
			g_mock.kb_r = req[5];
			g_mock.kb_g = req[6];
			g_mock.kb_b = req[7];
			if (g_mock.inject_bad_status)
				buf[0] = 1;
		} else if (method_id == 7) {
			int idx = (in64 == 1) ? 0 : (in64 == 2) ? 1 : (in64 == 4) ? 2 : 3;
			u64 val = ((u64)g_mock.kb_zones[idx]) << 32;
			put_unaligned_le64(be64_to_cpu(val), buf);
		}
	} else if (kind == 2 /* EP_BATTERY */) {
		if (method_id == 20) {
			buf[3] = g_mock.battery_limiter ? 1 : 0;
			buf[4] = g_mock.battery_calibration ? 1 : 0;
		} else if (method_id == 21 && in->data && in->length >= 3) {
			const u8 *req = (const u8 *)in->data;
			if (req[1] == 1) g_mock.battery_limiter = (req[2] != 0);
			else if (req[1] == 2) g_mock.battery_calibration = (req[2] != 0);
			if (g_mock.inject_bad_status)
				buf[0] = 1;
		}
	}

	if (g_mock.inject_bad_status && kind == 1 && method_id != 22 && method_id != 20)
		buf[0] = 1;

	out->data = buf;
	out->length = g_mock.inject_short_reply ? 1 : alloc_len;
	pthread_mutex_unlock(&mock_lock);
	return 0;
}

static struct device mock_profile_dev = { .name = "mock-profile" };
static struct device mock_hwmon_dev = { .name = "mock-hwmon" };

struct device *platform_profile_register(struct device *dev, const char *name,
					 void *drvdata, const struct platform_profile_ops *ops)
{
	(void)dev;
	(void)name;
	(void)drvdata;
	if (g_mock.inject_profile_reg_err < 0)
		return ERR_PTR(g_mock.inject_profile_reg_err);
	g_mock.profile_ops = ops;
	return &mock_profile_dev;
}

void platform_profile_remove(struct device *dev)
{
	(void)dev;
	g_mock.profile_removed++;
}

void platform_profile_notify(struct device *dev)
{
	(void)dev;
	pthread_mutex_lock(&mock_lock);
	g_mock.profile_notify_count++;
	pthread_mutex_unlock(&mock_lock);
}

struct device *hwmon_device_register_with_info(struct device *dev, const char *name,
					       void *drvdata, const struct hwmon_chip_info *info,
					       void *extra)
{
	(void)dev;
	(void)name;
	(void)extra;
	if (g_mock.inject_hwmon_reg_err < 0)
		return ERR_PTR(g_mock.inject_hwmon_reg_err);
	g_mock.hwmon_info = info;
	g_mock.hwmon_drvdata = drvdata;
	return &mock_hwmon_dev;
}

void hwmon_device_unregister(struct device *dev)
{
	(void)dev;
	g_mock.hwmon_unregistered++;
}

struct input_dev *input_allocate_device(void)
{
	if (g_mock.inject_input_alloc_err)
		return NULL;
	return calloc(1, sizeof(struct input_dev));
}

void input_free_device(struct input_dev *dev)
{
	g_mock.input_freed++;
	free(dev);
}

int input_register_device(struct input_dev *dev)
{
	(void)dev;
	return g_mock.inject_input_reg_err;
}

void input_unregister_device(struct input_dev *dev)
{
	g_mock.input_unregistered++;
	free(dev);
}

int sparse_keymap_setup(struct input_dev *dev, const struct key_entry *keymap,
			int (*setup)(struct input_dev *, struct key_entry *))
{
	(void)dev;
	(void)keymap;
	(void)setup;
	return g_mock.inject_keymap_err;
}

bool sparse_keymap_report_event(struct input_dev *dev, unsigned int code,
				unsigned int value, bool autorelease)
{
	(void)dev;
	(void)value;
	(void)autorelease;
	pthread_mutex_lock(&mock_lock);
	g_mock.hotkey_count++;
	g_mock.last_hotkey = code;
	pthread_mutex_unlock(&mock_lock);
	return true;
}

int platform_bus_type;
static struct device mock_existing_acer_dev = { .name = "acer-wmi" };
static struct wmi_device mock_wmi_devs[4];

void get_device(struct device *dev)
{
	(void)dev;
	pthread_mutex_lock(&mock_lock);
	g_mock.dev_refcount++;
	pthread_mutex_unlock(&mock_lock);
}

void put_device(struct device *dev)
{
	(void)dev;
	pthread_mutex_lock(&mock_lock);
	g_mock.dev_refcount--;
	pthread_mutex_unlock(&mock_lock);
}

struct device *bus_find_device_by_name(int *bus, struct device *start, const char *name)
{
	(void)bus;
	(void)start;
	(void)name;
	if (g_mock.existing_acer_wmi) {
		get_device(&mock_existing_acer_dev);
		return &mock_existing_acer_dev;
	}
	return NULL;
}

const char *dmi_get_system_info(int field)
{
	if (field == DMI_SYS_VENDOR)
		return g_mock.dmi_vendor;
	if (field == DMI_PRODUCT_NAME)
		return g_mock.dmi_product;
	return NULL;
}

int wmi_driver_register(struct wmi_driver *drv)
{
	const struct wmi_device_id *id;

	g_mock.wmi_drivers_live++;
	for (id = drv->id_table; id && id->guid_string[0]; id++) {
		uintptr_t idx = (uintptr_t)id->context;
		if (idx > 0 && idx <= 4) {
			if (g_mock.inject_skip_ep_mask & (1 << (idx - 1)))
				continue;
			mock_wmi_devs[idx - 1].kind_hint = (int)(idx - 1);
			if (drv->probe) {
				int ret = drv->probe(&mock_wmi_devs[idx - 1], id->context);
				if (ret < 0)
					return ret;
			}
		}
	}
	return 0;
}

void wmi_driver_unregister(struct wmi_driver *drv)
{
	const struct wmi_device_id *id;

	for (id = drv->id_table; id && id->guid_string[0]; id++) {
		uintptr_t idx = (uintptr_t)id->context;
		if (idx > 0 && idx <= 4) {
			if (g_mock.inject_skip_ep_mask & (1 << (idx - 1)))
				continue;
			if (drv->remove)
				drv->remove(&mock_wmi_devs[idx - 1]);
		}
	}
	g_mock.wmi_drivers_live--;
}

int platform_driver_register(struct platform_driver *drv)
{
	(void)drv;
	if (g_mock.inject_plat_drv_err < 0)
		return g_mock.inject_plat_drv_err;
	g_mock.plat_drivers_live++;
	return 0;
}

void platform_driver_unregister(struct platform_driver *drv)
{
	(void)drv;
	g_mock.plat_drivers_live--;
}

struct platform_device *platform_device_alloc(const char *name, int id)
{
	struct platform_device *pdev;
	(void)id;
	if (g_mock.inject_pdev_alloc_err)
		return NULL;
	pdev = calloc(1, sizeof(*pdev));
	if (pdev) {
		pdev->dev.name = name;
		g_mock.pdev_live++;
	}
	return pdev;
}

int platform_device_add(struct platform_device *pdev)
{
	(void)pdev;
	return g_mock.inject_pdev_add_err;
}

void platform_device_put(struct platform_device *pdev)
{
	if (pdev) {
		g_mock.pdev_live--;
		free(pdev);
	}
}

void platform_device_unregister(struct platform_device *pdev)
{
	platform_device_put(pdev);
}
