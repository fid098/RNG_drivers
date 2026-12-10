/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_MISC_EDU_RNG_ASYNC_H
#define _UAPI_MISC_EDU_RNG_ASYNC_H

#include <linux/ioctl.h>
#define EDU_RNG_ASYNC_DEVICE_NAME "edu_rng_async"
#define EDU_RNG_ASYNC_IOCTL_RAND _IOR('r', 1, unsigned int)
#define EDU_RNG_ASYNC_IOCTL_SEED _IOW('r', 1, unsigned int)

#endif
