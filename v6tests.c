#define _GNU_SOURCE
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <errno.h>
#include <signal.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <time.h>

#include "./mimalloc.h"

/*
 * Regression tests for mimalloc V7.
 *
 * V7 metadata:
 *   size bit 0: free
 *   size bit 1: small/medium block
 *   remaining size bits: payload size
 *   prev_size bit 0: previous block is free
 *   remaining prev_size bits: previous payload size
 *
 * Large allocations are independent mmap mappings, not linked-list nodes.
 */

#define T_FREE       ((size_t)0x1)
#define T_SMALL      ((size_t)0x2)
#define T_FLAGS      (T_FREE | T_SMALL)
#define PG           ((size_t)PAGE_SIZE)
#define TEST_SLOTS   400

extern char *sectionBrk;
extern char *sectionFinal;

static int g_nofork = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        if (g_nofork) abort(); \
        exit(1); \
    } \
} while (0)

#define CHECKF(cond, ...) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
        fprintf(stderr, __VA_ARGS__); \
        fputc('\n', stderr); \
        if (g_nofork) abort(); \
        exit(1); \
    } \
} while (0)

#define NEED_REGION(bytes) do { \
    if ((size_t)(bytes) >= (size_t)REGION_SIZE) { \
        fprintf(stderr, "SKIP: needs region >= %zu bytes\n", (size_t)(bytes)); \
        exit(77); \
    } \
} while (0)

static size_t bsize(const Block *b) {
    return b->size & ~T_FLAGS;
}
static int bfree(const Block *b) {
    return (b->size & T_FREE) != 0;
}
static int bsmall(const Block *b) {
    return (b->size & T_SMALL) != 0;
}
static size_t bprev_size(const Block *b) {
    return b->prev_size & ~T_FREE;
}
static int bprev_free(const Block *b) {
    return (b->prev_size & T_FREE) != 0;
}
static Block *next_block_test(Block *b) {
    return (Block *)((char *)(b + 1) + bsize(b));
}
static Block *prev_block_test(Block *b) {
    return (Block *)((char *)b - bprev_size(b) - sizeof(Block));
}
static Block *hdr(void *p) {
    return (Block *)p - 1;
}

static uint64_t rng_state = UINT64_C(0x8c3c010cb4754c91);
static uint64_t rng_next(void) {
    uint64_t x = rng_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    rng_state = x;
    return x * UINT64_C(2685821657736338717);
}
static size_t rng_range(size_t lo, size_t hi) {
    return lo + (size_t)(rng_next() % (hi - lo + 1));
}
static unsigned char pattern_for(size_t i, uint64_t seed) {
    uint64_t x = seed + i * UINT64_C(0x9e3779b97f4a7c15);
    x ^= x >> 29;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 31;
    return (unsigned char)x;
}
static void fill_pattern(void *p, size_t n, uint64_t seed) {
    unsigned char *s = p;
    for (size_t i = 0; i < n; ++i) s[i] = pattern_for(i, seed);
}
static void verify_pattern(const void *p, size_t n, uint64_t seed) {
    const unsigned char *s = p;
    for (size_t i = 0; i < n; ++i) {
        CHECKF(s[i] == pattern_for(i, seed),
               "payload corruption at offset %zu: got %u expected %u",
               i, (unsigned)s[i], (unsigned)pattern_for(i, seed));
    }
}
static void check_no_overlap(void **ptrs, size_t *sizes, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        uintptr_t ai = (uintptr_t)ptrs[i], ae = ai + sizes[i];
        for (size_t j = i + 1; j < n; ++j) {
            uintptr_t bi = (uintptr_t)ptrs[j], be = bi + sizes[j];
            CHECKF(ae <= bi || be <= ai,
                   "overlap: allocation %zu [%p,%p) and %zu [%p,%p)",
                   i, (void *)ai, (void *)ae, j, (void *)bi, (void *)be);
        }
    }
}
static void check_mutexes_released(void) {
    CHECK(pthread_mutex_trylock(&smallMediumMutex) == 0);
    pthread_mutex_unlock(&smallMediumMutex);
    CHECK(pthread_mutex_trylock(&largeMutex) == 0);
    pthread_mutex_unlock(&largeMutex);
}

/* Structural validation for the small/medium arena. */
static size_t check_heap(void) {
    CHECK(smallMediumFirst != NULL);
    CHECK(sectionBrk != NULL && sectionFinal != NULL);
    CHECK((char *)smallMediumFirst < sectionBrk);
    CHECK(sectionBrk <= sectionFinal);
    CHECK(((uintptr_t)sectionBrk % PG) == 0);
    CHECK((uintptr_t)sectionBrk - (uintptr_t)smallMediumFirst <= REGION_SIZE);

    Block *b = smallMediumFirst;
    Block *last = NULL;
    size_t count = 0;
    while ((char *)b < sectionBrk) {
        CHECK(((uintptr_t)b % ALIGNMENT) == 0);
        CHECK(bsmall(b));
        size_t sz = bsize(b);
        CHECK(sz >= MIN_SIZE);
        CHECK((sz % ALIGNMENT) == 0);
        CHECK((char *)(b + 1) + sz <= sectionBrk);
        if (last != NULL) {
            CHECK(bprev_size(b) == bsize(last));
            CHECK(bprev_free(b) == bfree(last));
            CHECK(!(bfree(last) && bfree(b))); /* eager coalescing */
            CHECK(next_block_test(last) == b);
        } else {
            CHECK(b->prev_size == 0);
        }
        last = b;
        b = next_block_test(b);
        CHECK(++count < (size_t)REGION_SIZE / sizeof(Block));
    }
    CHECK((char *)b == sectionBrk);
    CHECK(last == smallMediumLast);
    return count;
}
static void check_single_free_block(void) {
    CHECK(check_heap() == 1);
    CHECK(bfree(smallMediumFirst));
    CHECK(bsize(smallMediumFirst) == (size_t)(sectionBrk - (char *)smallMediumFirst) - BLOCK_SIZE);
}
static void check_large_mapping(void *p, size_t requested) {
    CHECK(p != NULL);
    CHECK(((uintptr_t)p % ALIGNMENT) == 0);
    CHECK(!bsmall(hdr(p)));
    CHECK(!bfree(hdr(p)));
    CHECK(bsize(hdr(p)) >= requested);
}

/* 1. Basic alignment, independent allocations and payload writes. */
static void test_basic_alignment_and_no_overlap(void) {
    enum { N = 600 };
    void *p[N];
    size_t sz[N];
    for (size_t i = 0; i < N; ++i) {
        sz[i] = i + 1;
        p[i] = mi_malloc(sz[i]);
        CHECKF(p[i] != NULL, "mi_malloc(%zu) returned NULL", sz[i]);
        CHECK(((uintptr_t)p[i] % ALIGNMENT) == 0);
        fill_pattern(p[i], sz[i], i + 100);
    }
    check_no_overlap(p, sz, N);
    for (size_t i = 0; i < N; ++i) verify_pattern(p[i], sz[i], i + 100);
    check_heap();
    for (size_t i = 0; i < N; ++i) mi_free(p[i]);
    check_heap();
    check_single_free_block();
}

static void test_payload_fully_writable(void) {
    const size_t sizes[] = {
        1,2,7,8,15,16,17,31,32,33,63,64,65,100,255,256,257,
        511,512,513,4096,4097,5000,65536,100000
    };
    enum { N = sizeof(sizes) / sizeof(sizes[0]) };
    void *p[N];
    for (size_t i = 0; i < N; ++i) {
        p[i] = mi_malloc(sizes[i]);
        CHECK(p[i] != NULL);
        fill_pattern(p[i], sizes[i], i + 900);
        verify_pattern(p[i], sizes[i], i + 900);
        if (sizes[i] <= MIN_LARGE_SIZE) CHECK(bsmall(hdr(p[i])));
        else check_large_mapping(p[i], sizes[i]);
    }
    check_heap();
    for (size_t i = 0; i < N; ++i) mi_free(p[i]);
    check_heap();
    check_single_free_block();
}

static void test_free_null_is_noop(void) {
    mi_free(NULL);
    check_mutexes_released();
}
static void test_malloc_zero(void) {
    void *p = mi_malloc(0);
    CHECK(p != NULL);
    CHECK(((uintptr_t)p % ALIGNMENT) == 0);
    mi_free(p);
    check_heap();
}

/* 2. Small/medium arena reuse and splitting. */
static void test_small_blocks_do_not_overlap(void) {
    NEED_REGION(4 * 1024 * 1024);
    enum { N = 2000 };
    void **p = calloc(N, sizeof(*p));
    size_t *sz = calloc(N, sizeof(*sz));
    CHECK(p != NULL && sz != NULL);
    for (size_t i = 0; i < N; ++i) {
        sz[i] = rng_range(1, MIN_LARGE_SIZE);
        p[i] = mi_malloc(sz[i]);
        CHECK(p[i] != NULL);
        fill_pattern(p[i], sz[i], i + 77);
    }
    check_no_overlap(p, sz, N);
    for (size_t i = 0; i < N; ++i) verify_pattern(p[i], sz[i], i + 77);
    check_heap();
    for (size_t i = 0; i < N; ++i) mi_free(p[i]);
    check_single_free_block();
    free(p);
    free(sz);
}

static void test_reuse_first_fit_reuses_hole(void) {
    void *a = mi_malloc(100), *guard = mi_malloc(100);
    CHECK(a && guard);
    mi_free(a);
    void *b = mi_malloc(50);
    CHECK(b == a);
    mi_free(b);
    mi_free(guard);
    check_single_free_block();
}

static void test_split_leaves_free_remainder(void) {
    void *p = mi_malloc(512), *guard = mi_malloc(32);
    CHECK(p && guard);
    Block *original = hdr(p);
    size_t original_size = bsize(original);
    mi_free(p);
    void *q = mi_malloc(64);
    CHECK(q == p);
    CHECK(bsize(hdr(q)) == align_size(64));
    Block *remainder = next_block_test(hdr(q));
    CHECK(bfree(remainder));
    CHECK(bsize(remainder) == original_size - align_size(64) - BLOCK_SIZE);
    CHECK(next_block_test(remainder) == hdr(guard));
    mi_free(q);
    mi_free(guard);
    check_single_free_block();
}

static void test_split_not_done_if_remainder_too_small(void) {
    void *p = mi_malloc(64), *guard = mi_malloc(32);
    CHECK(p && guard);
    size_t original_size = bsize(hdr(p));
    mi_free(p);
    void *q = mi_malloc(48);
    CHECK(q == p);
    CHECK(bsize(hdr(q)) == original_size);
    mi_free(q);
    mi_free(guard);
    check_single_free_block();
}

static void test_coalescing_all_free_orders(void) {
    const size_t orders[6][3] = {
        {0,1,2},{0,2,1},{1,0,2},{1,2,0},{2,0,1},{2,1,0}
    };
    for (size_t k = 0; k < 6; ++k) {
        void *p[4];
        p[0] = mi_malloc(100);
        p[1] = mi_malloc(200);
        p[2] = mi_malloc(300);
        p[3] = mi_malloc(32);
        for (size_t i = 0; i < 4; ++i) CHECK(p[i] != NULL);
        Block *guard = hdr(p[3]);
        for (size_t i = 0; i < 3; ++i) mi_free(p[orders[k][i]]);
        Block *merged = hdr(p[0]);
        CHECK(bfree(merged));
        CHECK(next_block_test(merged) == guard);
        CHECK(bsize(merged) ==
              align_size(100) + align_size(200) + align_size(300) + 2 * BLOCK_SIZE);
        check_heap();
        mi_free(p[3]);
        check_single_free_block();
    }
}

static void test_coalescing_free_all_shuffled_order(void) {
    NEED_REGION(4 * 1024 * 1024);
    enum { N = 1000 };
    void **p = calloc(N, sizeof(*p));
    size_t *order = calloc(N, sizeof(*order));
    CHECK(p && order);
    for (size_t i = 0; i < N; ++i) {
        p[i] = mi_malloc(rng_range(1, MIN_LARGE_SIZE));
        CHECK(p[i] != NULL);
        order[i] = i;
    }
    for (size_t i = N - 1; i > 0; --i) {
        size_t j = (size_t)(rng_next() % (i + 1));
        size_t tmp = order[i]; order[i] = order[j]; order[j] = tmp;
    }
    for (size_t i = 0; i < N; ++i) {
        mi_free(p[order[i]]);
        if (i % 100 == 0) check_heap();
    }
    check_single_free_block();
    free(p);
    free(order);
}

static void test_free_does_not_corrupt_neighbors(void) {
    enum { N = 300, EXTRA = 150 };
    void *p[N], *extra[EXTRA];
    size_t sz[N];
    for (size_t i = 0; i < N; ++i) {
        sz[i] = rng_range(1, 400);
        p[i] = mi_malloc(sz[i]);
        CHECK(p[i]);
        fill_pattern(p[i], sz[i], i + 2000);
    }
    for (size_t i = 0; i < N; i += 2) mi_free(p[i]);
    for (size_t i = 1; i < N; i += 2) verify_pattern(p[i], sz[i], i + 2000);
    for (size_t i = 0; i < EXTRA; ++i) {
        extra[i] = mi_malloc(rng_range(1, 400));
        CHECK(extra[i]);
        memset(extra[i], (int)i, 16);
    }
    for (size_t i = 0; i < N; i += 2) p[i] = NULL;
    for (size_t i = 1; i < N; i += 2) mi_free(p[i]);
    for (size_t i = 0; i < EXTRA; ++i) mi_free(extra[i]);
    check_single_free_block();
}

/* 3. Large mappings are individually mmapped and unmapped. */
static void test_large_basic(void) {
    const size_t sizes[] = {513,600,4096,10000,65536,1024*1024,5*1024*1024};
    enum { N = sizeof(sizes) / sizeof(sizes[0]) };
    void *p[N];
    for (size_t i = 0; i < N; ++i) {
        p[i] = mi_malloc(sizes[i]);
        check_large_mapping(p[i], sizes[i]);
        fill_pattern(p[i], sizes[i], i + 400);
        verify_pattern(p[i], sizes[i], i + 400);
    }
    for (size_t i = 0; i < N; ++i) mi_free(p[i]);
    /* This test uses only independent large mappings; the arena need not exist. */
    check_mutexes_released();
}

static void test_large_threshold(void) {
    void *a = mi_malloc(MIN_LARGE_SIZE);
    void *b = mi_malloc(MIN_LARGE_SIZE + 1);
    CHECK(a && b);
    CHECK(bsmall(hdr(a)));
    CHECK(!bsmall(hdr(b)));
    mi_free(a);
    mi_free(b);
    check_single_free_block();
}

static void test_large_free_really_unmaps(void) {
    void *p = mi_malloc(1024 * 1024);
    CHECK(p);
    void *base = (void *)hdr(p);
    mi_free(p);
    unsigned char vec = 0;
    errno = 0;
    int rc = mincore(base, PG, &vec);
    CHECK(rc == -1 && errno == ENOMEM);
}

/* 4. Edge cases and failure paths. */
static void test_edge_size_overflow_returns_null(void) {
    const size_t bad[] = {
        SIZE_MAX, SIZE_MAX - 1, SIZE_MAX - 8, SIZE_MAX - 15,
        SIZE_MAX - 31, SIZE_MAX - 4095
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i)
        CHECK(mi_malloc(bad[i]) == NULL);
    check_mutexes_released();
}

static void test_edge_failed_mmap_releases_lock(void) {
    CHECK(mi_malloc(SIZE_MAX / 2) == NULL);
    check_mutexes_released();
    void *p = mi_malloc(1024 * 1024);
    CHECK(p);
    mi_free(p);
    check_mutexes_released();
}

static void test_double_free_aborts(void) {
    void *p = mi_malloc(64);
    CHECK(p);
    mi_free(p);
    mi_free(p);
}

/* 5. Region growth and page-release behavior. */
static void test_region_every_block_inside_enabled_pages(void) {
    enum { N = 200 };
    void *p[N];
    for (size_t i = 0; i < N; ++i) {
        p[i] = mi_malloc(512);
        CHECK(p[i]);
    }
    for (size_t i = 0; i < N; i += 3) mi_free(p[i]);
    CHECK((size_t)(sectionFinal - (char *)smallMediumFirst) == REGION_SIZE);
    CHECK(sectionBrk > (char *)smallMediumFirst && sectionBrk <= sectionFinal);
    check_heap();
    for (size_t i = 0; i < N; ++i) {
        if (p[i] != NULL) {
            /* Touch only allocations still live; freed pointers are skipped below. */
            bool freed = (i % 3 == 0);
            if (!freed) memset(p[i], 0x5a, 512);
        }
    }
    for (size_t i = 0; i < N; ++i)
        if (i % 3 != 0) mi_free(p[i]);
    check_single_free_block();
}

static void test_region_growth_is_proportional(void) {
    enum { N = 1000 };
    void *p[N];
    for (size_t i = 0; i < N; ++i) {
        p[i] = mi_malloc(16);
        CHECK(p[i]);
    }
    size_t needed = N * (BLOCK_SIZE + align_size(16));
    size_t enabled = (size_t)(sectionBrk - (char *)smallMediumFirst);
    CHECK(enabled >= needed);
    CHECK(enabled <= needed + 4 * PG);
    for (size_t i = 0; i < N; ++i) mi_free(p[i]);
    check_single_free_block();
}

static void test_region_alloc_free_loop_does_not_grow(void) {
    void *p = mi_malloc(64);
    CHECK(p);
    mi_free(p);
    size_t before = (size_t)(sectionBrk - (char *)smallMediumFirst);
    for (size_t i = 0; i < 100000; ++i) {
        p = mi_malloc(64);
        CHECK(p);
        mi_free(p);
    }
    size_t after = (size_t)(sectionBrk - (char *)smallMediumFirst);
    CHECK(after <= before + 4 * PG);
    check_single_free_block();
}

static void test_release_does_not_corrupt_neighbors(void) {
    NEED_REGION(1024 * 1024);
    enum { N = 100 };
    void *p[N];
    for (size_t i = 0; i < N; ++i) {
        p[i] = mi_malloc(512);
        CHECK(p[i]);
        memset(p[i], (int)i, 512);
    }
    for (size_t i = 1; i < N - 1; i += 2) mi_free(p[i]);
    for (size_t i = 0; i < N; i += 2) {
        unsigned char *s = p[i];
        for (size_t j = 0; j < 512; ++j) CHECK(s[j] == (unsigned char)i);
    }
    check_heap();
    for (size_t i = 0; i < N; ++i)
        if (i % 2 == 0 || i == N - 1) mi_free(p[i]);
    check_single_free_block();
}

/* 6. Randomized and threaded regression. */
static void test_stress_random_ops(void) {
    enum { SLOTS = 400, OPS = 40000 };
    void *p[SLOTS] = {0};
    size_t sz[SLOTS] = {0};
    uint64_t seed[SLOTS] = {0};
    for (size_t op = 0; op < OPS; ++op) {
        size_t i = (size_t)(rng_next() % SLOTS);
        if (p[i]) {
            verify_pattern(p[i], sz[i], seed[i]);
            mi_free(p[i]);
            p[i] = NULL;
        } else {
            uint64_t r = rng_next() % 100;
            if (r < 70) sz[i] = rng_range(1, 512);
            else if (r < 95) sz[i] = rng_range(513, 4096);
            else sz[i] = rng_range(4097, 200000);
            p[i] = mi_malloc(sz[i]);
            if (p[i]) {
                seed[i] = rng_next();
                fill_pattern(p[i], sz[i], seed[i]);
            }
        }
        if (op % 2000 == 0) check_heap();
    }
    for (size_t i = 0; i < SLOTS; ++i) {
        if (p[i]) {
            verify_pattern(p[i], sz[i], seed[i]);
            mi_free(p[i]);
        }
    }
    check_single_free_block();
    check_mutexes_released();
}

typedef struct {
    unsigned id;
    unsigned iters;
    pthread_barrier_t *barrier;
} ThreadArg;

static void *thread_worker(void *opaque) {
    ThreadArg *arg = opaque;
    enum { SLOTS = 32 };
    void *p[SLOTS] = {0};
    size_t sz[SLOTS] = {0};
    uint64_t seeds[SLOTS] = {0};
    uint64_t state = UINT64_C(0x9e3779b97f4a7c15) ^ ((uint64_t)arg->id << 32);
    (void)pthread_barrier_wait(arg->barrier);
    for (unsigned op = 0; op < arg->iters; ++op) {
        state ^= state >> 12; state ^= state << 25; state ^= state >> 27;
        size_t i = (size_t)((state * UINT64_C(2685821657736338717)) % SLOTS);
        if (p[i]) {
            const unsigned char *s = p[i];
            for (size_t j = 0; j < sz[i]; ++j)
                if (s[j] != pattern_for(j, seeds[i])) abort();
            mi_free(p[i]);
            p[i] = NULL;
        } else {
            state ^= state >> 12; state ^= state << 25; state ^= state >> 27;
            uint64_t r = state % 100;
            sz[i] = r < 85 ? (size_t)(state % 512) + 1 : (size_t)(state % 100000) + 513;
            p[i] = mi_malloc(sz[i]);
            if (p[i]) {
                seeds[i] = state ^ ((uint64_t)arg->id << 48);
                fill_pattern(p[i], sz[i], seeds[i]);
            }
        }
    }
    for (size_t i = 0; i < SLOTS; ++i) {
        if (p[i]) {
            const unsigned char *s = p[i];
            for (size_t j = 0; j < sz[i]; ++j)
                if (s[j] != pattern_for(j, seeds[i])) abort();
            mi_free(p[i]);
        }
    }
    return NULL;
}

static void run_threads(unsigned nthreads, unsigned iters) {
    pthread_t threads[16];
    ThreadArg args[16];
    pthread_barrier_t barrier;
    CHECK(nthreads <= 16);
    CHECK(pthread_barrier_init(&barrier, NULL, nthreads) == 0);
    for (unsigned i = 0; i < nthreads; ++i) {
        args[i].id = i + 1;
        args[i].iters = iters;
        args[i].barrier = &barrier;
        CHECK(pthread_create(&threads[i], NULL, thread_worker, &args[i]) == 0);
    }
    for (unsigned i = 0; i < nthreads; ++i)
        CHECK(pthread_join(threads[i], NULL) == 0);
    pthread_barrier_destroy(&barrier);
    check_single_free_block();
    check_mutexes_released();
}
static void test_threads_small_blocks(void) { run_threads(8, 20000); }
static void test_threads_mixed_sizes(void) { run_threads(4, 3000); }

/* Runner: every test normally runs in a fresh child process. */
typedef void (*TestFn)(void);
typedef struct {
    const char *name;
    TestFn fn;
    int expect_sig;
    unsigned timeout_s;
} Test;

#define T(fn)       {#fn, fn, 0, 30}
#define T_SLOW(fn)  {#fn, fn, 0, 120}
#define T_SIG(fn,s) {#fn, fn, s, 10}

static const Test tests[] = {
    T(test_basic_alignment_and_no_overlap),
    T(test_payload_fully_writable),
    T(test_free_null_is_noop),
    T(test_malloc_zero),
    T(test_small_blocks_do_not_overlap),
    T(test_reuse_first_fit_reuses_hole),
    T(test_split_leaves_free_remainder),
    T(test_split_not_done_if_remainder_too_small),
    T(test_coalescing_all_free_orders),
    T_SLOW(test_coalescing_free_all_shuffled_order),
    T(test_free_does_not_corrupt_neighbors),
    T_SIG(test_double_free_aborts, SIGABRT),
    T(test_large_basic),
    T(test_large_threshold),
    T(test_large_free_really_unmaps),
    T(test_edge_size_overflow_returns_null),
    T(test_edge_failed_mmap_releases_lock),
    T(test_region_every_block_inside_enabled_pages),
    T(test_region_growth_is_proportional),
    T_SLOW(test_region_alloc_free_loop_does_not_grow),
    T(test_release_does_not_corrupt_neighbors),
    T_SLOW(test_stress_random_ops),
    T_SLOW(test_threads_small_blocks),
    T_SLOW(test_threads_mixed_sizes),
};

static int run_one(const Test *t) {
    int status = 0;
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return 1;
    }
    if (pid == 0) {
        struct rlimit core = {0, 0};
        setrlimit(RLIMIT_CORE, &core);
        alarm(t->timeout_s);
        t->fn();
        _exit(0);
    }
    pid_t w;
    do { w = waitpid(pid, &status, 0); } while (w < 0 && errno == EINTR);
    if (w < 0) {
        perror("waitpid");
        return 1;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 77) {
        printf("SKIP %s\n", t->name);
        return 0;
    }
    if (t->expect_sig) {
        if (WIFSIGNALED(status) && WTERMSIG(status) == t->expect_sig) {
            printf("OK   %s (signal %d)\n", t->name, t->expect_sig);
            return 0;
        }
        printf("FAIL %s (expected signal %d)\n", t->name, t->expect_sig);
        return 1;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        printf("OK   %s\n", t->name);
        return 0;
    }
    if (WIFSIGNALED(status))
        printf("FAIL %s (signal %d)\n", t->name, WTERMSIG(status));
    else
        printf("FAIL %s (exit %d)\n", t->name,
               WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    return 1;
}

int main(int argc, char **argv) {
    int failures = 0;
    if (argc > 1 && strcmp(argv[1], "--nofork") == 0) {
        g_nofork = 1;
        if (argc < 3) {
            fprintf(stderr, "--nofork requiere el nombre de un test para evitar mezclar estados.\n");
            return 2;
        }
        for (size_t i = 0; i < sizeof(tests)/sizeof(tests[0]); ++i) {
            if (strstr(tests[i].name, argv[2])) {
                tests[i].fn();
                printf("OK   %s\n", tests[i].name);
                return 0;
            }
        }
        fprintf(stderr, "No hay test que coincida con: %s\n", argv[2]);
        return 2;
    }
    if (argc > 1 && strcmp(argv[1], "--list") == 0) {
        for (size_t i = 0; i < sizeof(tests)/sizeof(tests[0]); ++i)
            puts(tests[i].name);
        return 0;
    }
    const char *filter = argc > 1 ? argv[1] : NULL;
    for (size_t i = 0; i < sizeof(tests)/sizeof(tests[0]); ++i) {
        if (filter && !strstr(tests[i].name, filter)) continue;
        failures += run_one(&tests[i]);
    }
    printf("\n%d test(s) failed\n", failures);
    return failures ? 1 : 0;
}
