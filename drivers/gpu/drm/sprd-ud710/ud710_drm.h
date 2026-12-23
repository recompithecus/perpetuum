/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2020 Unisoc Inc.
 */

#ifndef _UD710_DRM_H_
#define _UD710_DRM_H_

#include <drm/drm_atomic.h>
#include <drm/drm_print.h>

struct sprd_drm {
	struct drm_device drm;
};

extern struct platform_driver ud710_dpu_driver;
extern struct platform_driver ud710_dsi_driver;

#endif /* _UD710_DRM_H_ */
