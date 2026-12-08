#define _POSIX_C_SOURCE 200809L

#include "allocator.h"
#include "buddy_allocator.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SLOT_COUNT      512
#define OPERATION_COUNT 300000
#define SAMPLE_INTERVAL 2000

typedef enum {
    WORKLOAD_UNIFORM = 0,
    WORKLOAD_PARETO,
    WORKLOAD_SAWTOOTH,
    WORKLOAD_COUNT
} workload_t;

typedef struct {
    void  *ptr;
    size_t size;
} slot_t;

typedef struct {
    double peak_ext;
    double peak_int;
    double sum_ext;
    double sum_int;
    size_t samples;
} frag_acc_t;

static const char *workload_name(workload_t w)
{
    static const char *names[] = { "uniform", "pareto", "sawtooth" };
    return (w >= 0 && w < WORKLOAD_COUNT) ? names[w] : "unknown";
}

static uint32_t next_random(uint32_t *state)
{
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static uint64_t elapsed_ns(const struct timespec *start,
                           const struct timespec *end)
{
    return (uint64_t)(end->tv_sec - start->tv_sec) * 1000000000ULL +
           (uint64_t)(end->tv_nsec - start->tv_nsec);
}

/* Generates workload-specific request size */
static size_t sample_request_size(workload_t w, uint32_t *rng, size_t op)
{
    uint32_t r = next_random(rng);
    switch (w) {
    case WORKLOAD_UNIFORM:
        return 1 + (size_t)(r % 8192);
    case WORKLOAD_PARETO: {
        /* 85% small (8..128B), 12% medium (129..1024B), 3% large (1025..16384B) */
        uint32_t pct = r % 100;
        uint32_t r2 = next_random(rng);
        if (pct < 85) return 8 + (size_t)(r2 % 121);
        if (pct < 97) return 129 + (size_t)(r2 % 896);
        return 1025 + (size_t)(r2 % 15360);
    }
    case WORKLOAD_SAWTOOTH: {
        /* Periodic phases: small/medium ramp, checkerboard frees, then large bursts */
        size_t phase = (op / 4096) % 3;
        if (phase == 0) return 64 + (size_t)(r % 1536);
        if (phase == 1) return 32 + (size_t)(r % 512);
        return 2048 + (size_t)(r % 12288);
    }
    default:
        return 1 + (size_t)(r % 4096);
    }
}

static void record_sample(frag_acc_t *acc, double ext, double in_f,
                          int has_free, int has_used,
                          FILE *ts_out, workload_t w, const char *strat,
                          size_t step, size_t used_bytes, size_t free_blocks)
{
    if (has_free) {
        if (ext > acc->peak_ext) acc->peak_ext = ext;
        acc->sum_ext += ext;
    }
    if (has_used) {
        if (in_f > acc->peak_int) acc->peak_int = in_f;
        acc->sum_int += in_f;
    }
    acc->samples++;

    if (ts_out) {
        fprintf(ts_out, "%s,%s,%zu,%.6f,%.6f,%zu,%zu\n",
                workload_name(w), strat, step, ext, in_f, used_bytes, free_blocks);
    }
}

static int run_single_benchmark(workload_t w, int is_buddy, strategy_t strategy,
                                int csv, int multi_workload, uint32_t seed,
                                FILE *ts_out)
{
    slot_t slots[SLOT_COUNT] = {0};
    frag_acc_t acc = {0};
    uint32_t rng = seed;
    size_t successful_allocations = 0;
    size_t allocation_attempts = 0;
    uint64_t elapsed = 0;
    const char *sname = is_buddy ? "buddy_system" : strategy_name(strategy);

    if (is_buddy) {
        if (buddy_init() != 0) return -1;
    } else {
        if (allocator_init(strategy) != 0) return -1;
    }

    for (size_t base = 0; base < OPERATION_COUNT; base += SAMPLE_INTERVAL) {
        size_t limit = base + SAMPLE_INTERVAL;
        if (limit > OPERATION_COUNT) limit = OPERATION_COUNT;

        struct timespec start, end;
        clock_gettime(CLOCK_MONOTONIC, &start);

        for (size_t op = base; op < limit; op++) {
            /* In sawtooth mode, inject checkerboard odd-slot frees at phase transitions */
            if (w == WORKLOAD_SAWTOOTH && (op % 4096) == 2048) {
                for (size_t k = 1; k < SLOT_COUNT; k += 2) {
                    if (slots[k].ptr) {
                        if (is_buddy) buddy_free(slots[k].ptr);
                        else          my_free(slots[k].ptr);
                        slots[k].ptr = NULL;
                        slots[k].size = 0;
                    }
                }
            }

            size_t index = next_random(&rng) % SLOT_COUNT;
            slot_t *slot = &slots[index];

            if (slot->ptr != NULL) {
                if ((next_random(&rng) & 3u) == 0) {
                    size_t new_size = sample_request_size(w, &rng, op);
                    void *new_ptr = is_buddy
                        ? buddy_realloc(slot->ptr, new_size)
                        : my_realloc(slot->ptr, new_size);
                    if (new_ptr != NULL) {
                        slot->ptr = new_ptr;
                        slot->size = new_size;
                    }
                } else {
                    if (is_buddy) buddy_free(slot->ptr);
                    else          my_free(slot->ptr);
                    slot->ptr = NULL;
                    slot->size = 0;
                }
            } else {
                size_t requested = sample_request_size(w, &rng, op);
                allocation_attempts++;
                slot->ptr = is_buddy ? buddy_malloc(requested) : my_malloc(requested);
                if (slot->ptr != NULL) {
                    slot->size = requested;
                    successful_allocations++;
                }
            }
        }

        clock_gettime(CLOCK_MONOTONIC, &end);
        elapsed += elapsed_ns(&start, &end);

        /* Stats sampling excluded from timing to measure pure allocator latency */
        if (is_buddy) {
            buddy_stats_t cur;
            buddy_get_stats(&cur);
            record_sample(&acc,
                          buddy_external_fragmentation(&cur),
                          buddy_internal_fragmentation(&cur),
                          cur.free_bytes != 0, cur.used_block_bytes != 0,
                          ts_out, w, sname, limit, cur.used_block_bytes, cur.n_free_blocks);
        } else {
            alloc_stats_t cur;
            allocator_get_stats(&cur);
            record_sample(&acc,
                          external_fragmentation(&cur),
                          internal_fragmentation(&cur),
                          cur.free_bytes != 0, cur.used_block_bytes != 0,
                          ts_out, w, sname, limit, cur.used_block_bytes, cur.n_free_blocks);
        }
    }

    for (size_t i = 0; i < SLOT_COUNT; i++) {
        if (is_buddy) buddy_free(slots[i].ptr);
        else          my_free(slots[i].ptr);
    }

    double ns_per_op = (double)elapsed / (double)OPERATION_COUNT;
    double success_rate = allocation_attempts == 0
        ? 0.0
        : (double)successful_allocations / (double)allocation_attempts;
    double avg_ext = acc.samples ? acc.sum_ext / (double)acc.samples : 0.0;
    double avg_int = acc.samples ? acc.sum_int / (double)acc.samples : 0.0;

    if (csv) {
        if (multi_workload) {
            printf("%s,%s,%zu,%zu,%.6f,%.2f,%.6f,%.6f,%.6f,%.6f,%" PRIu64 "\n",
                   workload_name(w), sname, successful_allocations, allocation_attempts,
                   success_rate, ns_per_op, acc.peak_ext, avg_ext, acc.peak_int, avg_int,
                   elapsed);
        } else {
            printf("%s,%zu,%zu,%.6f,%.2f,%.6f,%.6f,%.6f,%.6f,%" PRIu64 "\n",
                   sname, successful_allocations, allocation_attempts,
                   success_rate, ns_per_op, acc.peak_ext, avg_ext, acc.peak_int, avg_int,
                   elapsed);
        }
    } else {
        printf("%-15s [%-8s] ops=%d  success=%6.2f%%  ns/op=%6.2f  "
               "ext(avg/peak)=%.4f/%.4f  int(avg/peak)=%.4f/%.4f\n",
               sname, workload_name(w), OPERATION_COUNT, success_rate * 100.0,
               ns_per_op, avg_ext, acc.peak_ext, avg_int, acc.peak_int);
    }

    if (is_buddy) buddy_destroy();
    else          allocator_destroy();
    return 0;
}

static int run_workload_suite(workload_t w, int csv, int multi_workload,
                              uint32_t seed, FILE *ts_out)
{
    if (!csv && multi_workload) {
        printf("\n=== Workload: %s (seed=0x%X, %d operations) ===\n",
               workload_name(w), seed, OPERATION_COUNT);
    }
    for (int i = 0; i < NUM_STRATEGIES; i++) {
        if (run_single_benchmark(w, 0, (strategy_t)i, csv, multi_workload, seed, ts_out) != 0)
            return -1;
    }
    if (run_single_benchmark(w, 1, FIRST_FIT, csv, multi_workload, seed, ts_out) != 0)
        return -1;
    return 0;
}

int main(int argc, char **argv)
{
    int csv = 0;
    int run_all_workloads = 0;
    workload_t chosen_workload = WORKLOAD_UNIFORM;
    uint32_t seed = 0xC0FFEEu;
    const char *ts_path = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--csv") == 0) {
            csv = 1;
        } else if (strcmp(argv[i], "--seed") == 0 && i + 1 < argc) {
            char *end = NULL;
            unsigned long parsed = strtoul(argv[++i], &end, 0);
            if (*argv[i] == '\0' || *end != '\0' || parsed > UINT32_MAX) {
                fprintf(stderr, "invalid seed: %s\n", argv[i]);
                return EXIT_FAILURE;
            }
            seed = (uint32_t)parsed;
        } else if (strcmp(argv[i], "--workload") == 0 && i + 1 < argc) {
            const char *w = argv[++i];
            if (strcmp(w, "all") == 0) {
                run_all_workloads = 1;
            } else if (strcmp(w, "uniform") == 0) {
                chosen_workload = WORKLOAD_UNIFORM;
            } else if (strcmp(w, "pareto") == 0) {
                chosen_workload = WORKLOAD_PARETO;
            } else if (strcmp(w, "sawtooth") == 0) {
                chosen_workload = WORKLOAD_SAWTOOTH;
            } else {
                fprintf(stderr, "unknown workload: %s (expected uniform|pareto|sawtooth|all)\n", w);
                return EXIT_FAILURE;
            }
        } else if (strcmp(argv[i], "--timeseries") == 0 && i + 1 < argc) {
            ts_path = argv[++i];
        } else {
            fprintf(stderr,
                    "usage: %s [--csv] [--seed N] [--workload uniform|pareto|sawtooth|all] "
                    "[--timeseries FILE.csv]\n", argv[0]);
            return EXIT_FAILURE;
        }
    }

    FILE *ts_out = NULL;
    if (ts_path) {
        ts_out = fopen(ts_path, "w");
        if (!ts_out) {
            perror("fopen timeseries");
            return EXIT_FAILURE;
        }
        fprintf(ts_out, "workload,strategy,step,ext_frag,int_frag,used_bytes,free_blocks\n");
    }

    if (csv) {
        if (run_all_workloads) {
            puts("workload,strategy,successful_allocations,allocation_attempts,success_rate,"
                 "ns_per_op,peak_external_fragmentation,avg_external_fragmentation,"
                 "peak_internal_fragmentation,avg_internal_fragmentation,elapsed_ns");
        } else {
            puts("strategy,successful_allocations,allocation_attempts,success_rate,"
                 "ns_per_op,peak_external_fragmentation,avg_external_fragmentation,"
                 "peak_internal_fragmentation,avg_internal_fragmentation,elapsed_ns");
        }
    }

    int rc = 0;
    if (run_all_workloads) {
        for (int w = 0; w < WORKLOAD_COUNT; w++) {
            if (run_workload_suite((workload_t)w, csv, 1, seed, ts_out) != 0) {
                rc = 1;
                break;
            }
        }
    } else {
        if (run_workload_suite(chosen_workload, csv, 0, seed, ts_out) != 0) rc = 1;
    }

    if (ts_out) fclose(ts_out);
    return rc == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
