/*
 * v7_unit_tests.c  --  Suite "para romperlo" del allocator v7            [version 2]
 *                      (header de 16 bytes + lista de bloques libres)
 *
 * Compilar:
 *   gcc -std=gnu11 -g -O0 -Wall -Wextra -pthread v7_unit_tests.c mimalloc.c -o v7_unit_tests
 *   Con una reserva chica (activa el test de agotamiento; los tests que alocan
 *   mucho se saltean solos):
 *   gcc -std=gnu11 -g -O0 -pthread -DREGION_SIZE='(256UL*1024)' v7_unit_tests.c mimalloc.c -o v7_small
 *
 * Usar:
 *   ./v7_unit_tests                 corre todo (cada test en su propio proceso)
 *   ./v7_unit_tests release         solo los tests cuyo nombre contiene "release"
 *   ./v7_unit_tests --list          lista los tests
 *   ./v7_unit_tests --fast          saltea los tests lentos (stress y threads)
 *   ./v7_unit_tests --verbose       no silencia el stdout del allocator (DEBUGGIN)
 *   ./v7_unit_tests --nofork NOMBRE corre UN test en este proceso (para gdb: un CHECK
 *                                   que falla hace abort() y gdb se frena ahi)
 *
 * IMPORTANTE: poner DEBUGGIN en 0 en mimalloc.c. Con 1 el allocator hace printf en
 * cada operacion: los tests de stress se vuelven muy lentos. (El runner manda el
 * stdout de cada test a /dev/null para que no inunde la salida, pero igual cuesta.)
 *
 * Diseño:
 *   - Cada test corre en un proceso hijo: un SIGSEGV, abort() o deadlock no tumba la
 *     suite y cada test arranca con el allocator virgen.
 *   - check_heap() recorre el heap por aritmetica y verifica: alineacion, prev_size,
 *     bits "anterior libre" sincronizados, sin dos libres seguidos, el ultimo bloque
 *     termina en sectionBrk Y la lista de libres contiene EXACTAMENTE los bloques libres
 *     (enlaces consistentes, sin ciclos, sin ocupados adentro, sin libres afuera).
 *   - Los tests asumen: header {size, prev_size} con flags en los bits bajos (bit 0 = libre,
 *     bit 1 = chico/mediano), struct FreeBlock {next_free, prev_free} en el payload de los
 *     libres, "freeTail" = cabeza de la lista, sectionBrk/sectionFinal, MIN_LARGE_SIZE = 512.
 */

#define _GNU_SOURCE
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include "mimalloc.h"

/* Definidas en mimalloc.c pero no declaradas en el header. */
extern char  *sectionBrk;
extern char  *sectionFinal;
extern Block *freeTail;        /* cabeza de la lista de libres */

#define SUITE_VERSION 2

#define PG ((size_t)PAGE_SIZE)

/* ------------------------------------------------------------------------- */
/*  Acceso a la metadata (tiene que coincidir con mimalloc.c)                */
/* ------------------------------------------------------------------------- */

#define T_FREE   0x1
#define T_SMALL  0x2
#define T_FLAGS  0x3

#define blk_size(b)       ((b)->size & ~(size_t)T_FLAGS)
#define blk_is_free(b)    (((b)->size & T_FREE) != 0)
#define blk_is_small(b)   (((b)->size & T_SMALL) != 0)
#define blk_prev_size(b)  ((b)->prev_size & ~(size_t)T_FREE)
#define blk_prev_free(b)  (((b)->prev_size & T_FREE) != 0)
#define BLOCK_OF(p)       ((Block *)(p) - 1)
#define LINKS(b)          ((FreeBlock *)((b) + 1))

static Block *blk_next(Block *b) {                 /* NULL si es el ultimo */
    char *n = (char *)(b + 1) + blk_size(b);
    return n < sectionBrk ? (Block *)n : NULL;
}
static Block *blk_prev(Block *b) {                 /* NULL si es el primero */
    size_t ps = blk_prev_size(b);
    return ps == 0 ? NULL : (Block *)((char *)b - ps) - 1;
}

/* ------------------------------------------------------------------------- */
/*  Infraestructura de checks                                                */
/* ------------------------------------------------------------------------- */

static int g_nofork = 0;
static int g_verbose = 0;

#define SKIP_EXIT 77
static void skip_test(const char *why) {
    fprintf(stderr, "      (salteado: %s)\n", why);
    if (g_nofork) exit(SKIP_EXIT);
    _exit(SKIP_EXIT);
}

/* Tests que alocan mucho: si compilaste con una reserva chica se saltean. */
#define NEED_REGION(bytes) \
    do { if ((size_t)REGION_SIZE < (size_t)(bytes)) skip_test("necesita una reserva mayor (REGION_SIZE chico)"); } while (0)

static void fail_now(void) {
    if (g_nofork) abort();        /* en gdb: queda parado aca, con el backtrace */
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

static uint64_t rng_next(uint64_t *s) {            /* xorshift64*, determinista */
    uint64_t x = *s;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    *s = x;
    return x * 0x2545F4914F6CDD1DULL;
}

static void fill(void *p, size_t n, unsigned seed) {
    unsigned char *c = p;
    for (size_t i = 0; i < n; i++) c[i] = (unsigned char)(seed * 31u + i * 7u);
}

static bool verify(const void *p, size_t n, unsigned seed) {
    const unsigned char *c = p;
    for (size_t i = 0; i < n; i++)
        if (c[i] != (unsigned char)(seed * 31u + i * 7u)) return false;
    return true;
}

#define CHECK_PATTERN(p, n, seed) \
    CHECKF(verify((p), (n), (seed)), "contenido corrupto en %p (%zu bytes, seed %u)", \
           (void *)(p), (size_t)(n), (unsigned)(seed))

static void *alloc_or_die(size_t n, int line) {
    void *p = mi_malloc(n);
    CHECKF(p != NULL, "mi_malloc(%zu) devolvio NULL (linea %d)", n, line);
    return p;
}
#define ALLOC(n) alloc_or_die((n), __LINE__)

static void check_no_overlap(void **p, const size_t *n, size_t count) {
    for (size_t i = 0; i < count; i++) {
        char *a0 = p[i]; char *a1 = a0 + n[i];
        for (size_t j = i + 1; j < count; j++) {
            char *b0 = p[j]; char *b1 = b0 + n[j];
            CHECKF(a1 <= b0 || b1 <= a0, "bloques solapados: [%p,%p) y [%p,%p)",
                   (void *)a0, (void *)a1, (void *)b0, (void *)b1);
        }
    }
}

/* Los mutex tienen que estar libres cuando no hay ninguna llamada en curso. */
static void check_mutexes_released(void) {
    int r = pthread_mutex_trylock(&smallMediumMutex);
    CHECKF(r == 0, "smallMediumMutex quedo tomado (return sin unlock?)");
    pthread_mutex_unlock(&smallMediumMutex);
    //r = pthread_mutex_trylock(&largeMutex);
    //CHECKF(r == 0, "largeMutex quedo tomado (return sin unlock?)");
    //pthread_mutex_unlock(&largeMutex);
}

/*
 * Verifica TODOS los invariantes del heap chico/mediano y de la lista de libres.
 * Un CHECK que falla imprime el motivo y termina el test.
 */
static void check_heap(void) {
    check_mutexes_released();

    if (smallMediumFirst == NULL) {
        CHECK(smallMediumLast == NULL);
        CHECKF(freeTail == NULL, "no hay heap pero freeTail=%p (puntero a una reserva anterior?)", (void *)freeTail);
        return;
    }

    char *base = (char *)smallMediumFirst;
    CHECK(/*sectionBrk > base &&*/ sectionBrk <= sectionFinal);
    size_t slots = (size_t)(sectionBrk - base) / 16;
    uint8_t *starts = calloc(slots / 8 + 1, 1);            /* bitmap: inicio de cada bloque */
    CHECK(starts != NULL);

    Block *prev = NULL;
    size_t nfree = 0, count = 0;
    for (Block *b = smallMediumFirst; (char *)b < sectionBrk; ) {
        CHECKF(((uintptr_t)(b + 1)) % ALIGNMENT == 0, "payload de %p desalineado", (void *)b);
        CHECKF(blk_size(b) % ALIGNMENT == 0, "bloque %p: size=%zu no es multiplo de %zu",
               (void *)b, blk_size(b), (size_t)ALIGNMENT);
        CHECKF(blk_size(b) >= MIN_SIZE, "bloque %p: payload de %zu < MIN_SIZE (no entra la lista de libres)",
               (void *)b, blk_size(b));
        CHECKF(blk_is_small(b), "bloque %p sin flag de chico/mediano", (void *)b);
        CHECKF((char *)(b + 1) + blk_size(b) <= sectionBrk, "bloque %p se pasa de sectionBrk", (void *)b);
        if (prev == NULL) {
            CHECKF(b->prev_size == 0, "el primer bloque tiene prev_size=%zu", b->prev_size);
        } else {
            CHECKF(blk_prev_size(b) == blk_size(prev), "bloque %p: prev_size=%zu pero el anterior mide %zu",
                   (void *)b, blk_prev_size(b), blk_size(prev));
            CHECKF(blk_prev_free(b) == blk_is_free(prev),
                   "bloque %p: el bit 'anterior libre' no coincide con el anterior", (void *)b);
            CHECKF(!(blk_is_free(prev) && blk_is_free(b)),
                   "dos bloques libres consecutivos (%p y %p): falto coalescer", (void *)prev, (void *)b);
        }
        size_t slot = (size_t)((char *)b - base) / 16;
        starts[slot / 8] |= (uint8_t)(1u << (slot % 8));
        if (blk_is_free(b)) nfree++;
        prev = b;
        b = (Block *)((char *)(b + 1) + blk_size(b));
        CHECK(++count < 200000000);
        if ((char *)b >= sectionBrk) {
            CHECKF((char *)b == sectionBrk, "el recorrido termina en %p y sectionBrk es %p", (void *)b, (void *)sectionBrk);
        }
    }
    CHECKF(prev == smallMediumLast, "smallMediumLast=%p pero el ultimo real es %p",
           (void *)smallMediumLast, (void *)prev);

    /* Lista de libres: exactamente el conjunto de bloques libres. */
    size_t listed = 0;
    Block *lprev = NULL;
    for (Block *n = freeTail; n != NULL; n = LINKS(n)->next_free) {
        CHECKF((char *)n >= base && (char *)n < sectionBrk && ((uintptr_t)n) % 16 == 0,
               "lista de libres: nodo %p fuera del heap (puntero basura o de otra reserva)", (void *)n);
        size_t slot = (size_t)((char *)n - base) / 16;
        CHECKF(starts[slot / 8] & (1u << (slot % 8)), "lista de libres: %p no es el inicio de ningun bloque", (void *)n);
        CHECKF(blk_is_free(n), "lista de libres: el bloque %p esta en la lista pero esta OCUPADO", (void *)n);
        CHECKF(LINKS(n)->prev_free == lprev, "lista de libres: prev_free de %p es %p y deberia ser %p",
               (void *)n, (void *)LINKS(n)->prev_free, (void *)lprev);
        CHECKF(++listed <= nfree, "lista de libres: mas nodos (%zu) que bloques libres (%zu): ciclo o duplicados", listed, nfree);
        lprev = n;
    }
    CHECKF(listed == nfree, "lista de libres: %zu nodos pero el heap tiene %zu bloques libres", listed, nfree);
    free(starts);
}

/* Todo liberado: un unico bloque libre, que es toda la lista. */
static void check_clean(void) {
    check_heap();
    CHECK(smallMediumFirst != NULL);
    CHECKF(smallMediumFirst == smallMediumLast && blk_is_free(smallMediumFirst),
           "tras liberar todo deberia quedar 1 bloque libre");
    CHECKF(freeTail == smallMediumFirst, "ese unico bloque libre deberia ser la unica entrada de la lista");
}

/* ========================================================================= */
/*  BASICOS                                                                  */
/* ========================================================================= */

static void test_basic_alignment_and_no_overlap(void) {
    enum { N = 701 };
    void *p[N]; size_t n[N], m[N];
    for (size_t i = 0; i < N; i++) {
        n[i] = i;
        p[i] = ALLOC(n[i]);
        CHECKF((uintptr_t)p[i] % ALIGNMENT == 0, "mi_malloc(%zu) = %p no esta alineado", n[i], p[i]);
        CHECKF(blk_size(BLOCK_OF(p[i])) >= n[i], "bloque de %zu < pedido %zu", blk_size(BLOCK_OF(p[i])), n[i]);
        m[i] = n[i] ? n[i] : 1;
    }
    check_no_overlap(p, m, N);
    check_heap();
    for (size_t i = 0; i < N; i++) mi_free(p[i]);
    check_clean();
}

static void test_basic_payload_fully_writable(void) {
    static const size_t sizes[] = {1, 2, 7, 8, 15, 16, 17, 31, 32, 33, 47, 48, 49, 63, 64, 65, 100, 255,
                                   256, 257, 511, 512, 513, 1000, 4096, 4097, 5000, 65536, 100000};
    enum { N = sizeof sizes / sizeof sizes[0] };
    void *p[N];
    for (size_t i = 0; i < N; i++) { p[i] = ALLOC(sizes[i]); fill(p[i], sizes[i], (unsigned)i); }
    for (size_t i = 0; i < N; i++) CHECK_PATTERN(p[i], sizes[i], (unsigned)i);
    check_heap();
    for (size_t i = 0; i < N; i++) mi_free(p[i]);
    check_clean();
}

static void test_basic_free_null_is_noop(void) {
    mi_free(NULL);
    void *p = ALLOC(16);
    mi_free(NULL);
    mi_free(p);
    check_clean();
}

static void test_basic_malloc_zero(void) {
    void *p = mi_malloc(0);
    CHECK(p != NULL);                                   /* bloque minimo: nunca NULL */
    CHECK((uintptr_t)p % ALIGNMENT == 0);
    CHECKF(blk_size(BLOCK_OF(p)) >= MIN_SIZE, "malloc(0) dio un bloque de %zu bytes: no entra la lista de libres",
           blk_size(BLOCK_OF(p)));
    void *q = ALLOC(32);
    CHECK(p != q);
    fill(q, 32, 7);
    mi_free(p);
    CHECK_PATTERN(q, 32, 7);
    check_heap();
    mi_free(q);
    check_clean();
}

static void test_basic_many_small_blocks_do_not_overlap(void) {
    NEED_REGION(4UL << 20);
    enum { N = 2000 };
    void **p = calloc(N, sizeof *p);
    size_t *n = calloc(N, sizeof *n);
    CHECK(p && n);
    for (size_t i = 0; i < N; i++) { n[i] = 1 + (i * 37) % 512; p[i] = ALLOC(n[i]); fill(p[i], n[i], (unsigned)i); }
    for (size_t i = 0; i < N; i++) CHECK_PATTERN(p[i], n[i], (unsigned)i);
    check_heap();
    for (size_t i = 0; i < N; i++) mi_free(p[i]);
    check_clean();
    free(p); free(n);
}

/* ========================================================================= */
/*  METADATA                                                                 */
/* ========================================================================= */

static void test_meta_first_block_has_no_prev(void) {
    void *a = ALLOC(100), *b = ALLOC(100);
    Block *A = BLOCK_OF(a);
    CHECK(A == smallMediumFirst);
    CHECK(A->prev_size == 0);
    CHECK(blk_prev(A) == NULL);
    CHECK(blk_prev(BLOCK_OF(b)) == A);
    mi_free(a); mi_free(b);
    check_clean();
}

/* Liberar sin fusion enciende el bit "anterior libre" del siguiente; volver a alocar lo apaga
 * SIN tocar el tamaño anterior (el bug de usar ++ / -- sobre un bit que no estaba en el estado esperado). */
static void test_meta_prev_bit_sync_on_free_and_realloc(void) {
    void *a = ALLOC(100), *b = ALLOC(200), *c = ALLOC(300);
    Block *B = BLOCK_OF(b), *C = BLOCK_OF(c);
    size_t sz_b = blk_size(B);

    mi_free(b);
    CHECK(blk_prev_free(C));
    CHECK(blk_prev_size(C) == sz_b);
    check_heap();

    void *b2 = ALLOC(200);
    CHECK(b2 == b);
    CHECK(!blk_prev_free(C));
    CHECKF(blk_prev_size(C) == sz_b, "el tamaño anterior de C se corrompio: %zu (era %zu)", blk_prev_size(C), sz_b);
    check_heap();

    mi_free(a); mi_free(b2); mi_free(c);
    check_clean();
}

/* Un bloque entregado SIN partir es mas grande que lo pedido y tiene que seguir siendo "chico":
 * clasificar por tamaño lo mandaria a munmap. */
static void test_meta_unsplit_block_stays_small_after_free(void) {
    void *a = ALLOC(64), *g = ALLOC(16);
    mi_free(a);
    void *p = ALLOC(48);                               /* 64 < 48 + header + MIN_SIZE: no se parte */
    CHECK(p == a);
    CHECK(blk_size(BLOCK_OF(p)) == 64);
    CHECK(blk_is_small(BLOCK_OF(p)));
    mi_free(p);
    CHECK(blk_is_free(BLOCK_OF(p)) && blk_is_small(BLOCK_OF(p)));
    check_heap();
    mi_free(g);
    check_clean();
}

/* ========================================================================= */
/*  SPLIT / REUTILIZACION / COALESCING                                       */
/* ========================================================================= */

static void test_reuse_freed_block_is_first_candidate(void) {
    void *a = ALLOC(100), *g = ALLOC(100);
    mi_free(a);
    void *b = ALLOC(50);
    CHECKF(b == a, "esperaba reutilizar %p y devolvio %p", a, b);
    check_heap();
    mi_free(b); mi_free(g);
    check_clean();
}

static void test_split_leaves_free_remainder_in_list(void) {
    void *a = ALLOC(512), *g = ALLOC(16);
    Block *G = BLOCK_OF(g);
    mi_free(a);
    void *p = ALLOC(64);
    CHECK(p == a);
    Block *R = blk_next(BLOCK_OF(p));
    CHECK(R != NULL && R != G);
    CHECK(blk_is_free(R));
    CHECKF(blk_size(R) == 512 - BLOCK_SIZE - 64, "resto: %zu, esperado %zu", blk_size(R), (size_t)(512 - BLOCK_SIZE - 64));
    check_heap();                                      /* verifica que R este en la lista */
    mi_free(p); mi_free(g);
    check_clean();
}

/* Ataque a trySplit: para cada tamaño de hueco H y cada pedido R <= H, se parte si y solo si
 * el sobrante entra (header + MIN_SIZE); si no, se entrega entero. */
static void test_split_threshold_sweep(void) {
    static const size_t holes[] = {32, 48, 64, 80, 96, 112, 128, 256, 512};
    for (size_t hi = 0; hi < sizeof holes / sizeof holes[0]; hi++) {
        size_t H = holes[hi];
        for (size_t R = 16; R <= H; R += 16) {
            void *a = ALLOC(H), *g = ALLOC(16);
            Block *A = BLOCK_OF(a), *G = BLOCK_OF(g);
            CHECKF(blk_size(A) == H, "hueco %zu: el bloque mide %zu", H, blk_size(A));
            mi_free(a);
            void *p = ALLOC(R);
            CHECKF(p == a, "hueco %zu, pedido %zu: no se reutilizo el hueco", H, R);
            bool splits = (H - R >= BLOCK_SIZE + MIN_SIZE);
            size_t expect = splits ? R : H;
            CHECKF(blk_size(BLOCK_OF(p)) == expect, "hueco %zu, pedido %zu: size=%zu, esperado %zu",
                   H, R, blk_size(BLOCK_OF(p)), expect);
            if (splits) {
                Block *rem = blk_next(BLOCK_OF(p));
                CHECKF(rem != NULL && rem != G && blk_is_free(rem) && blk_size(rem) == H - BLOCK_SIZE - R,
                       "hueco %zu, pedido %zu: sobrante mal formado", H, R);
            } else {
                CHECKF(blk_next(BLOCK_OF(p)) == G, "hueco %zu, pedido %zu: no deberia haber sobrante", H, R);
            }
            check_heap();
            mi_free(p); mi_free(g);
            check_clean();
        }
    }
}

static void test_coalescing_all_free_orders(void) {
    static const int perms[6][3] = {{0,1,2},{0,2,1},{1,0,2},{1,2,0},{2,0,1},{2,1,0}};
    static const size_t sz[3] = {100, 200, 300};
    for (int k = 0; k < 6; k++) {
        void *blk[3];
        for (int i = 0; i < 3; i++) blk[i] = ALLOC(sz[i]);
        void *guard = ALLOC(16);
        size_t total = 2 * BLOCK_SIZE;
        for (int i = 0; i < 3; i++) total += blk_size(BLOCK_OF(blk[i]));

        for (int j = 0; j < 3; j++) { mi_free(blk[perms[k][j]]); check_heap(); }

        Block *m = BLOCK_OF(blk[0]);
        CHECKF(blk_is_free(m), "perm %d: el fusionado no figura libre", k);
        CHECKF(blk_size(m) == total, "perm %d: size fusionado %zu, esperado %zu", k, blk_size(m), total);
        CHECKF(blk_next(m) == BLOCK_OF(guard), "perm %d: el fusionado deberia terminar en el guard", k);
        mi_free(guard);
        check_clean();
    }
}

static void test_coalescing_free_all_in_shuffled_order(void) {
    NEED_REGION(4UL << 20);
    enum { N = 1000 };
    void **p = calloc(N, sizeof *p);
    CHECK(p);
    uint64_t rng = 2024;
    for (int i = 0; i < N; i++) p[i] = ALLOC(1 + rng_next(&rng) % 512);
    for (int i = N - 1; i > 0; i--) {                              /* Fisher-Yates */
        int j = (int)(rng_next(&rng) % (uint64_t)(i + 1));
        void *t = p[i]; p[i] = p[j]; p[j] = t;
    }
    for (int i = 0; i < N; i++) { mi_free(p[i]); if (i % 50 == 0) check_heap(); }
    check_clean();
    free(p);
}

static void test_free_does_not_corrupt_neighbors(void) {
    NEED_REGION(4UL << 20);
    enum { N = 300, M = 150 };
    void *p[N + M]; size_t n[N + M];
    for (size_t i = 0; i < N; i++) { n[i] = 16 + (i % 7) * 40; p[i] = ALLOC(n[i]); fill(p[i], n[i], (unsigned)i); }
    for (size_t i = 0; i < N; i += 2) { mi_free(p[i]); p[i] = NULL; }
    for (size_t i = 1; i < N; i += 2) CHECK_PATTERN(p[i], n[i], (unsigned)i);
    check_heap();
    for (size_t i = N; i < N + M; i++) { n[i] = 1 + (i * 53) % 400; p[i] = ALLOC(n[i]); fill(p[i], n[i], (unsigned)i); }
    for (size_t i = 0; i < N + M; i++) if (p[i]) CHECK_PATTERN(p[i], n[i], (unsigned)i);
    check_heap();
    for (size_t i = 0; i < N + M; i++) if (p[i]) mi_free(p[i]);
    check_clean();
}

static void test_double_free_aborts(void) {
    void *p = ALLOC(64);
    mi_free(p);
    mi_free(p);            /* tiene que hacer abort() */
}

/* ========================================================================= */
/*  BLOQUES GRANDES                                                          */
/* ========================================================================= */

static void test_large_basic(void) {
    static const size_t sizes[] = {513, 600, 4096, 10000, 65536, 1u << 20, 5u << 20};
    enum { N = sizeof sizes / sizeof sizes[0] };
    void *p[N];
    for (size_t i = 0; i < N; i++) {
        p[i] = ALLOC(sizes[i]);
        CHECK((uintptr_t)p[i] % ALIGNMENT == 0);
        CHECK(!blk_is_small(BLOCK_OF(p[i])));
        CHECK(!blk_is_free(BLOCK_OF(p[i])));
        CHECKF(blk_size(BLOCK_OF(p[i])) == align_size(sizes[i]), "bloque grande de %zu mide %zu", sizes[i], blk_size(BLOCK_OF(p[i])));
        fill(p[i], sizes[i], (unsigned)i);
    }
    CHECKF(smallMediumFirst == NULL, "una alocacion grande inicializo la reserva chica/mediana");
    for (size_t i = 0; i < N; i++) CHECK_PATTERN(p[i], sizes[i], (unsigned)i);
    for (size_t i = 0; i < N; i++) mi_free(p[i]);
    check_mutexes_released();
}

static void test_large_threshold_between_small_and_large(void) {
    void *s = ALLOC(MIN_LARGE_SIZE), *l = ALLOC(MIN_LARGE_SIZE + 1);
    CHECK(blk_is_small(BLOCK_OF(s)));
    CHECK(!blk_is_small(BLOCK_OF(l)));
    mi_free(s); mi_free(l);
    check_clean();
}

static void test_large_free_really_unmaps(void) {
    size_t n = 1u << 20;
    void *p = ALLOC(n);
    char *first = (char *)BLOCK_OF(p);
    char *last  = (char *)p + n - 1;                  /* ultimo byte util del bloque */
    mi_free(p);
    unsigned char vec;
    errno = 0;
    CHECKF(mincore(first, 1, &vec) == -1 && errno == ENOMEM, "despues de mi_free la PRIMERA pagina sigue mapeada");
    char *last_page = (char *)((uintptr_t)last & ~(uintptr_t)(PG - 1));
    errno = 0;
    CHECKF(mincore(last_page, 1, &vec) == -1 && errno == ENOMEM,
           "despues de mi_free la ULTIMA pagina sigue mapeada (munmap con longitud incorrecta?)");
}

static void test_large_free_order_and_independence(void) {
    enum { N = 8 };
    static const int order[N] = {3, 0, 7, 1, 6, 2, 5, 4};
    void *p[N]; size_t n[N];
    for (int i = 0; i < N; i++) { n[i] = 1000 + (size_t)i * 5000; p[i] = ALLOC(n[i]); fill(p[i], n[i], (unsigned)i); }
    for (int k = 0; k < N; k++) {
        int i = order[k];
        CHECK_PATTERN(p[i], n[i], (unsigned)i);
        mi_free(p[i]);
        p[i] = NULL;
        for (int j = 0; j < N; j++) if (p[j]) CHECK_PATTERN(p[j], n[j], (unsigned)j);   /* liberar uno no toca a los demas */
    }
}

static void test_small_and_large_interleaved(void) {
    enum { N = 200 };
    void *p[N]; size_t n[N];
    uint64_t rng = 99;
    for (size_t i = 0; i < N; i++) {
        n[i] = (i % 2 == 0) ? 1 + rng_next(&rng) % 512 : 513 + rng_next(&rng) % 20000;
        p[i] = ALLOC(n[i]);
        fill(p[i], n[i], (unsigned)i);
    }
    for (size_t i = 0; i < N; i++) CHECK_PATTERN(p[i], n[i], (unsigned)i);
    check_heap();
    for (size_t i = N; i-- > 0;) mi_free(p[i]);
    check_clean();
}

/* ========================================================================= */
/*  CASOS BORDE Y ERRORES                                                    */
/* ========================================================================= */

static void test_edge_size_overflow_returns_null(void) {
    size_t bad[] = {SIZE_MAX, SIZE_MAX - 1, SIZE_MAX - 8, SIZE_MAX - 15, SIZE_MAX - 31, SIZE_MAX - 4095};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        void *p = mi_malloc(bad[i]);
        CHECKF(p == NULL, "mi_malloc(SIZE_MAX - %zu) devolvio %p (overflow sin detectar)", (size_t)(SIZE_MAX - bad[i]), p);
    }
    check_mutexes_released();
}

static void test_edge_absurd_size_returns_null_and_allocator_survives(void) {
    CHECK(mi_malloc(SIZE_MAX / 2) == NULL);            /* mmap tiene que fallar */
    check_mutexes_released();
    void *a = ALLOC(100), *b = ALLOC(1u << 20);
    fill(a, 100, 1); fill(b, 1u << 20, 2);
    CHECK_PATTERN(a, 100, 1);
    CHECK_PATTERN(b, 1u << 20, 2);
    mi_free(a); mi_free(b);
    check_clean();
}

/* Si el mmap inicial falla el allocator no puede quedar "envenenado". */
static void test_edge_failed_init_mmap_is_retryable(void) {
#if REGION_SIZE <= (128UL << 20)
    skip_test("REGION_SIZE es chico: no hay forma de hacer fallar el mmap inicial con RLIMIT_AS");
#else
    struct rlimit orig, lim;
    CHECK(getrlimit(RLIMIT_AS, &orig) == 0);
    lim = orig;
    lim.rlim_cur = 128UL << 20;
    CHECK(setrlimit(RLIMIT_AS, &lim) == 0);

    CHECK(mi_malloc(16) == NULL);
    check_mutexes_released();
    CHECKF(smallMediumFirst == NULL, "tras el fallo smallMediumFirst=%p (deberia seguir en NULL)", (void *)smallMediumFirst);
    CHECK(mi_malloc(16) == NULL);                      /* 2do intento: no debe romperse */
    check_mutexes_released();
    void *big = ALLOC(1UL << 20);                       /* los grandes no usan la reserva */
    mi_free(big);

    CHECK(setrlimit(RLIMIT_AS, &orig) == 0);           /* vuelve la memoria... */
    void *r = ALLOC(16);
    mi_free(r);
    check_clean();
#endif
}

/* Compilar con una reserva chica:  -DREGION_SIZE='(256UL*1024)' */
static void test_region_exhaustion_returns_null(void) {
#if REGION_SIZE > (64UL << 20)
    skip_test("compilar con -DREGION_SIZE='(256UL*1024)' para probar el agotamiento de la reserva");
#else
    size_t cap = REGION_SIZE / 512 + 1000;
    void **p = calloc(cap, sizeof *p);
    CHECK(p);
    size_t count = 0;
    for (; count < cap; count++) {
        p[count] = mi_malloc(512);
        if (p[count] == NULL) break;
        fill(p[count], 512, (unsigned)count);
    }
    CHECKF(count < cap, "nunca devolvio NULL tras %zu alocaciones de 512 bytes", count);
    CHECKF(count > 0 && count * 512 <= REGION_SIZE, "alocaciones exitosas: %zu", count);
    check_mutexes_released();
    for (size_t i = 0; i < count; i++) CHECK_PATTERN(p[i], 512, (unsigned)i);
    check_heap();                                      /* el fallo no dejo la lista a medias */
    for (size_t i = 0; i < count; i++) mi_free(p[i]);
    check_clean();
    void *again = ALLOC(512);                          /* liberado todo, tiene que volver a andar */
    mi_free(again);
    check_clean();
    free(p);
#endif
}

/* cleanDebug tiene que dejar TODO el estado como nuevo; si no, la lista de libres de la
 * nueva reserva queda enganchada a bloques de la anterior. */
static void test_misc_cleanDebug_resets_all_state(void) {
    void *a = ALLOC(100), *b = ALLOC(200);
    mi_free(a);                                        /* estado sucio: b vivo, hueco libre en la lista */
    (void)b;
    cleanDebug();
    CHECK(smallMediumFirst == NULL && smallMediumLast == NULL);
    CHECKF(freeTail == NULL, "cleanDebug no reseteo la lista de libres (freeTail=%p apunta a la reserva anterior)", (void *)freeTail);
    void *c = ALLOC(100);
    check_heap();                                      /* la lista solo puede tener bloques de la reserva nueva */
    mi_free(c);
    check_clean();
}

/* ========================================================================= */
/*  CRECIMIENTO DE LA REGION                                                 */
/* ========================================================================= */

static void test_region_every_block_inside_enabled_pages(void) {
    enum { N = 200 };
    void *p[N];
    for (int i = 0; i < N; i++) p[i] = ALLOC(512);
    for (int i = 0; i < N; i += 3) { mi_free(p[i]); p[i] = NULL; }

    char *base = (char *)smallMediumFirst;
    CHECKF(sectionFinal - base == (ptrdiff_t)REGION_SIZE, "sectionFinal - base = %td, esperado REGION_SIZE", (ptrdiff_t)(sectionFinal - base));
    CHECK(sectionBrk > base && sectionBrk <= sectionFinal);
    CHECKF((size_t)(sectionBrk - base) % PG == 0, "sectionBrk no esta alineado a pagina");

    for (Block *b = smallMediumFirst; b != NULL; b = blk_next(b)) {
        char *end = (char *)(b + 1) + blk_size(b);
        CHECKF(end <= sectionBrk, "el bloque %p termina %td bytes mas alla de sectionBrk", (void *)b, (ptrdiff_t)(end - sectionBrk));
    }
    /* Tocar todo el payload: si alguna pagina sigue en PROT_NONE, aca hay SIGSEGV.
     * En los libres se respetan los punteros de la lista (primeros bytes). */
    for (Block *b = smallMediumFirst; b != NULL; b = blk_next(b)) {
        size_t skip = blk_is_free(b) ? sizeof(FreeBlock) : 0;
        memset((char *)(b + 1) + skip, 0xAB, blk_size(b) - skip);
    }
    check_heap();
}

static void test_region_growth_is_proportional(void) {
    enum { N = 1000 };
    void *p[N];
    for (int i = 0; i < N; i++) p[i] = ALLOC(16);
    size_t needed  = (size_t)N * (BLOCK_SIZE + 16);
    size_t enabled = (size_t)(sectionBrk - (char *)smallMediumFirst);
    CHECKF(enabled >= needed, "habilitado %zu < necesario %zu", enabled, needed);
    CHECKF(enabled <= needed + 4 * PG, "habilitaste %zu bytes para usar %zu (crece de mas)", enabled, needed);
    for (int i = 0; i < N; i++) mi_free(p[i]);
    check_clean();
}

static void test_region_alloc_free_loop_does_not_grow(void) {
    void *p = ALLOC(64);
    mi_free(p);
    char *base = (char *)smallMediumFirst;
    size_t before = (size_t)(sectionBrk - base);
    for (int i = 0; i < 100000; i++) {
        p = ALLOC(64);
        mi_free(p);
        size_t now = (size_t)(sectionBrk - base);
        CHECKF(now <= before + 4 * PG, "iteracion %d: sectionBrk crecio %zu bytes con 1 solo bloque vivo", i, now - before);
    }
    check_clean();
}

/* Barrido de tamaños: cada tamaño desplaza los headers respecto de los limites de pagina. */
static void test_region_page_boundary_size_sweep(void) {
    for (size_t s = 16; s <= 512; s += 16) {
        size_t count = (6 * PG) / (s + BLOCK_SIZE) + 3;
        void **p = calloc(count, sizeof *p);
        CHECK(p);
        for (size_t i = 0; i < count; i++) {
            p[i] = ALLOC(s);
            fill(p[i], s, (unsigned)i);
            if (i % 16 == 0) check_heap();
        }
        check_heap();
        for (size_t i = 0; i < count; i++) CHECK_PATTERN(p[i], s, (unsigned)i);
        if ((s / 16) % 2 == 0) for (size_t i = 0; i < count; i++) mi_free(p[i]);       /* hacia adelante */
        else                   for (size_t i = count; i-- > 0;)   mi_free(p[i]);       /* hacia atras    */
        check_clean();
        free(p);
    }
}

/* ========================================================================= */
/*  DEVOLVER PAGINAS AL SO (madvise)  +  LISTA DE LIBRES                     */
/* ========================================================================= */
/*
 * Los punteros de la lista de libres viven en los primeros bytes del payload de cada
 * bloque libre, y MADV_DONTNEED pone las paginas en cero. Si el rango devuelto arranca
 * en el payload (payload alineado a pagina) se borrarian esos punteros; y si el final
 * no se redondea hacia abajo se pisa el header del bloque siguiente.
 */

/*
 * Aloca "centinelas" mirando las direcciones reales hasta que el payload del PROXIMO bloque
 * quede en el desfase `off` dentro de una pagina. Antes agranda el bloque libre del final
 * (alocando y liberando ~14 paginas) para poder partirlo justo donde hace falta.
 * Devuelve la cantidad de centinelas, o -1.
 */
static int build_prefix(size_t off, void **sent, size_t *slen, int max) {
    enum { WARM = 100 };
    void *warm[WARM];
    for (int i = 0; i < WARM; i++) warm[i] = ALLOC(512);
    for (int i = 0; i < WARM; i++) mi_free(warm[i]);

    int n = 0;
    void *last = ALLOC(512);
    sent[n] = last; slen[n++] = 512;
    while (n < max) {
        uintptr_t next = (uintptr_t)last + blk_size(BLOCK_OF(last)) + BLOCK_SIZE;
        size_t d = (off + PG - next % PG) % PG;
        if (d == 0) return n;
        size_t tailSize = (smallMediumLast && blk_is_free(smallMediumLast)) ? blk_size(smallMediumLast) : 0;
        int exact = d >= BLOCK_SIZE + MIN_SIZE && d <= BLOCK_SIZE + 512 && tailSize >= d + MIN_SIZE;
        size_t sz = exact ? d - BLOCK_SIZE : 512;
        last = ALLOC(sz);
        sent[n] = last; slen[n++] = sz;
    }
    return -1;
}

static void release_scenario(size_t off, int run_blocks, bool check_resident) {
    enum { TAIL = 8, MAXS = 80 };
    void *sent[MAXS]; size_t slen[MAXS];
    int ns = build_prefix(off, sent, slen, MAXS);
    CHECKF(ns >= 0, "no se pudo alinear el payload del proximo bloque al desfase %zu", off);
    for (int i = 0; i < ns; i++) fill(sent[i], slen[i], (unsigned)i);

    void **run = calloc((size_t)run_blocks, sizeof *run);
    CHECK(run);
    void *tail[TAIL];
    for (int i = 0; i < run_blocks; i++) { run[i] = ALLOC(512); fill(run[i], 512, 1000u + (unsigned)i); }
    for (int i = 0; i < TAIL; i++)       { tail[i] = ALLOC(512); fill(tail[i], 512, 2000u + (unsigned)i); }
    CHECKF(((uintptr_t)run[0]) % PG == off % PG, "el payload de la tanda quedo en el desfase %zu y se queria %zu",
           (size_t)(((uintptr_t)run[0]) % PG), off % PG);

    for (int i = 0; i < run_blocks; i++) mi_free(run[i]);          /* varias paginas libres: dispara madvise */

    check_heap();                                                  /* lista de libres intacta */
    for (int i = 0; i < ns; i++)   CHECK_PATTERN(sent[i], slen[i], (unsigned)i);
    for (int i = 0; i < TAIL; i++) CHECK_PATTERN(tail[i], 512, 2000u + (unsigned)i);

    if (check_resident) {
        Block *m = BLOCK_OF(run[0]);
        CHECKF(blk_is_free(m) && blk_size(m) >= 6 * PG, "se esperaba un bloque libre de 6+ paginas (free=%d size=%zu)", blk_is_free(m), blk_size(m));
        uintptr_t lo = ((uintptr_t)(m + 1) + sizeof(FreeBlock) + PG - 1) & ~(uintptr_t)(PG - 1);
        uintptr_t hi = ((uintptr_t)(m + 1) + blk_size(m)) & ~(uintptr_t)(PG - 1);
        CHECK(hi > lo);
        size_t npages = (hi - lo) / PG;
        unsigned char *vec = calloc(npages, 1);
        CHECK(vec);
        CHECKF(mincore((void *)lo, npages * PG, vec) == 0, "mincore fallo (errno %d)", errno);
        size_t resident = 0;
        for (size_t i = 0; i < npages; i++) resident += vec[i] & 1;
        CHECKF(resident == 0, "%zu de %zu paginas del hueco siguen residentes: no se devolvieron al SO", resident, npages);
        free(vec);

        for (int i = 0; i < run_blocks; i++) {                     /* el hueco tiene que seguir siendo usable */
            run[i] = ALLOC(512);
            fill(run[i], 512, 3000u + (unsigned)i);
        }
        for (int i = 0; i < run_blocks; i++) CHECK_PATTERN(run[i], 512, 3000u + (unsigned)i);
        check_heap();
        for (int i = 0; i < run_blocks; i++) mi_free(run[i]);
    }

    for (int i = 0; i < ns; i++)   mi_free(sent[i]);
    for (int i = 0; i < TAIL; i++) mi_free(tail[i]);
    check_clean();
    free(run);
}

static void test_release_aligned_payload_keeps_links_and_neighbors(void) {
    NEED_REGION(1UL << 20);
    release_scenario(0, 40, false);
}

static void test_release_returns_pages_to_the_os(void) {
    NEED_REGION(1UL << 20);
    release_scenario(0, 60, true);
}

static void test_release_offset_sweep(void) {
    NEED_REGION(1UL << 20);
    const size_t offs[] = {0, 16, 32, 48, 1024, 2048, PG - 48, PG - 32, PG - 16};   /* PG se conoce en runtime */
    for (size_t i = 0; i < sizeof offs / sizeof offs[0]; i++) release_scenario(offs[i], 40, false);
}

/* ========================================================================= */
/*  STRESS                                                                   */
/* ========================================================================= */

static void test_stress_many_small_allocations(void) {
    NEED_REGION(8UL << 20);
    enum { N = 100000 };
    void **p = calloc(N, sizeof *p);
    CHECK(p);
    for (size_t i = 0; i < N; i++) { p[i] = ALLOC(16); fill(p[i], 16, (unsigned)i); }
    for (size_t i = 0; i < N; i++) CHECK_PATTERN(p[i], 16, (unsigned)i);
    check_heap();
    for (size_t i = 0; i < N; i++) mi_free(p[i]);
    check_clean();
    free(p);
}

typedef struct { void *p; size_t n; unsigned seed; } Live;

static void test_stress_random_ops(void) {
    NEED_REGION(8UL << 20);
    enum { SLOTS = 400, OPS = 60000 };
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
                case 0:  n = 4097 + (r >> 8) % 200000; break;       /*  5% muy grandes */
                case 1: case 2: case 3: case 4:
                case 5:  n = 513 + (r >> 8) % 3584;    break;       /* 25% grandes     */
                case 6:  n = (r >> 8) % 4;             break;       /*  5% 0..3 bytes  */
                default: n = 1 + (r >> 8) % 512;       break;       /* 65% chicos      */
            }
            live[i].p = ALLOC(n);
            live[i].n = n; live[i].seed = (unsigned)op;
            fill(live[i].p, n, live[i].seed);
        }
        if (op % 1000 == 0) check_heap();
    }
    for (int i = 0; i < SLOTS; i++)
        if (live[i].p) { CHECK_PATTERN(live[i].p, live[i].n, live[i].seed); mi_free(live[i].p); }
    check_clean();
}

/* Fragmentacion: muchos huecos de tamaños distintos, y despues pedidos que a veces entran y a veces no. */
static void test_stress_fragmentation_pattern(void) {
    NEED_REGION(8UL << 20);
    enum { N = 3000, M = 1500 };
    void **p = calloc(N + M, sizeof *p);
    size_t *n = calloc(N + M, sizeof *n);
    CHECK(p && n);
    uint64_t rng = 777;
    for (int i = 0; i < N; i++) { n[i] = 16 + rng_next(&rng) % 497; p[i] = ALLOC(n[i]); fill(p[i], n[i], (unsigned)i); }
    for (int i = 0; i < N; i += 2) { mi_free(p[i]); p[i] = NULL; }                  /* ~1500 huecos */
    check_heap();
    for (int i = 1; i < N; i += 2) CHECK_PATTERN(p[i], n[i], (unsigned)i);
    for (int i = N; i < N + M; i++) {
        n[i] = 16 + rng_next(&rng) % 497;
        p[i] = ALLOC(n[i]);
        fill(p[i], n[i], (unsigned)i);
        if (i % 200 == 0) check_heap();
    }
    check_heap();
    for (int i = 0; i < N + M; i++) if (p[i]) CHECK_PATTERN(p[i], n[i], (unsigned)i);
    for (int i = 0; i < N + M; i++) if (p[i]) mi_free(p[i]);
    check_clean();
    free(p); free(n);
}

/* La busqueda tiene que saltear miles de huecos chicos y no devolver uno que no alcanza. */
static void test_stress_search_skips_small_holes(void) {
    NEED_REGION(4UL << 20);
    enum { N = 4000 };
    void *p[N];
    for (int i = 0; i < N; i++) { p[i] = ALLOC(16); fill(p[i], 16, (unsigned)i); }
    for (int i = 1; i < N; i += 2) { mi_free(p[i]); p[i] = NULL; }                  /* 2000 huecos de 16 */
    check_heap();
    void *big = ALLOC(512);
    CHECKF(blk_size(BLOCK_OF(big)) >= 512, "devolvio un bloque de %zu para un pedido de 512", blk_size(BLOCK_OF(big)));
    fill(big, 512, 4242);
    check_heap();
    for (int i = 0; i < N; i += 2) CHECK_PATTERN(p[i], 16, (unsigned)i);
    CHECK_PATTERN(big, 512, 4242);
    for (int i = 0; i < N; i += 2) mi_free(p[i]);
    mi_free(big);
    check_clean();
}

/* ========================================================================= */
/*  THREADS                                                                  */
/* ========================================================================= */

typedef struct { int id; int iters; size_t maxSize; pthread_barrier_t *barrier; } ThreadArg;

static void *thread_worker(void *v) {
    ThreadArg *a = v;
    enum { WIN = 32 };
    void *ptr[WIN]; size_t len[WIN]; unsigned seed[WIN];
    memset(ptr, 0, sizeof ptr); memset(len, 0, sizeof len); memset(seed, 0, sizeof seed);
    uint64_t rng = 0x9E3779B97F4A7C15ULL ^ ((uint64_t)(a->id + 1) * 0x1234567ULL);

    pthread_barrier_wait(a->barrier);              /* las primeras alocaciones compiten entre si */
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
        if (ptr[s]) { CHECKF(verify(ptr[s], len[s], seed[s]), "thread %d: contenido corrupto al final", a->id); mi_free(ptr[s]); }
    return NULL;
}

static void run_threads(int nthreads, int iters, size_t maxSize) {
    pthread_t th[32];
    ThreadArg args[32];
    pthread_barrier_t bar;
    CHECK(nthreads <= 32);
    CHECK(pthread_barrier_init(&bar, NULL, (unsigned)nthreads) == 0);
    for (int i = 0; i < nthreads; i++) {
        args[i] = (ThreadArg){ .id = i, .iters = iters, .maxSize = maxSize, .barrier = &bar };
        CHECK(pthread_create(&th[i], NULL, thread_worker, &args[i]) == 0);
    }
    for (int i = 0; i < nthreads; i++) pthread_join(th[i], NULL);
    pthread_barrier_destroy(&bar);
    check_heap();
    if (smallMediumFirst != NULL) check_clean();
}

static void test_threads_small_blocks(void)   { NEED_REGION(8UL << 20); run_threads(8, 20000, 512); }
static void test_threads_mixed_sizes(void)    { NEED_REGION(8UL << 20); run_threads(4, 3000, 100000); }
static void test_threads_tight_churn(void)    { NEED_REGION(8UL << 20); run_threads(16, 5000, 64); }   /* todos pelean por la cabeza de la lista */

/* Productores que alocan y consumidores que liberan en OTRO thread. */
#define QCAP 256
typedef struct { void *p; size_t n; unsigned seed; } Item;
typedef struct {
    Item q[QCAP];
    int head, tail, count, producers_left;
    pthread_mutex_t m;
    pthread_cond_t not_empty, not_full;
} Queue;
static Queue g_q;
typedef struct { int id; int items; } PCArg;

static void *producer_thread(void *v) {
    PCArg *a = v;
    uint64_t rng = 1234567ULL * (uint64_t)(a->id + 1) + 99;
    for (int i = 0; i < a->items; i++) {
        uint64_t r = rng_next(&rng);
        size_t n = (r % 16 == 0) ? 513 + (r >> 8) % 4000 : 1 + (r >> 8) % 512;
        void *p = mi_malloc(n);
        CHECKF(p != NULL, "productor %d: mi_malloc(%zu) devolvio NULL", a->id, n);
        unsigned seed = (unsigned)(a->id * 1000000 + i);
        fill(p, n, seed);
        pthread_mutex_lock(&g_q.m);
        while (g_q.count == QCAP) pthread_cond_wait(&g_q.not_full, &g_q.m);
        g_q.q[g_q.tail] = (Item){ p, n, seed };
        g_q.tail = (g_q.tail + 1) % QCAP;
        g_q.count++;
        pthread_cond_signal(&g_q.not_empty);
        pthread_mutex_unlock(&g_q.m);
    }
    pthread_mutex_lock(&g_q.m);
    g_q.producers_left--;
    pthread_cond_broadcast(&g_q.not_empty);
    pthread_mutex_unlock(&g_q.m);
    return NULL;
}

static void *consumer_thread(void *v) {
    (void)v;
    for (;;) {
        pthread_mutex_lock(&g_q.m);
        while (g_q.count == 0 && g_q.producers_left > 0) pthread_cond_wait(&g_q.not_empty, &g_q.m);
        if (g_q.count == 0) { pthread_mutex_unlock(&g_q.m); break; }
        Item it = g_q.q[g_q.head];
        g_q.head = (g_q.head + 1) % QCAP;
        g_q.count--;
        pthread_cond_signal(&g_q.not_full);
        pthread_mutex_unlock(&g_q.m);
        CHECKF(verify(it.p, it.n, it.seed), "consumidor: contenido corrupto (%zu bytes)", it.n);
        mi_free(it.p);
    }
    return NULL;
}

static void test_threads_cross_thread_free(void) {
    NEED_REGION(8UL << 20);
    memset(&g_q, 0, sizeof g_q);
    pthread_mutex_init(&g_q.m, NULL);
    pthread_cond_init(&g_q.not_empty, NULL);
    pthread_cond_init(&g_q.not_full, NULL);
    g_q.producers_left = 2;
    PCArg pa[2] = {{ .id = 0, .items = 20000 }, { .id = 1, .items = 20000 }};
    pthread_t pt[2], ct[2];
    for (int i = 0; i < 2; i++) CHECK(pthread_create(&pt[i], NULL, producer_thread, &pa[i]) == 0);
    for (int i = 0; i < 2; i++) CHECK(pthread_create(&ct[i], NULL, consumer_thread, NULL) == 0);
    for (int i = 0; i < 2; i++) pthread_join(pt[i], NULL);
    for (int i = 0; i < 2; i++) pthread_join(ct[i], NULL);
    check_heap();
    if (smallMediumFirst != NULL) check_clean();
}

/* ========================================================================= */
/*  RUNNER                                                                   */
/* ========================================================================= */

typedef struct {
    const char *name;
    void (*fn)(void);
    int expect_sig;        /* 0 = tiene que terminar bien; si no, la señal esperada */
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
    T(test_basic_many_small_blocks_do_not_overlap),

    T(test_meta_first_block_has_no_prev),
    T(test_meta_prev_bit_sync_on_free_and_realloc),
    T(test_meta_unsplit_block_stays_small_after_free),

    T(test_reuse_freed_block_is_first_candidate),
    T(test_split_leaves_free_remainder_in_list),
    T(test_split_threshold_sweep),
    T(test_coalescing_all_free_orders),
    T(test_coalescing_free_all_in_shuffled_order),
    T(test_free_does_not_corrupt_neighbors),
    T_SIG(test_double_free_aborts, SIGABRT),

    T(test_large_basic),
    T(test_large_threshold_between_small_and_large),
    T(test_large_free_really_unmaps),
    T(test_large_free_order_and_independence),
    T(test_small_and_large_interleaved),

    T(test_edge_size_overflow_returns_null),
    T(test_edge_absurd_size_returns_null_and_allocator_survives),
    T(test_edge_failed_init_mmap_is_retryable),
    T(test_region_exhaustion_returns_null),
    T(test_misc_cleanDebug_resets_all_state),

    T(test_region_every_block_inside_enabled_pages),
    T(test_region_growth_is_proportional),
    T(test_region_alloc_free_loop_does_not_grow),
    T(test_region_page_boundary_size_sweep),

    T(test_release_aligned_payload_keeps_links_and_neighbors),
    T(test_release_returns_pages_to_the_os),
    T(test_release_offset_sweep),

    T_SLOW(test_stress_many_small_allocations),
    T_SLOW(test_stress_random_ops),
    T_SLOW(test_stress_fragmentation_pattern),
    T_SLOW(test_stress_search_skips_small_holes),

    T_SLOW(test_threads_small_blocks),
    T_SLOW(test_threads_mixed_sizes),
    T_SLOW(test_threads_tight_churn),
    T_SLOW(test_threads_cross_thread_free),
};
#define NTESTS (sizeof TESTS / sizeof TESTS[0])

static const char *C_OK = "", *C_BAD = "", *C_DIM = "", *C_OFF = "";

/* Muestra (con sangria) lo que el test escribio en stderr. */
static void dump_captured(FILE *f) {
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

/* Devuelve 1 si paso, 0 si fallo, 2 si se salteo. El stderr del hijo se captura y se imprime
 * debajo de la linea de estado, asi cada FAIL/SKIP trae su motivo pegado. */
static int run_forked(const Test *t) {
    fflush(stdout); fflush(stderr);
    FILE *cap = tmpfile();
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); if (cap) fclose(cap); return 0; }
    if (pid == 0) {
        if (cap) dup2(fileno(cap), STDERR_FILENO);
        if (!g_verbose) {                          /* silencia el printf del allocator (DEBUGGIN) */
            int fd = open("/dev/null", O_WRONLY);
            if (fd >= 0) { dup2(fd, STDOUT_FILENO); close(fd); }
        }
        alarm(t->timeout_s);
        t->fn();
        _exit(0);
    }
    int st = 0;
    waitpid(pid, &st, 0);

    int res = 0;                                   /* 1 = ok, 0 = fail, 2 = skip */
    char note[200] = "";
    if (WIFEXITED(st)) {
        int code = WEXITSTATUS(st);
        if (code == SKIP_EXIT) res = 2;
        else if (code == 0) {
            if (t->expect_sig == 0) res = 1;
            else snprintf(note, sizeof note, "esperaba morir con %s pero termino normalmente", strsignal(t->expect_sig));
        } else snprintf(note, sizeof note, "termino con codigo %d (ver CHECK de abajo)", code);
    } else if (WIFSIGNALED(st)) {
        int sig = WTERMSIG(st);
        if (t->expect_sig && sig == t->expect_sig) {
            res = 1;
            snprintf(note, sizeof note, "murio con %s, como se esperaba", strsignal(sig));
        } else if (sig == SIGALRM) {
            snprintf(note, sizeof note, "TIMEOUT (%us): deadlock, loop infinito o algo demasiado lento", t->timeout_s);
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

int main(int argc, char **argv) {	
    const char *filter = NULL;
    int list = 0, fast = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--nofork") == 0) g_nofork = 1;
        else if (strcmp(argv[i], "--fast") == 0) fast = 1;
        else if (strcmp(argv[i], "--list") == 0) list = 1;
        else if (strcmp(argv[i], "--verbose") == 0) g_verbose = 1;
        else filter = argv[i];
    }
    if (list) {
        for (size_t i = 0; i < NTESTS; i++) puts(TESTS[i].name);
        return 0;
    }
    if (isatty(1)) { C_OK = "\033[32m"; C_BAD = "\033[31m"; C_DIM = "\033[2m"; C_OFF = "\033[0m"; }

    struct rlimit rl = {0, 0};
    setrlimit(RLIMIT_CORE, &rl);                   /* sin archivos core cuando un test crashea */

    int ran = 0, passed = 0, skipped = 0;
    for (size_t i = 0; i < NTESTS; i++) {
        if (filter && !strstr(TESTS[i].name, filter)) continue;
        if (fast && TESTS[i].timeout_s > 30) continue;          /* los T_SLOW */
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
    printf("\n[v7_unit_tests version %d] %d/%d tests pasaron", SUITE_VERSION, passed, ran - skipped);
    if (skipped) printf(" (%d salteados)", skipped);
    printf("\n");
    return passed == ran - skipped ? 0 : 1;
}
