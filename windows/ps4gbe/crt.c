// SPDX-License-Identifier: GPL-2.0
/*
 * memset / memcpy / memmove for ps4gbe.
 *
 * ntoskrnl.lib's versions come with MSVC "function override" metadata
 * (memset_$fo$ ...) that lld-link does not understand: it emits an odd
 * section with no attributes and Windows refuses to load the driver
 * (Code 39, STATUS_CONFLICTING_ADDRESSES).  These use rep movsb / stosb,
 * so the compiler cannot turn them back into calls to themselves.
 */
#include <stddef.h>

void *memset(void *d, int c, size_t n)
{
    void *r = d;
    __asm__ __volatile__("rep stosb" : "+D"(d), "+c"(n) : "a"(c) : "memory");
    return r;
}

void *memcpy(void *d, const void *s, size_t n)
{
    void *r = d;
    __asm__ __volatile__("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory");
    return r;
}

void *memmove(void *d, const void *s, size_t n)
{
    unsigned char       *dp = d;
    const unsigned char *sp = s;

    if (dp <= sp || dp >= sp + n)
        return memcpy(d, s, n);
    dp += n - 1;
    sp += n - 1;
    __asm__ __volatile__("std; rep movsb; cld" : "+D"(dp), "+S"(sp), "+c"(n) : : "memory");
    return d;
}
