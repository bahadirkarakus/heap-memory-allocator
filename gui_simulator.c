/*
 * Real-Time 60 FPS Heap Memory Allocator Visualizer (Raylib)
 *
 * Simultaneous dual-view visualization of the 1 MiB (2^20 B) arena:
 *   1) Top 1D Proportional Contiguous Arena Strip (with KB labels & hover outline)
 *   2) Left 2D 64x64 Memory Matrix (4,096 cells x 256 B = 1 MiB)
 *   3) Right-Top Real-Time Fragmentation & Utilization History Graph (200 samples)
 *   4) Right-Bottom Telemetry Dashboard + Mouse Hover Block Header/Tag Inspector
 *
 * Supports all 6 Boundary-Tag List strategies + Binary Buddy System across 3 live workloads.
 */

#include "allocator.h"
#include "buddy_allocator.h"

#include <raylib.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define WINDOW_WIDTH   1220
#define WINDOW_HEIGHT   730
#define MAX_BLOCKS     4096
#define SIM_SLOTS       192
#define GRID_DIM         64
#define GRID_CELLS     (GRID_DIM * GRID_DIM) /* 4,096 cells x 256 B = 1 MiB */
#define CELL_BYTES      256
#define HISTORY_LEN     200

/* Layout coordinates */
#define STRIP_X          36
#define STRIP_Y         112
#define STRIP_W        1148
#define STRIP_H          54

#define GRID_X           36
#define GRID_Y          198
#define CELL_PX           7
#define GRID_W         (GRID_DIM * CELL_PX) /* 448 px */
#define GRID_H         (GRID_DIM * CELL_PX) /* 448 px */

#define CHART_X         512
#define CHART_Y         198
#define CHART_W         672
#define CHART_H         205

#define INFO_X          512
#define INFO_Y          432
#define INFO_W          672
#define INFO_H          214

typedef enum {
    GUI_WORKLOAD_SAWTOOTH = 0,
    GUI_WORKLOAD_UNIFORM,
    GUI_WORKLOAD_PARETO,
    GUI_WORKLOAD_COUNT
} gui_workload_t;

typedef enum {
    CELL_FREE = 0,
    CELL_PAYLOAD = 1,
    CELL_WASTE = 2
} cell_state_t;

typedef struct {
    void  *ptr;
    size_t size;
} gui_slot_t;

typedef struct {
    strategy_t     strategy;
    int            use_buddy;
    gui_workload_t workload;
    int            paused;
    uint32_t       rng;
    size_t         ops_done;
    size_t         alloc_attempts;
    size_t         alloc_successes;
    char           last_event[128];
    gui_slot_t     slots[SIM_SLOTS];

    float          ext_hist[HISTORY_LEN];
    float          int_hist[HISTORY_LEN];
    float          util_hist[HISTORY_LEN];
    int            hist_count;
    int            hist_head;
} sim_ctx_t;

static const Color COL_BG        = { 15,  20,  30, 255 };
static const Color COL_PANEL     = { 24,  32,  46, 255 };
static const Color COL_BORDER    = { 58,  72,  96, 255 };
static const Color COL_FREE      = { 44,  54,  70, 255 };
static const Color COL_PAYLOAD   = { 52, 148, 235, 255 }; /* Allocated Payload (Blue) */
static const Color COL_WASTE     = { 232, 138, 42, 255 }; /* Internal Frag / Overhead (Orange) */
static const Color COL_HOVER     = { 250, 204, 21, 255 }; /* Gold highlight */
static const Color COL_EXT_LINE  = { 56, 189, 248, 255 }; /* Cyan */
static const Color COL_INT_LINE  = { 251, 146, 60, 255 }; /* Orange */
static const Color COL_UTIL_LINE = { 52, 211, 153, 255 }; /* Emerald */

static uint32_t xorshift32(uint32_t *state)
{
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static const char *gui_workload_name(gui_workload_t w)
{
    static const char *names[] = {
        "Sawtooth Burst",
        "Uniform (1B-12KB)",
        "Pareto Small-Obj"
    };
    return names[w % GUI_WORKLOAD_COUNT];
}

static const char *ctx_strategy_label(const sim_ctx_t *ctx)
{
    return ctx->use_buddy ? "buddy_system" : strategy_name(ctx->strategy);
}

static void push_history(sim_ctx_t *ctx, float ext, float in_f, float util)
{
    int idx;
    if (ctx->hist_count < HISTORY_LEN) {
        idx = (ctx->hist_head + ctx->hist_count) % HISTORY_LEN;
        ctx->hist_count++;
    } else {
        idx = ctx->hist_head;
        ctx->hist_head = (ctx->hist_head + 1) % HISTORY_LEN;
    }
    ctx->ext_hist[idx] = ext;
    ctx->int_hist[idx] = in_f;
    ctx->util_hist[idx] = util;
}

static void snapshot_metrics(const sim_ctx_t *ctx, alloc_stats_t *stats,
                             alloc_block_info_t *blocks, size_t *block_count,
                             double *ext_frag, double *int_frag)
{
    memset(stats, 0, sizeof(*stats));
    if (ctx->use_buddy) {
        buddy_stats_t b;
        buddy_get_stats(&b);
        stats->heap_size        = b.heap_size;
        stats->free_bytes       = b.free_bytes;
        stats->largest_free     = b.largest_free;
        stats->used_block_bytes = b.used_block_bytes;
        stats->requested_bytes  = b.requested_bytes;
        stats->n_alloc_blocks   = b.n_alloc_blocks;
        stats->n_free_blocks    = b.n_free_blocks;
        stats->errors           = b.errors;
        *ext_frag = buddy_external_fragmentation(&b);
        *int_frag = buddy_internal_fragmentation(&b);
        *block_count = buddy_get_blocks((buddy_block_info_t *)blocks, MAX_BLOCKS);
    } else {
        allocator_get_stats(stats);
        *ext_frag = external_fragmentation(stats);
        *int_frag = internal_fragmentation(stats);
        *block_count = allocator_get_blocks(blocks, MAX_BLOCKS);
    }
}

static void record_current_sample(sim_ctx_t *ctx)
{
    alloc_stats_t s;
    double ext = 0.0, in_f = 0.0;
    size_t dummy = 0;
    snapshot_metrics(ctx, &s, NULL, &dummy, &ext, &in_f);
    float util = s.heap_size ? (float)s.used_block_bytes / (float)s.heap_size : 0.0f;
    push_history(ctx, (float)ext, (float)in_f, util);
}

static void reset_sim(sim_ctx_t *ctx, strategy_t strat, int use_buddy)
{
    ctx->strategy = strat;
    ctx->use_buddy = use_buddy;
    ctx->rng = 0xC0FFEEu;
    ctx->ops_done = 0;
    ctx->alloc_attempts = 0;
    ctx->alloc_successes = 0;
    ctx->hist_count = 0;
    ctx->hist_head = 0;
    memset(ctx->slots, 0, sizeof(ctx->slots));

    if (use_buddy) {
        allocator_destroy();
        buddy_init();
    } else {
        buddy_destroy();
        allocator_init(strat);
    }
    snprintf(ctx->last_event, sizeof(ctx->last_event),
             "Initialized 1 MiB arena [%s | %s]",
             ctx_strategy_label(ctx), gui_workload_name(ctx->workload));
    record_current_sample(ctx);
}

static void clear_all_allocations(sim_ctx_t *ctx)
{
    size_t freed = 0;
    for (int i = 0; i < SIM_SLOTS; i++) {
        if (ctx->slots[i].ptr) {
            if (ctx->use_buddy) buddy_free(ctx->slots[i].ptr);
            else                my_free(ctx->slots[i].ptr);
            ctx->slots[i].ptr = NULL;
            ctx->slots[i].size = 0;
            freed++;
        }
    }
    snprintf(ctx->last_event, sizeof(ctx->last_event),
             "CLEAR: Freed %zu blocks -> Coalesced into 1 contiguous 1,048,576 B block", freed);
    record_current_sample(ctx);
}

static size_t pick_gui_size(sim_ctx_t *ctx)
{
    uint32_t r = xorshift32(&ctx->rng);
    switch (ctx->workload) {
    case GUI_WORKLOAD_UNIFORM:
        return 256 + (size_t)(r % 12288);
    case GUI_WORKLOAD_PARETO: {
        uint32_t pct = r % 100;
        uint32_t r2 = xorshift32(&ctx->rng);
        if (pct < 75) return 64 + (size_t)(r2 % 768);
        if (pct < 94) return 1024 + (size_t)(r2 % 4096);
        return 8192 + (size_t)(r2 % 32768);
    }
    case GUI_WORKLOAD_SAWTOOTH:
    default: {
        size_t phase = (ctx->ops_done / 96) % 3;
        if (phase == 0) return 1024 + (size_t)(r % 8192);
        if (phase == 1) return 256 + (size_t)(r % 3072);
        return 8192 + (size_t)(r % 36864);
    }
    }
}

static void step_simulation(sim_ctx_t *ctx, int count)
{
    for (int k = 0; k < count; k++) {
        /* Sawtooth checkerboard free wave to visibly demonstrate external fragmentation */
        if (ctx->workload == GUI_WORKLOAD_SAWTOOTH && (ctx->ops_done % 96) == 64) {
            size_t wave_freed = 0;
            for (int s = 1; s < SIM_SLOTS; s += 2) {
                if (ctx->slots[s].ptr) {
                    if (ctx->use_buddy) buddy_free(ctx->slots[s].ptr);
                    else                my_free(ctx->slots[s].ptr);
                    ctx->slots[s].ptr = NULL;
                    ctx->slots[s].size = 0;
                    wave_freed++;
                }
            }
            snprintf(ctx->last_event, sizeof(ctx->last_event),
                     "Step %zu: Checkerboard Free Wave (-%zu odd slots freed)",
                     ctx->ops_done + 1, wave_freed);
        }

        int idx = (int)(xorshift32(&ctx->rng) % SIM_SLOTS);
        gui_slot_t *slot = &ctx->slots[idx];

        if (slot->ptr != NULL) {
            if ((xorshift32(&ctx->rng) & 3u) == 0) {
                size_t nsz = pick_gui_size(ctx);
                void *old_p = slot->ptr;
                void *np = ctx->use_buddy ? buddy_realloc(old_p, nsz)
                                          : my_realloc(old_p, nsz);
                if (np) {
                    slot->ptr = np;
                    slot->size = nsz;
                    snprintf(ctx->last_event, sizeof(ctx->last_event),
                             "Step %zu: REALLOC slot %d -> %zu B (%s)",
                             ctx->ops_done + 1, idx, nsz, (np == old_p) ? "in-place" : "moved");
                }
            } else {
                size_t old_sz = slot->size;
                if (ctx->use_buddy) buddy_free(slot->ptr);
                else                my_free(slot->ptr);
                slot->ptr = NULL;
                slot->size = 0;
                snprintf(ctx->last_event, sizeof(ctx->last_event),
                         "Step %zu: FREE slot %d (%zu B) + O(1) neighbor check",
                         ctx->ops_done + 1, idx, old_sz);
            }
        } else {
            size_t req = pick_gui_size(ctx);
            ctx->alloc_attempts++;
            void *p = ctx->use_buddy ? buddy_malloc(req) : my_malloc(req);
            if (p) {
                slot->ptr = p;
                slot->size = req;
                ctx->alloc_successes++;
                snprintf(ctx->last_event, sizeof(ctx->last_event),
                         "Step %zu: MALLOC slot %d (%zu B) -> OK",
                         ctx->ops_done + 1, idx, req);
            } else {
                snprintf(ctx->last_event, sizeof(ctx->last_event),
                         "Step %zu: MALLOC slot %d (%zu B) -> OOM (External Frag)",
                         ctx->ops_done + 1, idx, req);
            }
        }
        ctx->ops_done++;
    }
    record_current_sample(ctx);
}

static int find_block_at_offset(const alloc_block_info_t *blocks, size_t n, size_t byte_off)
{
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (byte_off < blocks[mid].offset) {
            hi = mid;
        } else if (byte_off >= blocks[mid].offset + blocks[mid].size) {
            lo = mid + 1;
        } else {
            return (int)mid;
        }
    }
    return -1;
}

static void render_dashboard(const sim_ctx_t *ctx, const alloc_stats_t *stats,
                             const alloc_block_info_t *blocks, size_t block_count,
                             double ext_frag, double int_frag, Vector2 mouse)
{
    ClearBackground(COL_BG);

    /* ---- Header ---- */
    DrawText("Custom C11 Heap Memory Allocator - Live Arena Visualizer", 36, 18, 25, RAYWHITE);
    DrawText("[1-6] List Strats  [7] Buddy  [W] Workload  [SPACE] Burst x24  [S] Step  [P] Pause  [C] Clear  [R] Reset",
             36, 52, 16, LIGHTGRAY);
    DrawText(ctx->last_event, 36, 78, 18, COL_HOVER);

    /* Strategy & Workload Badge */
    DrawRectangleRounded((Rectangle){ 840, 14, 344, 34 }, 0.25f, 6, COL_PANEL);
    DrawRectangleRoundedLines((Rectangle){ 840, 14, 344, 34 }, 0.25f, 6, COL_BORDER);
    char badge[128];
    snprintf(badge, sizeof(badge), "%s  |  %s%s",
             ctx_strategy_label(ctx), gui_workload_name(ctx->workload),
             ctx->paused ? " [PAUSED]" : "");
    DrawText(badge, 854, 22, 17, SKYBLUE);

    /* Detect hovered block from either 1D Strip or 2D 64x64 Grid */
    int hovered_idx = -1;
    if (stats->heap_size > 0 && block_count > 0) {
        if (CheckCollisionPointRec(mouse, (Rectangle){ STRIP_X, STRIP_Y, STRIP_W, STRIP_H })) {
            double frac = (double)(mouse.x - STRIP_X) / (double)STRIP_W;
            if (frac < 0.0) frac = 0.0;
            if (frac >= 0.999999) frac = 0.999999;
            size_t off = (size_t)(frac * (double)stats->heap_size);
            hovered_idx = find_block_at_offset(blocks, block_count, off);
        } else if (CheckCollisionPointRec(mouse, (Rectangle){ GRID_X, GRID_Y, GRID_W, GRID_H })) {
            int gx = (int)(mouse.x - GRID_X) / CELL_PX;
            int gy = (int)(mouse.y - GRID_Y) / CELL_PX;
            if (gx >= 0 && gx < GRID_DIM && gy >= 0 && gy < GRID_DIM) {
                size_t off = (size_t)(gy * GRID_DIM + gx) * CELL_BYTES;
                hovered_idx = find_block_at_offset(blocks, block_count, off);
            }
        }
    }

    /* ---- 1) Top 1D Proportional Contiguous Arena Strip ---- */
    DrawRectangle(STRIP_X, STRIP_Y, STRIP_W, STRIP_H, COL_FREE);
    for (size_t i = 0; i < block_count && i < MAX_BLOCKS && stats->heap_size > 0; i++) {
        float start = (float)blocks[i].offset / (float)stats->heap_size;
        float end   = (float)(blocks[i].offset + blocks[i].size) / (float)stats->heap_size;
        int x0 = STRIP_X + (int)(start * STRIP_W);
        int x1 = STRIP_X + (int)(end * STRIP_W);
        int w  = x1 - x0;
        if (w < 1) w = 1;

        if (blocks[i].allocated) {
            DrawRectangle(x0, STRIP_Y, w, STRIP_H, COL_PAYLOAD);
            if (blocks[i].size > blocks[i].requested) {
                float req_frac = (float)blocks[i].requested / (float)stats->heap_size;
                int rw = (int)(req_frac * STRIP_W);
                if (rw < 0) rw = 0;
                if (w > rw) {
                    DrawRectangle(x0 + rw, STRIP_Y, w - rw, STRIP_H, COL_WASTE);
                }
            }
        } else {
            DrawRectangle(x0, STRIP_Y, w, STRIP_H, COL_FREE);
        }
        DrawLine(x0, STRIP_Y, x0, STRIP_Y + STRIP_H, (Color){ 20, 26, 38, 255 });
        if (w >= 54) {
            char kb[24];
            snprintf(kb, sizeof(kb), "%zuK", blocks[i].size / 1024);
            DrawText(kb, x0 + 5, STRIP_Y + 19, 15, RAYWHITE);
        }
    }
    if (hovered_idx >= 0 && stats->heap_size > 0) {
        const alloc_block_info_t *hb = &blocks[hovered_idx];
        int hx = STRIP_X + (int)((float)hb->offset / (float)stats->heap_size * STRIP_W);
        int hw = (int)((float)hb->size / (float)stats->heap_size * STRIP_W);
        if (hw < 3) hw = 3;
        DrawRectangleLinesEx((Rectangle){ (float)hx, (float)STRIP_Y, (float)hw, (float)STRIP_H },
                             2.5f, COL_HOVER);
    }
    DrawRectangleLines(STRIP_X, STRIP_Y, STRIP_W, STRIP_H, COL_BORDER);

    /* ---- 2) Left 2D 64x64 Memory Cell Grid (4,096 x 256 B = 1 MiB) ---- */
    DrawText("2D Virtual Arena Map (64x64 = 4,096 cells x 256 B)", GRID_X, GRID_Y - 22, 17, RAYWHITE);
    unsigned char cell_state[GRID_CELLS];
    int cell_block[GRID_CELLS];
    memset(cell_state, CELL_FREE, sizeof(cell_state));
    for (int c = 0; c < GRID_CELLS; c++) cell_block[c] = -1;

    for (size_t i = 0; i < block_count && i < MAX_BLOCKS; i++) {
        size_t c_start = blocks[i].offset / CELL_BYTES;
        size_t c_end   = (blocks[i].offset + blocks[i].size + CELL_BYTES - 1) / CELL_BYTES;
        if (c_end > GRID_CELLS) c_end = GRID_CELLS;
        size_t payload_end_byte = blocks[i].offset + 16 + blocks[i].requested;
        for (size_t c = c_start; c < c_end; c++) {
            cell_block[c] = (int)i;
            if (!blocks[i].allocated) {
                cell_state[c] = CELL_FREE;
            } else {
                size_t cell_mid = c * CELL_BYTES + (CELL_BYTES / 2);
                cell_state[c] = (cell_mid < payload_end_byte) ? CELL_PAYLOAD : CELL_WASTE;
            }
        }
    }

    DrawRectangle(GRID_X - 2, GRID_Y - 2, GRID_W + 4, GRID_H + 4, COL_PANEL);
    for (int gy = 0; gy < GRID_DIM; gy++) {
        for (int gx = 0; gx < GRID_DIM; gx++) {
            int idx = gy * GRID_DIM + gx;
            Color cc = (cell_state[idx] == CELL_PAYLOAD) ? COL_PAYLOAD :
                       (cell_state[idx] == CELL_WASTE)   ? COL_WASTE   : COL_FREE;
            int px = GRID_X + gx * CELL_PX;
            int py = GRID_Y + gy * CELL_PX;
            DrawRectangle(px, py, CELL_PX - 1, CELL_PX - 1, cc);
            if (hovered_idx >= 0 && cell_block[idx] == hovered_idx) {
                DrawRectangleLines(px, py, CELL_PX - 1, CELL_PX - 1, COL_HOVER);
            }
        }
    }
    DrawRectangleLines(GRID_X - 2, GRID_Y - 2, GRID_W + 4, GRID_H + 4, COL_BORDER);

    /* ---- 3) Right-Top Real-Time Fragmentation & Utilization Chart ---- */
    DrawText("Live Fragmentation & Utilization Trajectory", CHART_X, CHART_Y - 22, 17, RAYWHITE);
    DrawRectangle(CHART_X, CHART_Y, CHART_W, CHART_H, COL_PANEL);
    for (int g = 1; g <= 3; g++) {
        int gy = CHART_Y + CHART_H - (CHART_H * g) / 4;
        DrawLine(CHART_X, gy, CHART_X + CHART_W, gy, (Color){ 40, 52, 72, 255 });
        char pct[16];
        snprintf(pct, sizeof(pct), "%d%%", g * 25);
        DrawText(pct, CHART_X + 6, gy - 14, 13, GRAY);
    }

    if (ctx->hist_count >= 2) {
        for (int k = 1; k < ctx->hist_count; k++) {
            int i0 = (ctx->hist_head + k - 1) % HISTORY_LEN;
            int i1 = (ctx->hist_head + k) % HISTORY_LEN;
            float x0 = (float)CHART_X + (float)(k - 1) / (float)(HISTORY_LEN - 1) * (float)CHART_W;
            float x1 = (float)CHART_X + (float)k / (float)(HISTORY_LEN - 1) * (float)CHART_W;

            float ye0 = (float)(CHART_Y + CHART_H) - ctx->ext_hist[i0] * (float)(CHART_H - 12);
            float ye1 = (float)(CHART_Y + CHART_H) - ctx->ext_hist[i1] * (float)(CHART_H - 12);
            DrawLineEx((Vector2){ x0, ye0 }, (Vector2){ x1, ye1 }, 2.0f, COL_EXT_LINE);

            float yi0 = (float)(CHART_Y + CHART_H) - ctx->int_hist[i0] * (float)(CHART_H - 12);
            float yi1 = (float)(CHART_Y + CHART_H) - ctx->int_hist[i1] * (float)(CHART_H - 12);
            DrawLineEx((Vector2){ x0, yi0 }, (Vector2){ x1, yi1 }, 2.0f, COL_INT_LINE);

            float yu0 = (float)(CHART_Y + CHART_H) - ctx->util_hist[i0] * (float)(CHART_H - 12);
            float yu1 = (float)(CHART_Y + CHART_H) - ctx->util_hist[i1] * (float)(CHART_H - 12);
            DrawLineEx((Vector2){ x0, yu0 }, (Vector2){ x1, yu1 }, 1.6f, COL_UTIL_LINE);
        }
    }
    DrawRectangleLines(CHART_X, CHART_Y, CHART_W, CHART_H, COL_BORDER);
    DrawRectangle(CHART_X + 252, CHART_Y + 14, 14, 3, COL_EXT_LINE);
    DrawText("External Frag", CHART_X + 272, CHART_Y + 8, 15, COL_EXT_LINE);
    DrawRectangle(CHART_X + 394, CHART_Y + 14, 14, 3, COL_INT_LINE);
    DrawText("Internal Frag", CHART_X + 414, CHART_Y + 8, 15, COL_INT_LINE);
    DrawRectangle(CHART_X + 532, CHART_Y + 14, 14, 3, COL_UTIL_LINE);
    DrawText("Arena Used",    CHART_X + 552, CHART_Y + 8, 15, COL_UTIL_LINE);

    /* ---- 4) Right-Bottom Telemetry & Hover Block Inspector ---- */
    DrawRectangle(INFO_X, INFO_Y, INFO_W, INFO_H, COL_PANEL);
    DrawRectangleLines(INFO_X, INFO_Y, INFO_W, INFO_H, COL_BORDER);
    DrawLine(INFO_X + 340, INFO_Y + 12, INFO_X + 340, INFO_Y + INFO_H - 12, COL_BORDER);

    DrawText("Arena Telemetry", INFO_X + 16, INFO_Y + 12, 19, SKYBLUE);
    char line[128];
    double sr = ctx->alloc_attempts ? (100.0 * (double)ctx->alloc_successes / (double)ctx->alloc_attempts) : 100.0;
    snprintf(line, sizeof(line), "Operations:      %zu  (Success: %.1f%%)", ctx->ops_done, sr);
    DrawText(line, INFO_X + 16, INFO_Y + 42, 16, RAYWHITE);
    snprintf(line, sizeof(line), "Used / Req:      %zu KB / %zu KB",
             stats->used_block_bytes / 1024, stats->requested_bytes / 1024);
    DrawText(line, INFO_X + 16, INFO_Y + 67, 16, RAYWHITE);
    snprintf(line, sizeof(line), "Free / Max Free: %zu KB / %zu KB",
             stats->free_bytes / 1024, stats->largest_free / 1024);
    DrawText(line, INFO_X + 16, INFO_Y + 92, 16, RAYWHITE);
    snprintf(line, sizeof(line), "Blocks:          %zu alloc  |  %zu free",
             stats->n_alloc_blocks, stats->n_free_blocks);
    DrawText(line, INFO_X + 16, INFO_Y + 117, 16, RAYWHITE);
    snprintf(line, sizeof(line), "External Frag:   %.2f%%", ext_frag * 100.0);
    DrawText(line, INFO_X + 16, INFO_Y + 145, 17, COL_EXT_LINE);
    snprintf(line, sizeof(line), "Internal Frag:   %.2f%%", int_frag * 100.0);
    DrawText(line, INFO_X + 16, INFO_Y + 172, 17, COL_INT_LINE);

    int rx = INFO_X + 356;
    DrawText("Block Header Inspector", rx, INFO_Y + 12, 19, COL_HOVER);
    if (hovered_idx >= 0 && (size_t)hovered_idx < block_count) {
        const alloc_block_info_t *b = &blocks[hovered_idx];
        size_t waste = b->allocated && b->size > b->requested ? (b->size - b->requested) : 0;
        double waste_pct = (b->allocated && b->size) ? (100.0 * (double)waste / (double)b->size) : 0.0;

        snprintf(line, sizeof(line), "Physical Block: #%d / %zu", hovered_idx, block_count);
        DrawText(line, rx, INFO_Y + 42, 16, RAYWHITE);
        snprintf(line, sizeof(line), "State:          %s", b->allocated ? "ALLOCATED" : "FREE");
        DrawText(line, rx, INFO_Y + 67, 16, b->allocated ? COL_UTIL_LINE : LIGHTGRAY);
        snprintf(line, sizeof(line), "Arena Offset:   0x%05zX (%zu B)", b->offset, b->offset);
        DrawText(line, rx, INFO_Y + 92, 16, RAYWHITE);
        snprintf(line, sizeof(line), "Total Size:     %zu B (%.2f KB)", b->size, (double)b->size / 1024.0);
        DrawText(line, rx, INFO_Y + 117, 16, RAYWHITE);
        snprintf(line, sizeof(line), "User Payload:   %zu B", b->requested);
        DrawText(line, rx, INFO_Y + 142, 16, COL_PAYLOAD);
        snprintf(line, sizeof(line), "Header+Pad:     %zu B (%.1f%%)", waste, waste_pct);
        DrawText(line, rx, INFO_Y + 167, 16, COL_WASTE);
    } else {
        DrawText("Hover mouse over any region in", rx, INFO_Y + 58, 16, LIGHTGRAY);
        DrawText("the 1D Arena Strip or 64x64 Grid", rx, INFO_Y + 82, 16, LIGHTGRAY);
        DrawText("to inspect live Knuth boundary", rx, INFO_Y + 106, 16, LIGHTGRAY);
        DrawText("tags or Buddy order headers.", rx, INFO_Y + 130, 16, LIGHTGRAY);
    }

    /* ---- Footer Legend ---- */
    int ly = 668;
    DrawRectangle(36,  ly, 18, 18, COL_PAYLOAD);
    DrawText("Allocated Payload", 62, ly + 1, 17, RAYWHITE);
    DrawRectangle(250, ly, 18, 18, COL_WASTE);
    DrawText("Internal Frag / Tag Overhead", 276, ly + 1, 17, RAYWHITE);
    DrawRectangle(555, ly, 18, 18, COL_FREE);
    DrawText("Free Contiguous Space", 581, ly + 1, 17, RAYWHITE);
    DrawText("Keys 1-6: first/next/best/worst/explicit/segregated  |  Key 7: buddy_system",
             36, ly + 30, 15, GRAY);
}

static void export_mode_screenshot(strategy_t strat, int use_buddy,
                                   size_t bursts, const char *filename)
{
    sim_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.workload = GUI_WORKLOAD_SAWTOOTH;
    reset_sim(&ctx, strat, use_buddy);

    for (size_t b = 0; b < bursts; b++) {
        step_simulation(&ctx, 3);
    }

    alloc_stats_t stats;
    static alloc_block_info_t blocks[MAX_BLOCKS];
    size_t block_count = 0;
    double ext_frag = 0.0, int_frag = 0.0;
    snapshot_metrics(&ctx, &stats, blocks, &block_count, &ext_frag, &int_frag);

    /* Hover a mid-heap block so the Block Inspector panel is demonstrated in screenshots */
    Vector2 demo_mouse = { STRIP_X + 260.0f, STRIP_Y + 20.0f };

    RenderTexture2D target = LoadRenderTexture(WINDOW_WIDTH, WINDOW_HEIGHT);
    BeginTextureMode(target);
    render_dashboard(&ctx, &stats, blocks, block_count, ext_frag, int_frag, demo_mouse);
    EndTextureMode();

    Image img = LoadImageFromTexture(target.texture);
    ImageFlipVertical(&img);
    ExportImage(img, filename);
    UnloadImage(img);
    UnloadRenderTexture(target);

    clear_all_allocations(&ctx);
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--export-screenshots") == 0) {
        SetTraceLogLevel(LOG_WARNING);
        SetConfigFlags(FLAG_WINDOW_HIDDEN);
        InitWindow(WINDOW_WIDTH, WINDOW_HEIGHT, "Custom Heap Allocator Visualizer");
        if (!IsWindowReady()) {
            fprintf(stderr, "gui_simulator: OpenGL window context unavailable\n");
            return 1;
        }
        export_mode_screenshot(FIRST_FIT,      0, 95, "assets/fig_gui_first_fit.png");
        export_mode_screenshot(EXPLICIT_FIT,   0, 95, "assets/fig_gui_explicit_fit.png");
        export_mode_screenshot(SEGREGATED_FIT, 0, 95, "assets/fig_gui_segregated_fit.png");
        export_mode_screenshot(FIRST_FIT,      1, 95, "assets/fig_gui_buddy.png");
        buddy_destroy();
        allocator_destroy();
        CloseWindow();
        return 0;
    }

    static sim_ctx_t ctx;
    static alloc_block_info_t blocks[MAX_BLOCKS];
    memset(&ctx, 0, sizeof(ctx));
    ctx.workload = GUI_WORKLOAD_SAWTOOTH;
    reset_sim(&ctx, SEGREGATED_FIT, 0);

    InitWindow(WINDOW_WIDTH, WINDOW_HEIGHT, "Custom C11 Heap Memory Allocator - Live Visualizer");
    SetTargetFPS(60);

    float timer = 0.0f;
    const float tick_interval = 0.08f;

    while (!WindowShouldClose()) {
        float dt = GetFrameTime();
        if (!ctx.paused) timer += dt;

        if (IsKeyPressed(KEY_P)) ctx.paused = !ctx.paused;
        if (IsKeyPressed(KEY_ONE))   reset_sim(&ctx, FIRST_FIT, 0);
        if (IsKeyPressed(KEY_TWO))   reset_sim(&ctx, NEXT_FIT, 0);
        if (IsKeyPressed(KEY_THREE)) reset_sim(&ctx, BEST_FIT, 0);
        if (IsKeyPressed(KEY_FOUR))  reset_sim(&ctx, WORST_FIT, 0);
        if (IsKeyPressed(KEY_FIVE))  reset_sim(&ctx, EXPLICIT_FIT, 0);
        if (IsKeyPressed(KEY_SIX))   reset_sim(&ctx, SEGREGATED_FIT, 0);
        if (IsKeyPressed(KEY_SEVEN) || IsKeyPressed(KEY_B)) reset_sim(&ctx, FIRST_FIT, 1);

        if (IsKeyPressed(KEY_W)) {
            ctx.workload = (gui_workload_t)((ctx.workload + 1) % GUI_WORKLOAD_COUNT);
            reset_sim(&ctx, ctx.strategy, ctx.use_buddy);
        }
        if (IsKeyPressed(KEY_R)) reset_sim(&ctx, ctx.strategy, ctx.use_buddy);
        if (IsKeyPressed(KEY_C)) clear_all_allocations(&ctx);
        if (IsKeyPressed(KEY_S)) step_simulation(&ctx, 1);
        if (IsKeyPressed(KEY_SPACE)) step_simulation(&ctx, 24);

        if (!ctx.paused && timer >= tick_interval) {
            step_simulation(&ctx, 2);
            timer = 0.0f;
        }

        alloc_stats_t stats;
        size_t block_count = 0;
        double ext_frag = 0.0, int_frag = 0.0;
        snapshot_metrics(&ctx, &stats, blocks, &block_count, &ext_frag, &int_frag);

        BeginDrawing();
        render_dashboard(&ctx, &stats, blocks, block_count, ext_frag, int_frag, GetMousePosition());
        EndDrawing();
    }

    clear_all_allocations(&ctx);
    buddy_destroy();
    allocator_destroy();
    CloseWindow();
    return 0;
}
