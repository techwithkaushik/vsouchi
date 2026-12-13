/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef SHIM_V4L2_H
#define SHIM_V4L2_H

#include <dirent.h>

int shim_v4l2_has_event(int fd);
void shim_v4l2_event_cleanup(int fd);
int shim_v4l2_handle_ioctl(int fd, int request, void *arg);
int shim_v4l2_fix_dirent(int dirfd, struct dirent *entry);
int shim_v4l2_fix_dirent_name(int dirfd, const char *name, unsigned char *d_type);
#if defined(__GLIBC__)
int shim_v4l2_fix_dirent64(int dirfd, struct dirent64 *entry);
#endif

#endif // SHIM_V4L2_H
