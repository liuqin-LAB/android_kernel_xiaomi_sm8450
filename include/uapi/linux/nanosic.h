/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_NANOSIC_H
#define _UAPI_LINUX_NANOSIC_H

#include <linux/ioctl.h>
#include <linux/types.h>

/* A generation identifies a physical attachment. Zero means detached. */
struct nanosic_input_request {
	__u32 generation;
	__u32 flags;
};

#define NANOSIC_INPUT_ENABLED		(1U << 0)
#define NANOSIC_INPUT_BACKLIGHT		(1U << 1)

#define NANOSIC_GET_GENERATION	_IOR('N', 1, __u32)
#define NANOSIC_SET_INPUT	_IOW('N', 2, struct nanosic_input_request)

#endif
