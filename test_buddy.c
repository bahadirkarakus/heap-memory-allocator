#include "buddy_allocator.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SLOTS 128
#define THREAD_COUNT 4
#define THREAD_ITERS 2500

static void *buddy_thread_worker(void *arg)
{
    unsigned seed = (unsigned)(uintptr_t)arg;
    void *ptrs[32] = {0};

    for (int it = 0; it < THREAD_ITERS; it++) {
        seed = seed * 1103515245u + 12345u;
        int idx = (seed >> 16) % 32;
        if (ptrs[idx]) {
            if ((seed & 3u) == 0) {
                size_t new_sz = 16 + ((seed >> 8) % 1024);
                void *np = buddy_realloc(ptrs[idx], new_sz);
                if (np) {
                    memset(np, (int)(seed & 0xFF), new_sz);
                    ptrs[idx] = np;
                }
            } else {
                buddy_free(ptrs[idx]);
                ptrs[idx] = NULL;
            }
        } else {
            size_t sz = 16 + ((seed >> 8) % 1024);
            void *p = buddy_malloc(sz);
            if (p) {
                memset(p, (int)(seed & 0xFF), sz);
                ptrs[idx] = p;
            }
        }
    }
    for (int i = 0; i < 32; i++) buddy_free(ptrs[i]);
    return NULL;
}

int main(void)
{
    if (buddy_init() != 0) return 1;

    char *a = buddy_malloc(100);
    char *b = buddy_malloc(5000);
    if (!a || !b || buddy_check(0) != 0) return 1;
    if (((uintptr_t)a % 16) != 0 || ((uintptr_t)b % 16) != 0) {
        fprintf(stderr, "buddy alignment failed\n");
        return 1;
    }
    if (buddy_usable_size(a) < 100 || buddy_usable_size(b) < 5000) {
        fprintf(stderr, "buddy_usable_size failed\n");
        return 1;
    }

    /* Leak detection check: 100 + 5000 = 5100 bytes currently live */
    if (buddy_report_leaks() != 5100) {
        fprintf(stderr, "buddy_report_leaks expected 5100 bytes\n");
        return 1;
    }

    memset(a, 'A', 100);
    a = buddy_realloc(a, 4000); /* in-place or move expand */
    if (!a || a[0] != 'A' || buddy_check(0) != 0) return 1;

    /* Shrink test: order 12 (4096) -> order 7 (128) */
    a = buddy_realloc(a, 50);
    if (!a || a[0] != 'A' || buddy_check(0) != 0) return 1;

    buddy_free(b);
    /* Right buddies of `a` are now free; test in-place right-buddy expansion! */
    char *old_a = a;
    a = buddy_realloc(a, 2000);
    if (a != old_a || a[0] != 'A' || buddy_check(0) != 0) {
        fprintf(stderr, "in-place buddy_realloc right-buddy expansion failed\n");
        return 1;
    }
    buddy_free(a);

    if (buddy_report_leaks() != 0) return 1;

    /* Double-free & invalid free detection */
    buddy_free(a);
    buddy_free((void *)0x1234);
    if (buddy_realloc(a, 64) != NULL) return 1;

    buddy_stats_t stats;
    buddy_get_stats(&stats);
    if (stats.n_free_blocks != 1 || stats.largest_free != stats.heap_size || stats.errors != 3)
        return 1;
    if (buddy_calloc((size_t)-1, 16) != NULL) return 1;

    /* Random single-threaded stress test (15,000 steps) */
    struct { unsigned char *p; size_t n; unsigned char tag; } slot[SLOTS];
    memset(slot, 0, sizeof slot);
    srand(42);
    for (int it = 0; it < 15000; it++) {
        int i = rand() % SLOTS;
        if (slot[i].p) {
            for (size_t k = 0; k < slot[i].n; k++) {
                if (slot[i].p[k] != slot[i].tag) return 1;
            }
            buddy_free(slot[i].p);
            slot[i].p = NULL;
        } else {
            size_t n = 1 + (size_t)(rand() % 4000);
            unsigned char *p = buddy_malloc(n);
            if (p) {
                if (((uintptr_t)p % 16) != 0) return 1;
                slot[i].p = p;
                slot[i].n = n;
                slot[i].tag = (unsigned char)(it & 0xFF);
                memset(p, slot[i].tag, n);
            }
        }
        if (buddy_check(0) != 0) return 1;
    }
    for (int i = 0; i < SLOTS; i++) buddy_free(slot[i].p);
    buddy_get_stats(&stats);
    if (stats.n_free_blocks != 1 || stats.largest_free != stats.heap_size) return 1;

    /* Multi-threaded (4 threads x 2,500 ops) concurrency stress test */
    buddy_init();
    pthread_t threads[THREAD_COUNT];
    for (int i = 0; i < THREAD_COUNT; i++) {
        pthread_create(&threads[i], NULL, buddy_thread_worker, (void *)(uintptr_t)(200 + i));
    }
    for (int i = 0; i < THREAD_COUNT; i++) {
        pthread_join(threads[i], NULL);
    }
    if (buddy_check(0) != 0) return 1;
    buddy_get_stats(&stats);
    if (stats.n_free_blocks != 1 || stats.n_alloc_blocks != 0 ||
        stats.largest_free != stats.heap_size) {
        fprintf(stderr, "buddy multithreaded coalesce check failed\n");
        return 1;
    }

    buddy_destroy();
    puts("BUDDY TESTS PASSED (unit + leak check + 15k stress + 4-thread concurrency)");
    return 0;
}
