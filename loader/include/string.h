/* the loader has no libc: these are its own, in loader.c */
#include <stddef.h>
void *memset(void *, int, size_t);
size_t strlen(const char *);
