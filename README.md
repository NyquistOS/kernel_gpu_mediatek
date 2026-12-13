# GED for the MT6765

MediaTek's graphics userspace (`libged.so`, used by gralloc and the OpenGL
ES libraries) talks to the kernel through `/proc/ged`. This module provides
that interface for the PowerVR GE8320 of the MT6765 on the Android Common
Kernel, written for it from what MediaTek's GED does on this platform:

- **GE**: extra information about graphics buffers that gralloc keeps in
  the kernel, shared through a file descriptor (`ged/ged_ge.c`).
- **dma-buf names** given by gralloc, set through the dma-buf core.
- **GPU frequency**: MediaTek's loading-based policy, as the devfreq
  governor `mtk-ged` that the GPU driver uses, with the boosts and hints
  that userspace sends (`ged/ged_dvfs.c`).

The ioctl interface is described in `ged/ged_ioctl.h`.
