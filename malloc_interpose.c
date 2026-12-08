/*
 * POSIX malloc/free/calloc/realloc Dynamic Interposition Wrapper
 *
 * macOS:
 *   ALLOC_STATS=1 DYLD_INSERT_LIBRARIES=./liballocator_preload.dylib /bin/echo "hello"
 * Linux:
 *   ALLOC_STATS=1 LD_PRELOAD=./liballocator_preload.so /bin/echo "hello"
 *
 * Environment variables:
 *   ALLOC_STRATEGY = first_fit | next_fit | best_fit | worst_fit | explicit_fit | segregated_fit
 *   ALLOC_ARENA_MB = arena size in MiB (default: 32)
 *   ALLOC_GUARD    = 1 to enable redzone canary + free poisoning
 *   ALLOC_STATS    = 1 to print heap summary to stderr on process exit
 */

#define _GNU_SOURCE
#include "allocator.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static pthread_once_t preload_once = PTHREAD_ONCE_INIT;
static int print_stats_on_exit = 0;

#ifndef __APPLE__
static void write_str(const char *s)
{
    if (s) {
        ssize_t ignored = write(STDERR_FILENO, s, strlen(s));
        (void)ignored;
    }
}
#endif

static void init_preload(void)
{
    strategy_t strat = SEGREGATED_FIT;
    size_t arena_mb = 32;

    const char *env_strat = getenv("ALLOC_STRATEGY");
    if (env_strat) {
        for (int i = 0; i < NUM_STRATEGIES; i++) {
            if (strcmp(env_strat, strategy_name((strategy_t)i)) == 0) {
                strat = (strategy_t)i;
                break;
            }
        }
    }

    const char *env_mb = getenv("ALLOC_ARENA_MB");
    if (env_mb) {
        unsigned long val = strtoul(env_mb, NULL, 10);
        if (val >= 1 && val <= 1024) arena_mb = (size_t)val;
    }

    const char *env_guard = getenv("ALLOC_GUARD");
    if (env_guard && strcmp(env_guard, "1") == 0) {
        allocator_set_guard_mode(1);
    }

    const char *env_stats = getenv("ALLOC_STATS");
    if (env_stats && strcmp(env_stats, "1") == 0) {
        print_stats_on_exit = 1;
    }

    allocator_init_sized(strat, arena_mb * (1024u * 1024u));
}

__attribute__((destructor))
static void fini_preload(void)
{
    if (!print_stats_on_exit) return;
    alloc_stats_t s;
    allocator_get_stats(&s);
    char buf[256];
    int n = snprintf(buf, sizeof buf,
                     "[liballocator_preload] strategy=%s arena=%zuMB live_blocks=%zu "
                     "live_req=%zuB free_blocks=%zu ext_frag=%.4f errors=%zu\n",
                     strategy_name(allocator_get_strategy()),
                     s.heap_size / (1024u * 1024u),
                     s.n_alloc_blocks, s.requested_bytes, s.n_free_blocks,
                     external_fragmentation(&s), s.errors);
    if (n > 0) {
        ssize_t ignored = write(STDERR_FILENO, buf, (size_t)n);
        (void)ignored;
    }
}

#ifdef __APPLE__

static void *interposed_malloc(size_t size)
{
    pthread_once(&preload_once, init_preload);
    if (size == 0) size = 16;
    return my_malloc(size);
}

static void interposed_free(void *ptr)
{
    if (!ptr) return;
    if (allocator_owns_ptr(ptr)) {
        my_free(ptr);
    } else {
        /* Allocated by dyld/libSystem prior to interposition */
        free(ptr);
    }
}

static void *interposed_calloc(size_t n, size_t size)
{
    pthread_once(&preload_once, init_preload);
    if (n == 0 || size == 0) return my_calloc(1, 16);
    return my_calloc(n, size);
}

static void *interposed_realloc(void *ptr, size_t size)
{
    pthread_once(&preload_once, init_preload);
    if (!ptr) return interposed_malloc(size);
    if (allocator_owns_ptr(ptr)) return my_realloc(ptr, size);
    /* Migrate pre-interposition block into our arena */
    void *np = interposed_malloc(size);
    if (!np) return NULL;
    /* Conservative copy not possible without malloc_size; use system realloc fallback */
    my_free(np);
    return realloc(ptr, size);
}

#define DYLD_INTERPOSE(_replacement, _replacee) \
    __attribute__((used)) static struct { \
        const void *replacement; \
        const void *replacee; \
    } _interpose_##_replacee __attribute__((section("__DATA,__interpose"))) = { \
        (const void *)(unsigned long)&_replacement, \
        (const void *)(unsigned long)&_replacee \
    }

DYLD_INTERPOSE(interposed_malloc, malloc);
DYLD_INTERPOSE(interposed_free, free);
DYLD_INTERPOSE(interposed_calloc, calloc);
DYLD_INTERPOSE(interposed_realloc, realloc);

#else /* Linux / ELF LD_PRELOAD */

void *malloc(size_t size)
{
    pthread_once(&preload_once, init_preload);
    if (size == 0) size = 16;
    return my_malloc(size);
}

void free(void *ptr)
{
    if (!ptr) return;
    if (allocator_owns_ptr(ptr)) {
        my_free(ptr);
    } else {
        void (*real_free)(void *) = dlsym(RTLD_NEXT, "free");
        if (real_free) real_free(ptr);
    }
}

void *calloc(size_t n, size_t size)
{
    pthread_once(&preload_once, init_preload);
    if (n == 0 || size == 0) return my_calloc(1, 16);
    return my_calloc(n, size);
}

void *realloc(void *ptr, size_t size)
{
    pthread_once(&preload_once, init_preload);
    if (!ptr) return malloc(size);
    if (allocator_owns_ptr(ptr)) return my_realloc(ptr, size);
    write_str("[liballocator_preload] warning: external realloc forwarded\n");
    void *(*real_realloc)(void *, size_t) = dlsym(RTLD_NEXT, "realloc");
    return real_realloc ? real_realloc(ptr, size) : NULL;
}

#endif
