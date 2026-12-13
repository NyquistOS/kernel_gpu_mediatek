# SPDX-License-Identifier: GPL-2.0
#
# MediaTek's GPU extension device (GED), for the graphics userspace of the
# MT6765, as an external module.

obj-m += ged.o
ged-y := \
	ged/ged_main.o \
	ged/ged_ge.o \
	ged/ged_dvfs.o

# devfreq's governor interface
CFLAGS_ged/ged_dvfs.o += -I$(srctree)/drivers/devfreq
