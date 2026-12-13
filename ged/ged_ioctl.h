/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The ioctl interface of /proc/ged, as MediaTek's libged.so uses it.
 *
 * Every call is _IOWR('g', command, package): the package points to an
 * input and an output buffer, whose layout depends on the command. The
 * driver writes the whole output buffer back on success. Errors of the
 * command itself are reported in the output buffer (enum ged_error);
 * the ioctl fails only for a malformed call.
 *
 * Copyright (C) 2026 The NyquistOS Project
 */

#ifndef _GED_IOCTL_H
#define _GED_IOCTL_H

#include <linux/build_bug.h>
#include <linux/ioctl.h>
#include <linux/stddef.h>
#include <linux/types.h>

struct ged_package {
	__u32 cmd;		/* the ioctl number */
	__s32 size;		/* the size of this package */
	__u64 in;		/* user pointer */
	__s32 in_size;
	__u32 pad0;
	__u64 out;		/* user pointer */
	__s32 out_size;
	__u32 pad1;
};
static_assert(sizeof(struct ged_package) == 40);

/* The same, from 32-bit processes */
struct ged_package32 {
	__u32 cmd;
	__s32 size;
	__u32 in;
	__s32 in_size;
	__u32 out;
	__s32 out_size;
};
static_assert(sizeof(struct ged_package32) == 24);

#define GED_MAGIC			'g'
#define GED_IOCTL(nr)			_IOWR(GED_MAGIC, nr, struct ged_package)
#define GED_IOCTL32(nr)			_IOWR(GED_MAGIC, nr, struct ged_package32)

/* The commands that MediaTek's userspace uses on this platform */
#define GED_CMD_BOOST_GPU_FREQ		3
#define GED_CMD_QUERY_INFO		5
#define GED_CMD_EVENT_NOTIFY		9
#define GED_CMD_GPU_HINT_TO_CPU		13
#define GED_CMD_GE_ALLOC		100
#define GED_CMD_GE_GET			101
#define GED_CMD_GE_SET			102
#define GED_CMD_GE_INFO			105
#define GED_CMD_DMABUF_SET_NAME		107

enum ged_error {
	GED_OK				= 0,
	GED_ERROR_FAIL			= 1,
	GED_ERROR_OOM			= 2,
	GED_ERROR_INVALID_PARAMS	= 7,
	GED_ERROR_VENDOR_NOT_SUPPORT	= 9,
};

/*
 * BOOST_GPU_FREQ: keep the GPU at least this many operating points above
 * the lowest one, up to GED_BOOST_LEVEL_MAX (0: no boost).
 */
#define GED_BOOST_LEVEL_MAX		100

struct ged_boost_in {
	__s32 level;
};

struct ged_error_out {
	__s32 error;
};

/* QUERY_INFO: one value, chosen by type */
enum ged_info {
	GED_INFO_LOADING		= 0,	/* percent */
	GED_INFO_IDLE			= 1,	/* percent */
	GED_INFO_BLOCKING		= 2,	/* percent */
	GED_INFO_PRE_FREQ		= 3,	/* kHz */
	GED_INFO_PRE_FREQ_IDX		= 4,
	GED_INFO_CUR_FREQ		= 5,	/* kHz */
	GED_INFO_CUR_FREQ_IDX		= 6,
	GED_INFO_MAX_FREQ_IDX		= 7,
	GED_INFO_MAX_FREQ_IDX_FREQ	= 8,	/* kHz */
	GED_INFO_MIN_FREQ_IDX		= 9,
	GED_INFO_MIN_FREQ_IDX_FREQ	= 10,	/* kHz */
	GED_INFO_EVENT_STATUS		= 13,
	GED_INFO_EVENT_DEBUG_STATUS	= 14,
};

struct ged_query_info_in {
	__s32 type;
};

struct ged_query_info_out {
	__u64 value;
};

/* EVENT_NOTIFY: a system event starts or ends */
enum ged_event {
	GED_EVENT_DEBUG_CLEAR		= 0,
	GED_EVENT_FORCE_ON		= 1,
	GED_EVENT_FORCE_OFF		= 2,
	GED_EVENT_TOUCH			= 3,
	GED_EVENT_THERMAL		= 4,
	GED_EVENT_WFD			= 5,
	GED_EVENT_MHL			= 6,
	GED_EVENT_GAS			= 7,
	GED_EVENT_LOW_POWER_MODE	= 8,
	GED_EVENT_MHL4K_VID		= 9,
	GED_EVENT_VR			= 10,
	GED_EVENT_BOOST_HOST		= 11,
	GED_EVENT_VILTE_VID		= 12,
	GED_EVENT_LOW_LATENCY_MODE	= 13,
	GED_EVENT_DHWC			= 14,
};

struct ged_event_notify_in {
	__s32 event;
	__u8 on;
	__u8 pad[3];
};

/*
 * GPU_HINT_TO_CPU: hint 1 when a thread starts waiting for the GPU (as in
 * glFinish() or glReadPixels()), 0 when it is done. The output says how
 * libged boosts the GPU meanwhile: by boost_value levels if it is not -1,
 * else by boost_flag levels if that is not -1, else fully.
 */
struct ged_gpu_hint_in {
	__s32 bridge_fd;
	__s32 tid;
	__s32 hint;
};

struct ged_gpu_hint_out {
	__s32 error;
	__s32 boost_flag;
	__s32 boost_value;
};

/*
 * GE: gralloc's extra buffer information, in GE_REGIONS regions of up to
 * GE_REGION_MAX_SIZE bytes each, kept by the kernel for a file descriptor
 * that gralloc passes along with the buffer.
 */
#define GE_REGIONS			22
#define GE_REGION_MAX_SIZE		8192

struct ged_ge_alloc_in {
	__s32 regions;
	__u32 region_sizes[GE_REGIONS];
};

struct ged_ge_alloc_out {
	__s32 fd;
	__s32 error;
};

/* GE_GET and GE_SET: offsets and sizes count 32-bit words */
struct ged_ge_get_in {
	__s32 fd;
	__s32 region;
	__s32 offset;
	__s32 count;
};

struct ged_ge_get_out {
	__s32 error;
	__u32 data[];
};

struct ged_ge_set_in {
	__s32 fd;
	__s32 region;
	__s32 offset;
	__s32 count;
	__u32 data[];
};

struct ged_ge_info_in {
	__s32 fd;
};

struct ged_ge_info_out {
	__u64 id;
	__s32 error;
	__u32 pad;
};
static_assert(sizeof(struct ged_ge_info_out) == 16);

/* DMABUF_SET_NAME: name a dma-buf, as DMA_BUF_SET_NAME does */
#define GED_DMABUF_NAME_LEN		48

struct ged_dmabuf_set_name_in {
	__s32 fd;
	char name[GED_DMABUF_NAME_LEN];
};
static_assert(sizeof(struct ged_dmabuf_set_name_in) == 52);

#endif /* _GED_IOCTL_H */
