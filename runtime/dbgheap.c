// (debug) runtime/dbgheap.h: the checked free / realloc (only in a -DRT_DEBUG_FREE build)
#ifdef RT_DEBUG_FREE
#undef free
#undef realloc
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#endif
#include "rt.h"

static void check(void *p, const char *what, const char *file, int line) {
#ifdef _WIN32
    if (p && !HeapValidate(GetProcessHeap(), 0, p)) {
        fprintf(stderr, "[heap] %s of %p at %s:%d: not a valid heap block\n", what, p, file, line);
        FATAL("bad %s\n", what);
    }
#else
    (void)p, (void)what, (void)file, (void)line;
#endif
}
void rt_dbg_free(void *p, const char *file, int line) { check(p, "free", file, line); free(p); }
void *rt_dbg_realloc(void *p, size_t n, const char *file, int line) { check(p, "realloc", file, line); return realloc(p, n); }
#endif
