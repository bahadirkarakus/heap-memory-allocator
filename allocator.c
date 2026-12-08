/*
 * Boundary-Tag List-Based Heap Allocator
 * Supports Implicit Lists (First/Next/Best/Worst-Fit), Intrusive Doubly-Linked
 * Explicit Free List (EXPLICIT_FIT), and 16-Bucket Size-Class Segregated Free
 * Lists with O(1) Bitmask Non-Empty Lookup (SEGREGATED_FIT).
 *
 * Block layout (16-byte aligned address, block size is a multiple of 16):
 *
 *   +--------------------+--------------------+----------------+--------------------+
 *   | size | alloc bit   | requested (8 byte) |  payload ...   | footer = header    |
 *   |      (8 byte)      | (or prev_free ptr) | (or next_free) |     (8 byte)       |
 *   +--------------------+--------------------+----------------+--------------------+
 *   ^ block start        ^ +8                 ^ +16 (16-byte aligned user payload)
 *
 * - size: total block size (header + payload + footer), lower 4 bits reserved for flags.
 * - requested: user requested size when allocated; prev_free pointer when free.
 * - footer: copy of size_alloc. Enables O(1) bidirectional coalescing.
 * - Optional Guard Mode: fills trailing padding slack [requested .. usable) with
 *   REDZONE_CANARY (0xA5) to detect heap buffer overflows, and fills freed payloads
 *   with FREE_POISON (0xDE) to surface use-after-free bugs.
 */

#define _GNU_SOURCE
#include "allocator.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

#define ALIGNMENT        16
#define HDR_SIZE         16
#define FTR_SIZE         8
#define OVERHEAD         (HDR_SIZE + FTR_SIZE)
#define MIN_BLOCK        32
#define NUM_SEG_CLASSES  16

#define REDZONE_CANARY   ((unsigned char)0xA5)
#define FREE_POISON      ((unsigned char)0xDE)

typedef struct hdr {
    size_t size_alloc; /* block size | alloc bit */
    size_t requested;  /* allocated: requested size; free: prev_free pointer */
} hdr_t;

/* ---- global state ---- */
static char       *arena               = NULL;
static size_t      current_arena_size  = DEFAULT_ARENA_SIZE;
static hdr_t      *heap_start          = NULL;
static char       *heap_end            = NULL;
static hdr_t      *rover               = NULL; /* for NEXT_FIT */
static hdr_t      *free_head           = NULL; /* for EXPLICIT_FIT (LIFO, doubly-linked) */
static hdr_t      *seg_heads[NUM_SEG_CLASSES]; /* for SEGREGATED_FIT */
static uint32_t    seg_nonempty_mask   = 0;    /* bitmask of non-empty segregated buckets */
static strategy_t  strategy            = FIRST_FIT;
static size_t      err_count           = 0;
static int         guard_mode          = 0;

/* Recursive mutex for thread safety */
static pthread_mutex_t alloc_lock;
static pthread_once_t  lock_once = PTHREAD_ONCE_INIT;

static void init_recursive_lock(void)
{
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&alloc_lock, &attr);
    pthread_mutexattr_destroy(&attr);
}

static inline void lock_heap(void)
{
    pthread_once(&lock_once, init_recursive_lock);
    pthread_mutex_lock(&alloc_lock);
}

static inline void unlock_heap(void)
{
    pthread_mutex_unlock(&alloc_lock);
}

/* ---- block helpers ---- */
static inline size_t  blk_size(const hdr_t *h)  { return h->size_alloc & ~(size_t)15; }
static inline int     blk_alloc(const hdr_t *h) { return (int)(h->size_alloc & 1); }
static inline size_t *footer_of(hdr_t *h)       { return (size_t *)((char *)h + blk_size(h) - FTR_SIZE); }
static inline hdr_t  *next_blk(hdr_t *h)        { return (hdr_t *)((char *)h + blk_size(h)); }
static inline int     has_next(hdr_t *h)        { return (char *)next_blk(h) < heap_end; }
static inline void   *payload_of(hdr_t *h)      { return (char *)h + HDR_SIZE; }
static inline size_t  align_up(size_t n)        { return (n + ALIGNMENT - 1) & ~(size_t)(ALIGNMENT - 1); }

/* Doubly-linked list pointers stored in free blocks (offset 8 and offset 16) */
static inline hdr_t **free_prev_slot(hdr_t *h)  { return (hdr_t **)&h->requested; }
static inline hdr_t **free_next_slot(hdr_t *h)  { return (hdr_t **)payload_of(h); }

/*
 * Maps total block size (>= 32, multiple of 16) to one of 16 segregated size classes:
 *   0: 32 B          1: 48 B          2: 64 B          3: 80..96 B
 *   4: 112..128 B    5: 144..256 B    6: 272..512 B    7: 528..1024 B
 *   8: ..2048 B      9: ..4096 B     10: ..8192 B     11: ..16384 B
 *  12: ..32768 B    13: ..65536 B    14: ..131072 B   15: > 131072 B
 *
 * Notice every block in class (c + 1) is strictly larger than the maximum size in class c,
 * allowing O(1) bit-scan lookup across higher classes!
 */
static inline unsigned seg_index(size_t sz)
{
    if (sz <= 32)  return 0;
    if (sz <= 48)  return 1;
    if (sz <= 64)  return 2;
    if (sz <= 96)  return 3;
    if (sz <= 128) return 4;
    /* For sz > 128, find ceil(log2(sz)): (sz - 1) >= 128 => bit position >= 7 */
    unsigned top_bit = 63u - (unsigned)__builtin_clzll((unsigned long long)(sz - 1));
    unsigned idx = top_bit - 2u; /* (128..256] -> top_bit=7 -> idx=5 */
    return idx < NUM_SEG_CLASSES ? idx : (NUM_SEG_CLASSES - 1);
}

/* ---- guard mode helpers (redzone canary & free poisoning) ---- */
static inline void apply_redzone(hdr_t *h)
{
    if (!guard_mode || !blk_alloc(h)) return;
    size_t usable = blk_size(h) - OVERHEAD;
    if (h->requested < usable) {
        memset((unsigned char *)payload_of(h) + h->requested,
               REDZONE_CANARY, usable - h->requested);
    }
}

static inline int check_redzone(hdr_t *h)
{
    if (!guard_mode || !blk_alloc(h)) return 1;
    size_t usable = blk_size(h) - OVERHEAD;
    const unsigned char *p = (const unsigned char *)payload_of(h);
    for (size_t i = h->requested; i < usable; i++) {
        if (p[i] != REDZONE_CANARY) return 0;
    }
    return 1;
}

static inline void poison_free_payload(hdr_t *h)
{
    if (!guard_mode) return;
    /* Offset +16..+23 holds free_next_slot(h); poison remaining free payload [8 .. usable) */
    size_t usable = blk_size(h) - OVERHEAD;
    if (usable > sizeof(hdr_t *)) {
        memset((unsigned char *)payload_of(h) + sizeof(hdr_t *),
               FREE_POISON, usable - sizeof(hdr_t *));
    }
}

/* ---- intrusive free-list management (both EXPLICIT_FIT & SEGREGATED_FIT) ---- */
static void free_list_insert(hdr_t *h)
{
    if (strategy == SEGREGATED_FIT) {
        unsigned idx = seg_index(blk_size(h));
        hdr_t *head = seg_heads[idx];
        *free_prev_slot(h) = NULL;
        *free_next_slot(h) = head;
        if (head) *free_prev_slot(head) = h;
        seg_heads[idx] = h;
        seg_nonempty_mask |= (1u << idx);
    } else {
        *free_prev_slot(h) = NULL;
        *free_next_slot(h) = free_head;
        if (free_head) *free_prev_slot(free_head) = h;
        free_head = h;
    }
    poison_free_payload(h);
}

static void free_list_remove(hdr_t *h)
{
    hdr_t *prev = *free_prev_slot(h);
    hdr_t *next = *free_next_slot(h);
    if (strategy == SEGREGATED_FIT) {
        unsigned idx = seg_index(blk_size(h));
        if (prev) *free_next_slot(prev) = next;
        else      seg_heads[idx] = next;
        if (next) *free_prev_slot(next) = prev;
        if (!seg_heads[idx]) seg_nonempty_mask &= ~(1u << idx);
    } else {
        if (prev) *free_next_slot(prev) = next;
        else      free_head = next;
        if (next) *free_prev_slot(next) = prev;
    }
    *free_prev_slot(h) = NULL;
    *free_next_slot(h) = NULL;
}

static void set_block(hdr_t *h, size_t size, int alloc, size_t requested)
{
    h->size_alloc = size | (size_t)(alloc ? 1 : 0);
    h->requested  = requested;
    *footer_of(h) = h->size_alloc;
    if (alloc) apply_redzone(h);
}

/* Required total block size for payload; returns 0 on overflow */
static size_t needed_block(size_t size)
{
    if (size > current_arena_size - OVERHEAD) return 0;
    size_t need = align_up(size + OVERHEAD);
    return need < MIN_BLOCK ? MIN_BLOCK : need;
}

/* ---- init / destroy / config ---- */
const char *strategy_name(strategy_t s)
{
    static const char *names[] = {
        "first_fit",
        "next_fit",
        "best_fit",
        "worst_fit",
        "explicit_fit",
        "segregated_fit"
    };
    return (s >= 0 && s < NUM_STRATEGIES) ? names[s] : "unknown";
}

strategy_t allocator_get_strategy(void)
{
    return strategy;
}

void allocator_set_guard_mode(int enabled)
{
    lock_heap();
    guard_mode = enabled ? 1 : 0;
    unlock_heap();
}

int allocator_get_guard_mode(void)
{
    return guard_mode;
}

void allocator_destroy(void)
{
    lock_heap();
    if (arena) munmap(arena, current_arena_size);
    arena = NULL;
    heap_start = NULL;
    heap_end = NULL;
    rover = NULL;
    free_head = NULL;
    memset(seg_heads, 0, sizeof seg_heads);
    seg_nonempty_mask = 0;
    unlock_heap();
}

int allocator_init_sized(strategy_t s, size_t arena_bytes)
{
    if (s < 0 || s >= NUM_STRATEGIES) return -1;
    size_t aligned_arena = align_up(arena_bytes);
    if (aligned_arena < 4096) aligned_arena = 4096;

    lock_heap();
    allocator_destroy();
    void *p = mmap(NULL, aligned_arena, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { unlock_heap(); return -1; }

    arena              = p; /* page-aligned => 16-byte aligned */
    current_arena_size = aligned_arena;
    heap_start         = (hdr_t *)arena;
    heap_end           = arena + current_arena_size;
    strategy           = s;
    err_count          = 0;
    free_head          = NULL;
    memset(seg_heads, 0, sizeof seg_heads);
    seg_nonempty_mask  = 0;

    set_block(heap_start, current_arena_size, 0, 0);
    free_list_insert(heap_start);
    rover = heap_start;
    unlock_heap();
    return 0;
}

int allocator_init(strategy_t s)
{
    return allocator_init_sized(s, DEFAULT_ARENA_SIZE);
}

/* ---- placement search strategies ---- */
static hdr_t *find_first(size_t need)
{
    for (hdr_t *b = heap_start; (char *)b < heap_end; b = next_blk(b))
        if (!blk_alloc(b) && blk_size(b) >= need) return b;
    return NULL;
}

static hdr_t *find_next(size_t need)
{
    hdr_t *start = rover ? rover : heap_start;
    hdr_t *b = start;
    do {
        if (!blk_alloc(b) && blk_size(b) >= need) return b;
        b = next_blk(b);
        if ((char *)b >= heap_end) b = heap_start;
    } while (b != start);
    return NULL;
}

static hdr_t *find_best(size_t need)
{
    hdr_t *best = NULL;
    for (hdr_t *b = heap_start; (char *)b < heap_end; b = next_blk(b)) {
        if (blk_alloc(b) || blk_size(b) < need) continue;
        if (!best || blk_size(b) < blk_size(best)) {
            best = b;
            if (blk_size(b) == need) break; /* exact match */
        }
    }
    return best;
}

static hdr_t *find_worst(size_t need)
{
    hdr_t *worst = NULL;
    for (hdr_t *b = heap_start; (char *)b < heap_end; b = next_blk(b))
        if (!blk_alloc(b) && blk_size(b) >= need &&
            (!worst || blk_size(b) > blk_size(worst)))
            worst = b;
    return worst;
}

static hdr_t *find_explicit(size_t need)
{
    for (hdr_t *b = free_head; b != NULL; b = *free_next_slot(b))
        if (blk_size(b) >= need) return b;
    return NULL;
}

/*
 * Segregated Fit with bounded best-fit in target class + O(1) bitmask fallback:
 *  1) In target class `idx`, inspect up to 8 nodes for the tightest fit (early-exit on exact).
 *     If none found within the first 8, continue scanning `idx` for the first fit.
 *  2) If target class `idx` has no block >= need, use __builtin_ctz on `seg_nonempty_mask`
 *     to jump directly in O(1) to the smallest non-empty higher class, where EVERY block is
 *     guaranteed > max_size(idx) >= need!
 */
static hdr_t *find_segregated(size_t need)
{
    unsigned idx = seg_index(need);

    if (seg_nonempty_mask & (1u << idx)) {
        hdr_t *best = NULL;
        unsigned scanned = 0;
        for (hdr_t *b = seg_heads[idx]; b != NULL; b = *free_next_slot(b)) {
            size_t sz = blk_size(b);
            if (sz >= need) {
                if (sz == need) return b;
                if (!best || sz < blk_size(best)) best = b;
                if (++scanned >= 8) return best;
            }
        }
        if (best) return best;
    }

    uint32_t higher_mask = seg_nonempty_mask & (~0u << (idx + 1));
    while (higher_mask) {
        unsigned c = (unsigned)__builtin_ctz(higher_mask);
        /* For classes 0..14, any block in c > idx is strictly >= need.
         * Class 15 (>128 KiB) is the open-ended top bucket, so verify blk_size >= need. */
        for (hdr_t *b = seg_heads[c]; b != NULL; b = *free_next_slot(b)) {
            if (blk_size(b) >= need) return b;
        }
        higher_mask &= higher_mask - 1;
    }
    return NULL;
}

static hdr_t *find_fit(size_t need)
{
    switch (strategy) {
    case FIRST_FIT:      return find_first(need);
    case NEXT_FIT:       return find_next(need);
    case BEST_FIT:       return find_best(need);
    case WORST_FIT:      return find_worst(need);
    case EXPLICIT_FIT:   return find_explicit(need);
    case SEGREGATED_FIT: return find_segregated(need);
    default:             return NULL;
    }
}

/* ---- split + placement ---- */
static void place(hdr_t *h, size_t need, size_t requested)
{
    size_t total = blk_size(h);
    free_list_remove(h);
    if (total - need >= MIN_BLOCK) {          /* split remainder into a new free block */
        set_block(h, need, 1, requested);
        hdr_t *rest = next_blk(h);
        set_block(rest, total - need, 0, 0);
        free_list_insert(rest);
        rover = rest;
    } else {                                  /* internal fragmentation: use entire block */
        set_block(h, total, 1, requested);
        rover = has_next(h) ? next_blk(h) : heap_start;
    }
}

/* ---- coalesce: merge free block with adjacent free neighbors in O(1) ---- */
static hdr_t *coalesce(hdr_t *h)
{
    size_t size = blk_size(h);

    if (has_next(h)) {
        hdr_t *n = next_blk(h);
        if (!blk_alloc(n)) {
            free_list_remove(n);
            if (rover == n) rover = h;
            size += blk_size(n);
        }
    }
    if (h != heap_start) {
        size_t psize = *(size_t *)((char *)h - FTR_SIZE) & ~(size_t)15;
        hdr_t *p = (hdr_t *)((char *)h - psize);
        if (!blk_alloc(p)) {
            free_list_remove(p);
            if (rover == h) rover = p;
            h = p;
            size += psize;
        }
    }
    set_block(h, size, 0, 0);
    free_list_insert(h);
    return h;
}

/* ---- public API ---- */
void *my_malloc(size_t size)
{
    lock_heap();
    if (!arena && allocator_init(FIRST_FIT) != 0) { unlock_heap(); return NULL; }
    if (size == 0) { unlock_heap(); return NULL; }

    size_t need = needed_block(size);
    if (!need) { unlock_heap(); return NULL; }

    hdr_t *h = find_fit(need);
    if (!h) { unlock_heap(); return NULL; }
    place(h, need, size);
    void *res = payload_of(h);
    unlock_heap();
    return res;
}

/* Checks whether p points to a valid block payload inside this arena */
static int valid_ptr(void *p)
{
    char *c = p;
    if (!arena || ((uintptr_t)c & (ALIGNMENT - 1))) return 0;
    if (c - HDR_SIZE < (char *)heap_start || c >= heap_end) return 0;
    hdr_t *h = (hdr_t *)(c - HDR_SIZE);
    size_t sz = blk_size(h);
    if (sz < MIN_BLOCK || (sz & (ALIGNMENT - 1)) || (char *)h + sz > heap_end) return 0;
    if (*footer_of(h) != h->size_alloc) return 0; /* corrupted boundary tag */
    return 1;
}

void my_free(void *ptr)
{
    if (!ptr) return;
    lock_heap();
    if (!valid_ptr(ptr)) {
        fprintf(stderr, "my_free: invalid or corrupted pointer %p\n", ptr);
        err_count++;
        unlock_heap();
        return;
    }
    hdr_t *h = (hdr_t *)((char *)ptr - HDR_SIZE);
    if (!blk_alloc(h)) {
        fprintf(stderr, "my_free: double free %p\n", ptr);
        err_count++;
        unlock_heap();
        return;
    }
    if (!check_redzone(h)) {
        fprintf(stderr, "my_free: heap buffer overflow (redzone canary corrupted) at %p\n", ptr);
        err_count++;
    }
    set_block(h, blk_size(h), 0, 0);
    coalesce(h);
    unlock_heap();
}

void *my_calloc(size_t n, size_t size)
{
    if (n && size > SIZE_MAX / n) return NULL; /* multiplication overflow */
    size_t total = n * size;
    void *p = my_malloc(total);
    if (p) memset(p, 0, total);
    return p;
}

void *my_realloc(void *ptr, size_t size)
{
    if (!ptr) return my_malloc(size);
    if (size == 0) { my_free(ptr); return NULL; }

    lock_heap();
    if (!valid_ptr(ptr)) {
        fprintf(stderr, "my_realloc: invalid pointer %p\n", ptr);
        err_count++;
        unlock_heap();
        return NULL;
    }

    hdr_t *h = (hdr_t *)((char *)ptr - HDR_SIZE);
    if (!blk_alloc(h)) {
        fprintf(stderr, "my_realloc: pointer to free block %p\n", ptr);
        err_count++;
        unlock_heap();
        return NULL;
    }
    if (!check_redzone(h)) {
        fprintf(stderr, "my_realloc: heap buffer overflow (redzone canary corrupted) at %p\n", ptr);
        err_count++;
    }

    size_t need = needed_block(size);
    if (!need) { unlock_heap(); return NULL; }
    size_t cur = blk_size(h);

    /* 1) Current block is large enough (split and coalesce remainder if shrinking) */
    if (need <= cur) {
        if (cur - need >= MIN_BLOCK) {
            set_block(h, need, 1, size);
            hdr_t *rest = next_blk(h);
            set_block(rest, cur - need, 0, 0);
            rover = coalesce(rest);
        } else {
            h->requested = size;
            apply_redzone(h);
        }
        unlock_heap();
        return ptr;
    }

    /* 2) Expand in-place if the next block is free and large enough */
    if (has_next(h)) {
        hdr_t *n = next_blk(h);
        if (!blk_alloc(n) && cur + blk_size(n) >= need) {
            size_t total = cur + blk_size(n);
            free_list_remove(n);
            if (rover == n) rover = h;
            if (total - need >= MIN_BLOCK) {
                set_block(h, need, 1, size);
                hdr_t *rest = next_blk(h);
                set_block(rest, total - need, 0, 0);
                free_list_insert(rest);
                rover = rest;
            } else {
                set_block(h, total, 1, size);
            }
            unlock_heap();
            return ptr;
        }
    }

    /* 3) Allocate new block, copy payload, free old block */
    size_t old_req = h->requested;
    void *np = my_malloc(size);
    if (!np) { unlock_heap(); return NULL; }
    memcpy(np, ptr, old_req < size ? old_req : size);
    my_free(ptr);
    unlock_heap();
    return np;
}

void *my_aligned_alloc(size_t alignment, size_t size)
{
    if (alignment == 0 || (alignment & (alignment - 1)) != 0 || size == 0)
        return NULL;
    if (alignment <= ALIGNMENT)
        return my_malloc(size);

    lock_heap();
    if (!arena && allocator_init(FIRST_FIT) != 0) { unlock_heap(); return NULL; }

    size_t need = needed_block(size);
    if (!need) { unlock_heap(); return NULL; }

    for (hdr_t *b = heap_start; (char *)b < heap_end; b = next_blk(b)) {
        if (blk_alloc(b)) continue;
        size_t total = blk_size(b);
        if (total < need) continue;

        uintptr_t p_addr = (uintptr_t)payload_of(b);
        uintptr_t aligned_p = (p_addr + alignment - 1) & ~(uintptr_t)(alignment - 1);
        size_t front_pad = (size_t)(aligned_p - p_addr);

        while (front_pad > 0 && front_pad < MIN_BLOCK) {
            aligned_p += alignment;
            front_pad = (size_t)(aligned_p - p_addr);
        }
        if (front_pad + need > total) continue;

        if (front_pad > 0) {
            free_list_remove(b);
            hdr_t *aligned_blk = (hdr_t *)((char *)b + front_pad);
            set_block(b, front_pad, 0, 0);
            free_list_insert(b);
            set_block(aligned_blk, total - front_pad, 0, 0);
            free_list_insert(aligned_blk);
            b = aligned_blk;
        }
        place(b, need, size);
        void *res = payload_of(b);
        unlock_heap();
        return res;
    }
    unlock_heap();
    return NULL;
}

size_t my_usable_size(void *ptr)
{
    if (!ptr) return 0;
    lock_heap();
    if (!valid_ptr(ptr)) { unlock_heap(); return 0; }
    hdr_t *h = (hdr_t *)((char *)ptr - HDR_SIZE);
    size_t usable = blk_alloc(h) ? (blk_size(h) - OVERHEAD) : 0;
    unlock_heap();
    return usable;
}

int allocator_owns_ptr(const void *ptr)
{
    if (!ptr || !arena) return 0;
    const char *c = (const char *)ptr;
    return c >= arena && c < heap_end;
}

/* ---- metrics ---- */
void allocator_get_stats(alloc_stats_t *s)
{
    lock_heap();
    memset(s, 0, sizeof *s);
    s->errors = err_count;
    if (!arena) { unlock_heap(); return; }
    s->heap_size = current_arena_size;
    for (hdr_t *b = heap_start; (char *)b < heap_end; b = next_blk(b)) {
        size_t sz = blk_size(b);
        if (blk_alloc(b)) {
            s->n_alloc_blocks++;
            s->used_block_bytes += sz;
            s->requested_bytes  += b->requested;
        } else {
            s->n_free_blocks++;
            s->free_bytes += sz;
            if (sz > s->largest_free) s->largest_free = sz;
        }
    }
    unlock_heap();
}

size_t allocator_get_blocks(alloc_block_info_t *out, size_t capacity)
{
    lock_heap();
    size_t count = 0;
    if (!arena) { unlock_heap(); return 0; }
    for (hdr_t *b = heap_start; (char *)b < heap_end; b = next_blk(b)) {
        if (out && count < capacity) {
            out[count].offset = (size_t)((char *)b - arena);
            out[count].size = blk_size(b);
            out[count].requested = blk_alloc(b) ? b->requested : 0;
            out[count].allocated = blk_alloc(b);
        }
        count++;
    }
    unlock_heap();
    return count;
}

double external_fragmentation(const alloc_stats_t *s)
{
    if (s->free_bytes == 0) return 0.0;
    return 1.0 - (double)s->largest_free / (double)s->free_bytes;
}

double internal_fragmentation(const alloc_stats_t *s)
{
    if (s->used_block_bytes == 0) return 0.0;
    return (double)(s->used_block_bytes - s->requested_bytes) / (double)s->used_block_bytes;
}

/* ---- debugging & verification ---- */
#define FAIL(...) do { fprintf(stderr, "heap_check: " __VA_ARGS__); fputc('\n', stderr); unlock_heap(); return -1; } while (0)

int heap_check(int verbose)
{
    lock_heap();
    if (!arena) FAIL("allocator not initialized");
    int prev_free = 0, rover_ok = (rover == NULL);
    size_t count = 0, heap_free_count = 0, list_free_count = 0;

    for (hdr_t *b = heap_start; (char *)b < heap_end; b = next_blk(b)) {
        size_t sz = blk_size(b);
        if ((uintptr_t)b & (ALIGNMENT - 1))       FAIL("block %p is not aligned", (void *)b);
        if (sz < MIN_BLOCK)                        FAIL("block %p is too small (%zu)", (void *)b, sz);
        if (sz & (ALIGNMENT - 1))                  FAIL("block %p size is not a multiple of 16", (void *)b);
        if ((char *)b + sz > heap_end)             FAIL("block %p extends past heap_end", (void *)b);
        if (*footer_of(b) != b->size_alloc)        FAIL("block %p header/footer mismatch", (void *)b);
        if (!blk_alloc(b) && prev_free)            FAIL("two adjacent free blocks at %p (missed coalesce)", (void *)b);
        if (blk_alloc(b) && b->requested > sz - OVERHEAD)
                                                   FAIL("block %p requested > capacity", (void *)b);
        if (blk_alloc(b) && !check_redzone(b))     FAIL("block %p redzone canary corrupted", (void *)b);
        if (!blk_alloc(b)) heap_free_count++;
        if (b == rover) rover_ok = 1;
        prev_free = !blk_alloc(b);
        count++;
        if (verbose) printf("  block %zu: %p size=%zu %s\n", count, (void *)b, sz,
                            blk_alloc(b) ? "ALLOC" : "FREE");
    }
    if (!rover_ok) FAIL("rover does not point to a valid block boundary");

    /* Free list invariant verification */
    if (strategy == SEGREGATED_FIT) {
        for (unsigned c = 0; c < NUM_SEG_CLASSES; c++) {
            int bit_set = (seg_nonempty_mask & (1u << c)) != 0;
            if (bit_set != (seg_heads[c] != NULL))
                FAIL("seg_nonempty_mask mismatch for class %u", c);

            hdr_t *prev = NULL;
            for (hdr_t *f = seg_heads[c]; f != NULL; f = *free_next_slot(f)) {
                if ((char *)f < (char *)heap_start || (char *)f >= heap_end)
                    FAIL("seg_list[%u] node %p out of heap bounds", c, (void *)f);
                if (blk_alloc(f))
                    FAIL("allocated block %p found in seg_list[%u]", (void *)f, c);
                if (seg_index(blk_size(f)) != c)
                    FAIL("block %p of size %zu in wrong seg_list[%u]", (void *)f, blk_size(f), c);
                if (*free_prev_slot(f) != prev)
                    FAIL("seg_list[%u] prev pointer mismatch at %p", c, (void *)f);
                prev = f;
                list_free_count++;
                if (list_free_count > count)
                    FAIL("cycle detected in seg_list[%u]", c);
            }
        }
    } else {
        hdr_t *prev = NULL;
        for (hdr_t *f = free_head; f != NULL; f = *free_next_slot(f)) {
            if ((char *)f < (char *)heap_start || (char *)f >= heap_end)
                FAIL("free_list node %p out of heap bounds", (void *)f);
            if (blk_alloc(f))
                FAIL("allocated block %p found in free_list", (void *)f);
            if (*free_prev_slot(f) != prev)
                FAIL("free_list prev pointer mismatch at %p", (void *)f);
            prev = f;
            list_free_count++;
            if (list_free_count > count)
                FAIL("cycle detected in free_list");
        }
    }
    if (list_free_count != heap_free_count)
        FAIL("free_list count (%zu) != heap free block count (%zu)",
             list_free_count, heap_free_count);

    unlock_heap();
    return 0;
}

void heap_dump(void)      { heap_check(1); }
int  allocator_check(void){ return heap_check(0); }
void allocator_dump(void) { heap_dump(); }

size_t allocator_report_leaks(void)
{
    lock_heap();
    if (!arena) { unlock_heap(); return 0; }
    size_t leaked_bytes = 0, leaked_blocks = 0;
    for (hdr_t *b = heap_start; (char *)b < heap_end; b = next_blk(b)) {
        if (blk_alloc(b)) {
            if (leaked_blocks == 0)
                fprintf(stderr, "=== MEMORY LEAK REPORT ===\n");
            leaked_blocks++;
            leaked_bytes += b->requested;
            fprintf(stderr, "  [LEAK #%zu] ptr=%p offset=%zu block=%zuB requested=%zuB\n",
                    leaked_blocks, payload_of(b), (size_t)((char *)b - arena),
                    blk_size(b), b->requested);
        }
    }
    if (leaked_blocks > 0) {
        fprintf(stderr, "Total: %zu unfreed bytes in %zu blocks.\n",
                leaked_bytes, leaked_blocks);
    }
    unlock_heap();
    return leaked_bytes;
}

void heap_map(int width)
{
    lock_heap();
    if (!arena || width <= 0) { unlock_heap(); return; }
    hdr_t *b = heap_start;
    size_t b_start = 0;
    putchar('[');
    for (int i = 0; i < width; i++) {
        size_t off = (size_t)i * current_arena_size / (size_t)width;
        while (b_start + blk_size(b) <= off && has_next(b)) {
            b_start += blk_size(b);
            b = next_blk(b);
        }
        putchar(blk_alloc(b) ? '#' : '.');
    }
    printf("]  (1 char = %zu bytes)\n", current_arena_size / (size_t)width);
    unlock_heap();
}
