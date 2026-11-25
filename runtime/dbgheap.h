// (debug) A build with -DRT_DEBUG_FREE -include runtime/dbgheap.h (C files): the runtime's free / realloc check that
// the pointer is a block of the heap before it goes back (Windows: HeapValidate on that block), and stop there with
// the stack when it isn't - a bad free is caught where it happens, not as the process's silent end (0xc0000374).
#pragma once
#ifdef RT_DEBUG_FREE
#include <stdlib.h>
#include <malloc.h>
void rt_dbg_free(void *p, const char *file, int line);
void *rt_dbg_realloc(void *p, size_t n, const char *file, int line);
#define free(p) rt_dbg_free((p), __FILE__, __LINE__)
#define realloc(p, n) rt_dbg_realloc((p), (n), __FILE__, __LINE__)
#endif
