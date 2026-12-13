# SPDX-License-Identifier: GPL-2.0
#
# Builds the driver as an external module of the kernel in KERNEL_SRC:
#
#   make -C <this directory> KERNEL_SRC=<kernel source> M=<this directory>
#
# The kernel build reads the module's objects from Kbuild.

KERNEL_SRC ?= /lib/modules/$(shell uname -r)/build
M ?= $(shell pwd)

modules modules_install clean:
	$(MAKE) -C $(KERNEL_SRC) M=$(M) $(KBUILD_OPTIONS) $(@)
