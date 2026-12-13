/* SPDX-License-Identifier: MIT */
/* The four memory functions platform/dsp's stream reader needs; os/bare links without a libc. */
#include <stddef.h>
#include <string.h>

void *memset(void *s, int c, size_t n) {
	unsigned char *p = s;

	while (n--)
		*p++ = (unsigned char)c;
	return s;
}

void *memmove(void *dst, const void *src, size_t n) {
	unsigned char *d = dst;
	const unsigned char *s = src;

	if (d < s)
		while (n--)
			*d++ = *s++;
	else
		while (n--)
			d[n] = s[n];
	return dst;
}

void *memcpy(void *dst, const void *src, size_t n) {
	return memmove(dst, src, n);
}

int memcmp(const void *a, const void *b, size_t n) {
	const unsigned char *p = a, *q = b;

	for (; n; n--, p++, q++)
		if (*p != *q)
			return *p - *q;
	return 0;
}
