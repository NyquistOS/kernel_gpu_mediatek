// SPDX-License-Identifier: GPL-2.0
/*
 * GED's GPU frequency policy, as a devfreq governor ("mtk-ged").
 *
 * The GPU driver registers the GPU with devfreq: it provides the operating
 * points, sets them, and reports how busy the GPU was. This governor picks
 * the operating point the way MediaTek's GED does on the MT6765 when it has
 * no frame timing from the graphics stack (its loading-based policy, timer
 * driven):
 *
 * - every polling period, it takes the share of the time the GPU was busy;
 * - at each operating point, it keeps a margin of 30% of headroom: it moves
 *   up one point when the load reaches 70%, and down one when the load would
 *   stay below 70% at the next lower point. The thresholds are bounded by an
 *   ultra-high load of 95%, which moves up three points, and an ultra-low one
 *   of 20%, below which it always moves down;
 * - userspace can keep the GPU a number of operating points above the lowest
 *   one (BOOST_GPU_FREQ), for as long as it keeps /proc/ged open;
 * - while a thread waits for the GPU (GPU_HINT_TO_CPU), it never lowers the
 *   frequency, and it reevaluates the load every millisecond.
 *
 * devfreq applies the minimum and maximum frequencies that userspace and
 * the thermal framework request on top of that.
 *
 * Copyright (C) 2026 The NyquistOS Project
 */

#include <linux/devfreq.h>
#include <linux/hrtimer.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/units.h>
#include <linux/workqueue.h>

#include "governor.h"

#include "ged.h"

#define GED_GOVERNOR_NAME	"mtk-ged"

/* Headroom kept at each operating point, in percent of the time */
#define GED_MARGIN		30
#define GED_LOAD_ULTRA_HIGH	95
#define GED_LOAD_ULTRA_LOW	20

/* Operating points to move by */
#define GED_STEP_ULTRA_UP	3
#define GED_STEP_UP		1
#define GED_STEP_DOWN		1

/* How often the load is reevaluated while a thread waits for the GPU */
#define GED_WAIT_PERIOD_NS	NSEC_PER_MSEC

/* Event status bits, for QUERY_INFO */
#define GED_STATUS_TOUCH		BIT(0)
#define GED_STATUS_THERMAL		BIT(1)
#define GED_STATUS_WFD			BIT(2)
#define GED_STATUS_MHL			BIT(3)
#define GED_STATUS_GAS			BIT(4)
#define GED_STATUS_LOW_POWER_MODE	BIT(5)
#define GED_STATUS_MHL4K_VID		BIT(6)
#define GED_STATUS_VR			BIT(8)
#define GED_STATUS_VILTE_VID		BIT(9)
#define GED_STATUS_LOW_LATENCY_MODE	BIT(13)
#define GED_STATUS_DHWC			BIT(14)

#define GED_DEBUG_STATUS_FORCE_ON	BIT(0)
#define GED_DEBUG_STATUS_FORCE_OFF	BIT(1)

static struct {
	/* Serialises the clients, the device and the event status */
	struct mutex lock;
	struct list_head clients;
	struct devfreq *devfreq;
	bool suspended;

	/* What the clients ask for, read by the governor */
	int boost_level;
	unsigned int waiting;

	struct hrtimer wait_timer;
	struct work_struct wait_work;
	struct notifier_block transition_nb;

	/* For QUERY_INFO */
	unsigned int load;
	unsigned long freq;
	unsigned long prev_freq;
	u32 event_status;
	u32 event_debug_status;
} ged;

static bool ged_table_ascending(struct devfreq *df)
{
	return df->freq_table[0] < df->freq_table[df->max_state - 1];
}

/* The frequency of an operating point, ranked from 0, the lowest */
static unsigned long ged_rank_freq(struct devfreq *df, unsigned int rank)
{
	if (ged_table_ascending(df))
		return df->freq_table[rank];

	return df->freq_table[df->max_state - 1 - rank];
}

/* The rank of the lowest operating point at or above a frequency */
static unsigned int ged_freq_rank(struct devfreq *df, unsigned long freq)
{
	unsigned int rank;

	for (rank = 0; rank < df->max_state - 1; rank++)
		if (ged_rank_freq(df, rank) >= freq)
			break;

	return rank;
}

/*
 * The load at or below which the GPU moves down from an operating point:
 * the one at which the next lower point would be busy 100 - GED_MARGIN
 * percent of the time. The lowest point uses that of the second lowest.
 */
static unsigned int ged_down_threshold(struct devfreq *df, unsigned int rank)
{
	unsigned int lower;

	if (df->max_state < 2)
		return 0;

	rank = max(rank, 1U);
	lower = div64_u64((u64)(100 - GED_MARGIN) * ged_rank_freq(df, rank - 1),
			  ged_rank_freq(df, rank));

	return max_t(unsigned int, lower, GED_LOAD_ULTRA_LOW);
}

static int ged_get_target_freq(struct devfreq *df, unsigned long *freq)
{
	struct devfreq_dev_status *stat = &df->last_status;
	unsigned int up = min(100 - GED_MARGIN, GED_LOAD_ULTRA_HIGH);
	unsigned int cur, top, load, boost;
	int rank, err;

	cur = ged_freq_rank(df, df->previous_freq);
	*freq = df->previous_freq;

	/* Without a new sample of the load, keep the operating point */
	err = devfreq_update_stats(df);
	if (err || !stat->total_time)
		return 0;

	load = min_t(u64, div64_u64(100 * stat->busy_time, stat->total_time),
		     100);
	WRITE_ONCE(ged.load, load);

	rank = cur;
	if (load >= GED_LOAD_ULTRA_HIGH)
		rank += GED_STEP_ULTRA_UP;
	else if (load < GED_LOAD_ULTRA_LOW)
		rank -= GED_STEP_DOWN;
	else if (load >= up)
		rank += GED_STEP_UP;
	else if (load <= ged_down_threshold(df, cur))
		rank -= GED_STEP_DOWN;

	/* While a thread waits for the GPU, do not slow it down */
	if (READ_ONCE(ged.waiting) && rank < (int)cur)
		rank = cur;

	top = df->max_state - 1;
	rank = clamp(rank, 0, (int)top);

	boost = min_t(unsigned int, READ_ONCE(ged.boost_level), top);
	rank = max_t(int, rank, boost);

	*freq = ged_rank_freq(df, rank);

	return 0;
}

/* Reevaluate the operating point now. Called with ged.lock held. */
static void ged_update_locked(void)
{
	struct devfreq *df = ged.devfreq;
	int err;

	lockdep_assert_held(&ged.lock);

	if (!df || ged.suspended)
		return;

	mutex_lock(&df->lock);
	err = update_devfreq(df);
	mutex_unlock(&df->lock);

	if (err)
		dev_err(&df->dev, "failed to update the frequency: %d\n", err);
}

static void ged_wait_work(struct work_struct *work)
{
	mutex_lock(&ged.lock);
	if (ged.waiting)
		ged_update_locked();
	mutex_unlock(&ged.lock);
}

static enum hrtimer_restart ged_wait_timer(struct hrtimer *timer)
{
	queue_work(system_highpri_wq, &ged.wait_work);
	hrtimer_forward_now(timer, ns_to_ktime(GED_WAIT_PERIOD_NS));

	return HRTIMER_RESTART;
}

/* Start or stop reevaluating every millisecond. Called with ged.lock held. */
static void ged_wait_timer_update_locked(void)
{
	lockdep_assert_held(&ged.lock);

	if (ged.waiting && ged.devfreq && !ged.suspended) {
		if (!hrtimer_active(&ged.wait_timer))
			hrtimer_start(&ged.wait_timer,
				      ns_to_ktime(GED_WAIT_PERIOD_NS),
				      HRTIMER_MODE_REL);
	} else {
		hrtimer_cancel(&ged.wait_timer);
	}
}

static int ged_transition(struct notifier_block *nb, unsigned long event,
			  void *data)
{
	struct devfreq_freqs *freqs = data;

	if (event == DEVFREQ_POSTCHANGE && freqs->new != freqs->old) {
		WRITE_ONCE(ged.prev_freq, freqs->old);
		WRITE_ONCE(ged.freq, freqs->new);
	}

	return NOTIFY_OK;
}

static int ged_start(struct devfreq *df)
{
	int ret;

	if (!df->max_state || !df->freq_table)
		return -EINVAL;

	mutex_lock(&ged.lock);

	/* GED governs one GPU */
	if (ged.devfreq) {
		mutex_unlock(&ged.lock);
		return -EBUSY;
	}

	ret = devfreq_register_notifier(df, &ged.transition_nb,
					DEVFREQ_TRANSITION_NOTIFIER);
	if (ret) {
		mutex_unlock(&ged.lock);
		return ret;
	}

	ged.devfreq = df;
	ged.suspended = false;
	ged.freq = df->previous_freq;
	ged.prev_freq = df->previous_freq;

	devfreq_monitor_start(df);

	ged_wait_timer_update_locked();

	mutex_unlock(&ged.lock);

	return 0;
}

static void ged_stop(struct devfreq *df)
{
	mutex_lock(&ged.lock);
	if (ged.devfreq != df) {
		mutex_unlock(&ged.lock);
		return;
	}
	ged.devfreq = NULL;
	ged_wait_timer_update_locked();
	mutex_unlock(&ged.lock);

	cancel_work_sync(&ged.wait_work);
	devfreq_monitor_stop(df);
	devfreq_unregister_notifier(df, &ged.transition_nb,
				    DEVFREQ_TRANSITION_NOTIFIER);
}

static void ged_suspend(struct devfreq *df)
{
	mutex_lock(&ged.lock);
	ged.suspended = true;
	ged_wait_timer_update_locked();
	mutex_unlock(&ged.lock);

	cancel_work_sync(&ged.wait_work);
	devfreq_monitor_suspend(df);
}

static void ged_resume(struct devfreq *df)
{
	devfreq_monitor_resume(df);

	mutex_lock(&ged.lock);
	ged.suspended = false;
	ged_wait_timer_update_locked();
	/* Apply what was asked for while the GPU was suspended */
	if (ged.boost_level || ged.waiting)
		ged_update_locked();
	mutex_unlock(&ged.lock);
}

static int ged_event_handler(struct devfreq *df, unsigned int event,
			     void *data)
{
	switch (event) {
	case DEVFREQ_GOV_START:
		return ged_start(df);
	case DEVFREQ_GOV_STOP:
		ged_stop(df);
		break;
	case DEVFREQ_GOV_UPDATE_INTERVAL:
		devfreq_update_interval(df, data);
		break;
	case DEVFREQ_GOV_SUSPEND:
		ged_suspend(df);
		break;
	case DEVFREQ_GOV_RESUME:
		ged_resume(df);
		break;
	}

	return 0;
}

static struct devfreq_governor ged_governor = {
	.name = GED_GOVERNOR_NAME,
	.attrs = DEVFREQ_GOV_ATTR_POLLING_INTERVAL | DEVFREQ_GOV_ATTR_TIMER,
	.get_target_freq = ged_get_target_freq,
	.event_handler = ged_event_handler,
};

/* Recompute what the clients ask for. Called with ged.lock held. */
static void ged_clients_update_locked(void)
{
	struct ged_client *client;
	unsigned int waiting = 0;
	int boost = 0;

	lockdep_assert_held(&ged.lock);

	list_for_each_entry(client, &ged.clients, node) {
		boost = max(boost, client->boost_level);
		waiting += client->waiting;
	}

	if (boost == ged.boost_level && waiting == ged.waiting)
		return;

	WRITE_ONCE(ged.boost_level, boost);
	WRITE_ONCE(ged.waiting, waiting);

	ged_wait_timer_update_locked();
	ged_update_locked();
}

void ged_dvfs_add_client(struct ged_client *client)
{
	mutex_lock(&ged.lock);
	list_add_tail(&client->node, &ged.clients);
	mutex_unlock(&ged.lock);
}

void ged_dvfs_remove_client(struct ged_client *client)
{
	mutex_lock(&ged.lock);
	list_del(&client->node);
	ged_clients_update_locked();
	mutex_unlock(&ged.lock);
}

int ged_dvfs_set_boost(struct ged_client *client, int level)
{
	if (level < 0 || level > GED_BOOST_LEVEL_MAX)
		return GED_ERROR_INVALID_PARAMS;

	mutex_lock(&ged.lock);
	client->boost_level = level;
	ged_clients_update_locked();
	mutex_unlock(&ged.lock);

	return GED_OK;
}

void ged_dvfs_set_waiting(struct ged_client *client, bool waiting)
{
	mutex_lock(&ged.lock);
	client->waiting = waiting;
	ged_clients_update_locked();
	mutex_unlock(&ged.lock);
}

static u32 ged_event_status_bit(enum ged_event event)
{
	switch (event) {
	case GED_EVENT_TOUCH:
		return GED_STATUS_TOUCH;
	case GED_EVENT_THERMAL:
		return GED_STATUS_THERMAL;
	case GED_EVENT_WFD:
		return GED_STATUS_WFD;
	case GED_EVENT_MHL:
		return GED_STATUS_MHL;
	case GED_EVENT_GAS:
		return GED_STATUS_GAS;
	case GED_EVENT_LOW_POWER_MODE:
		return GED_STATUS_LOW_POWER_MODE;
	case GED_EVENT_MHL4K_VID:
		return GED_STATUS_MHL4K_VID;
	case GED_EVENT_VR:
		return GED_STATUS_VR;
	case GED_EVENT_VILTE_VID:
		return GED_STATUS_VILTE_VID;
	case GED_EVENT_LOW_LATENCY_MODE:
		return GED_STATUS_LOW_LATENCY_MODE;
	case GED_EVENT_DHWC:
		return GED_STATUS_DHWC;
	default:
		return 0;
	}
}

/*
 * Record a system event. On this platform, events only change the status
 * that QUERY_INFO reports: MediaTek's GED boosts the GPU on touch only when
 * its input boost is enabled, which it is not by default, and it passes the
 * others to its userspace DVFS service, which this platform does not run.
 */
int ged_dvfs_event(enum ged_event event, bool on)
{
	u32 bit;

	mutex_lock(&ged.lock);

	switch (event) {
	case GED_EVENT_DEBUG_CLEAR:
		ged.event_debug_status &= ~(GED_DEBUG_STATUS_FORCE_ON |
					    GED_DEBUG_STATUS_FORCE_OFF);
		break;
	case GED_EVENT_FORCE_ON:
		ged.event_debug_status |= GED_DEBUG_STATUS_FORCE_ON;
		ged.event_debug_status &= ~GED_DEBUG_STATUS_FORCE_OFF;
		break;
	case GED_EVENT_FORCE_OFF:
		ged.event_debug_status |= GED_DEBUG_STATUS_FORCE_OFF;
		ged.event_debug_status &= ~GED_DEBUG_STATUS_FORCE_ON;
		break;
	case GED_EVENT_BOOST_HOST:
		break;
	default:
		bit = ged_event_status_bit(event);
		if (!bit) {
			mutex_unlock(&ged.lock);
			return GED_ERROR_INVALID_PARAMS;
		}
		if (on)
			ged.event_status |= bit;
		else
			ged.event_status &= ~bit;
		break;
	}

	mutex_unlock(&ged.lock);

	return GED_OK;
}

/*
 * Information about the GPU's frequency. MediaTek numbers the operating
 * points from 0, the highest; frequencies are in kHz. As MediaTek's GED
 * reports them with its version 2 frequency interface, "MAX_FREQ_IDX" is
 * the index of the lowest operating point and "MIN_FREQ_IDX" that of the
 * highest. The GPU driver's load statistics do not separate the time the
 * GPU was blocked, which reads 0.
 */
u64 ged_dvfs_query(enum ged_info type)
{
	struct devfreq *df;
	unsigned int top;
	u64 value = 0;

	mutex_lock(&ged.lock);

	df = ged.devfreq;

	switch (type) {
	case GED_INFO_LOADING:
		value = READ_ONCE(ged.load);
		break;
	case GED_INFO_IDLE:
		value = 100 - READ_ONCE(ged.load);
		break;
	case GED_INFO_EVENT_STATUS:
		value = ged.event_status;
		break;
	case GED_INFO_EVENT_DEBUG_STATUS:
		value = ged.event_debug_status;
		break;
	default:
		break;
	}

	if (!df)
		goto out;

	top = df->max_state - 1;

	switch (type) {
	case GED_INFO_PRE_FREQ:
		value = READ_ONCE(ged.prev_freq) / HZ_PER_KHZ;
		break;
	case GED_INFO_PRE_FREQ_IDX:
		value = top - ged_freq_rank(df, READ_ONCE(ged.prev_freq));
		break;
	case GED_INFO_CUR_FREQ:
		value = READ_ONCE(ged.freq) / HZ_PER_KHZ;
		break;
	case GED_INFO_CUR_FREQ_IDX:
		value = top - ged_freq_rank(df, READ_ONCE(ged.freq));
		break;
	case GED_INFO_MAX_FREQ_IDX:
		value = top;
		break;
	case GED_INFO_MAX_FREQ_IDX_FREQ:
		value = ged_rank_freq(df, top) / HZ_PER_KHZ;
		break;
	case GED_INFO_MIN_FREQ_IDX:
		value = 0;
		break;
	case GED_INFO_MIN_FREQ_IDX_FREQ:
		value = ged_rank_freq(df, 0) / HZ_PER_KHZ;
		break;
	default:
		break;
	}

out:
	mutex_unlock(&ged.lock);

	return value;
}

int ged_dvfs_init(void)
{
	mutex_init(&ged.lock);
	INIT_LIST_HEAD(&ged.clients);
	INIT_WORK(&ged.wait_work, ged_wait_work);
	hrtimer_setup(&ged.wait_timer, ged_wait_timer, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL);
	ged.transition_nb.notifier_call = ged_transition;

	return devfreq_add_governor(&ged_governor);
}

void ged_dvfs_exit(void)
{
	int ret;

	ret = devfreq_remove_governor(&ged_governor);
	if (ret)
		pr_err("ged: failed to remove the devfreq governor: %d\n", ret);

	hrtimer_cancel(&ged.wait_timer);
	cancel_work_sync(&ged.wait_work);
	mutex_destroy(&ged.lock);
}
