/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int t_fail, t_pass;
#define CHECK(c)                                                                     \
	do {                                                                         \
		if (c) {                                                             \
			t_pass++;                                                    \
		} else {                                                             \
			t_fail++;                                                    \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
		}                                                                    \
	} while (0)
#define CHECK_STR(a, b)                                                                              \
	do {                                                                                         \
		const char *_a = (a), *_b = (b);                                                     \
		if (_a && _b && strcmp(_a, _b) == 0) {                                               \
			t_pass++;                                                                    \
		} else {                                                                             \
			t_fail++;                                                                    \
			fprintf(stderr, "%s:%d: \"%s\" != \"%s\"\n", __FILE__, __LINE__, _a ? _a : "(null)", \
				_b ? _b : "(null)");                                                 \
		}                                                                                    \
	} while (0)
#define DONE()                                                                 \
	do {                                                                   \
		printf("%s: %d passed, %d failed\n", __FILE__, t_pass, t_fail); \
		return t_fail ? 1 : 0;                                         \
	} while (0)
