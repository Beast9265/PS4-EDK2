// SPDX-License-Identifier: MIT
/*
 * C runtime pieces for ps4gpu.sys.
 *
 * memset / memcpy / memmove / memcmp: ntoskrnl.lib's versions come with MSVC
 * "function override" metadata (memset_$fo$ ...) that lld-link does not
 * understand: it emits an odd section with no attributes and Windows refuses
 * to load the driver (Code 39, STATUS_CONFLICTING_ADDRESSES).  These use
 * rep movsb / stosb / cmpsb, so the compiler cannot turn them back into
 * calls to themselves.
 *
 * __inbyte ... __outdword: MSVC compiler intrinsics that the WDK's port
 * access inlines (READ_PORT_UCHAR ...) call.  clang-cl only knows them
 * through its own <intrin.h>, which the upstream sources do not include, so
 * they arrive at the linker as ordinary functions.  The code that uses them
 * (the BC-250 board's fan and hardware monitor chip) never runs on a PS4.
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

int memcmp(const void *a, const void *b, size_t n)
{
    const unsigned char *x = a, *y = b;

    for (; n != 0; n--, x++, y++)
        if (*x != *y)
            return *x < *y ? -1 : 1;
    return 0;
}

unsigned char __inbyte(unsigned short port)
{
    unsigned char v;
    __asm__ __volatile__("inb %w1, %b0" : "=a"(v) : "d"(port));
    return v;
}

unsigned short __inword(unsigned short port)
{
    unsigned short v;
    __asm__ __volatile__("inw %w1, %w0" : "=a"(v) : "d"(port));
    return v;
}

unsigned long __indword(unsigned short port)
{
    unsigned long v;
    __asm__ __volatile__("inl %w1, %k0" : "=a"(v) : "d"(port));
    return v;
}

void __outbyte(unsigned short port, unsigned char v)
{
    __asm__ __volatile__("outb %b0, %w1" : : "a"(v), "d"(port));
}

void __outword(unsigned short port, unsigned short v)
{
    __asm__ __volatile__("outw %w0, %w1" : : "a"(v), "d"(port));
}

void __outdword(unsigned short port, unsigned long v)
{
    __asm__ __volatile__("outl %k0, %w1" : : "a"(v), "d"(port));
}
