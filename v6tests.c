/*
 * unit_tests.c  --  Tests para mimalloc (mi_malloc / mi_free)
 *
 * Compilar:
 *   gcc -std=gnu11 -g -O0 -Wall -Wextra -pthread unit_tests.c mimalloc.c -o unit_tests
 *   (opcional) agregar -fsanitize=undefined
 *
 * Usar:
 *   ./unit_tests                  corre todo
 *   ./unit_tests large            corre solo los tests cuyo nombre contiene "large"
 *   ./unit_tests --list           lista los tests
 *   ./unit_tests --fast           saltea los tests lentos (stress y threads)
 *   ./unit_tests --nofork NOMBRE  corre UN test en este mismo proceso (para gdb:
 *                                 un CHECK que falla hace abort() y gdb se frena ahí)
 *
 * Diseño:
 *   - Cada test corre en un proceso hijo (fork). Así un SIGSEGV, un abort() o un
 *     deadlock en un test no tumba la suite, y cada test arranca con el allocator
 *     "virgen" (el proceso padre nunca llama a mi_malloc).
 *   - Los deadlocks se detectan con alarm(): se reportan como TIMEOUT.
 *   - check_heap() recorre las listas internas y verifica los invariantes.
 *   - Los tests usan malloc/calloc de libc solo para su propia contabilidad.
 *
 * Los tests asumen la estructura actual (Block con size/free/next/prev, primer
 * ajuste, split, coalescing inmediato, sectionBrk/sectionFinal). Si cambiás el
 * diseño, algunos tests de "estructura" hay que adaptarlos.
 */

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
#include "mimalloc.h"

/* Definidas en mimalloc.c pero no declaradas en el header. */
extern char* sectionBrk;
extern char* sectionFinal;

#define PG ((size_t)PAGE_SIZE)

/* ------------------------------------------------------------------------- */
/*  Infraestructura de checks                                                */
/* ------------------------------------------------------------------------- */

static int g_nofork = 0;

#define SKIP_EXIT 77
static void skip_test(const char* why) {
    fprintf(stderr, "      (salteado: %s)\n", why);
    if (g_nofork) exit(SKIP_EXIT);
    _exit(SKIP_EXIT);
}

/* Tests que alocan mucho: si compilaste con una reserva chica (-DREGION_SIZE=...) se saltean. */
#define NEED_REGION(bytes) \
    do { if ((size_t)REGION_SIZE < (size_t)(bytes)) skip_test("necesita una reserva mayor (REGION_SIZE chico)"); } while (0)

static void fail_now(void) {
    if (g_nofork) abort();   /* en gdb: queda parado acá, con el backtrace */
    _exit(1);
}

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "      CHECK fallo: %s\n        en %s:%d\n",     \
                    #cond, __FILE__, __LINE__);                              \
            fail_now();                                                      \
        }                                                                    \
    } while (0)

#define CHECKF(cond, ...)                                                    \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "      CHECK fallo: %s\n        en %s:%d\n        ", \
                    #cond, __FILE__, __LINE__);                              \
            fprintf(stderr, __VA_ARGS__);                                    \
            fputc('\n', stderr);                                             \
            fail_now();                                                      \
        }                                                                    \
    } while (0)

/* ------------------------------------------------------------------------- */
/*  Utilidades                                                               */
/* ------------------------------------------------------------------------- */

static Block* hdr(void* p) { return (Block*)p - 1; }

static uint64_t rng_next(uint64_t* s) {          /* xorshift64*, determinista */
    uint64_t x = *s;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    *s = x;
    return x * 0x2545F4914F6CDD1DULL;
}

static void fill(void* p, size_t n, unsigned seed) {
    unsigned char* c = p;
    for (size_t i = 0; i < n; i++) c[i] = (unsigned char)(seed * 31u + i * 7u);
}

static bool verify(const void* p, size_t n, unsigned seed) {
    const unsigned char* c = p;
    for (size_t i = 0; i < n; i++)
        if (c[i] != (unsigned char)(seed * 31u + i * 7u)) return false;
    return true;
}

#define CHECK_PATTERN(p, n, seed) \
    CHECKF(verify((p), (n), (seed)), "contenido corrupto en %p (%zu bytes, seed %u)", \
           (void*)(p), (size_t)(n), (unsigned)(seed))

static void check_no_overlap(void** p, const size_t* n, size_t count) {
    for (size_t i = 0; i < count; i++) {
        char* a0 = p[i]; char* a1 = a0 + n[i];
        for (size_t j = i + 1; j < count; j++) {
            char* b0 = p[j]; char* b1 = b0 + n[j];
            CHECKF(a1 <= b0 || b1 <= a0,
                   "bloques solapados: [%p,%p) y [%p,%p)",
                   (void*)a0, (void*)a1, (void*)b0, (void*)b1);
        }
    }
}

/* Los dos mutex tienen que estar libres cuando no hay ninguna llamada en curso. */
static void check_mutexes_released(void) {
    int r = pthread_mutex_trylock(&smallMediumMutex);
    CHECKF(r == 0, "smallMediumMutex quedo tomado (return sin unlock?)");
    pthread_mutex_unlock(&smallMediumMutex);
    r = pthread_mutex_trylock(&largeMutex);
    CHECKF(r == 0, "largeMutex quedo tomado (return sin unlock?)");
    pthread_mutex_unlock(&largeMutex);
}

/* Invariantes estructurales de la lista de bloques chicos/medianos. */
static void check_heap(void) {
    check_mutexes_released();

    if (smallMediumFirst == NULL) {
        CHECK(smallMediumLast == NULL);
        return;
    }
    Block* prev = NULL;
    size_t count = 0;
    for (Block* b = smallMediumFirst; b != NULL; b = b->next) {
        CHECKF(b->prev == prev, "bloque %p: prev=%p pero el anterior real es %p",
               (void*)b, (void*)b->prev, (void*)prev);
        CHECKF(b->isSmallMediumBlock, "bloque %p en la lista chica sin isSmallMediumBlock", (void*)b);
        CHECKF(b->size % ALIGNMENT == 0, "bloque %p: size=%zu no es multiplo de %zu",
               (void*)b, b->size, (size_t)ALIGNMENT);
        CHECKF((uintptr_t)(b + 1) % ALIGNMENT == 0, "payload de %p desalineado", (void*)b);
        if (prev != NULL)
            CHECKF(!(prev->free && b->free), "dos bloques libres consecutivos (%p y %p): falto coalescer",
                   (void*)prev, (void*)b);
        if (b->next != NULL)
            CHECKF((char*)b + BLOCK_SIZE + b->size == (char*)b->next,
                   "bloque %p: size=%zu no llega justo al siguiente (%p)",
                   (void*)b, b->size, (void*)b->next);
        prev = b;
        CHECK(++count < 50000000);   /* corta si hay un ciclo */
    }
    CHECKF(prev == smallMediumLast, "smallMediumLast=%p pero el ultimo de la lista es %p",
           (void*)smallMediumLast, (void*)prev);
}

/* Lista de bloques grandes; devuelve cuantos hay. */
static size_t check_large_list(void) {
    size_t n = 0;
    Block* prev = NULL;
    for (Block* b = largeFirst; b != NULL; b = b->next) {
        CHECKF(b->prev == prev, "large %p: prev incorrecto", (void*)b);
        CHECKF(!b->isSmallMediumBlock, "large %p marcado como small", (void*)b);
        CHECKF(!b->free, "large %p marcado como libre", (void*)b);
        prev = b;
        CHECK(++n < 50000000);
    }
    CHECKF(prev == largeLast, "largeLast=%p pero el ultimo real es %p", (void*)largeLast, (void*)prev);
    if (largeFirst == NULL) CHECK(largeLast == NULL);
    return n;
}

/* Despues de liberar TODO lo chico, el heap tiene que ser un unico bloque libre. */
static void check_single_free_block(void) {
    CHECK(smallMediumFirst != NULL);
    CHECKF(smallMediumFirst == smallMediumLast && smallMediumFirst->free,
           "tras liberar todo deberia quedar 1 bloque libre; primer=%p ultimo=%p free=%d",
           (void*)smallMediumFirst, (void*)smallMediumLast, smallMediumFirst->free);
}

/* ------------------------------------------------------------------------- */
/*  Basicos                                                                  */
/* ------------------------------------------------------------------------- */

static void test_basic_alignment_and_no_overlap(void) {
    enum { N = 600 };
    void* p[N]; size_t n[N];
    for (size_t i = 0; i < N; i++) {
        n[i] = i + 1;
        p[i] = mi_malloc(n[i]);
        CHECKF(p[i] != NULL, "mi_malloc(%zu) devolvio NULL", n[i]);
        CHECKF((uintptr_t)p[i] % ALIGNMENT == 0, "mi_malloc(%zu) = %p no esta alineado a %zu",
               n[i], p[i], (size_t)ALIGNMENT);
    }
    check_no_overlap(p, n, N);
    check_heap();
    CHECK(check_large_list() == N - MIN_LARGE_SIZE);
    for (size_t i = 0; i < N; i++) mi_free(p[i]);
    check_heap();
    CHECK(check_large_list() == 0);
    check_single_free_block();
}

static void test_basic_payload_fully_writable(void) {
    static const size_t sizes[] = {1, 2, 7, 8, 15, 16, 17, 31, 32, 33, 63, 64, 65, 100, 255, 256,
                                   257, 511, 512, 513, 1000, 4096, 4097, 5000, 65536, 100000};
    enum { N = sizeof sizes / sizeof sizes[0] };
    void* p[N];
    for (size_t i = 0; i < N; i++) {
        p[i] = mi_malloc(sizes[i]);
        CHECKF(p[i] != NULL, "mi_malloc(%zu) devolvio NULL", sizes[i]);
        fill(p[i], sizes[i], (unsigned)i);
    }
    for (size_t i = 0; i < N; i++) CHECK_PATTERN(p[i], sizes[i], (unsigned)i);
    check_heap();
    for (size_t i = 0; i < N; i++) mi_free(p[i]);
    check_heap();
    CHECK(check_large_list() == 0);
}

static void test_basic_free_null_is_noop(void) {
    mi_free(NULL);
    void* p = mi_malloc(16);
    CHECK(p != NULL);
    mi_free(NULL);
    mi_free(p);
    check_heap();
}

static void test_basic_malloc_zero(void) {
    void* p = mi_malloc(0);          /* NULL o un puntero valido: ambos son aceptables */
    if (p != NULL) CHECK((uintptr_t)p % ALIGNMENT == 0);
    void* q = mi_malloc(32);
    CHECK(q != NULL);
    if (p != NULL) CHECK(p != q);
    fill(q, 32, 7);
    mi_free(p);                      /* free(NULL) tambien tiene que andar */
    CHECK_PATTERN(q, 32, 7);
    mi_free(q);
    check_heap();
}

static void test_basic_small_blocks_do_not_overlap(void) {
    NEED_REGION(4UL << 20);
    enum { N = 2000 };
    void** p = calloc(N, sizeof *p);
    size_t* n = calloc(N, sizeof *n);
    CHECK(p && n);
    for (size_t i = 0; i < N; i++) {
        n[i] = 1 + (i * 37) % 512;
        p[i] = mi_malloc(n[i]);
        CHECK(p[i] != NULL);
        fill(p[i], n[i], (unsigned)i);
    }
    for (size_t i = 0; i < N; i++) CHECK_PATTERN(p[i], n[i], (unsigned)i);
    check_heap();
    for (size_t i = 0; i < N; i++) mi_free(p[i]);
    check_heap();
    check_single_free_block();
    free(p); free(n);
}

/* ------------------------------------------------------------------------- */
/*  Split / reutilizacion / coalescing                                       */
/* ------------------------------------------------------------------------- */

static void test_reuse_first_fit_reuses_hole(void) {
    void* a = mi_malloc(100);
    void* guard = mi_malloc(100);
    CHECK(a && guard);
    mi_free(a);
    void* b = mi_malloc(50);
    CHECKF(b == a, "primer ajuste: esperaba reutilizar %p y devolvio %p", a, b);
    check_heap();
    mi_free(b); mi_free(guard);
    check_heap();
    check_single_free_block();
}

static void test_split_leaves_free_remainder(void) {
    void* a = mi_malloc(512);
    void* guard = mi_malloc(16);
    CHECK(a && guard);
    mi_free(a);                              /* hueco libre de 512 bytes */
    void* p = mi_malloc(64);
    CHECKF(p == a, "esperaba que el bloque se parta desde %p, devolvio %p", a, p);
    Block* h = hdr(p);
    CHECKF(h->size == 64, "el bloque entregado deberia medir 64, mide %zu", h->size);
    Block* rest = h->next;
    CHECK(rest != NULL && rest->free);
    CHECKF(rest->size == 512 - 64 - BLOCK_SIZE, "resto: %zu, esperado %zu",
           rest->size, (size_t)(512 - 64 - BLOCK_SIZE));
    CHECK((char*)rest == (char*)p + 64);
    check_heap();
    mi_free(p); mi_free(guard);
    check_heap();
    check_single_free_block();
}

static void test_split_not_done_if_remainder_too_small(void) {
    void* a = mi_malloc(64);
    void* guard = mi_malloc(16);
    CHECK(a && guard);
    mi_free(a);
    void* p = mi_malloc(48);                 /* 64 < 48 + header + MIN_SIZE: no se parte */
    CHECKF(p == a, "esperaba reutilizar %p, devolvio %p", a, p);
    CHECKF(hdr(p)->size == 64, "no deberia partirse: size=%zu", hdr(p)->size);
    check_heap();
    mi_free(p); mi_free(guard);
    check_heap();
}

static void test_coalescing_all_free_orders(void) {
    static const int perms[6][3] = {{0,1,2},{0,2,1},{1,0,2},{1,2,0},{2,0,1},{2,1,0}};
    static const size_t sz[3] = {100, 200, 300};
    for (int k = 0; k < 6; k++) {
        void* blk[3];
        for (int i = 0; i < 3; i++) { blk[i] = mi_malloc(sz[i]); CHECK(blk[i]); }
        void* guard = mi_malloc(16);
        CHECK(guard);
        size_t total = 2 * BLOCK_SIZE;
        for (int i = 0; i < 3; i++) total += hdr(blk[i])->size;

        for (int j = 0; j < 3; j++) mi_free(blk[perms[k][j]]);

        Block* m = hdr(blk[0]);
        CHECKF(m->free, "perm %d: el bloque fusionado no figura libre", k);
        CHECKF(m->size == total, "perm %d: size fusionado %zu, esperado %zu", k, m->size, total);
        CHECKF(m->next == hdr(guard), "perm %d: el fusionado deberia terminar en el guard", k);
        check_heap();

        mi_free(guard);
        check_heap();
        check_single_free_block();
    }
}

static void test_coalescing_free_all_in_shuffled_order(void) {
    NEED_REGION(4UL << 20);
    enum { N = 1000 };
    void** p = calloc(N, sizeof *p);
    CHECK(p);
    uint64_t rng = 2024;
    for (int i = 0; i < N; i++) {
        size_t n = 1 + rng_next(&rng) % 512;
        p[i] = mi_malloc(n);
        CHECK(p[i]);
    }
    for (int i = N - 1; i > 0; i--) {                 /* Fisher-Yates */
        int j = (int)(rng_next(&rng) % (uint64_t)(i + 1));
        void* t = p[i]; p[i] = p[j]; p[j] = t;
    }
    for (int i = 0; i < N; i++) {
        mi_free(p[i]);
        if (i % 100 == 0) check_heap();
    }
    check_heap();
    check_single_free_block();
    free(p);
}

static void test_free_does_not_corrupt_neighbors(void) {
    enum { N = 300, M = 150 };
    void* p[N + M]; size_t n[N + M];
    for (size_t i = 0; i < N; i++) {
        n[i] = 16 + (i % 7) * 40;
        p[i] = mi_malloc(n[i]); CHECK(p[i]);
        fill(p[i], n[i], (unsigned)i);
    }
    for (size_t i = 0; i < N; i += 2) { mi_free(p[i]); p[i] = NULL; }
    for (size_t i = 1; i < N; i += 2) CHECK_PATTERN(p[i], n[i], (unsigned)i);
    check_heap();
    for (size_t i = N; i < N + M; i++) {
        n[i] = 1 + (i * 53) % 400;
        p[i] = mi_malloc(n[i]); CHECK(p[i]);
        fill(p[i], n[i], (unsigned)i);
    }
    for (size_t i = 0; i < N + M; i++)
        if (p[i]) CHECK_PATTERN(p[i], n[i], (unsigned)i);
    check_heap();
    for (size_t i = 0; i < N + M; i++) if (p[i]) mi_free(p[i]);
    check_heap();
    check_single_free_block();
}

static void test_double_free_aborts(void) {
    void* p = mi_malloc(64);
    CHECK(p);
    mi_free(p);
    mi_free(p);          /* tiene que hacer abort() */
}

/* ------------------------------------------------------------------------- */
/*  Bloques grandes                                                          */
/* ------------------------------------------------------------------------- */

static void test_large_basic(void) {
    static const size_t sizes[] = {513, 600, 4096, 10000, 65536, 1u << 20, 5u << 20};
    enum { N = sizeof sizes / sizeof sizes[0] };
    void* p[N];
    for (size_t i = 0; i < N; i++) {
        p[i] = mi_malloc(sizes[i]);
        CHECKF(p[i] != NULL, "mi_malloc(%zu) devolvio NULL", sizes[i]);
        CHECK((uintptr_t)p[i] % ALIGNMENT == 0);
        CHECK(!hdr(p[i])->isSmallMediumBlock);
        CHECK(hdr(p[i])->size >= sizes[i]);
        fill(p[i], sizes[i], (unsigned)i);
    }
    CHECK(check_large_list() == N);
    for (size_t i = 0; i < N; i++) CHECK_PATTERN(p[i], sizes[i], (unsigned)i);
    for (size_t i = 0; i < N; i++) mi_free(p[i]);
    CHECK(check_large_list() == 0);
    CHECK(largeFirst == NULL && largeLast == NULL);
    check_mutexes_released();
}

static void test_large_threshold_between_small_and_large(void) {
    void* s = mi_malloc(MIN_LARGE_SIZE);
    void* l = mi_malloc(MIN_LARGE_SIZE + 1);
    CHECK(s && l);
    CHECKF(hdr(s)->isSmallMediumBlock, "%d bytes deberian ir a la zona chica", MIN_LARGE_SIZE);
    CHECKF(!hdr(l)->isSmallMediumBlock, "%d bytes deberian ir a mmap directo", MIN_LARGE_SIZE + 1);
    mi_free(s); mi_free(l);
    check_heap();
    CHECK(check_large_list() == 0);
}

static void test_large_list_integrity_on_any_free_order(void) {
    enum { N = 8 };
    static const int order[N] = {3, 0, 7, 1, 6, 2, 5, 4};   /* medio, primero, ultimo, ... */
    void* p[N];
    for (int i = 0; i < N; i++) {
        p[i] = mi_malloc(1000 + (size_t)i * 5000); CHECK(p[i]);
        fill(p[i], 1000 + (size_t)i * 5000, (unsigned)i);
    }
    CHECK(check_large_list() == N);
    for (int k = 0; k < N; k++) {
        int i = order[k];
        CHECK_PATTERN(p[i], 1000 + (size_t)i * 5000, (unsigned)i);
        mi_free(p[i]);
        CHECKF(check_large_list() == (size_t)(N - 1 - k), "tras liberar %d bloques la lista esta mal", k + 1);
    }
    CHECK(largeFirst == NULL && largeLast == NULL);
}

static void test_large_free_really_unmaps(void) {
    void* p = mi_malloc(1u << 20);
    CHECK(p);
    void* base = hdr(p);
    mi_free(p);
    unsigned char vec;
    errno = 0;
    int r = mincore(base, 1, &vec);
    CHECKF(r == -1 && errno == ENOMEM, "despues de mi_free el rango sigue mapeado (munmap no se hizo bien)");
}

static void test_small_and_large_interleaved(void) {
    enum { N = 200 };
    void* p[N]; size_t n[N];
    uint64_t rng = 99;
    for (size_t i = 0; i < N; i++) {
        n[i] = (i % 2 == 0) ? 1 + rng_next(&rng) % 512 : 513 + rng_next(&rng) % 20000;
        p[i] = mi_malloc(n[i]); CHECK(p[i]);
        fill(p[i], n[i], (unsigned)i);
    }
    for (size_t i = 0; i < N; i++) CHECK_PATTERN(p[i], n[i], (unsigned)i);
    for (size_t i = N; i-- > 0;) mi_free(p[i]);
    check_heap();
    CHECK(check_large_list() == 0);
    check_single_free_block();
}

/* ------------------------------------------------------------------------- */
/*  Casos borde y errores                                                    */
/* ------------------------------------------------------------------------- */

static void test_edge_size_overflow_returns_null(void) {
    size_t bad[] = {SIZE_MAX, SIZE_MAX - 1, SIZE_MAX - 8, SIZE_MAX - 15, SIZE_MAX - 31, SIZE_MAX - 4095};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        void* p = mi_malloc(bad[i]);
        CHECKF(p == NULL, "mi_malloc(SIZE_MAX - %zu) devolvio %p (overflow sin detectar)",
               (size_t)(SIZE_MAX - bad[i]), p);
    }
    check_mutexes_released();
}

static void test_edge_failed_mmap_releases_lock(void) {
    void* p = mi_malloc(SIZE_MAX / 2);        /* mmap tiene que fallar */
    CHECK(p == NULL);
    check_mutexes_released();                 /* si falla: return NULL con el mutex tomado */
    void* q = mi_malloc(1u << 20);            /* y el allocator sigue andando */
    CHECK(q != NULL);
    mi_free(q);
}


/* Si el primer mmap (la reserva) falla, el allocator no puede quedar "envenenado":
 * tiene que devolver NULL cada vez y funcionar de nuevo cuando vuelve a haber memoria. */
static void test_edge_failed_init_mmap_is_retryable(void) {
#if REGION_SIZE <= (128UL << 20)
    skip_test("REGION_SIZE es chico: no hay forma de hacer fallar el mmap inicial con RLIMIT_AS");
#else
    struct rlimit orig, lim;
    CHECK(getrlimit(RLIMIT_AS, &orig) == 0);
    lim = orig;
    lim.rlim_cur = 128UL << 20;                  /* menos que la reserva */
    CHECK(setrlimit(RLIMIT_AS, &lim) == 0);

    void* p = mi_malloc(16);
    CHECK(p == NULL);
    check_mutexes_released();
    void* q = mi_malloc(16);                     /* 2do intento: no debe romperse */
    CHECK(q == NULL);
    check_mutexes_released();

    void* big = mi_malloc(1u << 20);             /* los grandes no usan la reserva */
    CHECK(big != NULL);
    mi_free(big);

    CHECK(setrlimit(RLIMIT_AS, &orig) == 0);     /* vuelve la memoria... */
    void* r = mi_malloc(16);
    CHECKF(r != NULL, "tras un fallo del mmap inicial el allocator no se recupero");
    mi_free(r);
    check_heap();
#endif
}

/* Hay que compilar con una reserva chica:  -DREGION_SIZE='(256UL*1024)'
 * (el header tiene que tener #ifndef REGION_SIZE alrededor del #define). */
static void test_region_exhaustion_returns_null(void) {
#if REGION_SIZE > (64UL << 20)
    skip_test("compilar con -DREGION_SIZE='(256UL*1024)' para probar el agotamiento de la reserva");
#else
    size_t cap = REGION_SIZE / 512 + 1000;
    void** p = calloc(cap, sizeof *p);
    CHECK(p);
    size_t count = 0;
    for (; count < cap; count++) {
        p[count] = mi_malloc(512);
        if (p[count] == NULL) break;
        fill(p[count], 512, (unsigned)count);
    }
    CHECKF(count < cap, "nunca devolvio NULL tras %zu alocaciones de 512 bytes", count);
    CHECKF(count > 0 && count * 512 <= REGION_SIZE, "alocaciones exitosas: %zu", count);
    check_mutexes_released();                    /* ¿quedo tomado el mutex al fallar? */
    for (size_t i = 0; i < count; i++) CHECK_PATTERN(p[i], 512, (unsigned)i);
    check_heap();
    for (size_t i = 0; i < count; i++) mi_free(p[i]);
    check_heap();
    check_single_free_block();
    void* again = mi_malloc(512);                /* liberado todo, tiene que volver a andar */
    CHECK(again != NULL);
    mi_free(again);
    free(p);
#endif
}

/* ------------------------------------------------------------------------- */
/*  Crecimiento de la region (sectionBrk)                                    */
/* ------------------------------------------------------------------------- */

static void test_region_every_block_inside_enabled_pages(void) {
    enum { N = 200 };
    void* p[N];
    for (int i = 0; i < N; i++) { p[i] = mi_malloc(512); CHECK(p[i]); }
    for (int i = 0; i < N; i += 3) { mi_free(p[i]); p[i] = NULL; }

    char* base = (char*)smallMediumFirst;
    CHECK(base != NULL);
    CHECKF(sectionFinal - base == (ptrdiff_t)REGION_SIZE, "sectionFinal - base = %td, esperado REGION_SIZE",
           (ptrdiff_t)(sectionFinal - base));
    CHECK(sectionBrk > base && sectionBrk <= sectionFinal);
    CHECKF((size_t)(sectionBrk - base) % PG == 0, "sectionBrk no esta alineado a pagina");

    for (Block* b = smallMediumFirst; b != NULL; b = b->next) {
        char* end = (char*)(b + 1) + b->size;
        CHECKF(end <= sectionBrk, "el bloque %p termina en %p, %td bytes mas alla de sectionBrk (%p)",
               (void*)b, (void*)end, (ptrdiff_t)(end - sectionBrk), (void*)sectionBrk);
    }
    /* Tocar todo el payload: si alguna pagina sigue en PROT_NONE, acá hay SIGSEGV. */
    for (Block* b = smallMediumFirst; b != NULL; b = b->next) memset(b + 1, 0xAB, b->size);
    check_heap();
}

static void test_region_growth_is_proportional(void) {
    enum { N = 1000 };
    void* p[N];
    for (int i = 0; i < N; i++) { p[i] = mi_malloc(16); CHECK(p[i]); }
    size_t needed  = (size_t)N * (BLOCK_SIZE + 16);
    size_t enabled = (size_t)(sectionBrk - (char*)smallMediumFirst);
    CHECKF(enabled >= needed, "habilitado %zu < necesario %zu", enabled, needed);
    CHECKF(enabled <= needed + 4 * PG, "habilitaste %zu bytes para usar %zu (crece de mas)", enabled, needed);
    for (int i = 0; i < N; i++) mi_free(p[i]);
    check_heap();
}

static void test_region_alloc_free_loop_does_not_grow(void) {
    void* p = mi_malloc(64);
    CHECK(p);
    mi_free(p);
    char* base = (char*)smallMediumFirst;
    size_t before = (size_t)(sectionBrk - base);
    for (int i = 0; i < 100000; i++) {
        p = mi_malloc(64);
        CHECK(p != NULL);
        mi_free(p);
        size_t now = (size_t)(sectionBrk - base);
        CHECKF(now <= before + 4 * PG,
               "iteracion %d: sectionBrk crecio %zu bytes con 1 solo bloque vivo", i, now - before);
    }
    check_heap();
    check_single_free_block();
}


/* ------------------------------------------------------------------------- */
/*  Devolver paginas al SO (madvise)                                         */
/* ------------------------------------------------------------------------- */

/* Aloca bloques "centinela" mirando las direcciones reales hasta que el payload del
 * PROXIMO bloque quede alineado a pagina. Asi un madvise sobre (bloque + 1, size) tiene
 * direccion inicial valida: es el caso peligroso si el final no se redondea hacia abajo.
 * Devuelve la cantidad de centinelas, o -1 si no lo logro. */
static int build_aligned_prefix(void** sent, size_t* slen, int max) {
    /* Calentamiento: alocar y liberar ~14 paginas deja un unico bloque libre grande, asi
     * el "tail" es lo bastante largo como para partirlo justo en un limite de pagina. */
    enum { WARM = 100 };
    void* warm[WARM];
    for (int i = 0; i < WARM; i++) { warm[i] = mi_malloc(512); if (!warm[i]) return -1; }
    for (int i = 0; i < WARM; i++) mi_free(warm[i]);

    int n = 0;
    void* last = mi_malloc(512);
    if (!last) return -1;
    sent[n] = last; slen[n++] = 512;
    while (n < max) {
        uintptr_t next = (uintptr_t)last + hdr(last)->size + BLOCK_SIZE;
        size_t d = (PG - next % PG) % PG;
        if (d == 0) return n;
        /* Ajuste exacto solo si el bloque libre (el "tail") queda partible: si el resto
         * fuera menor que header + MIN_SIZE se entregaria entero y se correria el layout. */
        size_t tailSize = (smallMediumLast && smallMediumLast->free) ? smallMediumLast->size : 0;
        int exact = d >= BLOCK_SIZE + MIN_SIZE && d <= BLOCK_SIZE + 512 && tailSize >= d + MIN_SIZE;
        size_t sz = exact ? d - BLOCK_SIZE : 512;
        last = mi_malloc(sz);
        if (!last) return -1;
        sent[n] = last; slen[n++] = sz;
    }
    return -1;
}

static void test_release_does_not_corrupt_neighbors(void) {
    NEED_REGION(1UL << 20);
    enum { RUN = 40, TAIL = 8, MAXS = 64 };
    void* sent[MAXS]; size_t slen[MAXS];
    int ns = build_aligned_prefix(sent, slen, MAXS);
    if (ns < 0) skip_test("no se pudo alinear el payload del proximo bloque");
    for (int i = 0; i < ns; i++) fill(sent[i], slen[i], (unsigned)i);

    void* run[RUN]; void* tail[TAIL];
    for (int i = 0; i < RUN; i++)  { run[i] = mi_malloc(512);  CHECK(run[i]);  fill(run[i], 512, (unsigned)(1000 + i)); }
    for (int i = 0; i < TAIL; i++) { tail[i] = mi_malloc(512); CHECK(tail[i]); fill(tail[i], 512, (unsigned)(2000 + i)); }
    if ((uintptr_t)run[0] % PG != 0) skip_test("el layout del heap no es el que asume este test");

    for (int i = 0; i < RUN; i++) mi_free(run[i]);       /* tanda de ~5 paginas libres */

    for (int i = 0; i < ns; i++)   CHECK_PATTERN(sent[i], slen[i], (unsigned)i);
    for (int i = 0; i < TAIL; i++) CHECK_PATTERN(tail[i], 512, (unsigned)(2000 + i));
    check_heap();

    for (int i = 0; i < ns; i++)   mi_free(sent[i]);
    for (int i = 0; i < TAIL; i++) mi_free(tail[i]);
    check_heap();
    check_single_free_block();
}

static void test_release_returns_pages_to_the_os(void) {
    NEED_REGION(1UL << 20);
    enum { RUN = 60, TAIL = 4, MAXS = 64 };
    void* sent[MAXS]; size_t slen[MAXS];
    int ns = build_aligned_prefix(sent, slen, MAXS);
    if (ns < 0) skip_test("no se pudo alinear el payload del proximo bloque");
    for (int i = 0; i < ns; i++) fill(sent[i], slen[i], (unsigned)i);

    void* run[RUN]; void* tail[TAIL];
    for (int i = 0; i < RUN; i++)  { run[i] = mi_malloc(512);  CHECK(run[i]);  fill(run[i], 512, (unsigned)(1000 + i)); }
    for (int i = 0; i < TAIL; i++) { tail[i] = mi_malloc(512); CHECK(tail[i]); fill(tail[i], 512, (unsigned)(2000 + i)); }

    for (int i = 0; i < RUN; i++) mi_free(run[i]);

    Block* m = hdr(run[0]);                     /* la tanda liberada, ya fusionada */
    CHECKF(m->free && m->size >= 6 * PG, "se esperaba un bloque libre de 6+ paginas (free=%d size=%zu)",
           m->free, m->size);
    uintptr_t start = ((uintptr_t)(m + 1) + PG - 1) & ~(uintptr_t)(PG - 1);
    uintptr_t end   = ((uintptr_t)(m + 1) + m->size) & ~(uintptr_t)(PG - 1);
    CHECK(end > start);
    size_t npages = (end - start) / PG;
    unsigned char* vec = calloc(npages, 1);
    CHECK(vec);
    CHECKF(mincore((void*)start, npages * PG, vec) == 0, "mincore fallo (errno %d)", errno);
    size_t resident = 0;
    for (size_t i = 0; i < npages; i++) resident += vec[i] & 1;
    CHECKF(resident == 0, "%zu de %zu paginas del hueco siguen residentes: no se devolvieron al SO",
           resident, npages);
    free(vec);

    for (int i = 0; i < ns; i++)   CHECK_PATTERN(sent[i], slen[i], (unsigned)i);
    for (int i = 0; i < TAIL; i++) CHECK_PATTERN(tail[i], 512, (unsigned)(2000 + i));
    check_heap();

    for (int i = 0; i < RUN; i++) {             /* el hueco tiene que seguir siendo usable */
        run[i] = mi_malloc(512);
        CHECK(run[i] != NULL);
        fill(run[i], 512, (unsigned)(3000 + i));
    }
    for (int i = 0; i < RUN; i++) CHECK_PATTERN(run[i], 512, (unsigned)(3000 + i));
    check_heap();
    for (int i = 0; i < RUN; i++)  mi_free(run[i]);
    for (int i = 0; i < ns; i++)   mi_free(sent[i]);
    for (int i = 0; i < TAIL; i++) mi_free(tail[i]);
    check_heap();
    check_single_free_block();
}

/* ------------------------------------------------------------------------- */
/*  Stress                                                                   */
/* ------------------------------------------------------------------------- */

static void test_stress_many_small_allocations(void) {
    NEED_REGION(4UL << 20);
    /* OJO: con una sola lista y primer ajuste, cada mi_malloc recorre todos los bloques
     * ocupados que hay antes del primer libre, asi que esto es O(N^2). Con N = 30000 tarda
     * unos segundos; subilo para medir cuanto mejora cuando agregues listas libres. */
    enum { N = 30000 };
    void** p = calloc(N, sizeof *p);
    CHECK(p);
    for (size_t i = 0; i < N; i++) {
        p[i] = mi_malloc(16);
        CHECKF(p[i] != NULL, "mi_malloc devolvio NULL en la alocacion #%zu", i);
        fill(p[i], 16, (unsigned)i);
    }
    for (size_t i = 0; i < N; i++) CHECK_PATTERN(p[i], 16, (unsigned)i);
    check_heap();
    for (size_t i = 0; i < N; i++) mi_free(p[i]);
    check_heap();
    check_single_free_block();
    free(p);
}

typedef struct { void* p; size_t n; unsigned seed; } Live;

static void test_stress_random_ops(void) {
    enum { SLOTS = 400, OPS = 40000 };
    Live live[SLOTS];
    memset(live, 0, sizeof live);
    uint64_t rng = 12345;
    for (int op = 0; op < OPS; op++) {
        int i = (int)(rng_next(&rng) % SLOTS);
        if (live[i].p) {
            CHECK_PATTERN(live[i].p, live[i].n, live[i].seed);
            mi_free(live[i].p);
            live[i].p = NULL;
        } else {
            uint64_t r = rng_next(&rng);
            size_t n;
            switch (r % 20) {
                case 0:          n = 4097 + (r >> 8) % 200000; break;   /* 5%  muy grandes */
                case 1: case 2: case 3: case 4:
                case 5:          n = 513 + (r >> 8) % 3584;    break;   /* 25% grandes     */
                default:         n = 1 + (r >> 8) % 512;       break;   /* 70% chicos      */
            }
            live[i].p = mi_malloc(n);
            CHECKF(live[i].p != NULL, "mi_malloc(%zu) devolvio NULL en la operacion %d", n, op);
            live[i].n = n;
            live[i].seed = (unsigned)op;
            fill(live[i].p, n, live[i].seed);
        }
        if (op % 2000 == 0) check_heap();
    }
    for (int i = 0; i < SLOTS; i++)
        if (live[i].p) {
            CHECK_PATTERN(live[i].p, live[i].n, live[i].seed);
            mi_free(live[i].p);
        }
    check_heap();
    CHECK(check_large_list() == 0);
    check_single_free_block();
}

/* ------------------------------------------------------------------------- */
/*  Threads                                                                  */
/* ------------------------------------------------------------------------- */

typedef struct {
    int id;
    int iters;
    size_t maxSize;
    pthread_barrier_t* barrier;
} ThreadArg;

static void* thread_worker(void* v) {
    ThreadArg* a = v;
    enum { WIN = 32 };
    void* ptr[WIN];  size_t len[WIN];  unsigned seed[WIN];
    memset(ptr, 0, sizeof ptr); memset(len, 0, sizeof len); memset(seed, 0, sizeof seed);
    uint64_t rng = 0x9E3779B97F4A7C15ULL ^ ((uint64_t)(a->id + 1) * 0x1234567ULL);

    pthread_barrier_wait(a->barrier);       /* las primeras alocaciones compiten entre si */
    for (int it = 0; it < a->iters; it++) {
        int s = (int)(rng_next(&rng) % WIN);
        if (ptr[s]) {
            CHECKF(verify(ptr[s], len[s], seed[s]), "thread %d: contenido corrupto (%zu bytes)", a->id, len[s]);
            mi_free(ptr[s]);
            ptr[s] = NULL;
        } else {
            uint64_t r = rng_next(&rng);
            size_t n;
            if (a->maxSize <= MIN_LARGE_SIZE || r % 5 != 0)
                n = 1 + (r >> 8) % (a->maxSize <= MIN_LARGE_SIZE ? a->maxSize : (size_t)MIN_LARGE_SIZE);
            else
                n = MIN_LARGE_SIZE + 1 + (r >> 8) % (a->maxSize - MIN_LARGE_SIZE);
            ptr[s] = mi_malloc(n);
            CHECKF(ptr[s] != NULL, "thread %d: mi_malloc(%zu) devolvio NULL", a->id, n);
            len[s] = n;
            seed[s] = (unsigned)(a->id * 100000 + it);
            fill(ptr[s], n, seed[s]);
        }
    }
    for (int s = 0; s < WIN; s++)
        if (ptr[s]) {
            CHECKF(verify(ptr[s], len[s], seed[s]), "thread %d: contenido corrupto al final", a->id);
            mi_free(ptr[s]);
        }
    return NULL;
}

static void run_threads(int nthreads, int iters, size_t maxSize) {
    pthread_t th[16];
    ThreadArg args[16];
    pthread_barrier_t bar;
    CHECK(nthreads <= 16);
    CHECK(pthread_barrier_init(&bar, NULL, (unsigned)nthreads) == 0);
    for (int i = 0; i < nthreads; i++) {
        args[i] = (ThreadArg){ .id = i, .iters = iters, .maxSize = maxSize, .barrier = &bar };
        CHECK(pthread_create(&th[i], NULL, thread_worker, &args[i]) == 0);
    }
    for (int i = 0; i < nthreads; i++) pthread_join(th[i], NULL);
    pthread_barrier_destroy(&bar);

    check_heap();
    CHECK(check_large_list() == 0);
    if (smallMediumFirst != NULL) check_single_free_block();
}

static void test_threads_small_blocks(void)  { run_threads(8, 20000, 512); }
static void test_threads_mixed_sizes(void)   { run_threads(4, 3000, 100000); }

/* ------------------------------------------------------------------------- */
/*  Runner                                                                   */
/* ------------------------------------------------------------------------- */

typedef struct {
    const char* name;
    void (*fn)(void);
    int expect_sig;       /* 0 = tiene que terminar bien; si no, la senal esperada */
    unsigned timeout_s;
} Test;

#define T(f)          { #f, f, 0, 30 }
#define T_SLOW(f)     { #f, f, 0, 120 }
#define T_SIG(f, sg)  { #f, f, (sg), 30 }

static const Test TESTS[] = {
    T(test_basic_alignment_and_no_overlap),
    T(test_basic_payload_fully_writable),
    T(test_basic_free_null_is_noop),
    T(test_basic_malloc_zero),
    T(test_basic_small_blocks_do_not_overlap),

    T(test_reuse_first_fit_reuses_hole),
    T(test_split_leaves_free_remainder),
    T(test_split_not_done_if_remainder_too_small),
    T(test_coalescing_all_free_orders),
    T(test_coalescing_free_all_in_shuffled_order),
    T(test_free_does_not_corrupt_neighbors),
    T_SIG(test_double_free_aborts, SIGABRT),

    T(test_large_basic),
    T(test_large_threshold_between_small_and_large),
    T(test_large_list_integrity_on_any_free_order),
    T(test_large_free_really_unmaps),
    T(test_small_and_large_interleaved),

    T(test_edge_size_overflow_returns_null),
    T(test_edge_failed_mmap_releases_lock),
    T(test_edge_failed_init_mmap_is_retryable),

    T(test_region_every_block_inside_enabled_pages),
    T(test_region_growth_is_proportional),
    T(test_region_alloc_free_loop_does_not_grow),
    T(test_region_exhaustion_returns_null),

    T(test_release_does_not_corrupt_neighbors),
    T(test_release_returns_pages_to_the_os),

    T_SLOW(test_stress_many_small_allocations),
    T_SLOW(test_stress_random_ops),
    T_SLOW(test_threads_small_blocks),
    T_SLOW(test_threads_mixed_sizes),
};
#define NTESTS (sizeof TESTS / sizeof TESTS[0])

static const char *C_OK = "", *C_BAD = "", *C_DIM = "", *C_OFF = "";

/* Muestra (con sangria) lo que el test escribio en stderr. */
static void dump_captured(FILE* f) {
    if (!f) return;
    rewind(f);
    char line[512];
    int lines = 0;
    while (fgets(line, sizeof line, f)) {
        if (++lines > 40) { printf("         | ...\n"); break; }
        size_t n = strlen(line);
        printf("         | %s%s", line, (n && line[n - 1] == '\n') ? "" : "\n");
    }
}

/* Devuelve 1 si paso, 0 si fallo, 2 si se salteo.
 * El stderr del hijo se captura y se imprime debajo de la linea de estado, asi cada
 * FAIL/SKIP trae su motivo pegado. */
static int run_forked(const Test* t) {
    fflush(stdout); fflush(stderr);
    FILE* cap = tmpfile();
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); if (cap) fclose(cap); return 0; }
    if (pid == 0) {
        if (cap) dup2(fileno(cap), STDERR_FILENO);
        alarm(t->timeout_s);
        t->fn();
        _exit(0);
    }
    int st = 0;
    waitpid(pid, &st, 0);

    int res = 0;                 /* 1 = ok, 0 = fail, 2 = skip */
    char note[200] = "";
    if (WIFEXITED(st)) {
        int code = WEXITSTATUS(st);
        if (code == SKIP_EXIT) res = 2;
        else if (code == 0) {
            if (t->expect_sig == 0) res = 1;
            else snprintf(note, sizeof note, "esperaba morir con %s pero termino normalmente",
                          strsignal(t->expect_sig));
        } else snprintf(note, sizeof note, "termino con codigo %d (ver CHECK de abajo)", code);
    } else if (WIFSIGNALED(st)) {
        int sig = WTERMSIG(st);
        if (t->expect_sig && sig == t->expect_sig) {
            res = 1;
            snprintf(note, sizeof note, "murio con %s, como se esperaba", strsignal(sig));
        } else if (sig == SIGALRM) {
            snprintf(note, sizeof note, "TIMEOUT (%us): deadlock, loop infinito o algo demasiado lento",
                     t->timeout_s);
        } else {
            snprintf(note, sizeof note, "murio por senal %d (%s)", sig, strsignal(sig));
        }
    } else {
        snprintf(note, sizeof note, "estado desconocido");
    }

    if (res == 1) {
        printf("%s[  OK  ]%s %s", C_OK, C_OFF, t->name);
        if (note[0]) printf(" %s(%s)%s", C_DIM, note, C_OFF);
        printf("\n");
    } else if (res == 2) {
        printf("%s[ SKIP ]%s %s\n", C_DIM, C_OFF, t->name);
        dump_captured(cap);
    } else {
        printf("%s[ FAIL ]%s %s\n", C_BAD, C_OFF, t->name);
        if (note[0]) printf("         -> %s\n", note);
        dump_captured(cap);
    }
    if (cap) fclose(cap);
    return res;
}

int main(int argc, char** argv) {
    const char* filter = NULL;
    int list = 0, fast = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--nofork") == 0) g_nofork = 1;
        else if (strcmp(argv[i], "--fast") == 0) fast = 1;
        else if (strcmp(argv[i], "--list") == 0) list = 1;
        else filter = argv[i];
    }
    if (list) {
        for (size_t i = 0; i < NTESTS; i++) puts(TESTS[i].name);
        return 0;
    }
    if (isatty(1)) { C_OK = "\033[32m"; C_BAD = "\033[31m"; C_DIM = "\033[2m"; C_OFF = "\033[0m"; }

    struct rlimit rl = {0, 0};
    setrlimit(RLIMIT_CORE, &rl);               /* sin archivos core cuando un test crashea */

    int ran = 0, passed = 0, skipped = 0;
    for (size_t i = 0; i < NTESTS; i++) {
        if (filter && !strstr(TESTS[i].name, filter)) continue;
        if (fast && TESTS[i].timeout_s > 30) continue;      /* los T_SLOW */
        ran++;
        if (g_nofork) {
            printf("[ RUN  ] %s (en este proceso)\n", TESTS[i].name);
            TESTS[i].fn();
            printf("[  OK  ] %s\n", TESTS[i].name);
            passed++;
        } else {
            int r = run_forked(&TESTS[i]);
            if (r == 2) skipped++; else passed += r;
        }
    }
    printf("\n%d/%d tests pasaron", passed, ran - skipped);
    if (skipped) printf(" (%d salteados)", skipped);
    printf("\n");
    return passed == ran - skipped ? 0 : 1;
}
