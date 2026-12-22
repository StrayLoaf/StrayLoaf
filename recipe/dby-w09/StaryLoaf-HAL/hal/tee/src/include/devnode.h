/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef QTEE_DEVNODE_H
#define QTEE_DEVNODE_H

int devnode_setup(void);

int devnode_ensure(const char *path);

#endif
