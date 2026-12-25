/* Force-included into every emulator file: routes heap use through a checking allocator. */
#ifndef HOSTALLOC_H
#define HOSTALLOC_H
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
void *h_malloc(size_t n);
void *h_calloc(size_t n, size_t m);
void *h_realloc(void *p, size_t n);
char *h_strdup(const char *s);
void h_free(void *p);
#ifndef HOSTALLOC_IMPL
#define malloc(n) h_malloc(n)
#define calloc(n, m) h_calloc(n, m)
#define realloc(p, n) h_realloc(p, n)
#define strdup(s) h_strdup(s)
#define free(p) h_free(p)
#endif
#endif
