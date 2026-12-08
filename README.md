# Custom Heap Memory Allocator & Visualizer in C11

![Language](https://img.shields.io/badge/Language-C11-00599C?style=flat-square&logo=c)
![Domain](https://img.shields.io/badge/Domain-Operating%20Systems-2ea44f?style=flat-square)
![Platform](https://img.shields.io/badge/Platform-POSIX%20%7C%20macOS%20%7C%20Linux-lightgrey?style=flat-square)
![Thread-Safe](https://img.shields.io/badge/Concurrency-pthread%20Mutex-orange?style=flat-square)
![Safety](https://img.shields.io/badge/Safety-Redzone%20Canary%20%2B%20Poison-critical?style=flat-square)
![GUI](https://img.shields.io/badge/Visualizer-Raylib%2060FPS-ff69b4?style=flat-square)

A high-performance, thread-safe user-space dynamic memory management library (`liballocator.a` & `LD_PRELOAD` / `DYLD_INSERT_LIBRARIES` drop-in shared library) and real-time heap fragmentation visualizer built from scratch in **C11** for **Operating Systems** systems programming and empirical fragmentation research.

Rather than relying on `libc`'s `malloc`, this allocator requests raw virtual memory arenas directly from the OS kernel via `mmap` (default **1 MiB = `2^20` bytes**) and manages block splitting, immediate $O(1)$ bidirectional coalescing, arbitrary power-of-two alignment, redzone overflow guards, and reuse across **two complete allocator architectures** and **seven placement strategies**.

---

## Visual Previews

### Real-Time Raylib 60 FPS HiDPI Heap Visualizer (`gui_simulator`)
Modern dark-themed macOS/Linux HiDPI dashboard featuring anti-aliased vector typography, clickable strategy tabs & toolbar controls, a spacious **Physical 1 MiB Arena Map** (with live toggle between **Linear Blocks** and **2D 1 KB Tile Grid**), a `0..1024 KB` memory ruler, a hover-activated **Block Inspector**, **4 live KPI progress cards**, and a **Fragmentation & Usage Over Time** trend chart:

| Implicit First-Fit (`[1]`) | Size-Class Segregated-Fit (`[6]`) | Binary Buddy System (`[7]`) |
| :---: | :---: | :---: |
| ![First-Fit GUI](assets/fig_gui_first_fit.png) | ![Segregated-Fit GUI](assets/fig_gui_segregated_fit.png) | ![Buddy System GUI](assets/fig_gui_buddy.png) |

---

## Key Features

### 1. Boundary-Tag List Allocator (`allocator.c`)
- **Six Placement Strategies:**
  - `FIRST_FIT` — Scans physically from `heap_start` and selects the first free block with sufficient capacity.
  - `NEXT_FIT` — Resumes the search from the `rover` pointer left by the previous placement or coalesce.
  - `BEST_FIT` — Exhaustively scans for the tightest-fitting block (early-exits on exact match) to maximize space utilization.
  - `WORST_FIT` — Selects the largest available free block.
  - `EXPLICIT_FIT` — Maintains an intrusive **doubly-linked LIFO free list** (`prev`/`next` embedded inside free block headers/payloads with **0 bytes of extra block overhead**), reducing allocation search from $O(N_{\text{all}})$ to $O(N_{\text{free}})$.
  - `SEGREGATED_FIT` — Partitions free blocks across **16 fine-grained and power-of-two size-class buckets** ($32\,\text{B}, 48\,\text{B}, 64\,\text{B}, \dots, >128\,\text{KiB}$) backed by a 32-bit non-empty bucket bitmask (`__builtin_ctz`). Combines bounded best-fit search within the target bucket and $O(1)$ bit-scan fallback across higher buckets—matching **`best_fit`'s ~82% space utilization** while running **~9.5x faster (~41 ns/op)**.
- **Immediate $O(1)$ Bidirectional Coalescing:** Knuth boundary tags (header + footer) merge both physical neighbors in constant time on every `my_free` and shrinking `my_realloc`.
- **Smart In-Place `my_realloc`:**
  - **Shrinking:** Splits the trailing remainder in place and immediately coalesces it with any free right neighbor—zero `memcpy`.
  - **Expanding:** Absorbs an adjacent free right neighbor in place when combined capacity suffices.
- **Arbitrary Power-of-Two Alignment (`my_aligned_alloc`):** Carves out leading padding as an independent free block to satisfy arbitrary power-of-two alignments ($32, 64, 128, 256, 4096\,\text{B}$).
- **Memory Safety, Redzone Canary & Diagnostics:**
  - **Guard Mode (`allocator_set_guard_mode`):** Writes `0xA5` **redzone canaries** into trailing payload slack to catch 1-byte off-by-one heap buffer overflows on `my_free` / `my_realloc` / `heap_check`, and poisons freed payloads with `0xDE` to surface use-after-free bugs.
  - Double-free, stack-pointer, interior-pointer, and boundary-tag corruption detection (`errors` counter).
  - Active memory leak reporter (`allocator_report_leaks`) & full heap/free-list/bitmask invariant verifier (`heap_check`).
  - Recursive `pthread_mutex_t` synchronization for multi-threaded workloads.

### 2. Binary Buddy System Allocator (`buddy_allocator.c`)
- **Power-of-Two Orders ($2^5 = 32\,\text{B}$ to $2^{20} = 1\,\text{MiB}$):** Maintains 16 per-order singly-linked free lists (`free_lists[5..20]`).
- **Bitwise-XOR Buddy Arithmetic:** Computes the unique buddy address in $O(1)$ hardware instructions via `offset ^ (1 << order)`, scrubs merged interior midpoint headers, and recursively splits/coalesces in $O(\log N)$ time.
- **Compact 16-Byte Header with Magic Guard (`0xBADDCAFE`):** Guarantees strict 16-byte ABI payload alignment across all orders while catching invalid/double frees.
- **In-Place Buddy Reallocation & Leak Reporting:** Supports order-halving splits on shrink, right-buddy absorption on grow, `buddy_report_leaks()`, and thread-safe `pthread` locking.

### 3. Drop-In POSIX `malloc`/`free` Interposition (`malloc_interpose.c`)
- Compiles into `liballocator_preload.dylib` (macOS `__DATA,__interpose`) or `liballocator_preload.so` (Linux `LD_PRELOAD`), allowing unmodified dynamically-linked executables to run directly on top of this allocator with configurable strategy, arena size, guard mode, and exit telemetry (`ALLOC_STRATEGY`, `ALLOC_ARENA_MB`, `ALLOC_GUARD`, `ALLOC_STATS`).

---

## Memory Block Layout

### Boundary-Tag List Block (`allocator.c`)
Every block size is a multiple of **16 bytes** ($\ge 32\,\text{B}$). Because the lowest 4 bits of the size are always `0000`, bit `0` encodes the `allocated` flag:

```text
+-------------------------------------------------------------------------+
| Allocated Block (Overhead = 24 Bytes, Payload 16-Byte Aligned)          |
+----------------------+-------------------------+------------------------+
| Header (16 Bytes)    | Payload (N * 16 B)      | Footer (8 Bytes)       |
|  - size | alloc (8B) |  User Data              |  - size | alloc (8B)   |
|  - requested    (8B) |  [+ 0xA5 Redzone Guard] |                        |
+----------------------+-------------------------+------------------------+

+-------------------------------------------------------------------------+
| Free Block in EXPLICIT_FIT / SEGREGATED_FIT (Zero Extra Block Overhead) |
+----------------------+-------------------------+------------------------+
| Header (16 Bytes)    | Payload Area (>= 8B)    | Footer (8 Bytes)       |
|  - size | 0     (8B) |  - next_free ptr (8B)   |  - size | 0     (8B)   |
|  - prev_free    (8B) |  [+ 0xDE Poison Slack]  |                        |
+----------------------+-------------------------+------------------------+
```

### Binary Buddy Block (`buddy_allocator.c`)
```text
+-----------------------------------+-------------------------------------+
| Buddy Header (16 Bytes)           | Payload (2^k - 16 Bytes)            |
|  - magic (0xBADDCAFE)  (4 Bytes)  |  User Data (Strictly 16B Aligned)   |
|  - order (5..20)       (2 Bytes)  |  (When free: first 8B holds         |
|  - allocated (0 | 1)   (2 Bytes)  |   intrusive free_node_t *next ptr)  |
|  - requested           (8 Bytes)  |                                     |
+-----------------------------------+-------------------------------------+
```

---

## Multi-Workload Benchmark & Fragmentation Analysis

Evaluated over **300,000 deterministic operations per workload** (`xorshift32` seed `0xC0FFEE`, 512 active slots, 75% `malloc`/`free`, 25% `realloc`) timed via `clock_gettime(CLOCK_MONOTONIC)` across **three workloads**:
1. **`uniform`** — Uniform random requests across $1\,\text{B} \dots 8,192\,\text{B}$.
2. **`pareto`** — Realistic small-object distribution (85% $8\dots 128\,\text{B}$, 12% $129\dots 1,024\,\text{B}$, 3% $1,025\dots 16,384\,\text{B}$).
3. **`sawtooth`** — Phased allocation ramps punctuated by checkerboard odd-slot free waves and large ($2\dots 14\,\text{KiB}$) burst requests to stress external fragmentation and coalescing.

![Multi-Workload Fragmentation & Latency Analysis](assets/fig_fragmentation_analysis.png)

### Benchmark Summary (`uniform` Workload — 300,000 Ops)

| Strategy | Alloc Success Rate | Latency (`ns/op`) | Mean External Frag. | Peak External Frag. | Mean Internal Frag. | Total Time (`ms`) |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **`first_fit`** | 79.36% | 229.64 ns | 0.9549 | 0.9741 | 0.0093 | 68.89 ms |
| **`next_fit`** | 77.54% | 211.83 ns | 0.9629 | 0.9774 | 0.0095 | 63.55 ms |
| **`best_fit`** | **82.07%** | 390.45 ns | **0.9334** | **0.9605** | **0.0093** | 117.14 ms |
| **`worst_fit`** | 70.33% | 467.48 ns | 0.9790 | 0.9863 | 0.0102 | 140.25 ms |
| **`explicit_fit`** | 74.87% | 41.70 ns | 0.9714 | 0.9804 | 0.0098 | 12.51 ms |
| **`segregated_fit`** | **81.92%** | **40.93 ns** | **0.9391** | 0.9677 | **0.0093** | **12.28 ms** |
| **`buddy_system`** | 64.21% | **22.61 ns** | 0.9450 | 0.9776 | 0.2548 | **6.78 ms** |

### Cross-Workload Highlights (`pareto` & `sawtooth`)
- **`segregated_fit` Bridges the Speed–Space Gap:** Across all three workloads, `segregated_fit` achieves virtually identical space utilization to exhaustive `best_fit` (**81.92% vs. 82.07%** on Uniform; **78.40% vs. 78.40%** tied #1 on Sawtooth; **0.0987 vs. 0.0879** mean external fragmentation on Pareto—**6x lower** than single-list `explicit_fit`'s `0.5848`), while running **7.3x–9.5x faster** than `best_fit`.
- **`buddy_system` Delivers Lowest Raw Latency:** Direct order indexing and bitwise-XOR coalescing reach **22.61–25.13 ns/op** (**10x+ faster** than First-Fit), trading ~25.5%–30.8% mean internal fragmentation (from power-of-two rounding) for deterministic $O(\log N)$ latency.

> **Note:** Raw execution latencies depend on CPU architecture and system load; relative speedups and deterministic fragmentation metrics can be reproduced locally via `make bench` and `make plots`.

---

## Automated Verification & Interactive Simulators

| Correctness, Guard & Concurrency Suite (`make test` / `make asan`) | CLI Simulator & Interactive REPL (`./simulator`) |
| :---: | :---: |
| ![Unit and Stress Tests](assets/fig_terminal_test.png) | ![CLI Simulator](assets/fig_cli_simulator.png) |

The automated verification suite checks:
1. Basic allocation, data integrity, and freeing across all **6 list strategies + Binary Buddy System**.
2. Exact boundary-tag and XOR-buddy coalescing across all neighbor configurations.
3. `my_calloc` / `buddy_calloc` zero-initialization and `SIZE_MAX` multiplication-overflow protection.
4. `my_realloc` / `buddy_realloc` in-place shrinking splits, in-place right-neighbor/right-buddy expansion, and fallback move.
5. 16-byte default alignment and `my_aligned_alloc` ($64, 256, 4096\,\text{B}$).
6. **Guard Mode Security Checks:** Off-by-one 1-byte heap buffer-overflow detection via `0xA5` redzone canaries, `0xDE` freed-payload poisoning verification, double-free guards, invalid pointer rejection, and active leak reporting (`allocator_report_leaks` & `buddy_report_leaks`).
7. **20,000-step (List) & 15,000-step (Buddy) randomized stress tests** with byte-for-byte payload integrity checks and full heap/bitmask invariant validation after every operation.
8. **4-thread $\times$ 2,500-op `pthread` concurrency stress tests** on both list and buddy allocators, verified clean under **AddressSanitizer + UndefinedBehaviorSanitizer (`make asan`)**.

---

## Quick Start

### Prerequisites
- C11 compiler (`clang` or `gcc`) & `make`
- *(Optional, for GUI)* `raylib` (`brew install raylib` on macOS)
- *(Optional, for plots)* `python3` with `matplotlib`

### Build, Test & Benchmark
```bash
# Build static library (liballocator.a), preload shared library, tests, benchmarks, and simulators
make

# Run full unit, guard-mode canary, leak, stress, and multithreaded pthread test suites
make test

# Run both test suites under AddressSanitizer + UndefinedBehaviorSanitizer
make asan

# Run 300,000-op multi-workload benchmarks (uniform, pareto, sawtooth) & export CSVs
make bench

# Regenerate 4-panel speed & fragmentation analysis figure (assets/fig_fragmentation_analysis.png)
make plots
```

### Running the Simulators & Preload Wrapper
```bash
# 1. Interactive CLI REPL Shell (supports all 6 list strategies + buddy_system)
./simulator --strategy segregated_fit
# Inside REPL: malloc 4096 | calloc 10 256 | realloc 0 8192 | align 256 1024 | burst 20 | guard on | leaks | blocks | stats | clear

# Automated Step-by-Step CLI Animation Demo
./simulator --strategy best_fit --demo

# 2. Real-Time 60 FPS Raylib Dual-View GUI Visualizer
./gui_simulator

# 3. Run an unmodified binary using our allocator via dynamic interposition
# macOS (any non-SIP binary, e.g. Homebrew utilities or user executables):
ALLOC_STRATEGY=segregated_fit ALLOC_STATS=1 DYLD_INSERT_LIBRARIES=./liballocator_preload.dylib ./benchmark_buddy
# Linux:
ALLOC_STRATEGY=segregated_fit ALLOC_STATS=1 LD_PRELOAD=./liballocator_preload.so /bin/echo "Running on custom heap!"
```

#### GUI Keyboard & Mouse Controls
| Input | Action |
| :---: | :--- |
| `1` – `6` *(or Click Tab)* | Switch live to `first_fit`, `next_fit`, `best_fit`, `worst_fit`, `explicit_fit`, or `segregated_fit` |
| `7` / `B` *(or Click Tab)* | Switch live to `buddy_system` |
| `V` / `G` *(or Click View)* | Toggle arena view between **Linear Blocks** and **2D Tile Grid** |
| `W` *(or Click Button)* | Cycle live workload (`Sawtooth` $\to$ `Uniform` $\to$ `Pareto`) |
| `SPACE` | Inject an immediate 24-operation `malloc` / `free` / `realloc` burst |
| `S` | Execute a single operation step (ideal while paused) |
| `P` | Pause / Resume continuous simulation |
| `C` | Free all active allocations and watch full 1 MiB arena coalescing |
| `R` | Reset current simulation deterministically (`seed = 0xC0FFEE`) |
| **Mouse Hover** | Inspect live block offset, total size, requested payload, and internal padding waste |

---

## Public C API (`allocator.h` & `buddy_allocator.h`)

```c
#include "allocator.h"
#include "buddy_allocator.h"

/* Boundary-Tag List Allocator (FIRST_FIT .. SEGREGATED_FIT) */
int         allocator_init(strategy_t s);
int         allocator_init_sized(strategy_t s, size_t arena_bytes);
void        allocator_destroy(void);
void        allocator_set_guard_mode(int enabled);

void       *my_malloc(size_t size);
void        my_free(void *ptr);
void       *my_realloc(void *ptr, size_t size);
void       *my_calloc(size_t n, size_t size);
void       *my_aligned_alloc(size_t alignment, size_t size);
size_t      my_usable_size(void *ptr);
int         allocator_owns_ptr(const void *ptr);

void        allocator_get_stats(alloc_stats_t *out);
int         heap_check(int verbose);
void        heap_dump(void);
void        heap_map(int width);
size_t      allocator_report_leaks(void);

/* Binary Buddy System Allocator */
int         buddy_init(void);
void        buddy_destroy(void);
void       *buddy_malloc(size_t size);
void        buddy_free(void *ptr);
void       *buddy_realloc(void *ptr, size_t size);
void       *buddy_calloc(size_t n, size_t size);
size_t      buddy_usable_size(void *ptr);

void        buddy_get_stats(buddy_stats_t *out);
int         buddy_check(int verbose);
void        buddy_dump(void);
void        buddy_map(int width);
size_t      buddy_report_leaks(void);
```

---

## Author

**Fatih Bahadır Karakuş**
- GitHub: [@bahadirkarakus](https://github.com/bahadirkarakus)
