#define _POSIX_C_SOURCE 200809L

#include "allocator.h"
#include "buddy_allocator.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAP_WIDTH  64
#define MAX_SLOTS  64
#define DEMO_SLOTS 8

typedef enum {
    OP_ALLOC,
    OP_FREE,
    OP_REALLOC
} operation_kind_t;

typedef struct {
    operation_kind_t kind;
    int slot;
    size_t size;
} operation_t;

typedef struct {
    void  *ptr;
    size_t size;
} sim_slot_t;

static int        use_buddy = 0;
static strategy_t current_strat = EXPLICIT_FIT;
static sim_slot_t slots[MAX_SLOTS];
static uint32_t   rng_state = 0xC0FFEEu;

static uint32_t next_rng(void)
{
    uint32_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rng_state = x;
    return x;
}

static const char *active_strategy_name(void)
{
    return use_buddy ? "buddy_system" : strategy_name(current_strat);
}

static int parse_strategy(const char *name, strategy_t *out_strat, int *out_buddy)
{
    if (strcmp(name, "buddy") == 0 || strcmp(name, "buddy_system") == 0) {
        *out_buddy = 1;
        return 0;
    }
    for (int i = 0; i < NUM_STRATEGIES; i++) {
        if (strcmp(name, strategy_name((strategy_t)i)) == 0) {
            *out_buddy = 0;
            *out_strat = (strategy_t)i;
            return 0;
        }
    }
    return -1;
}

static int reset_arena(strategy_t strat, int buddy_mode)
{
    memset(slots, 0, sizeof slots);
    use_buddy = buddy_mode;
    current_strat = strat;
    if (use_buddy) {
        allocator_destroy();
        return buddy_init();
    } else {
        buddy_destroy();
        return allocator_init(current_strat);
    }
}

static void sim_print_map(int width)
{
    if (width <= 0) width = MAP_WIDTH;
    if (use_buddy) buddy_map(width);
    else           heap_map(width);
}

static void sim_print_stats(void)
{
    if (use_buddy) {
        buddy_stats_t s;
        buddy_get_stats(&s);
        printf("Strategy: %-14s | Arena: %zu B | Used: %zu B (req %zu B) | Free: %zu B (max %zu B)\n",
               "buddy_system", s.heap_size, s.used_block_bytes, s.requested_bytes,
               s.free_bytes, s.largest_free);
        printf("Blocks: %zu alloc, %zu free | External Frag: %.4f | Internal Frag: %.4f | Errors: %zu\n",
               s.n_alloc_blocks, s.n_free_blocks,
               buddy_external_fragmentation(&s), buddy_internal_fragmentation(&s), s.errors);
    } else {
        alloc_stats_t s;
        allocator_get_stats(&s);
        printf("Strategy: %-14s | Arena: %zu B | Used: %zu B (req %zu B) | Free: %zu B (max %zu B)\n",
               strategy_name(current_strat), s.heap_size, s.used_block_bytes, s.requested_bytes,
               s.free_bytes, s.largest_free);
        printf("Blocks: %zu alloc, %zu free | External Frag: %.4f | Internal Frag: %.4f | Guard: %s | Errors: %zu\n",
               s.n_alloc_blocks, s.n_free_blocks,
               external_fragmentation(&s), internal_fragmentation(&s),
               allocator_get_guard_mode() ? "ON" : "OFF", s.errors);
    }
}

static int find_empty_slot(void)
{
    for (int i = 0; i < MAX_SLOTS; i++) {
        if (!slots[i].ptr) return i;
    }
    return -1;
}

/* ---- Automated Scripted Demo Mode (--demo) ---- */
static const char *operation_name(operation_kind_t kind)
{
    switch (kind) {
    case OP_ALLOC:   return "ALLOC";
    case OP_FREE:    return "FREE";
    case OP_REALLOC: return "REALLOC";
    default:         return "UNKNOWN";
    }
}

static void pause_for(unsigned milliseconds)
{
    struct timespec delay = {
        .tv_sec = milliseconds / 1000,
        .tv_nsec = (long)(milliseconds % 1000) * 1000000L
    };
    nanosleep(&delay, NULL);
}

static int perform_demo_op(const operation_t *op)
{
    sim_slot_t *slot = &slots[op->slot];
    switch (op->kind) {
    case OP_ALLOC:
        if (slot->ptr) return -1;
        slot->ptr = use_buddy ? buddy_malloc(op->size) : my_malloc(op->size);
        if (!slot->ptr) return -1;
        slot->size = op->size;
        return 0;
    case OP_FREE:
        if (!slot->ptr) return -1;
        if (use_buddy) buddy_free(slot->ptr);
        else           my_free(slot->ptr);
        slot->ptr = NULL;
        slot->size = 0;
        return 0;
    case OP_REALLOC: {
        if (!slot->ptr) return -1;
        void *np = use_buddy ? buddy_realloc(slot->ptr, op->size)
                             : my_realloc(slot->ptr, op->size);
        if (!np) return -1;
        slot->ptr = np;
        slot->size = op->size;
        return 0;
    }
    default:
        return -1;
    }
}

static int run_demo(int clear, unsigned delay_ms)
{
    static const operation_t operations[] = {
        {OP_ALLOC, 0, 90000},    {OP_ALLOC, 1, 140000},
        {OP_ALLOC, 2, 70000},    {OP_ALLOC, 3, 110000},
        {OP_FREE, 1, 0},         {OP_FREE, 3, 0},
        {OP_ALLOC, 4, 120000},   {OP_REALLOC, 0, 180000},
        {OP_FREE, 2, 0},         {OP_ALLOC, 5, 50000},
        {OP_ALLOC, 6, 200000},   {OP_FREE, 4, 0},
        {OP_REALLOC, 5, 160000}, {OP_FREE, 0, 0},
        {OP_FREE, 5, 0},         {OP_FREE, 6, 0}
    };
    size_t total_steps = sizeof(operations) / sizeof(operations[0]);

    for (size_t i = 0; i < total_steps; i++) {
        int ok = perform_demo_op(&operations[i]);
        int chk = use_buddy ? buddy_check(0) : heap_check(0);
        if (ok != 0 || chk != 0) {
            fprintf(stderr, "\nsimulation failed at step %zu\n", i + 1);
            return EXIT_FAILURE;
        }
        if (clear) printf("\033[2J\033[H");
        printf("Custom Heap Allocator Simulator (Demo) | step %zu/%zu\n", i + 1, total_steps);
        printf("strategy: %-15s operation: %-7s slot=%d size=%zu\n\n",
               active_strategy_name(), operation_name(operations[i].kind),
               operations[i].slot, operations[i].size);
        printf("Legend: # allocated, . free\n");
        sim_print_map(80);
        sim_print_stats();
        printf("\nSlots: ");
        for (int s = 0; s < DEMO_SLOTS; s++)
            printf("[%d:%s] ", s, slots[s].ptr ? "USED" : "----");
        putchar('\n');
        fflush(stdout);
        if (i + 1 < total_steps && delay_ms > 0) pause_for(delay_ms);
    }
    return EXIT_SUCCESS;
}

/* ---- Interactive REPL Mode ---- */
static void print_help(void)
{
    puts("Commands:\n"
         "  malloc <bytes>            Allocate block into next available slot\n"
         "  calloc <n> <size>         Zero-initialized allocation into next slot\n"
         "  realloc <slot> <bytes>    Resize allocation in <slot> (shows IN-PLACE vs MOVED)\n"
         "  align <align> <bytes>     Power-of-two aligned allocation (list strategies)\n"
         "  free <slot>               Free block in <slot> and coalesce neighbors\n"
         "  burst [count]             Run N (default 16) random malloc/free/realloc ops\n"
         "  clear                     Free all active slots (full arena coalesce)\n"
         "  strategy <name>           Switch to first_fit|next_fit|best_fit|worst_fit|\n"
         "                            explicit_fit|segregated_fit|buddy_system\n"
         "  guard <on|off>            Toggle redzone canary (0xA5) & free poison (0xDE)\n"
         "  slots                     List active allocation slots\n"
         "  blocks                    Dump physical heap blocks & free lists\n"
         "  map [width]               Render ASCII arena occupancy map\n"
         "  stats                     Show fragmentation & utilization metrics\n"
         "  check                     Run full heap invariant verifier\n"
         "  leaks                     Report all currently unfreed blocks\n"
         "  help | quit               Show help or exit");
}

static int run_repl(void)
{
    int interactive = isatty(STDIN_FILENO);
    if (interactive) {
        printf("Custom C11 Heap Allocator Interactive REPL (strategy: %s)\n",
               active_strategy_name());
        puts("Type 'help' for commands, or try: malloc 65536 | burst 20 | stats | clear");
        sim_print_map(MAP_WIDTH);
    }

    char line[256];
    while (1) {
        if (interactive) {
            printf("\n[%s]> ", active_strategy_name());
            fflush(stdout);
        }
        if (!fgets(line, sizeof line, stdin)) break;

        char *cmd = strtok(line, " \t\r\n");
        if (!cmd || cmd[0] == '#') continue;

        if (strcmp(cmd, "quit") == 0 || strcmp(cmd, "exit") == 0) {
            break;
        } else if (strcmp(cmd, "help") == 0) {
            print_help();
        } else if (strcmp(cmd, "malloc") == 0) {
            char *arg = strtok(NULL, " \t\r\n");
            if (!arg) { puts("usage: malloc <bytes>"); continue; }
            size_t sz = (size_t)strtoull(arg, NULL, 0);
            int id = find_empty_slot();
            if (id < 0) { puts("All 64 slots full; free or clear first."); continue; }
            void *p = use_buddy ? buddy_malloc(sz) : my_malloc(sz);
            if (!p) {
                printf("  [OOM] malloc(%zu) returned NULL\n", sz);
            } else {
                slots[id].ptr = p;
                slots[id].size = sz;
                size_t usable = use_buddy ? buddy_usable_size(p) : my_usable_size(p);
                printf("  [slot %d] allocated req=%zuB usable=%zuB ptr=%p\n",
                       id, sz, usable, p);
                sim_print_map(MAP_WIDTH);
            }
        } else if (strcmp(cmd, "calloc") == 0) {
            char *a1 = strtok(NULL, " \t\r\n");
            char *a2 = strtok(NULL, " \t\r\n");
            if (!a1 || !a2) { puts("usage: calloc <nmemb> <size>"); continue; }
            size_t n = (size_t)strtoull(a1, NULL, 0);
            size_t sz = (size_t)strtoull(a2, NULL, 0);
            int id = find_empty_slot();
            if (id < 0) { puts("All 64 slots full."); continue; }
            void *p = use_buddy ? buddy_calloc(n, sz) : my_calloc(n, sz);
            if (!p) {
                printf("  [OOM] calloc(%zu, %zu) returned NULL\n", n, sz);
            } else {
                slots[id].ptr = p;
                slots[id].size = n * sz;
                printf("  [slot %d] zero-allocated %zuB ptr=%p\n", id, n * sz, p);
                sim_print_map(MAP_WIDTH);
            }
        } else if (strcmp(cmd, "realloc") == 0) {
            char *a1 = strtok(NULL, " \t\r\n");
            char *a2 = strtok(NULL, " \t\r\n");
            if (!a1 || !a2) { puts("usage: realloc <slot> <bytes>"); continue; }
            int id = atoi(a1);
            size_t sz = (size_t)strtoull(a2, NULL, 0);
            if (id < 0 || id >= MAX_SLOTS || !slots[id].ptr) {
                printf("  slot %d is empty or out of range\n", id);
                continue;
            }
            void *old_p = slots[id].ptr;
            void *np = use_buddy ? buddy_realloc(old_p, sz) : my_realloc(old_p, sz);
            if (sz == 0) {
                slots[id].ptr = NULL;
                slots[id].size = 0;
                printf("  [slot %d] freed via realloc(0)\n", id);
            } else if (!np) {
                printf("  [OOM] realloc(slot %d, %zu) failed; original block intact\n", id, sz);
            } else {
                slots[id].ptr = np;
                slots[id].size = sz;
                printf("  [slot %d] resized to %zuB (%s) ptr=%p\n",
                       id, sz, (np == old_p) ? "IN-PLACE" : "MOVED", np);
            }
            sim_print_map(MAP_WIDTH);
        } else if (strcmp(cmd, "align") == 0) {
            char *a1 = strtok(NULL, " \t\r\n");
            char *a2 = strtok(NULL, " \t\r\n");
            if (!a1 || !a2) { puts("usage: align <alignment> <bytes>"); continue; }
            if (use_buddy) {
                puts("  arbitrary >16B alignment is supported on list strategies (switch via 'strategy segregated_fit')");
                continue;
            }
            size_t al = (size_t)strtoull(a1, NULL, 0);
            size_t sz = (size_t)strtoull(a2, NULL, 0);
            int id = find_empty_slot();
            if (id < 0) { puts("All 64 slots full."); continue; }
            void *p = my_aligned_alloc(al, sz);
            if (!p) {
                printf("  aligned_alloc(%zu, %zu) returned NULL (ensure power-of-two alignment)\n", al, sz);
            } else {
                slots[id].ptr = p;
                slots[id].size = sz;
                printf("  [slot %d] aligned(%zuB) req=%zuB ptr=%p (addr %% %zu == %zu)\n",
                       id, al, sz, p, al, (size_t)((uintptr_t)p % al));
                sim_print_map(MAP_WIDTH);
            }
        } else if (strcmp(cmd, "free") == 0) {
            char *arg = strtok(NULL, " \t\r\n");
            if (!arg) { puts("usage: free <slot>"); continue; }
            int id = atoi(arg);
            if (id < 0 || id >= MAX_SLOTS || !slots[id].ptr) {
                printf("  slot %d is already empty\n", id);
                continue;
            }
            if (use_buddy) buddy_free(slots[id].ptr);
            else           my_free(slots[id].ptr);
            slots[id].ptr = NULL;
            slots[id].size = 0;
            printf("  [slot %d] freed and coalesced\n", id);
            sim_print_map(MAP_WIDTH);
        } else if (strcmp(cmd, "burst") == 0) {
            char *arg = strtok(NULL, " \t\r\n");
            int n = arg ? atoi(arg) : 16;
            if (n <= 0) n = 16;
            if (n > 10000) n = 10000;
            int allocs = 0, frees = 0, reallocs = 0;
            for (int k = 0; k < n; k++) {
                int id = (int)(next_rng() % MAX_SLOTS);
                if (slots[id].ptr) {
                    if ((next_rng() & 3u) == 0) {
                        size_t nsz = 512 + (size_t)(next_rng() % 32768);
                        void *np = use_buddy ? buddy_realloc(slots[id].ptr, nsz)
                                             : my_realloc(slots[id].ptr, nsz);
                        if (np) { slots[id].ptr = np; slots[id].size = nsz; reallocs++; }
                    } else {
                        if (use_buddy) buddy_free(slots[id].ptr);
                        else           my_free(slots[id].ptr);
                        slots[id].ptr = NULL;
                        slots[id].size = 0;
                        frees++;
                    }
                } else {
                    size_t sz = 512 + (size_t)(next_rng() % 32768);
                    void *p = use_buddy ? buddy_malloc(sz) : my_malloc(sz);
                    if (p) { slots[id].ptr = p; slots[id].size = sz; allocs++; }
                }
            }
            printf("  burst(%d): +%d allocs, %d reallocs, -%d frees\n",
                   n, allocs, reallocs, frees);
            sim_print_map(MAP_WIDTH);
            sim_print_stats();
        } else if (strcmp(cmd, "clear") == 0) {
            int freed = 0;
            for (int i = 0; i < MAX_SLOTS; i++) {
                if (slots[i].ptr) {
                    if (use_buddy) buddy_free(slots[i].ptr);
                    else           my_free(slots[i].ptr);
                    slots[i].ptr = NULL;
                    slots[i].size = 0;
                    freed++;
                }
            }
            printf("  freed %d active slot(s); arena fully coalesced.\n", freed);
            sim_print_map(MAP_WIDTH);
            sim_print_stats();
        } else if (strcmp(cmd, "strategy") == 0) {
            char *arg = strtok(NULL, " \t\r\n");
            if (!arg) {
                printf("  active strategy: %s\n", active_strategy_name());
                continue;
            }
            strategy_t st = current_strat;
            int bm = 0;
            if (parse_strategy(arg, &st, &bm) != 0) {
                printf("  unknown strategy '%s'\n", arg);
                continue;
            }
            reset_arena(st, bm);
            printf("  switched arena to '%s'\n", active_strategy_name());
            sim_print_map(MAP_WIDTH);
        } else if (strcmp(cmd, "guard") == 0) {
            char *arg = strtok(NULL, " \t\r\n");
            if (!arg) {
                printf("  guard mode is %s\n", allocator_get_guard_mode() ? "ON" : "OFF");
                continue;
            }
            int en = (strcmp(arg, "on") == 0 || strcmp(arg, "1") == 0);
            allocator_set_guard_mode(en);
            printf("  guard mode (redzone canary + free poison) set to %s\n", en ? "ON" : "OFF");
        } else if (strcmp(cmd, "slots") == 0) {
            int any = 0;
            for (int i = 0; i < MAX_SLOTS; i++) {
                if (slots[i].ptr) {
                    printf("  [slot %2d] ptr=%p requested=%zuB\n", i, slots[i].ptr, slots[i].size);
                    any = 1;
                }
            }
            if (!any) puts("  (no active slots)");
        } else if (strcmp(cmd, "blocks") == 0 || strcmp(cmd, "dump") == 0) {
            if (use_buddy) buddy_dump();
            else           heap_dump();
        } else if (strcmp(cmd, "map") == 0) {
            char *arg = strtok(NULL, " \t\r\n");
            sim_print_map(arg ? atoi(arg) : MAP_WIDTH);
        } else if (strcmp(cmd, "stats") == 0) {
            sim_print_stats();
        } else if (strcmp(cmd, "check") == 0) {
            int rc = use_buddy ? buddy_check(0) : heap_check(0);
            printf("  invariant check: %s\n", rc == 0 ? "OK (0 errors)" : "CORRUPTED");
        } else if (strcmp(cmd, "leaks") == 0) {
            size_t leaked = use_buddy ? buddy_report_leaks() : allocator_report_leaks();
            if (leaked == 0) puts("  0 leaked bytes (heap is clean).");
        } else {
            printf("  unknown command '%s' (type 'help' for usage)\n", cmd);
        }
    }
    return EXIT_SUCCESS;
}

static void usage(const char *program)
{
    fprintf(stderr,
            "usage: %s [--demo] [--repl] [--no-clear] [--strategy NAME] [delay_ms]\n"
            "  strategies: first_fit, next_fit, best_fit, worst_fit, explicit_fit, segregated_fit, buddy_system\n",
            program);
}

int main(int argc, char **argv)
{
    unsigned delay_ms = 350;
    int clear = 1;
    int demo_mode = 0;
    int repl_explicit = 0;
    strategy_t strat = EXPLICIT_FIT;
    int buddy_mode = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--demo") == 0) {
            demo_mode = 1;
        } else if (strcmp(argv[i], "--repl") == 0) {
            repl_explicit = 1;
        } else if (strcmp(argv[i], "--no-clear") == 0) {
            clear = 0;
            demo_mode = 1;
        } else if (strcmp(argv[i], "--strategy") == 0 && i + 1 < argc) {
            if (parse_strategy(argv[++i], &strat, &buddy_mode) != 0) {
                usage(argv[0]);
                return EXIT_FAILURE;
            }
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return EXIT_SUCCESS;
        } else {
            char *end = NULL;
            unsigned long value = strtoul(argv[i], &end, 10);
            if (*argv[i] == '\0' || *end != '\0' || value > 60000) {
                usage(argv[0]);
                return EXIT_FAILURE;
            }
            delay_ms = (unsigned)value;
            demo_mode = 1;
        }
    }

    if (reset_arena(strat, buddy_mode) != 0) {
        fprintf(stderr, "arena initialization failed\n");
        return EXIT_FAILURE;
    }

    int rc = (demo_mode && !repl_explicit) ? run_demo(clear, delay_ms) : run_repl();
    buddy_destroy();
    allocator_destroy();
    return rc;
}
