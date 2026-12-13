/* SPDX-License-Identifier: GPL-2.0 */
/*
 * GED: the GPU extension device of MediaTek's graphics userspace.
 *
 * Copyright (C) 2026 The NyquistOS Project
 */

#ifndef _GED_H
#define _GED_H

#include <linux/list.h>
#include <linux/types.h>

#include "ged_ioctl.h"

/* What one opener of /proc/ged asks of the GPU's frequency */
struct ged_client {
	struct list_head node;
	int boost_level;	/* 0 to GED_BOOST_LEVEL_MAX */
	bool waiting;		/* a thread waits for the GPU */
};

/* ged_ge.c */
int ged_ge_alloc(const struct ged_ge_alloc_in *in, struct ged_ge_alloc_out *out);
int ged_ge_get(const struct ged_ge_get_in *in, struct ged_ge_get_out *out);
int ged_ge_set(const struct ged_ge_set_in *in, struct ged_error_out *out);
int ged_ge_info(const struct ged_ge_info_in *in, struct ged_ge_info_out *out);

/* ged_dvfs.c */
int ged_dvfs_init(void);
void ged_dvfs_exit(void);
void ged_dvfs_add_client(struct ged_client *client);
void ged_dvfs_remove_client(struct ged_client *client);
int ged_dvfs_set_boost(struct ged_client *client, int level);
void ged_dvfs_set_waiting(struct ged_client *client, bool waiting);
int ged_dvfs_event(enum ged_event event, bool on);
u64 ged_dvfs_query(enum ged_info type);

#endif /* _GED_H */
