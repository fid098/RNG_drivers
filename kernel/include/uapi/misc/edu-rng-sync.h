/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_MISC_EDU_RNG_SYNC_H
#define _UAPI_MISC_EDU_RNG_SYNC_H

#include <linux/ioctl.h>
#define EDU_RNG_SYNC_DEVICE_NAME "edu_rng_sync"
#define EDU_RNG_SYNC_IOCTL_RAND _IOR('q', 1, unsigned int)
#define EDU_RNG_SYNC_IOCTL_SEED _IOW('q', 1, unsigned int)
#endif
