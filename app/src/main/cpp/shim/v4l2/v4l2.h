/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef SHIM_V4L2_H
#define SHIM_V4L2_H

int shim_v4l2_has_event(int fd);
void shim_v4l2_event_cleanup(int fd);
int shim_v4l2_handle_ioctl(int fd, int request, void *arg);
int shim_v4l2_fix_dirent(int dirfd, struct dirent *entry);
int shim_v4l2_fix_dirent64(int dirfd, struct dirent64 *entry);

#endif // SHIM_V4L2_H
