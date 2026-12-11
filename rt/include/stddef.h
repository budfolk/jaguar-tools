/* stddef.h for jagc (68000: int, long and pointers 32 bits). Written for this project. */
#ifndef JAG_STDDEF_H
#define JAG_STDDEF_H
typedef unsigned long size_t;
typedef long ptrdiff_t;
#ifndef NULL
#define NULL ((void *)0)
#endif
#define offsetof(type, member) ((size_t)&((type *)0)->member)
#endif
