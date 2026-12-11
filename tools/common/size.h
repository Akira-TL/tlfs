/* SPDX-License-Identifier: GPL-2.0 */
#ifndef TLFS_TOOLS_SIZE_H
#define TLFS_TOOLS_SIZE_H

int parse_number(const char *s, unsigned long long *n);
unsigned long long number_arg(const char *s);
int parse_size(const char *s, unsigned long long *bytes);

#endif
