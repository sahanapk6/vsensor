/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * vsensor_ioctl.h - user/kernel ABI for the vsensor TMP102 I2C driver.
 *
 * Shared by the kernel module and user-space tools, so it only uses
 * fixed-width __u* types from <linux/types.h>.
 */
#ifndef _VSENSOR_IOCTL_H
#define _VSENSOR_IOCTL_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define VSENSOR_DEV_PREFIX    "vsensor"   /* /dev/vsensor0, vsensor1, ... */
#define VSENSOR_MIN_PERIOD_MS 10
#define VSENSOR_MAX_PERIOD_MS 10000

/* One sample, as returned by read(2). 16 bytes, naturally aligned. */
struct vsensor_sample {
	__u64 timestamp_ns; /* CLOCK_MONOTONIC time the sample was read     */
	__u32 seq;          /* +1 per sample; a gap means samples dropped   */
	__s32 value_mc;     /* temperature in milli-degrees Celsius         */
};

/* Counters returned by VSENSOR_IOC_GET_STATS. */
struct vsensor_stats {
	__u64 produced;   /* samples read from the chip                 */
	__u64 consumed;   /* samples handed to user space via read(2)   */
	__u64 overruns;   /* samples dropped because the FIFO was full  */
	__u64 i2c_errors; /* failed bus transfers                       */
	__u32 fifo_level; /* samples waiting in the FIFO right now      */
	__u32 period_ms;  /* current polling period                     */
};

#define VSENSOR_IOC_MAGIC 'v'

#define VSENSOR_IOC_SET_PERIOD _IOW(VSENSOR_IOC_MAGIC, 1, __u32)
#define VSENSOR_IOC_GET_PERIOD _IOR(VSENSOR_IOC_MAGIC, 2, __u32)
#define VSENSOR_IOC_GET_STATS  _IOR(VSENSOR_IOC_MAGIC, 3, struct vsensor_stats)
#define VSENSOR_IOC_FLUSH      _IO(VSENSOR_IOC_MAGIC, 4)

#endif /* _VSENSOR_IOCTL_H */
