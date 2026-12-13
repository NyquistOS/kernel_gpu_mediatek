// SPDX-License-Identifier: GPL-2.0
/*
 * GED: the GPU extension device of MediaTek's graphics userspace.
 *
 * MediaTek's libged.so reaches the kernel through ioctls on /proc/ged. On
 * this platform its users are gralloc, which keeps extra information about
 * graphics buffers in GED (GE) and names their dma-bufs, and the OpenGL ES
 * libraries, which tell GED about system events and about threads waiting
 * for the GPU. GED also runs MediaTek's GPU frequency policy, as a devfreq
 * governor for the GPU driver (ged_dvfs.c).
 *
 * Copyright (C) 2026 The NyquistOS Project
 */

#include <linux/compat.h>
#include <linux/dma-buf.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include "ged.h"

#define GED_PROC_NAME		"ged"

/* GE_GET and GE_SET move up to a whole region */
#define GE_MAX_WORDS		(GE_REGION_MAX_SIZE / sizeof(u32))

struct ged_call {
	unsigned int nr;
	void __user *in;
	size_t in_size;
	void __user *out;
	size_t out_size;
};

static int ged_dmabuf_set_name(const struct ged_dmabuf_set_name_in *in,
			       struct ged_error_out *out)
{
	char name[GED_DMABUF_NAME_LEN + 1];
	struct dma_buf *dmabuf;
	long ret;

	dmabuf = dma_buf_get(in->fd);
	if (IS_ERR(dmabuf)) {
		out->error = GED_ERROR_INVALID_PARAMS;
		return 0;
	}

	memcpy(name, in->name, GED_DMABUF_NAME_LEN);
	name[GED_DMABUF_NAME_LEN] = '\0';

	ret = dma_buf_set_name(dmabuf, name);
	out->error = ret ? GED_ERROR_OOM : GED_OK;

	dma_buf_put(dmabuf);

	return 0;
}

static int ged_gpu_hint(struct ged_client *client,
			const struct ged_gpu_hint_in *in,
			struct ged_gpu_hint_out *out)
{
	/*
	 * Hints 0 and 1 end and start a wait for the GPU. The others drive
	 * features of MediaTek's newer GPUs, which this one does not have.
	 */
	if (in->hint == 0 || in->hint == 1)
		ged_dvfs_set_waiting(client, in->hint);

	/*
	 * libged boosts the GPU while the thread waits by the levels these
	 * say; the policy itself keeps the frequency up meanwhile, as
	 * MediaTek's GED does by default.
	 */
	out->boost_flag = 0;
	out->boost_value = -1;
	out->error = GED_OK;

	return 0;
}

/* The exact sizes of the buffers of a command with fixed ones */
static bool ged_sizes_are(const struct ged_call *call, size_t in, size_t out)
{
	return call->in_size == in && call->out_size == out;
}

static int ged_check_sizes(const struct ged_call *call)
{
	switch (call->nr) {
	case GED_CMD_BOOST_GPU_FREQ:
		return ged_sizes_are(call, sizeof(struct ged_boost_in),
				     sizeof(struct ged_error_out));
	case GED_CMD_QUERY_INFO:
		return ged_sizes_are(call, sizeof(struct ged_query_info_in),
				     sizeof(struct ged_query_info_out));
	case GED_CMD_EVENT_NOTIFY:
		return ged_sizes_are(call, sizeof(struct ged_event_notify_in),
				     sizeof(struct ged_error_out));
	case GED_CMD_GPU_HINT_TO_CPU:
		return ged_sizes_are(call, sizeof(struct ged_gpu_hint_in),
				     sizeof(struct ged_gpu_hint_out));
	case GED_CMD_GE_ALLOC:
		return ged_sizes_are(call, sizeof(struct ged_ge_alloc_in),
				     sizeof(struct ged_ge_alloc_out));
	case GED_CMD_GE_GET:
		/* The output size depends on the input, checked later */
		return call->in_size == sizeof(struct ged_ge_get_in) &&
		       call->out_size > sizeof(struct ged_ge_get_out) &&
		       call->out_size <= struct_size_t(struct ged_ge_get_out,
						       data, GE_MAX_WORDS);
	case GED_CMD_GE_SET:
		return call->in_size > sizeof(struct ged_ge_set_in) &&
		       call->in_size <= struct_size_t(struct ged_ge_set_in,
						      data, GE_MAX_WORDS) &&
		       call->out_size == sizeof(struct ged_error_out);
	case GED_CMD_GE_INFO:
		return ged_sizes_are(call, sizeof(struct ged_ge_info_in),
				     sizeof(struct ged_ge_info_out));
	case GED_CMD_DMABUF_SET_NAME:
		return ged_sizes_are(call, sizeof(struct ged_dmabuf_set_name_in),
				     sizeof(struct ged_error_out));
	default:
		return false;
	}
}

static int ged_dispatch(struct ged_client *client, unsigned int nr,
			const void *in, size_t in_size, void *out,
			size_t out_size)
{
	const struct ged_ge_get_in *get_in = in;
	const struct ged_ge_set_in *set_in = in;
	const struct ged_event_notify_in *event = in;
	struct ged_query_info_out *query_out = out;
	struct ged_error_out *error_out = out;

	switch (nr) {
	case GED_CMD_BOOST_GPU_FREQ:
		error_out->error = ged_dvfs_set_boost(client,
				((const struct ged_boost_in *)in)->level);
		return 0;
	case GED_CMD_QUERY_INFO:
		query_out->value = ged_dvfs_query(
				((const struct ged_query_info_in *)in)->type);
		return 0;
	case GED_CMD_EVENT_NOTIFY:
		error_out->error = ged_dvfs_event(event->event, event->on);
		return 0;
	case GED_CMD_GPU_HINT_TO_CPU:
		return ged_gpu_hint(client, in, out);
	case GED_CMD_GE_ALLOC:
		return ged_ge_alloc(in, out);
	case GED_CMD_GE_GET:
		if (get_in->count <= 0 ||
		    out_size != struct_size_t(struct ged_ge_get_out, data,
					      get_in->count))
			return -EINVAL;
		return ged_ge_get(in, out);
	case GED_CMD_GE_SET:
		if (set_in->count <= 0 ||
		    in_size != struct_size(set_in, data, set_in->count))
			return -EINVAL;
		return ged_ge_set(in, out);
	case GED_CMD_GE_INFO:
		return ged_ge_info(in, out);
	case GED_CMD_DMABUF_SET_NAME:
		return ged_dmabuf_set_name(in, out);
	default:
		return -ENOTTY;
	}
}

static long ged_call(struct file *file, const struct ged_call *call)
{
	struct ged_client *client = file->private_data;
	void *in, *out;
	long ret;

	if (!ged_check_sizes(call))
		return -EINVAL;

	in = memdup_user(call->in, call->in_size);
	if (IS_ERR(in))
		return PTR_ERR(in);

	out = kzalloc(call->out_size, GFP_KERNEL);
	if (!out) {
		ret = -ENOMEM;
		goto out_in;
	}

	ret = ged_dispatch(client, call->nr, in, call->in_size, out,
			   call->out_size);
	if (!ret && copy_to_user(call->out, out, call->out_size))
		ret = -EFAULT;

	kfree(out);
out_in:
	kfree(in);

	return ret;
}

static long ged_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ged_package pkg;
	struct ged_call call;

	if (cmd != GED_IOCTL(_IOC_NR(cmd)))
		return -ENOTTY;

	if (copy_from_user(&pkg, (void __user *)arg, sizeof(pkg)))
		return -EFAULT;

	if (pkg.cmd != cmd || pkg.in_size < 0 || pkg.out_size < 0)
		return -EINVAL;

	call.nr = _IOC_NR(cmd);
	call.in = u64_to_user_ptr(pkg.in);
	call.in_size = pkg.in_size;
	call.out = u64_to_user_ptr(pkg.out);
	call.out_size = pkg.out_size;

	return ged_call(file, &call);
}

#ifdef CONFIG_COMPAT
static long ged_compat_ioctl(struct file *file, unsigned int cmd,
			     unsigned long arg)
{
	struct ged_package32 pkg;
	struct ged_call call;

	if (cmd != GED_IOCTL32(_IOC_NR(cmd)))
		return -ENOTTY;

	if (copy_from_user(&pkg, compat_ptr(arg), sizeof(pkg)))
		return -EFAULT;

	if (pkg.cmd != cmd || pkg.in_size < 0 || pkg.out_size < 0)
		return -EINVAL;

	call.nr = _IOC_NR(cmd);
	call.in = compat_ptr(pkg.in);
	call.in_size = pkg.in_size;
	call.out = compat_ptr(pkg.out);
	call.out_size = pkg.out_size;

	return ged_call(file, &call);
}
#endif

static int ged_open(struct inode *inode, struct file *file)
{
	struct ged_client *client;

	client = kzalloc(sizeof(*client), GFP_KERNEL);
	if (!client)
		return -ENOMEM;

	ged_dvfs_add_client(client);
	file->private_data = client;

	return 0;
}

/* What a process asked for ends when it closes /proc/ged */
static int ged_release(struct inode *inode, struct file *file)
{
	struct ged_client *client = file->private_data;

	ged_dvfs_remove_client(client);
	kfree(client);

	return 0;
}

static const struct proc_ops ged_proc_ops = {
	.proc_open = ged_open,
	.proc_release = ged_release,
	.proc_ioctl = ged_ioctl,
#ifdef CONFIG_COMPAT
	.proc_compat_ioctl = ged_compat_ioctl,
#endif
};

static int __init ged_init(void)
{
	int ret;

	ret = ged_dvfs_init();
	if (ret) {
		pr_err("ged: failed to add the devfreq governor: %d\n", ret);
		return ret;
	}

	if (!proc_create(GED_PROC_NAME, 0644, NULL, &ged_proc_ops)) {
		pr_err("ged: failed to create /proc/%s\n", GED_PROC_NAME);
		ged_dvfs_exit();
		return -ENOMEM;
	}

	return 0;
}
module_init(ged_init);

static void __exit ged_exit(void)
{
	remove_proc_entry(GED_PROC_NAME, NULL);
	ged_dvfs_exit();
}
module_exit(ged_exit);

MODULE_DESCRIPTION("MediaTek GPU extension device (GED)");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
