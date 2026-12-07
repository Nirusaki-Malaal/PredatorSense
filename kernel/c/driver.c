// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Module entry point, DMI guard, WMI/platform registration, and suspend/resume.
 */
#include "predator.h"

bool cycle_gaming_thermal_profile = true;
module_param(cycle_gaming_thermal_profile, bool, 0644);
MODULE_PARM_DESC(cycle_gaming_thermal_profile, "Cycle profiles with the physical mode key");

DEFINE_MUTEX(predator_state_lock);
struct predator_state predator_state;
atomic_t predator_ready = ATOMIC_INIT(0);
atomic_t predator_initializing = ATOMIC_INIT(1);
struct completion predator_wake;
unsigned long predator_profile_choices;
u64 predator_supported_sensors;

static struct task_struct *worker_task;
static bool methods_registered;
static bool events_registered;
static bool platform_registered;

static void state_init(struct predator_state *s)
{
	memset(s, 0, sizeof(*s));
	s->fan_mode = FAN_MODE_AUTO;
	s->curve_profile = CURVE_CONSERVATIVE;
	memcpy(s->curve_points, predator_default_points, sizeof(predator_default_points));
	s->point_count = 5;
	predator_reset_hysteresis(s);
	s->maximum_profile = 5;
	s->previous_profile = 1;
	predator_thermal_state_init(&s->power_states[0], false);
	predator_thermal_state_init(&s->power_states[1], true);
	s->keyboard.brightness = 100;
	s->keyboard.zone_brightness = 100;
}

static int predator_wmi_probe(struct wmi_device *wdev, const void *context)
{
	uintptr_t idx = (uintptr_t)context;
	int ret = 0;

	if (idx == 0 || idx > EP_COUNT)
		return -EINVAL;
	idx--;

	mutex_lock(&predator_state_lock);
	if (predator_state.endpoints[idx]) {
		mutex_unlock(&predator_state_lock);
		return -EBUSY;
	}
	get_device(&wdev->dev);
	predator_state.endpoints[idx] = wdev;

	if (!atomic_read(&predator_initializing) && predator_state.platform &&
	    !predator_state.ready &&
	    predator_state.endpoints[EP_ACTION] && predator_state.endpoints[EP_GAMING] &&
	    predator_state.endpoints[EP_BATTERY] && predator_state.endpoints[EP_EVENTS]) {
		ret = predator_register_resources(&predator_state);
		if (ret < 0) {
			predator_unregister_resources(&predator_state);
			pr_warn("PHN16-71 registration failed: %d\n", ret);
			ret = 0;
		} else {
			predator_state.ready = true;
			atomic_set(&predator_ready, 1);
		}
	}
	mutex_unlock(&predator_state_lock);
	return ret;
}

static void predator_wmi_remove(struct wmi_device *wdev)
{
	int i;

	atomic_set(&predator_ready, 0);
	mutex_lock(&predator_state_lock);
	if (predator_state.ready)
		predator_unregister_resources(&predator_state);
	for (i = 0; i < EP_COUNT; i++) {
		if (predator_state.endpoints[i] == wdev) {
			predator_state.endpoints[i] = NULL;
			put_device(&wdev->dev);
			break;
		}
	}
	mutex_unlock(&predator_state_lock);
}

static const struct wmi_device_id method_ids[] = {
	{ "61EF69EA-865C-4BC3-A502-A0DEBA0CB531", (const void *)(uintptr_t)(EP_ACTION + 1) },
	{ "7A4DDFE7-5B5D-40B4-8595-4408E0CC7F56", (const void *)(uintptr_t)(EP_GAMING + 1) },
	{ "79772EC5-04B1-4BFD-843C-61E7F77B6CC9", (const void *)(uintptr_t)(EP_BATTERY + 1) },
	{}
};

static const struct wmi_device_id event_ids[] = {
	{ "676AA15E-6A47-4D9F-A2CC-1E6D18D14026", (const void *)(uintptr_t)(EP_EVENTS + 1) },
	{}
};
MODULE_DEVICE_TABLE(wmi, event_ids);

static struct wmi_driver method_driver = {
	.driver = {
		.name = "predator-phn16-methods",
		.probe_type = PROBE_FORCE_SYNCHRONOUS,
	},
	.id_table = method_ids,
	.no_singleton = true,
	.probe = predator_wmi_probe,
	.remove = predator_wmi_remove,
};

static struct wmi_driver event_driver = {
	.driver = {
		.name = "predator-phn16-events",
		.probe_type = PROBE_FORCE_SYNCHRONOUS,
	},
	.id_table = event_ids,
	.min_event_size = 8,
	.no_singleton = true,
	.probe = predator_wmi_probe,
	.remove = predator_wmi_remove,
	.notify_new = predator_notify,
};

static int predator_suspend(struct device *dev)
{
	mutex_lock(&predator_state_lock);
	predator_state.suspended = true;
	mutex_unlock(&predator_state_lock);
	return 0;
}

static int predator_resume(struct device *dev)
{
	u8 cur;
	int ret;

	mutex_lock(&predator_state_lock);
	predator_state.suspended = false;
	if (predator_misc_get(&predator_state, 11, &cur) == 0 && predator_valid_profile_id(cur)) {
		predator_state.current_profile = cur;
		predator_state.has_current_profile = true;
	} else {
		predator_state.has_current_profile = false;
	}
	ret = predator_apply_fan_policy(&predator_state);
	if (ret == 0 && predator_state.keyboard_valid)
		ret = predator_keyboard_set(&predator_state, predator_state.keyboard);
	mutex_unlock(&predator_state_lock);
	return ret;
}

static const struct dev_pm_ops predator_pm_ops = {
	.suspend = predator_suspend,
	.freeze = predator_suspend,
	.poweroff = predator_suspend,
	.resume = predator_resume,
	.thaw = predator_resume,
	.restore = predator_resume,
};

static struct platform_driver predator_platform_driver = {
	.driver = {
		.name = "acer-wmi",
		.pm = &predator_pm_ops,
	},
};

static void predator_cleanup(void)
{
	struct platform_device *pdev;

	atomic_set(&predator_ready, 0);
	atomic_set(&predator_initializing, 1);
	if (events_registered) {
		wmi_driver_unregister(&event_driver);
		events_registered = false;
	}
	complete_all(&predator_wake);
	if (worker_task) {
		kthread_stop(worker_task);
		worker_task = NULL;
	}
	mutex_lock(&predator_state_lock);
	if (predator_state.platform)
		predator_unregister_resources(&predator_state);
	pdev = predator_state.platform;
	predator_state.platform = NULL;
	mutex_unlock(&predator_state_lock);

	if (pdev)
		platform_device_unregister(pdev);
	if (platform_registered) {
		platform_driver_unregister(&predator_platform_driver);
		platform_registered = false;
	}
	if (methods_registered) {
		wmi_driver_unregister(&method_driver);
		methods_registered = false;
	}
}

static int __init predator_init(void)
{
	const char *vendor = dmi_get_system_info(DMI_SYS_VENDOR);
	const char *product = dmi_get_system_info(DMI_PRODUCT_NAME);
	struct device *existing;
	struct platform_device *pdev;
	int ret, i;
	static const u8 init_cmds[2][8] = {
		{ 1, 255, 255, 255, 255, 0x10, 0x10, 0 },
		{ 1, 255, 255, 255, 255, 1, 1, 0 },
	};

	if (!vendor || !product || strcmp(vendor, "Acer") != 0 ||
	    strcmp(product, "Predator PHN16-71") != 0)
		return -ENODEV;

	existing = bus_find_device_by_name(&platform_bus_type, NULL, "acer-wmi");
	if (existing) {
		put_device(existing);
		return -EBUSY;
	}

	state_init(&predator_state);
	predator_queue_reset();
	init_completion(&predator_wake);

	ret = wmi_driver_register(&method_driver);
	if (ret < 0)
		return ret;
	methods_registered = true;

	mutex_lock(&predator_state_lock);
	if (!predator_state.endpoints[EP_ACTION] || !predator_state.endpoints[EP_GAMING] ||
	    !predator_state.endpoints[EP_BATTERY]) {
		mutex_unlock(&predator_state_lock);
		ret = -ENODEV;
		goto err;
	}
	for (i = 0; i < 2; i++) {
		struct wmi_buffer out;
		const u8 *b;

		ret = predator_wmi_invoke(&predator_state, EP_ACTION, 1,
					  init_cmds[i], 8, &out, 4);
		if (ret < 0) {
			mutex_unlock(&predator_state_lock);
			goto err;
		}
		b = out.data;
		if (b[0] != 0 || b[1] != 0) {
			kfree(out.data);
			mutex_unlock(&predator_state_lock);
			ret = -EIO;
			goto err;
		}
		kfree(out.data);
	}
	mutex_unlock(&predator_state_lock);

	ret = wmi_driver_register(&event_driver);
	if (ret < 0)
		goto err;
	events_registered = true;

	mutex_lock(&predator_state_lock);
	if (!predator_state.endpoints[EP_EVENTS]) {
		mutex_unlock(&predator_state_lock);
		ret = -ENODEV;
		goto err;
	}
	mutex_unlock(&predator_state_lock);

	ret = platform_driver_register(&predator_platform_driver);
	if (ret < 0)
		goto err;
	platform_registered = true;

	pdev = platform_device_alloc("acer-wmi", -1);
	if (!pdev) {
		ret = -ENOMEM;
		goto err;
	}
	ret = platform_device_add(pdev);
	if (ret < 0) {
		platform_device_put(pdev);
		goto err;
	}

	mutex_lock(&predator_state_lock);
	predator_state.platform = pdev;
	ret = predator_register_resources(&predator_state);
	if (ret == 0) {
		predator_state.ready = true;
		atomic_set(&predator_ready, 1);
	}
	mutex_unlock(&predator_state_lock);
	if (ret < 0)
		goto err;

	atomic_set(&predator_initializing, 0);
	worker_task = kthread_run(predator_worker, NULL, "predator-events");
	if (IS_ERR(worker_task)) {
		ret = PTR_ERR(worker_task);
		worker_task = NULL;
		goto err;
	}

	pr_info("PHN16-71 driver registered (C fallback)\n");
	return 0;

err:
	predator_cleanup();
	return ret;
}

static void __exit predator_exit(void)
{
	predator_cleanup();
}

module_init(predator_init);
module_exit(predator_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Nirusaki");
MODULE_DESCRIPTION("Predator PHN16-71 driver (C fallback)");
MODULE_VERSION(DRIVER_VERSION);
