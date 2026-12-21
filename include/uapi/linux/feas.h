/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * Copyright (C) 2026 zclkkk
 */

#ifndef _UAPI_LINUX_FEAS_H
#define _UAPI_LINUX_FEAS_H

#include <linux/ioctl.h>
#include <linux/types.h>

/*
 * Fixed 32-byte ABI-identical frame notification payload for both arm64
 * and 32-bit compat userspace producers (BLASTBufferQueue).
 */
struct feas_frame_info {
	__u64 producer_id;
	__u64 frame_number;
	__s32 fence_fd;
	__u32 width;
	__u32 height;
	__s32 api;
};

#define FEAS_IOC_MAGIC 'F'
#define FEAS_IOC_FRAME _IOW(FEAS_IOC_MAGIC, 0x01, struct feas_frame_info)
#define FEAS_IOC_REPLACED _IOW(FEAS_IOC_MAGIC, 0x02, struct feas_frame_info)

#endif /* _UAPI_LINUX_FEAS_H */
