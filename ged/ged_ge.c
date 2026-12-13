// SPDX-License-Identifier: GPL-2.0
/*
 * GE: extra information about graphics buffers, for MediaTek's gralloc.
 *
 * gralloc allocates a set of regions with GE_ALLOC and gets a file
 * descriptor for them, which it sends along with the buffer's handle, so
 * every process the buffer goes to can read and write the same regions.
 * A region's memory is allocated by its first write; reading a region that
 * was never written gives zeros. The regions are freed with the last
 * reference to the file. Each set has an identifier that is never reused.
 *
 * Copyright (C) 2026 The NyquistOS Project
 */

#include <linux/anon_inodes.h>
#include <linux/atomic.h>
#include <linux/err.h>
#include <linux/fcntl.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/mutex.h>
#include <linux/slab.h>

#include "ged.h"

struct ge_set {
	u64 id;
	unsigned int regions;
	/* Serialises reads and writes of the regions, and their allocation */
	struct mutex lock;
	u32 size[GE_REGIONS];
	u32 *data[GE_REGIONS];
};

static atomic64_t ge_next_id = ATOMIC64_INIT(0);

static int ge_release(struct inode *inode, struct file *file)
{
	struct ge_set *set = file->private_data;
	unsigned int i;

	for (i = 0; i < set->regions; i++)
		kfree(set->data[i]);
	mutex_destroy(&set->lock);
	kfree(set);

	return 0;
}

static const struct file_operations ge_fops = {
	.owner = THIS_MODULE,
	.release = ge_release,
};

int ged_ge_alloc(const struct ged_ge_alloc_in *in, struct ged_ge_alloc_out *out)
{
	struct ge_set *set;
	struct file *file;
	unsigned int i;
	int fd;

	out->fd = -1;

	if (in->regions <= 0 || in->regions > GE_REGIONS) {
		out->error = GED_ERROR_INVALID_PARAMS;
		return 0;
	}

	for (i = 0; i < in->regions; i++) {
		if (!in->region_sizes[i] ||
		    in->region_sizes[i] > GE_REGION_MAX_SIZE) {
			out->error = GED_ERROR_INVALID_PARAMS;
			return 0;
		}
	}

	set = kzalloc(sizeof(*set), GFP_KERNEL);
	if (!set) {
		out->error = GED_ERROR_OOM;
		return 0;
	}

	set->id = atomic64_inc_return(&ge_next_id);
	set->regions = in->regions;
	mutex_init(&set->lock);
	memcpy(set->size, in->region_sizes, set->regions * sizeof(u32));

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0) {
		out->error = GED_ERROR_FAIL;
		goto err_set;
	}

	file = anon_inode_getfile("gralloc_extra", &ge_fops, set, O_RDWR);
	if (IS_ERR(file)) {
		out->error = GED_ERROR_OOM;
		put_unused_fd(fd);
		goto err_set;
	}

	fd_install(fd, file);

	out->fd = fd;
	out->error = GED_OK;

	return 0;

err_set:
	mutex_destroy(&set->lock);
	kfree(set);
	return 0;
}

/*
 * The set behind a GE file descriptor, with a reference to its file, and
 * the region of it that the request covers.
 */
static int ge_lookup(int fd, int region, int offset, int count,
		     struct file **file, struct ge_set **set)
{
	struct ge_set *s;
	struct file *f;

	f = fget(fd);
	if (!f)
		return GED_ERROR_INVALID_PARAMS;

	if (f->f_op != &ge_fops) {
		fput(f);
		return GED_ERROR_INVALID_PARAMS;
	}

	s = f->private_data;

	/* A region past those allocated is one this gralloc does not know */
	if (region >= 0 && region >= s->regions) {
		fput(f);
		return GED_ERROR_VENDOR_NOT_SUPPORT;
	}

	if (region < 0 || offset < 0 || count <= 0 ||
	    (u64)offset + count > s->size[region] / sizeof(u32)) {
		fput(f);
		return GED_ERROR_INVALID_PARAMS;
	}

	*file = f;
	*set = s;

	return GED_OK;
}

int ged_ge_get(const struct ged_ge_get_in *in, struct ged_ge_get_out *out)
{
	struct ge_set *set;
	struct file *file;

	out->error = ge_lookup(in->fd, in->region, in->offset, in->count,
			       &file, &set);
	if (out->error)
		return 0;

	mutex_lock(&set->lock);
	if (set->data[in->region])
		memcpy(out->data, set->data[in->region] + in->offset,
		       in->count * sizeof(u32));
	else
		memset(out->data, 0, in->count * sizeof(u32));
	mutex_unlock(&set->lock);

	fput(file);

	return 0;
}

int ged_ge_set(const struct ged_ge_set_in *in, struct ged_error_out *out)
{
	struct ge_set *set;
	struct file *file;
	u32 *data;

	out->error = ge_lookup(in->fd, in->region, in->offset, in->count,
			       &file, &set);
	if (out->error)
		return 0;

	mutex_lock(&set->lock);
	data = set->data[in->region];
	if (!data) {
		data = kzalloc(set->size[in->region], GFP_KERNEL);
		set->data[in->region] = data;
	}
	if (data)
		memcpy(data + in->offset, in->data, in->count * sizeof(u32));
	else
		out->error = GED_ERROR_OOM;
	mutex_unlock(&set->lock);

	fput(file);

	return 0;
}

int ged_ge_info(const struct ged_ge_info_in *in, struct ged_ge_info_out *out)
{
	struct ge_set *set;
	struct file *file;

	file = fget(in->fd);
	if (!file) {
		out->error = GED_ERROR_INVALID_PARAMS;
		return 0;
	}

	if (file->f_op != &ge_fops) {
		out->error = GED_ERROR_INVALID_PARAMS;
		fput(file);
		return 0;
	}

	set = file->private_data;
	out->id = set->id;
	out->error = GED_OK;

	fput(file);

	return 0;
}
