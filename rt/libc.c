/* libc.c - the few C library functions a Jaguar program needs, for jagc (tools/cbuild.py links it).
   Written from scratch for this project. No file or console I/O, no malloc: a Jaguar program owns all memory. */
#include <stddef.h>
#include <string.h>

void *memcpy(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    /* long words when both addresses are even (the 68000 moves .l from even addresses only) */
    if ((((unsigned long)d | (unsigned long)s) & 1) == 0) {
        while (n >= 4) {
            *(unsigned long *)d = *(const unsigned long *)s;
            d += 4;
            s += 4;
            n -= 4;
        }
    }
    while (n) {
        *d++ = *s++;
        n--;
    }
    return dst;
}

void *memmove(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    if (d <= s || d >= s + n)
        return memcpy(dst, src, n);
    d += n;
    s += n;
    while (n) {
        *--d = *--s;
        n--;
    }
    return dst;
}

void *memset(void *dst, int c, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    unsigned long v = (unsigned char)c;
    v |= v << 8;
    v |= v << 16;
    if (((unsigned long)d & 1) == 0) {
        while (n >= 4) {
            *(unsigned long *)d = v;
            d += 4;
            n -= 4;
        }
    }
    while (n) {
        *d++ = (unsigned char)c;
        n--;
    }
    return dst;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const unsigned char *p = (const unsigned char *)a;
    const unsigned char *q = (const unsigned char *)b;
    while (n) {
        if (*p != *q)
            return *p - *q;
        p++;
        q++;
        n--;
    }
    return 0;
}

size_t strlen(const char *s)
{
    const char *p = s;
    while (*p)
        p++;
    return (size_t)(p - s);
}

int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n)
{
    while (n && *a && *a == *b) {
        a++;
        b++;
        n--;
    }
    return n ? (unsigned char)*a - (unsigned char)*b : 0;
}

char *strcpy(char *dst, const char *src)
{
    char *d = dst;
    while ((*d++ = *src++) != 0)
        ;
    return dst;
}

char *strchr(const char *s, int c)
{
    for (;; s++) {
        if (*s == (char)c)
            return (char *)s;
        if (!*s)
            return NULL;
    }
}
