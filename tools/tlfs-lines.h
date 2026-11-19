/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _TLFS_LINES_H
#define _TLFS_LINES_H

int cmd_diff(const char *path, const char *va, const char *vb);
int cmd_blame(const char *path, const char *version);
int cmd_edit(int argc, char **argv);
int cmd_group(const char *id, const char *path);

#endif
