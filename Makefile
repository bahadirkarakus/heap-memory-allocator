CC      ?= gcc
CFLAGS   = -std=c11 -Wall -Wextra -pthread -O2 -g

UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
    PRELOAD_LIB   = liballocator_preload.dylib
    SHARED_FLAGS  = -dynamiclib
    RAYLIB_CFLAGS = -I/opt/homebrew/include -I/usr/local/include
    RAYLIB_LIBS   = -L/opt/homebrew/lib -L/usr/local/lib -lraylib \
                    -framework OpenGL -framework Cocoa -framework IOKit \
                    -framework CoreAudio -framework CoreVideo
else
    PRELOAD_LIB   = liballocator_preload.so
    SHARED_FLAGS  = -shared -fPIC
    RAYLIB_CFLAGS = $(shell pkg-config --cflags raylib 2>/dev/null)
    RAYLIB_LIBS   = $(shell pkg-config --libs raylib 2>/dev/null || echo "-lraylib -lm -ldl")
endif

.PHONY: all test asan bench plots preload clean

all: liballocator.a $(PRELOAD_LIB) test_basic test_buddy benchmark benchmark_buddy simulator gui_simulator

liballocator.a: allocator.c allocator.h buddy_allocator.c buddy_allocator.h
	$(CC) $(CFLAGS) -c allocator.c -o allocator.o
	$(CC) $(CFLAGS) -c buddy_allocator.c -o buddy_allocator.o
	ar rcs $@ allocator.o buddy_allocator.o
	rm -f allocator.o buddy_allocator.o

preload: $(PRELOAD_LIB)

$(PRELOAD_LIB): malloc_interpose.c allocator.c allocator.h
	$(CC) $(CFLAGS) $(SHARED_FLAGS) -o $@ malloc_interpose.c allocator.c -ldl

test_basic: test_basic.c allocator.c allocator.h
	$(CC) $(CFLAGS) -o $@ test_basic.c allocator.c

test_buddy: test_buddy.c buddy_allocator.c buddy_allocator.h
	$(CC) $(CFLAGS) -o $@ test_buddy.c buddy_allocator.c

test: test_basic test_buddy
	./test_basic
	./test_buddy

asan: test_basic.c test_buddy.c allocator.c allocator.h buddy_allocator.c buddy_allocator.h
	$(CC) $(CFLAGS) -fsanitize=address,undefined -o test_asan test_basic.c allocator.c
	$(CC) $(CFLAGS) -fsanitize=address,undefined -o test_buddy_asan test_buddy.c buddy_allocator.c
	ASAN_OPTIONS=detect_leaks=0 ./test_asan
	ASAN_OPTIONS=detect_leaks=0 ./test_buddy_asan

benchmark: benchmark.c allocator.c allocator.h buddy_allocator.c buddy_allocator.h
	$(CC) $(CFLAGS) -o $@ benchmark.c allocator.c buddy_allocator.c

benchmark_buddy: benchmark_buddy.c buddy_allocator.c buddy_allocator.h
	$(CC) $(CFLAGS) -o $@ benchmark_buddy.c buddy_allocator.c

bench: benchmark
	./benchmark --workload all
	./benchmark --csv > results.csv
	./benchmark --csv --workload all --timeseries results_timeseries.csv > results_workloads.csv

plots: bench
	MPLCONFIGDIR=/tmp/mpl python3 scripts/plot_benchmarks.py

simulator: simulator.c allocator.c allocator.h buddy_allocator.c buddy_allocator.h
	$(CC) $(CFLAGS) -o $@ simulator.c allocator.c buddy_allocator.c

gui_simulator: gui_simulator.c allocator.c allocator.h buddy_allocator.c buddy_allocator.h
	$(CC) $(CFLAGS) $(RAYLIB_CFLAGS) -o $@ gui_simulator.c allocator.c buddy_allocator.c $(RAYLIB_LIBS)

clean:
	rm -f liballocator.a $(PRELOAD_LIB) *.o test_basic test_buddy test_asan test_buddy_asan \
	      benchmark benchmark_buddy simulator gui_simulator results_timeseries.csv
