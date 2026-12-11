// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>

#include "size.h"

int parse_number(const char *s, unsigned long long *n)
{
	char *end;

	if (!isdigit((unsigned char)*s))
		return -1;
	errno = 0;
	*n = strtoull(s, &end, 0);
	return errno || *end ? -1 : 0;
}

unsigned long long number_arg(const char *s)
{
	unsigned long long n;

	if (parse_number(s, &n)) {
		fprintf(stderr, "%s: not a number: %s\n", program_invocation_short_name, s);
		exit(2);
	}
	return n;
}

int parse_size(const char *s, unsigned long long *bytes)
{
	unsigned long long n;
	unsigned int shift = 0;
	char *end;

	if (!isdigit((unsigned char)*s))
		return -1;
	errno = 0;
	n = strtoull(s, &end, 10);
	if (errno || !n)
		return -1;
	switch (toupper((unsigned char)*end)) {
	case 'K': shift = 10; end++; break;
	case 'M': shift = 20; end++; break;
	case 'G': shift = 30; end++; break;
	default: break;
	}
	if (*end || n > ULLONG_MAX >> shift)
		return -1;
	*bytes = n << shift;
	return 0;
}
