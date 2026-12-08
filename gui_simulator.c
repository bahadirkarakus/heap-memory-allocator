/*
 * Modern HiDPI 60 FPS Heap Memory Allocator Visualizer (Raylib)
 *
 * Designed for instant visual clarity:
 *   - Crisp anti-aliased system TrueType fonts (macOS SF / Arial + Monospace numbers)
 *   - Interactive clickable Strategy Tabs (1-7) & Action Toolbar (Play/Pause, Step, Burst, Clear, Workload)
 *   - Spacious Hero Arena Card with toggleable [Linear Blocks] and [2D 1KB Tile Map] views + Memory Ruler
 *   - 4 Large KPI Cards with live progress bars + Smooth Fragmentation Trend Chart
 */

#include "allocator.h"
#include "buddy_allocator.h"

#include <raylib.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define WINDOW_WIDTH    1200
#define WINDOW_HEIGHT    740
#define MAX_BLOCKS      4096
#define SIM_SLOTS        160
#define HISTORY_LEN      180

/* 2D Tile Grid: 64 cols x 16 rows = 1,024 tiles x 1 KiB = 1 MiB */
#define TILE_COLS         64
#define TILE_ROWS         16
#define TILE_COUNT      (TILE_COLS * TILE_ROWS)
#define TILE_BYTES      1024

typedef enum {
    GUI_WORKLOAD_SAWTOOTH = 0,
    GUI_WORKLOAD_UNIFORM,
    GUI_WORKLOAD_PARETO,
    GUI_WORKLOAD_COUNT
} gui_workload_t;

typedef enum {
    VIEW_LINEAR = 0,
    VIEW_GRID_2D = 1
} arena_view_t;

typedef struct {
    void  *ptr;
    size_t size;
} gui_slot_t;

typedef struct {
    strategy_t     strategy;
    int            use_buddy;
    gui_workload_t workload;
    arena_view_t   view_mode;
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

typedef struct {
    Font ui_reg;
    Font ui_bold;
    Font mono;
    int  custom_reg;
    int  custom_bold;
    int  custom_mono;
} ui_fonts_t;

/* Modern Slate / Tailwind Dark Palette */
static const Color C_BG          = {  11,  15,  25, 255 }; /* #0B0F19 */
static const Color C_CARD        = {  19,  26,  41, 255 }; /* #131A29 */
static const Color C_CARD_ALT    = {  26,  35,  54, 255 }; /* #1A2336 */
static const Color C_BORDER      = {  42,  54,  79, 255 }; /* #2A364F */
static const Color C_TEXT        = { 241, 245, 249, 255 }; /* #F1F5F9 */
static const Color C_SUBTEXT     = { 148, 163, 184, 255 }; /* #94A3B8 */
static const Color C_MUTED       = { 100, 116, 139, 255 }; /* #64748B */

static const Color C_BLUE        = {  59, 130, 246, 255 }; /* #3B82F6 Allocated Payload */
static const Color C_BLUE_DARK   = {  37,  99, 235, 255 }; /* #2563EB Active Tab */
static const Color C_AMBER       = { 245, 158,  11, 255 }; /* #F59E0B Internal Waste */
static const Color C_FREE_BLK    = {  30,  41,  59, 255 }; /* #1E293B Free Arena */
static const Color C_CYAN        = {  56, 189, 248, 255 }; /* #38BDF8 External Frag */
static const Color C_EMERALD     = {  16, 185, 129, 255 }; /* #10B981 Utilization / Active */
static const Color C_GOLD        = { 250, 204,  21, 255 }; /* #FACC15 Hover Highlight */

/* ---- Font Loader & Crisp Text Helpers ---- */
static Font try_load_font(const char *const *paths, int size_px, int *is_custom)
{
    for (int i = 0; paths[i] != NULL; i++) {
        if (FileExists(paths[i])) {
            Font f = LoadFontEx(paths[i], size_px, NULL, 0);
            if (f.texture.id != 0 && f.glyphCount > 0) {
                SetTextureFilter(f.texture, TEXTURE_FILTER_BILINEAR);
                *is_custom = 1;
                return f;
            }
        }
    }
    *is_custom = 0;
    return GetFontDefault();
}

static void load_ui_fonts(ui_fonts_t *f)
{
    static const char *const reg_candidates[] = {
        "/System/Library/Fonts/Supplemental/Arial.ttf",
        "/System/Library/Fonts/SFNS.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
        NULL
    };
    static const char *const bold_candidates[] = {
        "/System/Library/Fonts/Supplemental/Arial Bold.ttf",
        "/System/Library/Fonts/Supplemental/Arial Rounded Bold.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/liberation/LiberationSans-Bold.ttf",
        NULL
    };
    static const char *const mono_candidates[] = {
        "/System/Library/Fonts/SFNSMono.ttf",
        "/System/Library/Fonts/Supplemental/Andale Mono.ttf",
        "/System/Library/Fonts/Supplemental/Courier New Bold.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
        NULL
    };

    f->ui_reg  = try_load_font(reg_candidates,  64, &f->custom_reg);
    f->ui_bold = try_load_font(bold_candidates, 64, &f->custom_bold);
    f->mono    = try_load_font(mono_candidates, 64, &f->custom_mono);
}

static void unload_ui_fonts(ui_fonts_t *f)
{
    if (f->custom_reg)  UnloadFont(f->ui_reg);
    if (f->custom_bold) UnloadFont(f->ui_bold);
    if (f->custom_mono) UnloadFont(f->mono);
}

static void draw_txt(Font font, const char *text, float x, float y, float size, Color col)
{
    DrawTextEx(font, text, (Vector2){ (float)(int)x, (float)(int)y }, size, 0.4f, col);
}

static float measure_txt(Font font, const char *text, float size)
{
    return MeasureTextEx(font, text, size, 0.4f).x;
}

static void draw_txt_centered(Font font, const char *text, Rectangle box, float size, Color col)
{
    Vector2 m = MeasureTextEx(font, text, size, 0.4f);
    float tx = box.x + (box.width - m.x) * 0.5f;
    float ty = box.y + (box.height - m.y) * 0.5f;
    DrawTextEx(font, text, (Vector2){ (float)(int)tx, (float)(int)ty }, size, 0.4f, col);
}

static void draw_card(Rectangle r)
{
    DrawRectangleRounded(r, 0.06f, 8, C_CARD);
    DrawRectangleRoundedLinesEx(r, 0.06f, 8, 1.0f, C_BORDER);
}

/* Returns 1 if button clicked */
static int draw_button(const ui_fonts_t *f, Rectangle r, const char *label,
                       int active, Color active_col, Vector2 mouse, int clicked)
{
    int hovered = CheckCollisionPointRec(mouse, r);
    Color bg = active ? active_col : (hovered ? C_CARD_ALT : C_CARD);
    Color border = active ? active_col : (hovered ? C_SUBTEXT : C_BORDER);
    DrawRectangleRounded(r, 0.24f, 8, bg);
    DrawRectangleRoundedLinesEx(r, 0.24f, 8, 1.0f, border);
    draw_txt_centered(active ? f->ui_bold : f->ui_reg, label, r, 14.5f,
                      active ? WHITE : (hovered ? C_TEXT : C_SUBTEXT));
    return hovered && clicked;
}

/* ---- Simulation Logic ---- */
static uint32_t xorshift32(uint32_t *state)
{
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static const char *gui_workload_label(gui_workload_t w)
{
    static const char *names[] = { "Sawtooth", "Uniform", "Pareto" };
    return names[w % GUI_WORKLOAD_COUNT];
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
    ctx->ext_hist[idx]  = ext;
    ctx->int_hist[idx]  = in_f;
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
    ctx->strategy        = strat;
    ctx->use_buddy       = use_buddy;
    ctx->rng             = 0xC0FFEEu;
    ctx->ops_done        = 0;
    ctx->alloc_attempts  = 0;
    ctx->alloc_successes = 0;
    ctx->hist_count      = 0;
    ctx->hist_head       = 0;
    memset(ctx->slots, 0, sizeof(ctx->slots));

    if (use_buddy) {
        allocator_destroy();
        buddy_init();
    } else {
        buddy_destroy();
        allocator_init(strat);
    }
    snprintf(ctx->last_event, sizeof(ctx->last_event),
             "Arena ready (1,024 KB)  -  Hover any block to inspect header & boundary tags");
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
             "Cleared %zu active blocks  ->  Coalesced into 1 contiguous 1,024 KB free block", freed);
    record_current_sample(ctx);
}

static size_t pick_gui_size(sim_ctx_t *ctx)
{
    uint32_t r = xorshift32(&ctx->rng);
    switch (ctx->workload) {
    case GUI_WORKLOAD_UNIFORM:
        return 1024 + (size_t)(r % 24576);
    case GUI_WORKLOAD_PARETO: {
        uint32_t pct = r % 100;
        uint32_t r2 = xorshift32(&ctx->rng);
        if (pct < 70) return 512 + (size_t)(r2 % 3072);
        if (pct < 92) return 4096 + (size_t)(r2 % 12288);
        return 16384 + (size_t)(r2 % 49152);
    }
    case GUI_WORKLOAD_SAWTOOTH:
    default: {
        size_t phase = (ctx->ops_done / 72) % 3;
        if (phase == 0) return 2048 + (size_t)(r % 16384);
        if (phase == 1) return 1024 + (size_t)(r % 8192);
        return 12288 + (size_t)(r % 45056);
    }
    }
}

static void step_simulation(sim_ctx_t *ctx, int count)
{
    for (int k = 0; k < count; k++) {
        if (ctx->workload == GUI_WORKLOAD_SAWTOOTH && (ctx->ops_done % 72) == 48) {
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
                     "Op #%zu:  Checkerboard free wave (-%zu alternating blocks freed)",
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
                             "Op #%zu:  realloc(slot %d, %zu B)  ->  %s",
                             ctx->ops_done + 1, idx, nsz, (np == old_p) ? "resized in-place" : "relocated");
                }
            } else {
                size_t old_sz = slot->size;
                if (ctx->use_buddy) buddy_free(slot->ptr);
                else                my_free(slot->ptr);
                slot->ptr = NULL;
                slot->size = 0;
                snprintf(ctx->last_event, sizeof(ctx->last_event),
                         "Op #%zu:  free(slot %d, %zu B)  ->  merged adjacent free neighbors",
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
                         "Op #%zu:  malloc(%zu B)  ->  slot %d allocated",
                         ctx->ops_done + 1, req, idx);
            } else {
                snprintf(ctx->last_event, sizeof(ctx->last_event),
                         "Op #%zu:  malloc(%zu B)  ->  rejected (external fragmentation)",
                         ctx->ops_done + 1, req);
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

/* ---- KPI Card Renderer ---- */
static void draw_kpi_card(const ui_fonts_t *f, Rectangle r, const char *title,
                          const char *big_val, const char *subtitle,
                          float progress, Color accent)
{
    draw_card(r);
    draw_txt(f->ui_bold, title, r.x + 18, r.y + 15, 12.5f, C_SUBTEXT);
    draw_txt(f->mono,    big_val, r.x + 18, r.y + 42, 30.0f, C_TEXT);
    draw_txt(f->ui_reg,  subtitle, r.x + 18, r.y + 84, 13.5f, C_MUTED);

    /* Progress bar track & fill */
    Rectangle track = { r.x + 18, r.y + r.height - 22, r.width - 36, 7 };
    DrawRectangleRounded(track, 0.5f, 4, C_FREE_BLK);
    if (progress < 0.0f) progress = 0.0f;
    if (progress > 1.0f) progress = 1.0f;
    if (progress > 0.005f) {
        Rectangle fill = { track.x, track.y, track.width * progress, track.height };
        if (fill.width < 6.0f) fill.width = 6.0f;
        DrawRectangleRounded(fill, 0.5f, 4, accent);
    }
}

/* ---- Full Dashboard Scene Renderer (also handles mouse clicks on UI buttons) ---- */
static void render_and_interact(sim_ctx_t *ctx, const ui_fonts_t *f,
                                const alloc_stats_t *stats,
                                const alloc_block_info_t *blocks, size_t block_count,
                                double ext_frag, double int_frag,
                                Vector2 mouse, int clicked)
{
    ClearBackground(C_BG);

    /* =========================================================================
     * 1) TOP HEADER & ACTION TOOLBAR (y = 18 .. 116)
     * ========================================================================= */
    draw_txt(f->ui_bold, "Heap Memory Allocator", 32, 20, 24.0f, C_TEXT);
    draw_txt(f->ui_reg,  "1 MiB Virtual Memory Arena   |   Live Fragmentation Visualizer", 32, 48, 14.0f, C_SUBTEXT);

    /* Action buttons (top-right) */
    char wk_btn[48];
    snprintf(wk_btn, sizeof(wk_btn), "Workload: %s (W)", gui_workload_label(ctx->workload));

    if (draw_button(f, (Rectangle){ 558, 22, 118, 34 },
                    ctx->paused ? "Resume (P)" : "Pause (P)",
                    !ctx->paused, C_EMERALD, mouse, clicked)) {
        ctx->paused = !ctx->paused;
    }
    if (draw_button(f, (Rectangle){ 684, 22, 86, 34 }, "Step (S)", 0, C_BLUE_DARK, mouse, clicked)) {
        step_simulation(ctx, 1);
    }
    if (draw_button(f, (Rectangle){ 778, 22, 118, 34 }, "+24 Burst", 0, C_BLUE_DARK, mouse, clicked)) {
        step_simulation(ctx, 24);
    }
    if (draw_button(f, (Rectangle){ 904, 22, 92, 34 }, "Clear (C)", 0, C_BLUE_DARK, mouse, clicked)) {
        clear_all_allocations(ctx);
    }
    if (draw_button(f, (Rectangle){ 1004, 22, 164, 34 }, wk_btn, 0, C_BLUE_DARK, mouse, clicked)) {
        ctx->workload = (gui_workload_t)((ctx->workload + 1) % GUI_WORKLOAD_COUNT);
        reset_sim(ctx, ctx->strategy, ctx->use_buddy);
    }

    /* 7 Strategy Pill Tabs (y = 76 .. 110) */
    static const char *const tab_labels[7] = {
        "1  First-Fit",
        "2  Next-Fit",
        "3  Best-Fit",
        "4  Worst-Fit",
        "5  Explicit-Fit",
        "6  Segregated-Fit",
        "7  Buddy System"
    };
    float tab_gap = 8.0f;
    float tab_w = (1136.0f - tab_gap * 6.0f) / 7.0f;
    for (int t = 0; t < 7; t++) {
        int is_active = (t < 6) ? (!ctx->use_buddy && (int)ctx->strategy == t) : ctx->use_buddy;
        Rectangle tr = { 32.0f + (float)t * (tab_w + tab_gap), 76.0f, tab_w, 34.0f };
        if (draw_button(f, tr, tab_labels[t], is_active, C_BLUE_DARK, mouse, clicked)) {
            if (t < 6) reset_sim(ctx, (strategy_t)t, 0);
            else       reset_sim(ctx, FIRST_FIT, 1);
        }
    }

    /* =========================================================================
     * 2) CENTER HERO CARD: PHYSICAL 1 MiB ARENA MAP (y = 124 .. 404)
     * ========================================================================= */
    Rectangle hero = { 32, 124, 1136, 280 };
    draw_card(hero);

    draw_txt(f->ui_bold, "Physical 1 MiB Arena Map", hero.x + 20, hero.y + 16, 17.0f, C_TEXT);

    /* Inline Legend inside Hero Header */
    float lx = hero.x + 270;
    float ly = hero.y + 19;
    DrawCircle((int)lx + 6, (int)ly + 7, 5.0f, C_BLUE);
    draw_txt(f->ui_reg, "Payload", lx + 17, ly, 14.0f, C_SUBTEXT);
    DrawCircle((int)lx + 96, (int)ly + 7, 5.0f, C_AMBER);
    draw_txt(f->ui_reg, "Internal Padding / Overhead", lx + 107, ly, 14.0f, C_SUBTEXT);
    DrawCircle((int)lx + 318, (int)ly + 7, 5.0f, C_SUBTEXT);
    draw_txt(f->ui_reg, "Free Block", lx + 329, ly, 14.0f, C_SUBTEXT);

    /* View Toggle Buttons (Linear Blocks vs 2D Tile Grid) */
    if (draw_button(f, (Rectangle){ hero.x + hero.width - 252, hero.y + 11, 114, 28 },
                    "Linear Blocks", ctx->view_mode == VIEW_LINEAR, C_CARD_ALT, mouse, clicked)) {
        ctx->view_mode = VIEW_LINEAR;
    }
    if (draw_button(f, (Rectangle){ hero.x + hero.width - 130, hero.y + 11, 110, 28 },
                    "2D Tile Grid", ctx->view_mode == VIEW_GRID_2D, C_CARD_ALT, mouse, clicked)) {
        ctx->view_mode = VIEW_GRID_2D;
    }

    int hovered_idx = -1;
    Rectangle map_area = { hero.x + 20, hero.y + 54, hero.width - 40, 148 };

    if (ctx->view_mode == VIEW_LINEAR) {
        /* Tall, super-clean 1D Contiguous Block Bar + Address Ruler */
        Rectangle bar = { map_area.x, map_area.y + 4, map_area.width, 116 };
        DrawRectangle((int)bar.x, (int)bar.y, (int)bar.width, (int)bar.height, C_FREE_BLK);

        if (stats->heap_size > 0 && CheckCollisionPointRec(mouse, bar)) {
            double frac = (double)(mouse.x - bar.x) / (double)bar.width;
            if (frac < 0.0) frac = 0.0;
            if (frac >= 0.999999) frac = 0.999999;
            hovered_idx = find_block_at_offset(blocks, block_count,
                                               (size_t)(frac * (double)stats->heap_size));
        }

        for (size_t i = 0; i < block_count && i < MAX_BLOCKS && stats->heap_size > 0; i++) {
            float s_frac = (float)blocks[i].offset / (float)stats->heap_size;
            float e_frac = (float)(blocks[i].offset + blocks[i].size) / (float)stats->heap_size;
            int x0 = (int)(bar.x + s_frac * bar.width);
            int x1 = (int)(bar.x + e_frac * bar.width);
            int w  = x1 - x0;
            if (w < 1) w = 1;

            if (blocks[i].allocated) {
                DrawRectangle(x0, (int)bar.y, w, (int)bar.height, C_BLUE);
                if (blocks[i].size > blocks[i].requested) {
                    float r_frac = (float)blocks[i].requested / (float)stats->heap_size;
                    int rw = (int)(r_frac * bar.width);
                    if (rw < 0) rw = 0;
                    if (w > rw) {
                        DrawRectangle(x0 + rw, (int)bar.y, w - rw, (int)bar.height, C_AMBER);
                    }
                }
            } else {
                DrawRectangle(x0, (int)bar.y, w, (int)bar.height, C_FREE_BLK);
            }

            /* Clean block separator line */
            DrawLine(x0, (int)bar.y, x0, (int)(bar.y + bar.height), C_BG);

            if (w >= 52) {
                char lbl[24];
                snprintf(lbl, sizeof(lbl), "%zu KB", blocks[i].size / 1024);
                draw_txt(f->mono, lbl, (float)x0 + 7.0f, bar.y + 49.0f, 13.0f,
                         blocks[i].allocated ? WHITE : C_SUBTEXT);
            }
        }

        DrawRectangleLinesEx(bar, 1.0f, C_BORDER);

        if (hovered_idx >= 0 && stats->heap_size > 0) {
            const alloc_block_info_t *hb = &blocks[hovered_idx];
            float hx = bar.x + ((float)hb->offset / (float)stats->heap_size) * bar.width;
            float hw = ((float)hb->size / (float)stats->heap_size) * bar.width;
            if (hw < 4.0f) hw = 4.0f;
            DrawRectangleLinesEx((Rectangle){ hx, bar.y - 1, hw, bar.height + 2 }, 2.5f, C_GOLD);
        }

        /* Address Ruler: 0 KB, 256 KB, 512 KB, 768 KB, 1024 KB */
        static const char *const ticks[5] = { "0 KB", "256 KB", "512 KB", "768 KB", "1024 KB" };
        for (int t = 0; t < 5; t++) {
            float tx = bar.x + (bar.width * (float)t) / 4.0f;
            DrawLine((int)tx, (int)(bar.y + bar.height + 2), (int)tx, (int)(bar.y + bar.height + 7), C_BORDER);
            float tw = measure_txt(f->mono, ticks[t], 12.0f);
            float lx_pos = (t == 0) ? tx : (t == 4 ? tx - tw : tx - tw * 0.5f);
            draw_txt(f->mono, ticks[t], lx_pos, bar.y + bar.height + 10.0f, 12.0f, C_MUTED);
        }
    } else {
        /* Spacious 64 x 16 = 1,024 x 1 KiB Rectangular Page Tile Grid */
        float cell_w = map_area.width / (float)TILE_COLS;
        float cell_h = 144.0f / (float)TILE_ROWS;

        unsigned char tile_state[TILE_COUNT];
        int tile_blk[TILE_COUNT];
        memset(tile_state, 0, sizeof(tile_state));
        for (int c = 0; c < TILE_COUNT; c++) tile_blk[c] = -1;

        for (size_t i = 0; i < block_count && i < MAX_BLOCKS; i++) {
            size_t t0 = blocks[i].offset / TILE_BYTES;
            size_t t1 = (blocks[i].offset + blocks[i].size + TILE_BYTES - 1) / TILE_BYTES;
            if (t1 > TILE_COUNT) t1 = TILE_COUNT;
            size_t pay_end = blocks[i].offset + 16 + blocks[i].requested;
            for (size_t c = t0; c < t1; c++) {
                tile_blk[c] = (int)i;
                if (!blocks[i].allocated) tile_state[c] = 0;
                else tile_state[c] = (c * TILE_BYTES + TILE_BYTES / 2 < pay_end) ? 1 : 2;
            }
        }

        if (CheckCollisionPointRec(mouse, (Rectangle){ map_area.x, map_area.y, map_area.width, 144.0f })) {
            int gx = (int)((mouse.x - map_area.x) / cell_w);
            int gy = (int)((mouse.y - map_area.y) / cell_h);
            if (gx >= 0 && gx < TILE_COLS && gy >= 0 && gy < TILE_ROWS) {
                hovered_idx = tile_blk[gy * TILE_COLS + gx];
            }
        }

        for (int r = 0; r < TILE_ROWS; r++) {
            for (int c = 0; c < TILE_COLS; c++) {
                int idx = r * TILE_COLS + c;
                Color tc = (tile_state[idx] == 1) ? C_BLUE :
                           (tile_state[idx] == 2) ? C_AMBER : C_FREE_BLK;
                Rectangle cr = {
                    map_area.x + (float)c * cell_w + 1.0f,
                    map_area.y + (float)r * cell_h + 1.0f,
                    cell_w - 2.0f,
                    cell_h - 2.0f
                };
                DrawRectangleRounded(cr, 0.25f, 4, tc);
                if (hovered_idx >= 0 && tile_blk[idx] == hovered_idx) {
                    DrawRectangleLinesEx(cr, 1.5f, C_GOLD);
                }
            }
        }
    }

    /* Sleek 1-Line Inspector / Event Footer inside Hero Card */
    Rectangle insp = { hero.x + 20, hero.y + hero.height - 52, hero.width - 40, 36 };
    DrawRectangleRounded(insp, 0.25f, 6, C_BG);
    DrawRectangleRoundedLinesEx(insp, 0.25f, 6, 1.0f, C_BORDER);

    if (hovered_idx >= 0 && (size_t)hovered_idx < block_count) {
        const alloc_block_info_t *b = &blocks[hovered_idx];
        size_t waste = (b->allocated && b->size > b->requested) ? (b->size - b->requested) : 0;
        double wpct = (b->allocated && b->size) ? (100.0 * (double)waste / (double)b->size) : 0.0;
        char info[200];
        if (b->allocated) {
            snprintf(info, sizeof(info),
                     "Block #%d/%zu   |   ALLOCATED   |   Offset: 0x%05zX   |   Block Size: %.2f KB (%zu B)   |   Payload: %zu B   |   Waste: %zu B (%.1f%%)",
                     hovered_idx, block_count, b->offset, (double)b->size / 1024.0, b->size,
                     b->requested, waste, wpct);
        } else {
            snprintf(info, sizeof(info),
                     "Block #%d/%zu   |   FREE BLOCK   |   Offset: 0x%05zX   |   Contiguous Capacity: %.2f KB (%zu B)",
                     hovered_idx, block_count, b->offset, (double)b->size / 1024.0, b->size);
        }
        draw_txt(f->mono, info, insp.x + 14, insp.y + 10, 13.5f, C_GOLD);
    } else {
        draw_txt(f->ui_reg, ctx->last_event, insp.x + 14, insp.y + 9, 14.5f, C_SUBTEXT);
    }

    /* =========================================================================
     * 3) BOTTOM ANALYTICS ROW: 4 KPI CARDS + FRAGMENTATION TREND (y = 420 .. 718)
     * ========================================================================= */
    char val_buf[64], sub_buf[96];

    /* KPI 1: External Fragmentation */
    snprintf(val_buf, sizeof(val_buf), "%.1f%%", ext_frag * 100.0);
    snprintf(sub_buf, sizeof(sub_buf), "Largest free: %zu KB of %zu KB",
             stats->largest_free / 1024, stats->free_bytes / 1024);
    draw_kpi_card(f, (Rectangle){ 32, 420, 270, 142 },
                  "EXTERNAL FRAGMENTATION", val_buf, sub_buf, (float)ext_frag, C_CYAN);

    /* KPI 2: Internal Fragmentation */
    snprintf(val_buf, sizeof(val_buf), "%.1f%%", int_frag * 100.0);
    size_t waste_kb = (stats->used_block_bytes > stats->requested_bytes)
                    ? (stats->used_block_bytes - stats->requested_bytes) / 1024 : 0;
    snprintf(sub_buf, sizeof(sub_buf), "Overhead + padding: %zu KB", waste_kb);
    draw_kpi_card(f, (Rectangle){ 316, 420, 270, 142 },
                  "INTERNAL FRAGMENTATION", val_buf, sub_buf, (float)int_frag, C_AMBER);

    /* KPI 3: Arena Utilization */
    float util_frac = stats->heap_size ? (float)stats->used_block_bytes / (float)stats->heap_size : 0.0f;
    snprintf(val_buf, sizeof(val_buf), "%zu / %zu KB",
             stats->used_block_bytes / 1024, stats->heap_size / 1024);
    snprintf(sub_buf, sizeof(sub_buf), "%zu allocated  |  %zu free blocks",
             stats->n_alloc_blocks, stats->n_free_blocks);
    draw_kpi_card(f, (Rectangle){ 32, 576, 270, 142 },
                  "ARENA UTILIZATION", val_buf, sub_buf, util_frac, C_EMERALD);

    /* KPI 4: Allocation Success Rate */
    double sr = ctx->alloc_attempts
              ? ((double)ctx->alloc_successes / (double)ctx->alloc_attempts) : 1.0;
    snprintf(val_buf, sizeof(val_buf), "%.1f%%", sr * 100.0);
    snprintf(sub_buf, sizeof(sub_buf), "%zu operations executed", ctx->ops_done);
    draw_kpi_card(f, (Rectangle){ 316, 576, 270, 142 },
                  "ALLOCATION SUCCESS", val_buf, sub_buf, (float)sr, C_BLUE);

    /* Right Half: Clean Fragmentation Trend Chart (x = 602, y = 420, w = 566, h = 298) */
    Rectangle chart_card = { 602, 420, 566, 298 };
    draw_card(chart_card);
    draw_txt(f->ui_bold, "Fragmentation & Usage Over Time", chart_card.x + 20, chart_card.y + 16, 16.5f, C_TEXT);

    /* Clean chart legend */
    float clx = chart_card.x + 305;
    float cly = chart_card.y + 19;
    DrawRectangle((int)clx, (int)cly + 5, 12, 3, C_CYAN);
    draw_txt(f->ui_reg, "External", clx + 17, cly, 13.5f, C_SUBTEXT);
    DrawRectangle((int)clx + 84, (int)cly + 5, 12, 3, C_AMBER);
    draw_txt(f->ui_reg, "Internal", clx + 101, cly, 13.5f, C_SUBTEXT);
    DrawRectangle((int)clx + 166, (int)cly + 5, 12, 3, C_EMERALD);
    draw_txt(f->ui_reg, "Used", clx + 183, cly, 13.5f, C_SUBTEXT);

    Rectangle plot = { chart_card.x + 48, chart_card.y + 54, chart_card.width - 68, chart_card.height - 74 };
    DrawRectangleRounded(plot, 0.04f, 6, C_BG);

    for (int g = 0; g <= 4; g++) {
        float gy = plot.y + plot.height - (plot.height * (float)g) / 4.0f;
        DrawLine((int)plot.x, (int)gy, (int)(plot.x + plot.width), (int)gy,
                 (g == 0 || g == 4) ? C_BORDER : (Color){ 24, 34, 52, 255 });
        char ylbl[16];
        snprintf(ylbl, sizeof(ylbl), "%d%%", g * 25);
        float yw = measure_txt(f->mono, ylbl, 11.5f);
        draw_txt(f->mono, ylbl, plot.x - yw - 8.0f, gy - 6.0f, 11.5f, C_MUTED);
    }

    if (ctx->hist_count >= 2) {
        float pad_y = 8.0f;
        float usable_h = plot.height - pad_y * 2.0f;
        for (int k = 1; k < ctx->hist_count; k++) {
            int i0 = (ctx->hist_head + k - 1) % HISTORY_LEN;
            int i1 = (ctx->hist_head + k) % HISTORY_LEN;
            float x0 = plot.x + ((float)(k - 1) / (float)(HISTORY_LEN - 1)) * plot.width;
            float x1 = plot.x + ((float)k / (float)(HISTORY_LEN - 1)) * plot.width;

            float ye0 = (plot.y + plot.height - pad_y) - ctx->ext_hist[i0] * usable_h;
            float ye1 = (plot.y + plot.height - pad_y) - ctx->ext_hist[i1] * usable_h;
            DrawLineEx((Vector2){ x0, ye0 }, (Vector2){ x1, ye1 }, 2.2f, C_CYAN);

            float yi0 = (plot.y + plot.height - pad_y) - ctx->int_hist[i0] * usable_h;
            float yi1 = (plot.y + plot.height - pad_y) - ctx->int_hist[i1] * usable_h;
            DrawLineEx((Vector2){ x0, yi0 }, (Vector2){ x1, yi1 }, 2.2f, C_AMBER);

            float yu0 = (plot.y + plot.height - pad_y) - ctx->util_hist[i0] * usable_h;
            float yu1 = (plot.y + plot.height - pad_y) - ctx->util_hist[i1] * usable_h;
            DrawLineEx((Vector2){ x0, yu0 }, (Vector2){ x1, yu1 }, 1.8f, C_EMERALD);
        }
    }
    DrawRectangleRoundedLinesEx(plot, 0.04f, 6, 1.0f, C_BORDER);
}

static void export_mode_screenshot(const ui_fonts_t *fonts, strategy_t strat,
                                   int use_buddy, size_t bursts, const char *filename)
{
    static sim_ctx_t ctx;
    static alloc_block_info_t blocks[MAX_BLOCKS];
    memset(&ctx, 0, sizeof(ctx));
    ctx.workload  = GUI_WORKLOAD_SAWTOOTH;
    ctx.view_mode = VIEW_LINEAR;
    reset_sim(&ctx, strat, use_buddy);

    for (size_t b = 0; b < bursts; b++) {
        step_simulation(&ctx, 2);
    }

    alloc_stats_t stats;
    size_t block_count = 0;
    double ext_frag = 0.0, int_frag = 0.0;
    snapshot_metrics(&ctx, &stats, blocks, &block_count, &ext_frag, &int_frag);

    Vector2 demo_mouse = { 280.0f, 220.0f };

    RenderTexture2D target = LoadRenderTexture(WINDOW_WIDTH, WINDOW_HEIGHT);
    BeginTextureMode(target);
    render_and_interact(&ctx, fonts, &stats, blocks, block_count, ext_frag, int_frag, demo_mouse, 0);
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
    ui_fonts_t fonts;
    memset(&fonts, 0, sizeof(fonts));

    if (argc > 1 && strcmp(argv[1], "--export-screenshots") == 0) {
        SetTraceLogLevel(LOG_WARNING);
        SetConfigFlags(FLAG_WINDOW_HIDDEN | FLAG_MSAA_4X_HINT);
        InitWindow(WINDOW_WIDTH, WINDOW_HEIGHT, "Heap Memory Allocator Visualizer");
        if (!IsWindowReady()) {
            fprintf(stderr, "gui_simulator: OpenGL window context unavailable\n");
            return 1;
        }
        load_ui_fonts(&fonts);
        export_mode_screenshot(&fonts, FIRST_FIT,      0, 95, "assets/fig_gui_first_fit.png");
        export_mode_screenshot(&fonts, EXPLICIT_FIT,   0, 95, "assets/fig_gui_explicit_fit.png");
        export_mode_screenshot(&fonts, SEGREGATED_FIT, 0, 95, "assets/fig_gui_segregated_fit.png");
        export_mode_screenshot(&fonts, FIRST_FIT,      1, 95, "assets/fig_gui_buddy.png");
        unload_ui_fonts(&fonts);
        buddy_destroy();
        allocator_destroy();
        CloseWindow();
        return 0;
    }

    static sim_ctx_t ctx;
    static alloc_block_info_t blocks[MAX_BLOCKS];
    memset(&ctx, 0, sizeof(ctx));
    ctx.workload  = GUI_WORKLOAD_SAWTOOTH;
    ctx.view_mode = VIEW_LINEAR;
    reset_sim(&ctx, SEGREGATED_FIT, 0);

    SetConfigFlags(FLAG_WINDOW_HIGHDPI | FLAG_MSAA_4X_HINT);
    InitWindow(WINDOW_WIDTH, WINDOW_HEIGHT, "Heap Memory Allocator - Live Arena Visualizer");
    if (!IsWindowReady()) {
        fprintf(stderr, "gui_simulator: failed to open GUI window\n");
        return 1;
    }
    load_ui_fonts(&fonts);
    SetTargetFPS(60);

    float timer = 0.0f;
    const float tick_interval = 0.14f;

    while (!WindowShouldClose()) {
        float dt = GetFrameTime();
        if (!ctx.paused) timer += dt;

        if (IsKeyPressed(KEY_P))     ctx.paused = !ctx.paused;
        if (IsKeyPressed(KEY_V) || IsKeyPressed(KEY_G))
            ctx.view_mode = (ctx.view_mode == VIEW_LINEAR) ? VIEW_GRID_2D : VIEW_LINEAR;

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
        if (IsKeyPressed(KEY_R))     reset_sim(&ctx, ctx.strategy, ctx.use_buddy);
        if (IsKeyPressed(KEY_C))     clear_all_allocations(&ctx);
        if (IsKeyPressed(KEY_S))     step_simulation(&ctx, 1);
        if (IsKeyPressed(KEY_SPACE)) step_simulation(&ctx, 24);

        if (!ctx.paused && timer >= tick_interval) {
            step_simulation(&ctx, 1);
            timer = 0.0f;
        }

        alloc_stats_t stats;
        size_t block_count = 0;
        double ext_frag = 0.0, int_frag = 0.0;
        snapshot_metrics(&ctx, &stats, blocks, &block_count, &ext_frag, &int_frag);

        BeginDrawing();
        render_and_interact(&ctx, &fonts, &stats, blocks, block_count, ext_frag, int_frag,
                            GetMousePosition(), IsMouseButtonPressed(MOUSE_BUTTON_LEFT));
        EndDrawing();
    }

    clear_all_allocations(&ctx);
    unload_ui_fonts(&fonts);
    buddy_destroy();
    allocator_destroy();
    CloseWindow();
    return 0;
}
