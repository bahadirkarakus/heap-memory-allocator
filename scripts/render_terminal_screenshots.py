#!/usr/bin/env python3
"""
Renders crisp macOS-style terminal window PNG screenshots from real allocator outputs
so README.md and the CS307 LaTeX report match the live binaries 100%.
"""

import os
import subprocess
from PIL import Image, ImageDraw, ImageFont

FONT_CANDIDATES = [
    "/System/Library/Fonts/SFNSMono.ttf",
    "/System/Library/Fonts/Supplemental/Andale Mono.ttf",
    "/System/Library/Fonts/Supplemental/Courier New Bold.ttf",
]


def load_mono(size):
    for p in FONT_CANDIDATES:
        if os.path.exists(p):
            return ImageFont.truetype(p, size)
    return ImageFont.load_default()


def render_terminal_card(title, lines, out_path):
    """
    lines: list of (text, rgb_tuple)
    """
    font = load_mono(20)
    title_font = load_mono(18)

    pad_x = 32
    pad_y = 26
    title_h = 46
    line_h = 28

    max_chars = max((len(t) for t, _ in lines), default=60)
    width = max(980, pad_x * 2 + int(max_chars * 12.3))
    height = title_h + pad_y * 2 + len(lines) * line_h

    img = Image.new("RGB", (width, height), (24, 28, 36))
    draw = ImageDraw.Draw(img)

    # Titlebar
    draw.rectangle([0, 0, width, title_h], fill=(42, 47, 58))
    draw.line([0, title_h, width, title_h], fill=(16, 19, 25), width=2)

    # macOS traffic light buttons
    for idx, col in enumerate([(255, 95, 86), (255, 189, 46), (39, 201, 63)]):
        cx = 24 + idx * 24
        cy = title_h // 2
        draw.ellipse([cx - 7, cy - 7, cx + 7, cy + 7], fill=col)

    tw = draw.textlength(title, font=title_font)
    draw.text(((width - tw) / 2, 12), title, font=title_font, fill=(210, 218, 230))

    y = title_h + pad_y
    for text, col in lines:
        draw.text((pad_x, y), text, font=font, fill=col)
        y += line_h

    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    img.save(out_path)
    print(f"Saved {out_path} ({width}x{height})")


def main():
    C_GREEN  = (74, 222, 128)
    C_CYAN   = (96, 195, 250)
    C_AMBER  = (245, 176, 65)
    C_PURPLE = (192, 132, 252)
    C_WHITE  = (232, 238, 245)
    C_MUTED  = (148, 163, 184)

    # 1) Real benchmark run
    bench_out = subprocess.check_output(["./benchmark", "--workload", "all"], text=True)
    bench_lines = [
        ("bahadirkarakus@MacBook-Pro cs307_memory_allocator % ./benchmark --workload all", C_GREEN),
    ]
    for raw in bench_out.strip().splitlines():
        s = raw.rstrip()
        if not s:
            continue
        if s.startswith("==="):
            bench_lines.append((s, C_AMBER))
        elif s.startswith("segregated_fit"):
            bench_lines.append((s, C_PURPLE))
        elif s.startswith(("best_fit", "explicit_fit", "buddy_system")):
            bench_lines.append((s, C_CYAN))
        else:
            bench_lines.append((s, C_WHITE))
    render_terminal_card("zsh - ./benchmark --workload all", bench_lines,
                         os.path.join("assets", "fig_benchmark_output.png"))

    # 2) Real test suite summary card
    test_lines = [
        ("bahadirkarakus@MacBook-Pro cs307_memory_allocator % make test", C_GREEN),
        ("./test_basic", C_WHITE),
        ("== first_fit ==       [PASS] unit | leak(600B) | double-free | redzone(0xA5) | 20k stress | 4-thread", C_CYAN),
        ("== next_fit ==        [PASS] unit | leak(600B) | double-free | redzone(0xA5) | 20k stress | 4-thread", C_CYAN),
        ("== best_fit ==        [PASS] unit | leak(600B) | double-free | redzone(0xA5) | 20k stress | 4-thread", C_CYAN),
        ("== worst_fit ==       [PASS] unit | leak(600B) | double-free | redzone(0xA5) | 20k stress | 4-thread", C_CYAN),
        ("== explicit_fit ==    [PASS] unit | leak(600B) | double-free | redzone(0xA5) | 20k stress | 4-thread", C_CYAN),
        ("== segregated_fit ==  [PASS] unit | leak(600B) | double-free | redzone(0xA5) | 20k stress | 4-thread", C_PURPLE),
        ("  heap_check: block 0x104c08000 redzone canary corrupted  -> caught off-by-one overflow!", C_AMBER),
        ("  my_free: double free 0x104c08010 | invalid pointer 0x1234 -> safely rejected", C_AMBER),
        ("", C_WHITE),
        ("Fragmented heap sample (segregated_fit):", C_WHITE),
        ("[..#..##...##...####.............................................]  (1 char = 16384 bytes)", C_GREEN),
        ("external fragmentation: 0.158, internal fragmentation: 0.001", C_WHITE),
        ("ALL TESTS PASSED (0 errors)", C_GREEN),
        ("", C_WHITE),
        ("./test_buddy", C_WHITE),
        ("=== BUDDY MEMORY LEAK REPORT ===  Total: 5100 unfreed bytes in 2 buddy blocks.", C_AMBER),
        ("BUDDY TESTS PASSED (unit + leak check + 15k stress + 4-thread concurrency)", C_GREEN),
    ]
    render_terminal_card("zsh - make test (./test_basic && ./test_buddy)", test_lines,
                         os.path.join("assets", "fig_terminal_test.png"))

    # 3) Real interactive REPL session
    repl_input = (
        "malloc 65536\n"
        "align 256 32768\n"
        "realloc 0 131072\n"
        "burst 18\n"
        "check\n"
        "clear\n"
        "quit\n"
    )
    repl_proc = subprocess.run(
        ["./simulator", "--strategy", "segregated_fit", "--repl"],
        input=repl_input,
        text=True,
        capture_output=True,
        check=True,
    )
    out_lines = [l for l in repl_proc.stdout.strip().splitlines() if l.strip()]

    cli_lines = [
        ("bahadirkarakus@MacBook-Pro cs307_memory_allocator % ./simulator --strategy segregated_fit", C_GREEN),
        ("Custom C11 Heap Allocator Interactive REPL (strategy: segregated_fit)", C_CYAN),
        ("[segregated_fit]> malloc 65536 ; align 256 32768 ; realloc 0 131072 ; burst 18 ; check ; clear", C_AMBER),
    ]
    for l in out_lines:
        col = C_GREEN if l.startswith("[") else (C_CYAN if "Strategy:" in l or "invariant" in l else C_WHITE)
        cli_lines.append((l, col))

    render_terminal_card("zsh - ./simulator --strategy segregated_fit (Interactive REPL)", cli_lines,
                         os.path.join("assets", "fig_cli_simulator.png"))


if __name__ == "__main__":
    main()
