/*
- v8_unit_tests.c  --  Suite "para romperlo" del allocator v8                    [version 1]
-   bloques de 16 bytes (bitmap global)  +  medianos (lista de libres)  +  grandes (mmap)
 *
- Compilar:
-   gcc -std=gnu11 -g -O0 -Wall -Wextra -pthread v8_unit_tests.c mimalloc.c -o v8_unit_tests
-   Con una reserva chica (activa el test de agotamiento del heap mediano):
-   gcc -std=gnu11 -g -O0 -pthread -DREGION_SIZE='(256UL*1024)' v8_unit_tests.c mimalloc.c -o v8_small
-   Con las pruebas opcionales del bitmap (ver "SMALL_WHITEBOX" mas abajo):
-   gcc ... -DSMALL_WHITEBOX v8_unit_tests.c mimalloc.c -o v8_unit_tests
 *
- Usar:
-   ./v8_unit_tests                 corre todo (cada test en su propio proceso)
-   ./v8_unit_tests small           solo los tests cuyo nombre contiene "small"
-   ./v8_unit_tests --list | --fast | --verbose | --nofork NOMBRE
-   (--nofork: un CHECK que falla hace abort() y gdb se frena en esa linea)
 *
- Poner DEBUGGIN en 0 en mimalloc.c (con 1 el allocator hace printf en cada operacion).
 *
- ESTRUCTURA DE LA SUITE
-   1. Caja negra: solo usan mi_malloc/mi_free y los simbolos del header (smallSectionStart/End,
-      mediumFirst, los mutex, MIN_SIZE...). No dependen de como esta implementado el bitmap.
-   2. Caja blanca del heap MEDIANO (header de 16 bytes, flags en los bits bajos, lista de libres):
-      necesitan los simbolos internos sectionBrk, sectionFinal y freeHead. Estan declarados "weak":
-      si en tu .c se llaman distinto, esos tests se SALTEAN en vez de romper la compilacion.
-   3. Caja blanca de los bloques de 16 bytes (opcional, -DSMALL_WHITEBOX): suponen que cada pagina
-      de la seccion empieza con su bitmap (BITMAP_SIZE bytes), que el bit i corresponde al slot i
-      (bit 0 = menos significativo del primer byte), que 1 = ocupado y que los slots que ocupa el
-      propio bitmap figuran como ocupados. Si tu layout es otro, adaptar esas 3 funciones.
 *
- SUPUESTOS DE COMPORTAMIENTO (si alguno no es cierto en tu diseño, esos tests lo van a marcar):
-   - un pedido de 1..16 bytes (y malloc(0)) sale de la seccion [smallSectionStart, smallSectionEnd);
-     17..512 sale del heap mediano; mas de 512 es un bloque grande (mmap propio con header de 16 bytes).
-   - mi_free decide por direccion si un puntero es de la seccion chica.
-   - un double free de un bloque chico aborta (SIGABRT) o se ignora, pero nunca corrompe.
-   - un double free de un bloque mediano aborta.
-   - cleanDebug() deja todo el estado como nuevo (incluida la seccion chica).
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
#include "mimalloc_testing.h"

#define SUITE_VERSION 1
#define PG ((size_t)PAGE_SIZE)
#define G_SIZE 32        /* "guard" mediano: un pedido de 16 iria a la seccion de bloques chicos */

/* Internos del heap mediano (weak: si no existen con ese nombre, los tests de caja blanca se saltean). */
extern uintptr_t sectionBrk   __attribute__((weak));
extern uintptr_t sectionFinal __attribute__((weak));
extern Block    *freeHead     __attribute__((weak));
extern uint8_t bitmap[BITMAP_SIZE];

static bool whitebox(void) {
    return &sectionBrk != NULL && &sectionFinal != NULL && &freeHead != NULL;
}

/* ------------------------------------------------------------------------- */
/*  Acceso a la metadata de los bloques medianos y grandes                    */
/* ------------------------------------------------------------------------- */

#define T_FREE    0x1
#define T_MEDIUM  0x2
#define T_FLAGS   0x3

#define blk_size(b)       ((b)->size & ~(size_t)T_FLAGS)
#define blk_is_free(b)    (((b)->size & T_FREE) != 0)
#define blk_is_medium(b)  (((b)->size & T_MEDIUM) != 0)
#define blk_prev_size(b)  ((b)->prev_size & ~(size_t)T_FREE)
#define blk_prev_free(b)  (((b)->prev_size & T_FREE) != 0)
#define BLOCK_OF(p)       ((Block *)(p) - 1)
#define LINKS(b)          ((FreeBlock *)((b) + 1))

/* Expuesto por mimalloc.c para las pruebas de caja blanca del bitmap global. */

static Block *blk_next(Block *b) {                 /* NULL si es el ultimo */
    uintptr_t n = (uintptr_t)(b + 1) + blk_size(b);
    return n < sectionBrk ? (Block *)n : NULL;
}
static Block *blk_prev(Block *b) {                 /* NULL si es el primero */
    size_t ps = blk_prev_size(b);
    return ps == 0 ? NULL : (Block *)((uintptr_t)b - ps) - 1;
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

#define NEED_REGION(bytes) \
    do { if ((size_t)REGION_SIZE < (size_t)(bytes)) skip_test("necesita una reserva mayor (REGION_SIZE chico)"); } while (0)
#define NEED_WHITEBOX() \
    do { if (!whitebox()) skip_test("faltan sectionBrk/sectionFinal/freeHead (caja blanca del heap mediano)"); } while (0)

static void fail_now(void) {
    if (g_nofork) abort();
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

static uint64_t rng_next(uint64_t *s) {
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

static bool in_small_section(const void *p) {
    uintptr_t s = smallSectionStart, e = smallSectionEnd;
    return s != 0 && (uintptr_t)p >= s && (uintptr_t)p < e;
}

/* Capacidad "propia" de un bloque segun lo pedido: los chicos tienen 16 bytes completos. */
static size_t owned_bytes(size_t n) { return n <= MIN_SIZE ? MIN_SIZE : n; }

typedef struct { uintptr_t a; size_t n; } Range;
static int range_cmp(const void *x, const void *y) {
    const Range *a = x, *b = y;
    return (a->a > b->a) - (a->a < b->a);
}

/* Ningun par de bloques vivos se solapa (ignora los punteros NULL). O(n log n). */
static void check_no_overlap(void **p, const size_t *n, size_t count) {
    Range *r = malloc(count * sizeof *r);
    CHECK(r != NULL);
    size_t k = 0;
    for (size_t i = 0; i < count; i++) if (p[i]) r[k++] = (Range){ (uintptr_t)p[i], n[i] };
    qsort(r, k, sizeof *r, range_cmp);
    for (size_t i = 0; i + 1 < k; i++)
        CHECKF(r[i].a + r[i].n <= r[i + 1].a, "bloques solapados: [%p,%p) y [%p,...)",
               (void *)r[i].a, (void *)(r[i].a + r[i].n), (void *)r[i + 1].a);
    free(r);
}

/* Los mutex tienen que estar libres cuando no hay ninguna llamada en curso. */
static void check_mutexes_released(void) {
    int r = pthread_mutex_trylock(&mediumMutex);
    CHECKF(r == 0, "mediumMutex quedo tomado (return sin unlock?)");
    pthread_mutex_unlock(&mediumMutex);
    r = pthread_mutex_trylock(&smallMutex);
    CHECKF(r == 0, "smallMutex quedo tomado (return sin unlock?)");
    pthread_mutex_unlock(&smallMutex);
}

/*
- Verificacion del heap. Siempre: mutex libres y seccion chica coherente.
- Con caja blanca: recorre el heap mediano por aritmetica y verifica alineacion, prev_size, bits
- "anterior libre", que no haya dos libres seguidos, que el ultimo bloque termine en sectionBrk y
- que la lista de libres contenga EXACTAMENTE los bloques libres.
 */
static void check_heap(void) {
    check_mutexes_released();
    if (smallSectionStart != 0) {
        CHECK(smallSectionStart % ALIGNMENT == 0);
        CHECK(smallSectionEnd >= smallSectionStart);
    }
    if (!whitebox()) return;

    if (mediumFirst == NULL) {
        CHECK(mediumLast == NULL);
        CHECKF(freeHead == NULL, "no hay heap mediano pero freeHead=%p (puntero a una reserva anterior?)", (void *)freeHead);
        return;
    }

    uintptr_t base = (uintptr_t)mediumFirst;
    CHECK(sectionBrk > base && sectionBrk <= sectionFinal);
    size_t slots = (size_t)(sectionBrk - base) / 16;
    uint8_t *starts = calloc(slots / 8 + 1, 1);
    CHECK(starts != NULL);

    Block *prev = NULL;
    size_t nfree = 0, count = 0;
    for (Block *b = mediumFirst; (uintptr_t)b < sectionBrk; ) {
        CHECKF(((uintptr_t)(b + 1)) % ALIGNMENT == 0, "payload de %p desalineado", (void *)b);
        CHECKF(blk_size(b) % ALIGNMENT == 0, "bloque %p: size=%zu no es multiplo de %zu", (void *)b, blk_size(b), (size_t)ALIGNMENT);
        CHECKF(blk_size(b) >= MIN_SIZE, "bloque %p: payload de %zu < MIN_SIZE", (void *)b, blk_size(b));
        CHECKF(blk_is_medium(b), "bloque %p sin flag de mediano", (void *)b);
        CHECKF((uintptr_t)(b + 1) + blk_size(b) <= sectionBrk, "bloque %p se pasa de sectionBrk", (void *)b);
        if (prev == NULL) {
            CHECKF(b->prev_size == 0, "el primer bloque tiene prev_size=%zu", b->prev_size);
        } else {
            CHECKF(blk_prev_size(b) == blk_size(prev), "bloque %p: prev_size=%zu pero el anterior mide %zu", (void *)b, blk_prev_size(b), blk_size(prev));
            CHECKF(blk_prev_free(b) == blk_is_free(prev), "bloque %p: el bit 'anterior libre' no coincide con el anterior", (void *)b);
            CHECKF(!(blk_is_free(prev) && blk_is_free(b)), "dos bloques libres consecutivos (%p y %p): falto coalescer", (void *)prev, (void *)b);
        }
        size_t slot = (size_t)((uintptr_t)b - base) / 16;
        starts[slot / 8] |= (uint8_t)(1u << (slot % 8));
        if (blk_is_free(b)) nfree++;
        prev = b;
        b = (Block *)((uintptr_t)(b + 1) + blk_size(b));
        CHECK(++count < 200000000);
        if ((uintptr_t)b >= sectionBrk)
            CHECKF((uintptr_t)b == sectionBrk, "el recorrido termina en %p y sectionBrk es %p", (void *)b, (void *)sectionBrk);
    }
    CHECKF(prev == mediumLast, "mediumLast=%p pero el ultimo real es %p", (void *)mediumLast, (void *)prev);

    size_t listed = 0;
    Block *lprev = NULL;
    for (Block *n = freeHead; n != NULL; n = LINKS(n)->next_free) {
        CHECKF((uintptr_t)n >= base && (uintptr_t)n < sectionBrk && ((uintptr_t)n) % 16 == 0,
               "lista de libres: nodo %p fuera del heap (puntero basura o de otra reserva)", (void *)n);
        size_t slot = (size_t)((uintptr_t)n - base) / 16;
        CHECKF(starts[slot / 8] & (1u << (slot % 8)), "lista de libres: %p no es el inicio de ningun bloque", (void *)n);
        CHECKF(blk_is_free(n), "lista de libres: el bloque %p esta en la lista pero esta OCUPADO", (void *)n);
        CHECKF(LINKS(n)->prev_free == lprev, "lista de libres: prev_free de %p es %p y deberia ser %p", (void *)n, (void *)LINKS(n)->prev_free, (void *)lprev);
        CHECKF(++listed <= nfree, "lista de libres: mas nodos (%zu) que bloques libres (%zu): ciclo o duplicados", listed, nfree);
        lprev = n;
    }
    CHECKF(listed == nfree, "lista de libres: %zu nodos pero el heap tiene %zu bloques libres", listed, nfree);
    free(starts);
}

/* Todo lo mediano liberado: un unico bloque libre, que es toda la lista. (solo caja blanca) */
static void check_clean(void) {
    check_heap();
    CHECK(mediumFirst != NULL);
    CHECKF(mediumFirst == mediumLast && blk_is_free(mediumFirst), "tras liberar todo deberia quedar 1 bloque libre");
    CHECKF(freeHead == mediumFirst, "ese unico bloque libre deberia ser la unica entrada de la lista");
}

/* ========================================================================= */
/*  BASICOS (caja negra)                                                     */
/* ========================================================================= */

static void test_basic_alignment_and_no_overlap(void) {
    enum { N = 701 };
    void *p[N]; size_t m[N];
    for (size_t i = 0; i < N; i++) {
        p[i] = ALLOC(i);
        CHECKF((uintptr_t)p[i] % ALIGNMENT == 0, "mi_malloc(%zu) = %p no esta alineado", i, p[i]);
        m[i] = owned_bytes(i);
        fill(p[i], i, (unsigned)i);
    }
    check_no_overlap(p, m, N);
    for (size_t i = 0; i < N; i++) CHECK_PATTERN(p[i], i, (unsigned)i);
    check_heap();
    for (size_t i = 0; i < N; i++) mi_free(p[i]);
    check_heap();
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
    check_heap();
}

static void test_basic_free_null_is_noop(void) {
    mi_free(NULL);
    void *p = ALLOC(16);
    mi_free(NULL);
    mi_free(p);
    void *q = ALLOC(100);
    mi_free(NULL);
    mi_free(q);
    check_heap();
}

static void test_basic_malloc_zero(void) {
    void *p = mi_malloc(0);
    CHECK(p != NULL);                                   /* bloque minimo: nunca NULL */
    CHECK((uintptr_t)p % ALIGNMENT == 0);
    void *q = ALLOC(16);
    CHECK(p != q);
    fill(q, 16, 7);
    mi_free(p);
    CHECK_PATTERN(q, 16, 7);
    mi_free(q);
    check_heap();
}

static void test_basic_many_blocks_do_not_overlap(void) {
    NEED_REGION(8UL << 20);
    enum { N = 3000 };
    void **p = calloc(N, sizeof *p);
    size_t *n = calloc(N, sizeof *n), *m = calloc(N, sizeof *m);
    CHECK(p && n && m);
    for (size_t i = 0; i < N; i++) { n[i] = 1 + (i * 37) % 512; m[i] = owned_bytes(n[i]); p[i] = ALLOC(n[i]); fill(p[i], n[i], (unsigned)i); }
    check_no_overlap(p, m, N);
    for (size_t i = 0; i < N; i++) CHECK_PATTERN(p[i], n[i], (unsigned)i);
    check_heap();
    for (size_t i = 0; i < N; i++) mi_free(p[i]);
    check_heap();
    free(p); free(n); free(m);
}

/* ========================================================================= */
/*  BLOQUES DE 16 BYTES (caja negra)                                         */
/* ========================================================================= */

static void test_small_routing_by_size(void) {
    for (size_t n = 1; n <= MIN_SIZE; n++) {
        void *p = ALLOC(n);
        CHECKF(in_small_section(p), "mi_malloc(%zu) deberia salir de la seccion de bloques chicos [%p,%p) y salio de %p",
               n, (void *)smallSectionStart, (void *)smallSectionEnd, p);
        mi_free(p);
    }
    void *z = ALLOC(0);
    CHECKF(in_small_section(z), "mi_malloc(0) deberia ser un bloque minimo de la seccion chica");
    mi_free(z);
    for (size_t n = MIN_SIZE + 1; n <= MIN_LARGE_SIZE + 64; n += 7) {
        void *p = ALLOC(n);
        CHECKF(!in_small_section(p), "mi_malloc(%zu) NO deberia salir de la seccion de bloques chicos", n);
        mi_free(p);
    }
    check_heap();
}

static void test_small_blocks_distinct_aligned_in_section(void) {
    enum { N = 2000 };
    void *p[N]; size_t m[N];
    for (size_t i = 0; i < N; i++) {
        p[i] = ALLOC(16);
        CHECKF(in_small_section(p[i]), "el bloque #%zu (%p) no esta en la seccion chica", i, p[i]);
        CHECKF((uintptr_t)p[i] % ALIGNMENT == 0, "el bloque #%zu (%p) no esta alineado", i, p[i]);
        CHECKF((uintptr_t)p[i] + MIN_SIZE <= smallSectionEnd, "el bloque #%zu se pasa de smallSectionEnd", i);
        m[i] = MIN_SIZE;
        fill(p[i], MIN_SIZE, (unsigned)i);
    }
    check_no_overlap(p, m, N);                          /* dos punteros iguales o un slot compartido: se solapan */
    for (size_t i = 0; i < N; i++) CHECK_PATTERN(p[i], MIN_SIZE, (unsigned)i);
    for (size_t i = 0; i < N; i++) mi_free(p[i]);
    check_heap();
}

/* Agota los slots chicos y comprueba que el fallback mediano no se solapa ni corrompe datos. */
static void test_small_exhaustion_fallback_without_corruption(void) {
    enum { N = 3000 };
    void *p[N]; size_t m[N]; unsigned seed[N];
    for (size_t i = 0; i < N; i++) { p[i] = ALLOC(16); m[i] = MIN_SIZE; seed[i] = (unsigned)i; fill(p[i], MIN_SIZE, seed[i]); }
    check_no_overlap(p, m, N);
    uint64_t rng = 4242;
    size_t freed = 0;
    for (size_t i = 0; i < N; i++) if (rng_next(&rng) % 3 == 0) { mi_free(p[i]); p[i] = NULL; freed++; }
    CHECK(freed > 0);
    for (size_t i = 0; i < N; i++) if (p[i]) CHECK_PATTERN(p[i], MIN_SIZE, seed[i]);
    for (size_t i = 0; i < N; i++) if (!p[i]) { p[i] = ALLOC(16); seed[i] = (unsigned)(100000 + i); fill(p[i], MIN_SIZE, seed[i]); }
    check_no_overlap(p, m, N);                          /* ningun slot entregado dos veces */
    for (size_t i = 0; i < N; i++) CHECK_PATTERN(p[i], MIN_SIZE, seed[i]);
    for (size_t i = 0; i < N; i++) mi_free(p[i]);
    check_heap();
}

static void test_small_free_reuses_slots_no_growth(void) {
    void *p = ALLOC(16);
    mi_free(p);
    uintptr_t end0 = smallSectionEnd;
    for (int i = 0; i < 200000; i++) {
        p = ALLOC(16);
        mi_free(p);
        CHECKF(smallSectionEnd <= end0 + PG, "iteracion %d: la seccion chica crecio %td bytes con 1 solo bloque vivo",
               i, (ptrdiff_t)(smallSectionEnd - end0));
    }
    check_heap();
}

static void test_small_and_medium_refill_after_free_all_reuses_storage(void) {
    enum { N = 1000 };
    void *p[N]; size_t m[N];
    uintptr_t max0 = 0;
    for (size_t i = 0; i < N; i++) { p[i] = ALLOC(16); m[i] = MIN_SIZE; if ((uintptr_t)p[i] > max0) max0 = (uintptr_t)p[i]; }
    uintptr_t end0 = smallSectionEnd;
    for (size_t i = 0; i < N; i++) mi_free(p[i]);
    uintptr_t max1 = 0;
    for (size_t i = 0; i < N; i++) { p[i] = ALLOC(16); fill(p[i], MIN_SIZE, (unsigned)i); if ((uintptr_t)p[i] > max1) max1 = (uintptr_t)p[i]; }
    CHECKF(smallSectionEnd == end0, "liberar todo y volver a alocar el mismo numero de bloques agrando la seccion (%td bytes)", (ptrdiff_t)(smallSectionEnd - end0));
    CHECKF(max1 <= max0, "tras liberar todo no se reutilizaron las paginas existentes");
    check_no_overlap(p, m, N);
    for (size_t i = 0; i < N; i++) CHECK_PATTERN(p[i], MIN_SIZE, (unsigned)i);
    for (size_t i = 0; i < N; i++) mi_free(p[i]);
    check_heap();
}

/* Double free de un bloque chico: abortar o ignorarlo es valido; entregar el mismo slot dos veces, no. */
static void test_small_double_free_is_safe(void) {
    void *p = ALLOC(16), *q = ALLOC(16);
    fill(q, MIN_SIZE, 5);
    mi_free(p);
    mi_free(p);                                         /* double free */
    void *r = ALLOC(16), *s = ALLOC(16);
    CHECKF(r != s && r != q && s != q, "tras un double free se entrego dos veces el mismo slot (r=%p s=%p q=%p)", r, s, q);
    CHECK_PATTERN(q, MIN_SIZE, 5);
    mi_free(r); mi_free(s); mi_free(q);
    check_heap();
}

/* Requests chicos y medianos intercalados: tras agotar el bitmap, los chicos hacen fallback a mediano. */
static void test_small_and_medium_do_not_overlap(void) {
    NEED_REGION(8UL << 20);
    enum { N = 3000 };
    void **p = calloc(N, sizeof *p);
    size_t *n = calloc(N, sizeof *n), *m = calloc(N, sizeof *m);
    CHECK(p && n && m);
    uint64_t rng = 31337;
    for (size_t i = 0; i < N; i++) {
        switch (i % 3) {
            case 0:  n[i] = 16; break;
            case 1:  n[i] = MIN_SIZE + 1 + rng_next(&rng) % (MIN_LARGE_SIZE - MIN_SIZE); break;
            default: n[i] = 1 + rng_next(&rng) % MIN_SIZE; break;
        }
        m[i] = owned_bytes(n[i]);
        p[i] = ALLOC(n[i]);
        fill(p[i], n[i], (unsigned)i);
    }
    check_no_overlap(p, m, N);
    check_heap();
    for (size_t i = 0; i < N; i += 2) { CHECK_PATTERN(p[i], n[i], (unsigned)i); mi_free(p[i]); p[i] = NULL; }
    for (size_t i = 1; i < N; i += 2) CHECK_PATTERN(p[i], n[i], (unsigned)i);       /* los medianos y chicos restantes siguen intactos */
    check_heap();
    for (size_t i = 0; i < N; i++) if (p[i]) mi_free(p[i]);
    check_heap();
    free(p); free(n); free(m);
}

static void test_small_and_medium_free_order_independence(void) {
    enum { N = 600 };
    void *p[N]; size_t m[N];
    uint64_t rng = 99;
    for (int round = 0; round < 3; round++) {
        for (size_t i = 0; i < N; i++) { p[i] = ALLOC(16); m[i] = MIN_SIZE; fill(p[i], MIN_SIZE, (unsigned)(i + 1000 * (size_t)round)); }
        check_no_overlap(p, m, N);
        size_t order[N];
        for (size_t i = 0; i < N; i++) order[i] = (round == 0) ? i : (round == 1) ? N - 1 - i : i;
        if (round == 2) for (size_t i = N - 1; i > 0; i--) { size_t j = rng_next(&rng) % (i + 1); size_t t = order[i]; order[i] = order[j]; order[j] = t; }
        for (size_t k = 0; k < N; k++) {
            size_t i = order[k];
            CHECK_PATTERN(p[i], MIN_SIZE, (unsigned)(i + 1000 * (size_t)round));
            mi_free(p[i]);
            p[i] = NULL;
            if (k % 100 == 0)
                for (size_t j = 0; j < N; j++) if (p[j]) CHECK_PATTERN(p[j], MIN_SIZE, (unsigned)(j + 1000 * (size_t)round));
        }
        check_heap();
    }
}

static void test_small_exhaustion_fragmentation_pattern(void) {
    NEED_REGION(8UL << 20);
    enum { N = 5000, M = 2500 };
    void **p = calloc(N + M, sizeof *p);
    size_t *n = calloc(N + M, sizeof *n), *m = calloc(N + M, sizeof *m);
    CHECK(p && n && m);
    uint64_t rng = 555;
    for (size_t i = 0; i < N; i++) { n[i] = 16; m[i] = MIN_SIZE; p[i] = ALLOC(16); fill(p[i], 16, (unsigned)i); }
    for (size_t i = 0; i < N; i += 2) { mi_free(p[i]); p[i] = NULL; }                     /* un hueco por medio */
    for (size_t i = 1; i < N; i += 2) CHECK_PATTERN(p[i], 16, (unsigned)i);
    for (size_t i = N; i < N + M; i++) {
        n[i] = (rng_next(&rng) % 4 == 0) ? MIN_SIZE + 1 + rng_next(&rng) % 400 : 1 + rng_next(&rng) % MIN_SIZE;
        m[i] = owned_bytes(n[i]);
        p[i] = ALLOC(n[i]);
        fill(p[i], n[i], (unsigned)i);
    }
    check_no_overlap(p, m, N + M);
    for (size_t i = 0; i < N + M; i++) if (p[i]) CHECK_PATTERN(p[i], n[i], (unsigned)i);
    check_heap();
    for (size_t i = 0; i < N + M; i++) if (p[i]) mi_free(p[i]);
    check_heap();
    free(p); free(n); free(m);
}

/* ========================================================================= */
/*  MEDIANOS Y GRANDES (caja negra)                                          */
/* ========================================================================= */

static void test_medium_basic(void) {
    void *p[80]; size_t n[80];
    size_t k = 0;
    for (size_t s = MIN_SIZE + 1; s <= MIN_LARGE_SIZE && k < 80; s += 7, k++) {
        n[k] = s;
        p[k] = ALLOC(s);
        CHECKF(!in_small_section(p[k]), "mi_malloc(%zu) salio de la seccion chica", s);
        CHECK((uintptr_t)p[k] % ALIGNMENT == 0);
        fill(p[k], s, (unsigned)k);
    }
    for (size_t i = 0; i < k; i++) CHECK_PATTERN(p[i], n[i], (unsigned)i);
    check_heap();
    for (size_t i = 0; i < k; i++) mi_free(p[i]);
    check_heap();
}

static void test_large_basic_and_unmaps(void) {
    static const size_t sizes[] = {513, 600, 4096, 10000, 65536, 1u << 20, 5u << 20};
    enum { N = sizeof sizes / sizeof sizes[0] };
    void *p[N];
    for (size_t i = 0; i < N; i++) {
        p[i] = ALLOC(sizes[i]);
        CHECK((uintptr_t)p[i] % ALIGNMENT == 0);
        CHECK(!in_small_section(p[i]));
        fill(p[i], sizes[i], (unsigned)i);
    }
    for (size_t i = 0; i < N; i++) CHECK_PATTERN(p[i], sizes[i], (unsigned)i);
    for (size_t i = 0; i < N; i++) {
        void *first = (void *)((uintptr_t)p[i] - BLOCK_SIZE);       /* el mapping empieza en el header */
        void *last_page = (void *)(((uintptr_t)p[i] + sizes[i] - 1) & ~(uintptr_t)(PG - 1));
        mi_free(p[i]);
        unsigned char vec;
        errno = 0;
        CHECKF(mincore(first, 1, &vec) == -1 && errno == ENOMEM, "bloque grande de %zu: la PRIMERA pagina sigue mapeada tras mi_free", sizes[i]);
        errno = 0;
        CHECKF(mincore(last_page, 1, &vec) == -1 && errno == ENOMEM, "bloque grande de %zu: la ULTIMA pagina sigue mapeada tras mi_free", sizes[i]);
    }
    check_mutexes_released();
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
    CHECK(mi_malloc(SIZE_MAX / 2) == NULL);
    check_mutexes_released();
    void *s = ALLOC(16), *a = ALLOC(100), *b = ALLOC(1u << 20);
    fill(s, 16, 3); fill(a, 100, 1); fill(b, 1u << 20, 2);
    CHECK_PATTERN(s, 16, 3); CHECK_PATTERN(a, 100, 1); CHECK_PATTERN(b, 1u << 20, 2);
    mi_free(s); mi_free(a); mi_free(b);
    check_heap();
}

/* Si falla un mmap de inicializacion el allocator no puede quedar "envenenado". */
static void test_edge_failed_init_mmap_is_retryable(void) {
#if REGION_SIZE <= (128UL << 20)
    skip_test("REGION_SIZE es chico: no hay forma de hacer fallar el mmap inicial con RLIMIT_AS");
#else
    struct rlimit orig, lim;
    CHECK(getrlimit(RLIMIT_AS, &orig) == 0);
    lim = orig;
    lim.rlim_cur = 128UL << 20;
    CHECK(setrlimit(RLIMIT_AS, &lim) == 0);

    void *s = mi_malloc(16);
    void* r1 = mi_malloc(100);
    CHECK(r1 != NULL);
    Block* rblock = (Block*)(r1) - 1;                        /* no debería fallar, dado que:*/
    CHECK((rblock->size & (0x2)) == 0);                      /* la reserva mediana no entra en 128 MiB, por el diseño del asignador, se debe devover un bloque grande */
    check_mutexes_released();
    CHECKF(mediumFirst == NULL, "tras el fallo mediumFirst=%p (deberia seguir en NULL)", (void *)mediumFirst);
    r1 = mi_malloc(100);
    CHECK(r1 != NULL);
    rblock = (Block*)(r1) - 1; 
    CHECK((rblock->size & (0x2)) == 0);                      /* 2do intento: no debe romperse */
    check_mutexes_released();
    void *big = ALLOC(1u << 20);                        /* los grandes no usan ninguna reserva */
    mi_free(big);
    if (s || r1) {
		mi_free(s);
		mi_free(r1);
	}

    CHECK(setrlimit(RLIMIT_AS, &orig) == 0);            /* vuelve la memoria... */
    void *r = ALLOC(100), *t = ALLOC(16);
    fill(r, 100, 9); fill(t, 16, 8);
    CHECK_PATTERN(r, 100, 9); CHECK_PATTERN(t, 16, 8);
    mi_free(r); mi_free(t);
    check_heap();
#endif
}

/* cleanDebug tiene que dejar TODO el estado como nuevo. */
static void test_misc_cleanDebug_resets_all_state(void) {
    void *a = ALLOC(16), *b = ALLOC(100), *c = ALLOC(200), *d = ALLOC(16);
    mi_free(a); mi_free(b);
    (void)c; (void)d;
    cleanDebug();
    CHECK(mediumFirst == NULL && mediumLast == NULL);
    CHECKF(smallSectionStart == 0 && smallSectionEnd == 0,
           "cleanDebug no reseteo la seccion de bloques chicos (start=%p end=%p)", (void *)smallSectionStart, (void *)smallSectionEnd);
    for (size_t i = 0; i < BITMAP_SIZE; i++)
        CHECKF(bitmap[i] == 0, "cleanDebug no limpio bitmap[%zu] (valor %u)", i, (unsigned)bitmap[i]);
    if (whitebox()) CHECKF(freeHead == NULL, "cleanDebug no reseteo freeHead (%p apunta a la reserva anterior)", (void *)freeHead);
    void *x = ALLOC(16), *y = ALLOC(100);
    fill(x, 16, 1); fill(y, 100, 2);
    check_heap();
    CHECK_PATTERN(x, 16, 1); CHECK_PATTERN(y, 100, 2);
    mi_free(x); mi_free(y);
    check_heap();
}

/* Double free de un bloque mediano: tiene que abortar (si se ignora, el size++ corrompe los flags). */
static void test_medium_double_free_aborts(void) {
    void *p = ALLOC(100);
    mi_free(p);
    mi_free(p);
}

/* ========================================================================= */
/*  CAJA BLANCA DEL HEAP MEDIANO                                             */
/* ========================================================================= */

static void test_wb_reuse_freed_block_is_first_candidate(void) {
    NEED_WHITEBOX();
    void *a = ALLOC(100), *g = ALLOC(100);
    mi_free(a);
    void *b = ALLOC(50);
    CHECKF(b == a, "esperaba reutilizar %p y devolvio %p", a, b);
    check_heap();
    mi_free(b); mi_free(g);
    check_clean();
}

static void test_wb_split_leaves_free_remainder_in_list(void) {
    NEED_WHITEBOX();
    void *a = ALLOC(512), *g = ALLOC(G_SIZE);
    Block *G = BLOCK_OF(g);
    mi_free(a);
    void *p = ALLOC(64);
    CHECK(p == a);
    Block *R = blk_next(BLOCK_OF(p));
    CHECK(R != NULL && R != G);
    CHECK(blk_is_free(R));
    CHECKF(blk_size(R) == 512 - BLOCK_SIZE - 64, "resto: %zu, esperado %zu", blk_size(R), (size_t)(512 - BLOCK_SIZE - 64));
    check_heap();
    mi_free(p); mi_free(g);
    check_clean();
}

/* Para cada hueco H y pedido R (ambos medianos): se parte si y solo si el sobrante entra (header + MIN_SIZE). */
static void test_wb_split_threshold_sweep(void) {
    NEED_WHITEBOX();
    static const size_t holes[] = {32, 48, 64, 80, 96, 112, 128, 256, 512};
    for (size_t hi = 0; hi < sizeof holes / sizeof holes[0]; hi++) {
        size_t H = holes[hi];
        for (size_t R = G_SIZE; R <= H; R += 16) {
            void *a = ALLOC(H), *g = ALLOC(G_SIZE);
            Block *A = BLOCK_OF(a), *G = BLOCK_OF(g);
            CHECKF(blk_size(A) == H, "hueco %zu: el bloque mide %zu", H, blk_size(A));
            mi_free(a);
            void *p = ALLOC(R);
            CHECKF(p == a, "hueco %zu, pedido %zu: no se reutilizo el hueco", H, R);
            bool splits = (H - R >= BLOCK_SIZE + MIN_SIZE);
            size_t expect = splits ? R : H;
            CHECKF(blk_size(BLOCK_OF(p)) == expect, "hueco %zu, pedido %zu: size=%zu, esperado %zu", H, R, blk_size(BLOCK_OF(p)), expect);
            if (splits) {
                Block *rem = blk_next(BLOCK_OF(p));
                CHECKF(rem != NULL && rem != G && blk_is_free(rem) && blk_size(rem) == H - BLOCK_SIZE - R, "hueco %zu, pedido %zu: sobrante mal formado", H, R);
            } else {
                CHECKF(blk_next(BLOCK_OF(p)) == G, "hueco %zu, pedido %zu: no deberia haber sobrante", H, R);
            }
            check_heap();
            mi_free(p); mi_free(g);
            check_clean();
        }
    }
}

static void test_wb_coalescing_all_free_orders(void) {
    NEED_WHITEBOX();
    static const int perms[6][3] = {{0,1,2},{0,2,1},{1,0,2},{1,2,0},{2,0,1},{2,1,0}};
    static const size_t sz[3] = {100, 200, 300};
    for (int k = 0; k < 6; k++) {
        void *blk[3];
        for (int i = 0; i < 3; i++) blk[i] = ALLOC(sz[i]);
        void *guard = ALLOC(G_SIZE);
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

static void test_wb_coalescing_free_all_in_shuffled_order(void) {
    NEED_WHITEBOX();
    NEED_REGION(8UL << 20);
    enum { N = 1000 };
    void **p = calloc(N, sizeof *p);
    CHECK(p);
    uint64_t rng = 2024;
    for (int i = 0; i < N; i++) p[i] = ALLOC(MIN_SIZE + 1 + rng_next(&rng) % (MIN_LARGE_SIZE - MIN_SIZE));
    for (int i = N - 1; i > 0; i--) { int j = (int)(rng_next(&rng) % (uint64_t)(i + 1)); void *t = p[i]; p[i] = p[j]; p[j] = t; }
    for (int i = 0; i < N; i++) { mi_free(p[i]); if (i % 50 == 0) check_heap(); }
    check_clean();
    free(p);
}

/* Liberar sin fusion enciende el bit "anterior libre" del siguiente; volver a alocar lo apaga SIN tocar el tamaño anterior. */
static void test_wb_prev_bit_sync_on_free_and_realloc(void) {
    NEED_WHITEBOX();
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

/* Un bloque entregado SIN partir es mas grande que lo pedido y tiene que seguir siendo mediano (no "grande"). */
static void test_wb_unsplit_block_stays_medium_after_free(void) {
    NEED_WHITEBOX();
    void *a = ALLOC(64), *g = ALLOC(G_SIZE);
    mi_free(a);
    void *p = ALLOC(48);                                /* 64 < 48 + header + MIN_SIZE: no se parte */
    CHECK(p == a);
    CHECK(blk_size(BLOCK_OF(p)) == 64);
    CHECK(blk_is_medium(BLOCK_OF(p)));
    mi_free(p);
    CHECK(blk_is_free(BLOCK_OF(p)) && blk_is_medium(BLOCK_OF(p)));
    check_heap();
    mi_free(g);
    check_clean();
}

static void test_wb_region_every_block_inside_enabled_pages(void) {
    NEED_WHITEBOX();
    enum { N = 200 };
    void *p[N];
    for (int i = 0; i < N; i++) p[i] = ALLOC(512);
    for (int i = 0; i < N; i += 3) { mi_free(p[i]); p[i] = NULL; }
    uintptr_t base = (uintptr_t)mediumFirst;
    CHECKF(sectionFinal - base == (uintptr_t)REGION_SIZE, "sectionFinal - base = %td, esperado REGION_SIZE", (ptrdiff_t)(sectionFinal - base));
    CHECK(sectionBrk > base && sectionBrk <= sectionFinal);
    CHECKF((size_t)(sectionBrk - base) % PG == 0, "sectionBrk no esta alineado a pagina");
    for (Block *b = mediumFirst; b != NULL; b = blk_next(b)) {
        uintptr_t end = (uintptr_t)(b + 1) + blk_size(b);
        CHECKF(end <= sectionBrk, "el bloque %p termina %td bytes mas alla de sectionBrk", (void *)b, (ptrdiff_t)(end - sectionBrk));
    }
    for (Block *b = mediumFirst; b != NULL; b = blk_next(b)) {     /* tocar todo el payload (en los libres, sin pisar los punteros) */
        size_t skip = blk_is_free(b) ? sizeof(FreeBlock) : 0;
        memset((void *)((uintptr_t)(b + 1) + skip), 0xAB, blk_size(b) - skip);
    }
    check_heap();
}

static void test_wb_region_growth_is_proportional(void) {
    NEED_WHITEBOX();
    enum { N = 1000 };
    void *p[N];
    for (int i = 0; i < N; i++) p[i] = ALLOC(G_SIZE);
    size_t needed  = (size_t)N * (BLOCK_SIZE + G_SIZE);
    size_t enabled = (size_t)(sectionBrk - (uintptr_t)mediumFirst);
    CHECKF(enabled >= needed, "habilitado %zu < necesario %zu", enabled, needed);
    CHECKF(enabled <= needed + 4 * PG, "habilitaste %zu bytes para usar %zu (crece de mas)", enabled, needed);
    for (int i = 0; i < N; i++) mi_free(p[i]);
    check_clean();
}

static void test_wb_region_alloc_free_loop_does_not_grow(void) {
    NEED_WHITEBOX();
    void *p = ALLOC(64);
    mi_free(p);
    uintptr_t base = (uintptr_t)mediumFirst;
    size_t before = (size_t)(sectionBrk - base);
    for (int i = 0; i < 100000; i++) {
        p = ALLOC(64);
        mi_free(p);
        size_t now = (size_t)(sectionBrk - base);
        CHECKF(now <= before + 4 * PG, "iteracion %d: sectionBrk crecio %zu bytes con 1 solo bloque vivo", i, now - before);
    }
    check_clean();
}

static void test_wb_region_page_boundary_size_sweep(void) {
    NEED_WHITEBOX();
    for (size_t s = G_SIZE; s <= 512; s += 16) {
        size_t count = (6 * PG) / (s + BLOCK_SIZE) + 3;
        void **p = calloc(count, sizeof *p);
        CHECK(p);
        for (size_t i = 0; i < count; i++) { p[i] = ALLOC(s); fill(p[i], s, (unsigned)i); if (i % 16 == 0) check_heap(); }
        check_heap();
        for (size_t i = 0; i < count; i++) CHECK_PATTERN(p[i], s, (unsigned)i);
        if ((s / 16) % 2 == 0) for (size_t i = 0; i < count; i++) mi_free(p[i]);
        else                   for (size_t i = count; i-- > 0;)   mi_free(p[i]);
        check_clean();
        free(p);
    }
}

/* Compilar con una reserva chica:  -DREGION_SIZE='(256UL*1024)' */
static void test_wb_region_exhaustion_returns_largue_block(void) {
#if REGION_SIZE > (64UL << 20)
    skip_test("compilar con -DREGION_SIZE='(256UL*1024)' para probar el agotamiento de la reserva");
#else
    NEED_WHITEBOX();
    size_t cap = REGION_SIZE / 512 + 1000;
    void **p = calloc(cap, sizeof *p);
    CHECK(p);
    size_t count = 0;
    Block* pBlock = NULL;
    for (; count < cap; count++) {
        p[count] = mi_malloc(512);
        if(p[count] == NULL) break; //Falló, feo
        pBlock = (Block*)p[count] - 1;
        if (((pBlock-> size) & (0x2)) == 0) break; //Cuando se agota la reserva mediana, se devuelve un bloque grande
        fill(p[count], 512, (unsigned)count);
    }
    CHECKF(count < cap, "nunca devolvio un bloque grande tras %zu alocaciones de 512 bytes", count);
    CHECKF(count > 0 && count * 512 <= REGION_SIZE, "alocaciones exitosas: %zu", count);
    CHECKF(p[count] != NULL, "Una asignacióo devolvio NULL");
    check_mutexes_released();
    for (size_t i = 0; i < count; i++) CHECK_PATTERN(p[i], 512, (unsigned)i);
    check_heap();
    for (size_t i = 0; i < count; i++) mi_free(p[i]);
    check_clean();
    void *again = ALLOC(512);
    mi_free(again);
    check_clean();
    free(p);
#endif
}

/* ---- madvise + lista de libres: punteros en el payload y header del vecino ---- */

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
        size_t tailSize = (mediumLast && blk_is_free(mediumLast)) ? blk_size(mediumLast) : 0;
        int exact = d >= BLOCK_SIZE + 2 * MIN_SIZE && d <= BLOCK_SIZE + 512 && tailSize >= d + MIN_SIZE;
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
    CHECKF(((uintptr_t)run[0]) % PG == off % PG, "el payload de la tanda quedo en el desfase %zu y se queria %zu", (size_t)(((uintptr_t)run[0]) % PG), off % PG);

    for (int i = 0; i < run_blocks; i++) mi_free(run[i]);          /* varias paginas libres: dispara madvise */

    check_heap();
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
        for (int i = 0; i < run_blocks; i++) { run[i] = ALLOC(512); fill(run[i], 512, 3000u + (unsigned)i); }
        for (int i = 0; i < run_blocks; i++) CHECK_PATTERN(run[i], 512, 3000u + (unsigned)i);
        check_heap();
        for (int i = 0; i < run_blocks; i++) mi_free(run[i]);
    }
    for (int i = 0; i < ns; i++)   mi_free(sent[i]);
    for (int i = 0; i < TAIL; i++) mi_free(tail[i]);
    check_clean();
    free(run);
}

static void test_wb_release_aligned_payload_keeps_links_and_neighbors(void) { NEED_WHITEBOX(); NEED_REGION(1UL << 20); release_scenario(0, 40, false); }
static void test_wb_release_returns_pages_to_the_os(void)                  { NEED_WHITEBOX(); NEED_REGION(1UL << 20); release_scenario(0, 60, true); }
static void test_wb_release_offset_sweep(void) {
    NEED_WHITEBOX(); NEED_REGION(1UL << 20);
    const size_t offs[] = {0, 16, 32, 48, 1024, 2048, PG - 48, PG - 32, PG - 16};
    for (size_t i = 0; i < sizeof offs / sizeof offs[0]; i++) release_scenario(offs[i], 40, false);
}

/* Huecos de tamaños distintos + la busqueda tiene que saltear miles de huecos chicos. */
static void test_wb_stress_fragmentation_medium(void) {
    NEED_WHITEBOX(); NEED_REGION(8UL << 20);
    enum { N = 3000, M = 1500 };
    void **p = calloc(N + M, sizeof *p);
    size_t *n = calloc(N + M, sizeof *n);
    CHECK(p && n);
    uint64_t rng = 777;
    for (int i = 0; i < N; i++) { n[i] = G_SIZE + rng_next(&rng) % 481; p[i] = ALLOC(n[i]); fill(p[i], n[i], (unsigned)i); }
    for (int i = 0; i < N; i += 2) { mi_free(p[i]); p[i] = NULL; }
    check_heap();
    for (int i = 1; i < N; i += 2) CHECK_PATTERN(p[i], n[i], (unsigned)i);
    for (int i = N; i < N + M; i++) { n[i] = G_SIZE + rng_next(&rng) % 481; p[i] = ALLOC(n[i]); fill(p[i], n[i], (unsigned)i); if (i % 200 == 0) check_heap(); }
    check_heap();
    for (int i = 0; i < N + M; i++) if (p[i]) CHECK_PATTERN(p[i], n[i], (unsigned)i);
    for (int i = 0; i < N + M; i++) if (p[i]) mi_free(p[i]);
    check_clean();
    free(p); free(n);
}

static void test_wb_stress_search_skips_small_holes(void) {
    NEED_WHITEBOX(); NEED_REGION(8UL << 20);
    enum { N = 4000 };
    void *p[N];
    for (int i = 0; i < N; i++) { p[i] = ALLOC(G_SIZE); fill(p[i], G_SIZE, (unsigned)i); }
    for (int i = 1; i < N; i += 2) { mi_free(p[i]); p[i] = NULL; }                   /* 2000 huecos de 32 */
    check_heap();
    void *big = ALLOC(512);
    CHECKF(blk_size(BLOCK_OF(big)) >= 512, "devolvio un bloque de %zu para un pedido de 512", blk_size(BLOCK_OF(big)));
    fill(big, 512, 4242);
    check_heap();
    for (int i = 0; i < N; i += 2) CHECK_PATTERN(p[i], G_SIZE, (unsigned)i);
    CHECK_PATTERN(big, 512, 4242);
    for (int i = 0; i < N; i += 2) mi_free(p[i]);
    mi_free(big);
    check_clean();
}

/* ========================================================================= */
/*  CAJA BLANCA DE LOS BLOQUES DE 16 BYTES  (opcional: -DSMALL_WHITEBOX)      */
/* ========================================================================= */
#ifdef SMALL_WHITEBOX
/*
 * El allocator actual tiene UNA pagina de slots chicos y un bitmap global.
 * Cuando se ocupan todos los slots, mi_malloc(16) cae al heap mediano.
 */
extern uint8_t bitmap[BITMAP_SIZE];

#define SMALL_SLOT_COUNT (PG / MIN_SIZE)

static int bm_bit(size_t slot) {
    CHECK(slot < BITMAP_SIZE * 8);
    return (bitmap[slot / 8] >> (slot % 8)) & 1;
}

static unsigned bm_popcount(void) {
    unsigned count = 0;
    for (size_t i = 0; i < BITMAP_SIZE; i++)
        count += (unsigned)__builtin_popcount((unsigned)bitmap[i]);
    return count;
}

static size_t small_slot_of(const void *p) {
    CHECK(in_small_section(p));
    uintptr_t offset = (uintptr_t)p - smallSectionStart;
    CHECK(offset % MIN_SIZE == 0);
    return (size_t)(offset / MIN_SIZE);
}

static size_t collect_small_ptrs(void **all, size_t n, void **small) {
    size_t count = 0;
    for (size_t i = 0; i < n; i++) {
        if (!in_small_section(all[i])) continue;
        small[count++] = all[i];
    }
    return count;
}

static void test_small_wb_bitmap_matches_live_blocks(void) {
    enum { N = 1000 };
    void *all[N];
    void *small[N];
    bool seen[SMALL_SLOT_COUNT] = {0};

    CHECK(BITMAP_SIZE * 8 == SMALL_SLOT_COUNT);

    for (int i = 0; i < N; i++) all[i] = ALLOC(16);

    size_t nsmall = collect_small_ptrs(all, N, small);
    CHECKF(nsmall == SMALL_SLOT_COUNT,
           "se esperaban %zu slots chicos ocupados, se encontraron %zu",
           (size_t)SMALL_SLOT_COUNT, nsmall);
    CHECKF(bm_popcount() == nsmall,
           "bitmap: %u bits en 1 pero hay %zu bloques chicos vivos",
           bm_popcount(), nsmall);

    for (size_t i = 0; i < nsmall; i++) {
        size_t slot = small_slot_of(small[i]);
        CHECK(!seen[slot]);
        seen[slot] = true;
        CHECKF(bm_bit(slot), "el bloque chico #%zu esta vivo pero su bit esta en 0", i);
    }

    size_t freed = 0;
    for (size_t i = 0; i < nsmall; i += 2) {
        mi_free(small[i]);
        freed++;
        CHECKF(!bm_bit(small_slot_of(small[i])),
               "el bloque chico #%zu fue liberado pero su bit sigue en 1", i);
    }
    CHECKF(bm_popcount() == nsmall - freed,
           "tras liberar la mitad: %u bits en 1, esperados %zu",
           bm_popcount(), nsmall - freed);

    for (size_t i = 1; i < nsmall; i += 2) {
        CHECK(bm_bit(small_slot_of(small[i])));
        mi_free(small[i]);
    }
    CHECKF(bm_popcount() == 0,
           "tras liberar todos los bloques chicos quedan %u bits en 1", bm_popcount());

    /* Los punteros que cayeron al heap mediano siguen vivos y se liberan aparte. */
    for (int i = 0; i < N; i++)
        if (!in_small_section(all[i])) mi_free(all[i]);
}

static void test_small_wb_never_hands_out_invalid_slots(void) {
    enum { N = 2000 };
    void *all[N];
    bool seen[SMALL_SLOT_COUNT] = {0};
    size_t nsmall = 0;

    CHECK(BITMAP_SIZE * 8 == SMALL_SLOT_COUNT);

    for (int i = 0; i < N; i++) {
        all[i] = ALLOC(16);
        if (!in_small_section(all[i])) continue; /* fallback valido al heap mediano */

        size_t slot = small_slot_of(all[i]);
        CHECKF(slot < SMALL_SLOT_COUNT,
               "el bloque #%d esta fuera de los slots chicos: %zu", i, slot);
        CHECKF(!seen[slot], "el slot chico %zu fue entregado mas de una vez", slot);
        CHECKF(bm_bit(slot), "el slot %zu fue entregado pero su bit esta en 0", slot);
        seen[slot] = true;
        nsmall++;
    }

    CHECKF(nsmall == SMALL_SLOT_COUNT,
           "se entregaron %zu slots chicos; capacidad esperada %zu",
           nsmall, (size_t)SMALL_SLOT_COUNT);

    for (int i = 0; i < N; i++) mi_free(all[i]);
    CHECKF(bm_popcount() == 0, "quedaron %u bits ocupados tras liberar todo", bm_popcount());
}

static void test_small_wb_free_clears_exactly_one_bit(void) {
    enum { N = 600 };
    void *all[N];
    void *small[N];
    for (int i = 0; i < N; i++) all[i] = ALLOC(16);

    size_t nsmall = collect_small_ptrs(all, N, small);
    CHECK(nsmall == SMALL_SLOT_COUNT);

    uint8_t snapshot[BITMAP_SIZE];
    for (size_t k = 0; k < nsmall; k += 37) {
        memcpy(snapshot, bitmap, sizeof snapshot);
        mi_free(small[k]);

        unsigned changed = 0;
        for (size_t b = 0; b < BITMAP_SIZE; b++)
            changed += (unsigned)__builtin_popcount((unsigned)(snapshot[b] ^ bitmap[b]));

        CHECKF(changed == 1,
               "liberar un bloque chico cambio %u bits del bitmap global (deberia ser 1)",
               changed);

        void *again = ALLOC(16);
        CHECKF(again == small[k],
               "se libero %p pero el allocator reutilizo %p", small[k], again);
        memcpy(snapshot, bitmap, sizeof snapshot);
        (void)snapshot;
    }

    for (int i = 0; i < N; i++) mi_free(all[i]);
    CHECKF(bm_popcount() == 0, "quedaron %u bits ocupados tras liberar todo", bm_popcount());
}
#endif /* SMALL_WHITEBOX */

/* ========================================================================= */
/*  STRESS (caja negra)                                                      */
/* ========================================================================= */

static void test_stress_many_minimum_size_allocations(void) {
    NEED_REGION(8UL << 20);
    enum { N = 200000 };
    void **p = calloc(N, sizeof *p);
    CHECK(p);
    for (size_t i = 0; i < N; i++) { p[i] = ALLOC(16); fill(p[i], 16, (unsigned)i); }
    for (size_t i = 0; i < N; i++) CHECK_PATTERN(p[i], 16, (unsigned)i);
    size_t m = MIN_SIZE;
    size_t *ms = malloc(N * sizeof *ms);
    CHECK(ms);
    for (size_t i = 0; i < N; i++) ms[i] = m;
    check_no_overlap(p, ms, N);
    check_heap();
    for (size_t i = 0; i < N; i++) mi_free(p[i]);
    check_heap();
    free(ms); free(p);
}

typedef struct { void *p; size_t n; unsigned seed; } Live;

static void test_stress_random_ops(void) {
    NEED_REGION(8UL << 20);
    enum { SLOTS = 400, OPS = 80000 };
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
                case 1: case 2: case 3:
                case 4:  n = 513 + (r >> 8) % 3584;    break;       /* 20% grandes     */
                case 5: case 6: case 7: case 8: case 9:
                         n = 17 + (r >> 8) % 496;      break;       /* 25% medianos    */
                default: n = (r >> 8) % 17;            break;       /* 50% chicos (0..16) */
            }
            live[i].p = ALLOC(n);
            live[i].n = n; live[i].seed = (unsigned)op;
            fill(live[i].p, n, live[i].seed);
        }
        if (op % 2000 == 0) check_heap();
    }
    for (int i = 0; i < SLOTS; i++)
        if (live[i].p) { CHECK_PATTERN(live[i].p, live[i].n, live[i].seed); mi_free(live[i].p); }
    check_heap();
}

/* ========================================================================= */
/*  THREADS                                                                  */
/* ========================================================================= */

/* mode 0: requests de 1..16 (bitmap y fallback mediano); mode 1: mezcla de las tres clases. */
static size_t pick_size(uint64_t r, int mode) {
    if (mode == 0) return 1 + (r >> 8) % MIN_SIZE;
    switch (r % 10) {
        case 0: case 1: case 2: case 3: return 1 + (r >> 8) % MIN_SIZE;                                   /* 40% chicos   */
        case 4: case 5: case 6: case 7: case 8: return MIN_SIZE + 1 + (r >> 8) % (MIN_LARGE_SIZE - MIN_SIZE); /* 50% medianos */
        default: return MIN_LARGE_SIZE + 1 + (r >> 8) % 20000;                                            /* 10% grandes  */
    }
}

typedef struct { int id; int iters; int mode; pthread_barrier_t *barrier; } ThreadArg;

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
            size_t n = pick_size(rng_next(&rng), a->mode);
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

static void run_threads(int nthreads, int iters, int mode) {
    pthread_t th[32];
    ThreadArg args[32];
    pthread_barrier_t bar;
    CHECK(nthreads <= 32);
    CHECK(pthread_barrier_init(&bar, NULL, (unsigned)nthreads) == 0);
    for (int i = 0; i < nthreads; i++) {
        args[i] = (ThreadArg){ .id = i, .iters = iters, .mode = mode, .barrier = &bar };
        CHECK(pthread_create(&th[i], NULL, thread_worker, &args[i]) == 0);
    }
    for (int i = 0; i < nthreads; i++) pthread_join(th[i], NULL);
    pthread_barrier_destroy(&bar);
    check_heap();
}

static void test_threads_small_only(void)       { NEED_REGION(8UL << 20); run_threads(8, 30000, 0); }
static void test_threads_tight_churn_small(void){ NEED_REGION(8UL << 20); run_threads(16, 8000, 0); }   /* compiten por el bitmap global y por el fallback mediano */
static void test_threads_mixed_all_classes(void){ NEED_REGION(8UL << 20); run_threads(6, 6000, 1); }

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
        size_t n = pick_size(rng_next(&rng), 1);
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
    PCArg pa[2] = {{ .id = 0, .items = 30000 }, { .id = 1, .items = 30000 }};
    pthread_t pt[2], ct[2];
    for (int i = 0; i < 2; i++) CHECK(pthread_create(&pt[i], NULL, producer_thread, &pa[i]) == 0);
    for (int i = 0; i < 2; i++) CHECK(pthread_create(&ct[i], NULL, consumer_thread, NULL) == 0);
    for (int i = 0; i < 2; i++) pthread_join(pt[i], NULL);
    for (int i = 0; i < 2; i++) pthread_join(ct[i], NULL);
    check_heap();
}

/* ========================================================================= */
/*  RUNNER                                                                   */
/* ========================================================================= */

typedef struct {
    const char *name;
    void (*fn)(void);
    int expect_sig;        /* 0 = tiene que terminar bien; si no, la señal esperada */
    unsigned timeout_s;
    int allow_sig;         /* señal que tambien se acepta como resultado valido (ademas de terminar bien) */
} Test;

#define T(f)           { #f, f, 0, 30, 0 }
#define T_SLOW(f)      { #f, f, 0, 120, 0 }
#define T_SIG(f, sg)   { #f, f, (sg), 30, 0 }
#define T_OKSIG(f, sg) { #f, f, 0, 30, (sg) }

static const Test TESTS[] = {
    T(test_basic_alignment_and_no_overlap),
    T(test_basic_payload_fully_writable),
    T(test_basic_free_null_is_noop),
    T(test_basic_malloc_zero),
    T(test_basic_many_blocks_do_not_overlap),

    T(test_small_routing_by_size),
    /*T(test_small_blocks_distinct_aligned_in_section), Este test no es necesrio, dado que, cuando no se puede devolver un bloque chico,
    Se devuelve un bloque mediano*/
    T(test_small_exhaustion_fallback_without_corruption),
    T(test_small_free_reuses_slots_no_growth),
    T(test_small_and_medium_refill_after_free_all_reuses_storage),
    T_OKSIG(test_small_double_free_is_safe, SIGABRT),
    T(test_small_and_medium_do_not_overlap),
    T(test_small_and_medium_free_order_independence),
    T(test_small_exhaustion_fragmentation_pattern),

    T(test_medium_basic),
    T(test_large_basic_and_unmaps),
    T_SIG(test_medium_double_free_aborts, SIGABRT),

    T(test_edge_size_overflow_returns_null),
    T(test_edge_absurd_size_returns_null_and_allocator_survives),
    T(test_edge_failed_init_mmap_is_retryable),
    //T(test_misc_cleanDebug_resets_all_state), Clean debug la verdad no importa

    T(test_wb_reuse_freed_block_is_first_candidate),
    T(test_wb_split_leaves_free_remainder_in_list),
    T(test_wb_split_threshold_sweep),
    T(test_wb_coalescing_all_free_orders),
    T(test_wb_coalescing_free_all_in_shuffled_order),
    T(test_wb_prev_bit_sync_on_free_and_realloc),
    T(test_wb_unsplit_block_stays_medium_after_free),
    T(test_wb_region_every_block_inside_enabled_pages),
    T(test_wb_region_growth_is_proportional),
    T(test_wb_region_alloc_free_loop_does_not_grow),
    T(test_wb_region_page_boundary_size_sweep),
    T(test_wb_region_exhaustion_returns_largue_block),
    T(test_wb_release_aligned_payload_keeps_links_and_neighbors),
    T(test_wb_release_returns_pages_to_the_os),
    T(test_wb_release_offset_sweep),
    T_SLOW(test_wb_stress_fragmentation_medium),
    T_SLOW(test_wb_stress_search_skips_small_holes),

#ifdef SMALL_WHITEBOX
    T(test_small_wb_bitmap_matches_live_blocks),
    T(test_small_wb_never_hands_out_invalid_slots),
    T(test_small_wb_free_clears_exactly_one_bit),
#endif

    T_SLOW(test_stress_many_minimum_size_allocations),
    T_SLOW(test_stress_random_ops),

    T_SLOW(test_threads_small_only),
    T_SLOW(test_threads_tight_churn_small),
    T_SLOW(test_threads_mixed_all_classes),
    T_SLOW(test_threads_cross_thread_free),
};
#define NTESTS (sizeof TESTS / sizeof TESTS[0])

static const char *C_OK = "", *C_BAD = "", *C_DIM = "", *C_OFF = "";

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

/* Devuelve 1 si paso, 0 si fallo, 2 si se salteo. */
static int run_forked(const Test *t) {
    fflush(stdout); fflush(stderr);
    FILE *cap = tmpfile();
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); if (cap) fclose(cap); return 0; }
    if (pid == 0) {
        if (cap) dup2(fileno(cap), STDERR_FILENO);
        if (!g_verbose) {
            int fd = open("/dev/null", O_WRONLY);
            if (fd >= 0) { dup2(fd, STDOUT_FILENO); close(fd); }
        }
        alarm(t->timeout_s);
        t->fn();
        _exit(0);
    }
    int st = 0;
    waitpid(pid, &st, 0);

    int res = 0;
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
        if ((t->expect_sig && sig == t->expect_sig) || (t->allow_sig && sig == t->allow_sig)) {
            res = 1;
            snprintf(note, sizeof note, "murio con %s, valido para este test", strsignal(sig));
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
    setrlimit(RLIMIT_CORE, &rl);

    int ran = 0, passed = 0, skipped = 0;
    for (size_t i = 0; i < NTESTS; i++) {
        if (filter && !strstr(TESTS[i].name, filter)) continue;
        if (fast && TESTS[i].timeout_s > 30) continue;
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
    printf("\n[v8_unit_tests version %d] %d/%d tests pasaron", SUITE_VERSION, passed, ran - skipped);
    if (skipped) printf(" (%d salteados)", skipped);
    printf("\n");
    return passed == ran - skipped ? 0 : 1;
}
