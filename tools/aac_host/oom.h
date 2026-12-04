#include <stddef.h>
void *oom_malloc(size_t n); void *oom_calloc(size_t a, size_t b); void oom_free(void *p);
#define malloc(n) oom_malloc(n)
#define calloc(a, b) oom_calloc(a, b)
#define free(p) oom_free(p)
