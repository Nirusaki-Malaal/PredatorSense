// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * WMI event dispatching and background curve worker thread.
 */
#include "predator.h"

int predator_handle_event(struct predator_state *s, u64 raw)
{
	u8 b[8];

	put_unaligned_le64(raw, b);
	switch (b[0]) {
	case 1:
		predator_report_hotkey(s, b[1]);
		return 0;
	case 7:
		if (b[1] == 4 || b[1] == 5)
			return predator_cycle_profile(s);
		return 0;
	case 8:
		if (b[1] <= 1) {
			int ret = predator_save_power_snapshot(s, 1 - b[1]);

			if (ret < 0)
				return ret;
			return predator_restore_power_snapshot(s, b[1]);
		}
		return 0;
	case 11:
		if (b[1] <= 1)
			return predator_battery_set(s, true, b[1] != 0);
		return 0;
	default:
		return 0;
	}
}

int predator_worker(void *arg)
{
	u64 last_curve = 0;

	while (!kthread_should_stop()) {
		unsigned int delay_ms = 5000;

		if (mutex_trylock(&predator_state_lock)) {
			if (predator_state.ready && !predator_state.suspended) {
				u64 ev;
				int i;

				for (i = 0; i < 32 && predator_queue_pop(&ev); i++) {
					int ret = predator_handle_event(&predator_state, ev);

					if (ret < 0)
						pr_warn("PHN16-71 event failed: %d\n", ret);
				}
				{
					u64 now = ktime_get_mono_fast_ns();

					if (now - last_curve >= CURVE_INTERVAL_NS) {
						int ret;

						last_curve = now;
						ret = predator_curve_tick(&predator_state);
						if (ret < 0)
							pr_warn("Fan curve failed: %d\n", ret);
					}
				}
			}
			mutex_unlock(&predator_state_lock);
		} else {
			delay_ms = 1;
		}
		wait_for_completion_timeout(&predator_wake, msecs_to_jiffies(delay_ms));
	}
	return 0;
}

void predator_notify(struct wmi_device *wdev, const struct wmi_buffer *data)
{
	u64 val;

	if (!data || !data->data || data->length < 8)
		return;
	val = get_unaligned_le64(data->data);
	if (predator_queue_push(val))
		complete(&predator_wake);
	else
		pr_warn("PHN16-71 event queue full\n");
}
