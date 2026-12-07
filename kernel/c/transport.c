// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * WMI transport primitives and bounded event ring buffer.
 */
#include "predator.h"

static DEFINE_SPINLOCK(queue_lock);
static u64 event_ring[EVENT_QUEUE_SIZE];
static unsigned int queue_head;
static unsigned int queue_tail;
static unsigned int queue_count;

void predator_queue_reset(void)
{
	unsigned long flags;

	spin_lock_irqsave(&queue_lock, flags);
	queue_head = 0;
	queue_tail = 0;
	queue_count = 0;
	spin_unlock_irqrestore(&queue_lock, flags);
}

bool predator_queue_push(u64 val)
{
	unsigned long flags;
	bool ok = false;

	spin_lock_irqsave(&queue_lock, flags);
	if (queue_count < EVENT_QUEUE_SIZE) {
		event_ring[queue_tail] = val;
		queue_tail = (queue_tail + 1) % EVENT_QUEUE_SIZE;
		queue_count++;
		ok = true;
	}
	spin_unlock_irqrestore(&queue_lock, flags);
	return ok;
}

bool predator_queue_pop(u64 *out)
{
	unsigned long flags;
	bool ok = false;

	spin_lock_irqsave(&queue_lock, flags);
	if (queue_count > 0) {
		*out = event_ring[queue_head];
		queue_head = (queue_head + 1) % EVENT_QUEUE_SIZE;
		queue_count--;
		ok = true;
	}
	spin_unlock_irqrestore(&queue_lock, flags);
	return ok;
}

int predator_wmi_invoke(struct predator_state *s, int kind, u32 method,
			const void *in_buf, size_t in_len,
			struct wmi_buffer *out, size_t min_len)
{
	struct wmi_device *dev;
	struct wmi_buffer input = {
		.length = in_len,
		.data = (void *)in_buf,
	};
	int ret;

	if (kind < 0 || kind >= EP_COUNT)
		return -EINVAL;
	dev = s->endpoints[kind];
	if (!dev)
		return -ENODEV;

	out->length = 0;
	out->data = NULL;
	ret = wmidev_invoke_method(dev, 0, method, &input, out, min_len);
	if (ret < 0) {
		kfree(out->data);
		out->data = NULL;
		return ret;
	}
	if (!out->data || out->length < min_len) {
		kfree(out->data);
		out->data = NULL;
		return -EIO;
	}
	return 0;
}

int predator_wmi_procedure(struct predator_state *s, int kind, u32 method,
			   const void *in_buf, size_t in_len)
{
	struct wmi_device *dev;
	struct wmi_buffer input = {
		.length = in_len,
		.data = (void *)in_buf,
	};

	if (kind < 0 || kind >= EP_COUNT)
		return -EINVAL;
	dev = s->endpoints[kind];
	if (!dev)
		return -ENODEV;

	return wmidev_invoke_procedure(dev, 0, method, &input);
}

int predator_wmi_reply_u64(const struct wmi_buffer *out, u64 *val)
{
	if (!out->data || out->length < 4)
		return -EIO;
	if (out->length >= 8)
		*val = get_unaligned_le64(out->data);
	else
		*val = (u64)get_unaligned_le32(out->data);
	return 0;
}

int predator_wmi_number64(struct predator_state *s, int kind, u32 method,
			  u64 in_val, u64 *out_val)
{
	struct wmi_buffer out;
	u8 le[8];
	int ret;

	put_unaligned_le64(in_val, le);
	ret = predator_wmi_invoke(s, kind, method, le, sizeof(le), &out, 4);
	if (ret < 0)
		return ret;
	ret = predator_wmi_reply_u64(&out, out_val);
	kfree(out.data);
	return ret;
}

int predator_wmi_number32(struct predator_state *s, int kind, u32 method,
			  u32 in_val, u64 *out_val)
{
	struct wmi_buffer out;
	u8 le[4];
	int ret;

	put_unaligned_le32(in_val, le);
	ret = predator_wmi_invoke(s, kind, method, le, sizeof(le), &out, 4);
	if (ret < 0)
		return ret;
	ret = predator_wmi_reply_u64(&out, out_val);
	kfree(out.data);
	return ret;
}

int predator_misc_get(struct predator_state *s, u8 setting, u8 *val)
{
	u64 res;
	int ret = predator_wmi_number32(s, EP_GAMING, 23, setting, &res);

	if (ret < 0)
		return ret;
	if ((res & 0xff) != 0)
		return -EIO;
	*val = (u8)(res >> 8);
	return 0;
}

int predator_misc_set(struct predator_state *s, u8 setting, u8 val)
{
	u64 res;
	u64 arg = (u64)setting | ((u64)val << 8);
	int ret = predator_wmi_number64(s, EP_GAMING, 22, arg, &res);

	if (ret < 0)
		return ret;
	if ((res & 0xff) != 0)
		return -EIO;
	return 0;
}

int predator_system_info_get(struct predator_state *s, u32 cmd, u64 *out)
{
	u64 res;
	int ret = predator_wmi_number64(s, EP_GAMING, 5, cmd, &res);

	if (ret < 0)
		return ret;
	if ((res & 0xff) != 0)
		return -EIO;
	*out = res;
	return 0;
}
