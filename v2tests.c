#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mimalloc_testing.h"

typedef struct {
    int v1;
    int v2;
} testeo;


/* ============================================================
 * Test utilities by ChatGPT (I'll not test my code because I wrote it)
 * ============================================================ */

static int tests_run = 0;
static int tests_failed = 0;

#define ASSERT(condition, message)                                      \
    do {                                                               \
        tests_run++;                                                   \
        if (!(condition)) {                                           \
            printf("  [FAIL] %s\n", message);                         \
            tests_failed++;                                           \
        } else {                                                       \
            printf("  [ OK ] %s\n", message);                         \
        }                                                              \
    } while (0)


static void test_header(const char *name)
{
    printf("\n========================================\n");
    printf("%s\n", name);
    printf("========================================\n");
}


/* ============================================================
 * Test 1: malloc básico
 * ============================================================ */

static void test_basic_malloc(void)
{
    test_header("1. malloc basico");

    int *p = mi_malloc(sizeof(int));

    ASSERT(p != NULL, "malloc devuelve un puntero valido");

    if (p != NULL) {
        *p = 42;

        ASSERT(*p == 42, "se puede escribir en la memoria");

        mi_free(p);
    }
}


/* ============================================================
 * Test 2: distintos tamaños
 * ============================================================ */

static void test_different_sizes(void)
{
    test_header("2. Distintos tamanos");

    char *a = mi_malloc(1);
    char *b = mi_malloc(10);
    char *c = mi_malloc(100);
    char *d = mi_malloc(1000);

    ASSERT(a != NULL, "malloc(1)");
    ASSERT(b != NULL, "malloc(10)");
    ASSERT(c != NULL, "malloc(100)");
    ASSERT(d != NULL, "malloc(1000)");

    if (a)
        a[0] = 'A';

    if (b)
        memset(b, 'B', 10);

    if (c)
        memset(c, 'C', 100);

    if (d)
        memset(d, 'D', 1000);

    if (a)
        ASSERT(a[0] == 'A', "se puede escribir en malloc(1)");

    if (b)
        ASSERT(b[9] == 'B', "se puede escribir hasta el final de malloc(10)");

    if (c)
        ASSERT(c[99] == 'C', "se puede escribir hasta el final de malloc(100)");

    if (d)
        ASSERT(d[999] == 'D', "se puede escribir hasta el final de malloc(1000)");

    mi_free(a);
    mi_free(b);
    mi_free(c);
    mi_free(d);
}


/* ============================================================
 * Test 3: multiples allocations independientes
 * ============================================================ */

static void test_independent_allocations(void)
{
    test_header("3. Allocaciones independientes");

    int *a = mi_malloc(sizeof(int));
    int *b = mi_malloc(sizeof(int));
    int *c = mi_malloc(sizeof(int));

    ASSERT(a != NULL, "primera allocation");
    ASSERT(b != NULL, "segunda allocation");
    ASSERT(c != NULL, "tercera allocation");

    if (a && b && c) {
        *a = 10;
        *b = 20;
        *c = 30;

        ASSERT(*a == 10, "a mantiene su valor");
        ASSERT(*b == 20, "b mantiene su valor");
        ASSERT(*c == 30, "c mantiene su valor");

        ASSERT(a != b, "a y b tienen direcciones diferentes");
        ASSERT(a != c, "a y c tienen direcciones diferentes");
        ASSERT(b != c, "b y c tienen direcciones diferentes");
    }

    mi_free(a);
    mi_free(b);
    mi_free(c);
}


/* ============================================================
 * Test 4: reutilizacion de bloques
 * ============================================================ */

static void test_reuse(void)
{
    test_header("4. Reutilizacion de bloques");

    int *a = mi_malloc(sizeof(int));

    ASSERT(a != NULL, "primera allocation");

    if (a) {
        *a = 123;

        mi_free(a);

        int *b = mi_malloc(sizeof(int));

        ASSERT(b != NULL, "allocation despues de free");
        ASSERT(b == a, "se reutiliza el bloque liberado");

        if (b)
           // ASSERT(*b == 123, "el bloque reutilizado conserva la memoria anterior");
           //Este test ya no es válido, dado que ahora el payload se usa para guardar los punteros de la lista de bloques libres

        mi_free(b);
    }
}


/* ============================================================
 * Test 5: free de varios bloques
 * ============================================================ */

static void test_multiple_free(void)
{
    test_header("5. Free de multiples bloques");

    int *a = mi_malloc(sizeof(int));
    int *b = mi_malloc(sizeof(int));
    int *c = mi_malloc(sizeof(int));

    ASSERT(a != NULL, "allocation A");
    ASSERT(b != NULL, "allocation B");
    ASSERT(c != NULL, "allocation C");

    if (a)
        *a = 1;

    if (b)
        *b = 2;

    if (c)
        *c = 3;

    mi_free(b);

    int *d = mi_malloc(sizeof(int));

    ASSERT(d != NULL, "allocation despues de liberar bloque intermedio");

    if (d)
        ASSERT(d == b, "se reutiliza el bloque intermedio");

    mi_free(a);
    mi_free(c);
    mi_free(d);
}


/* ============================================================
 * Test 6: reutilizacion de bloques de distintos tamanos
 * ============================================================ */

static void test_size_selection(void)
{
    test_header("6. Seleccion de bloques por tamano");

    char *small = mi_malloc(10);
    char *large = mi_malloc(100);

    ASSERT(small != NULL, "allocation pequena");
    ASSERT(large != NULL, "allocation grande");

    mi_free(small);
    mi_free(large);

    /*
     * Pedimos 10 bytes.
     *
     * El allocator deberia poder reutilizar un bloque
     * suficientemente grande.
     */
    char *new_Block = mi_malloc(10);

    ASSERT(new_Block != NULL, "allocation despues de liberar");

    /*
     * Este test es deliberadamente sencillo.
     *
     * Si tu algoritmo es first-fit, deberia reutilizar
     * el primer bloque libre compatible.
     */
    ASSERT(new_Block == small || new_Block == large,
           "se reutiliza algun bloque libre compatible");

    mi_free(new_Block);
}


/* ============================================================
 * Test 7: estructuras
 * ============================================================ */

static void test_structs(void)
{
    test_header("7. Allocacion de estructuras");

    testeo *a = mi_malloc(sizeof(testeo));
    testeo *b = mi_malloc(sizeof(testeo));

    ASSERT(a != NULL, "estructura A");
    ASSERT(b != NULL, "estructura B");

    if (a) {
        a->v1 = 100;
        a->v2 = 200;
    }

    if (b) {
        b->v1 = 300;
        b->v2 = 400;
    }

    if (a) {
        ASSERT(a->v1 == 100, "A.v1");
        ASSERT(a->v2 == 200, "A.v2");
    }

    if (b) {
        ASSERT(b->v1 == 300, "B.v1");
        ASSERT(b->v2 == 400, "B.v2");
    }

    mi_free(a);
    mi_free(b);
}


/* ============================================================
 * Test 8: muchas allocations
 * ============================================================ */

static void test_many_allocations(void)
{
    test_header("8. Muchas allocations");

    enum { COUNT = 100 };

    int *ptrs[COUNT];

    for (int i = 0; i < COUNT; i++) {
        ptrs[i] = mi_malloc(sizeof(int));

        ASSERT(ptrs[i] != NULL, "allocation");

        if (ptrs[i])
            *ptrs[i] = i;
    }

    for (int i = 0; i < COUNT; i++) {
        if (ptrs[i])
            ASSERT(*ptrs[i] == i, "los bloques conservan sus valores");
    }

    for (int i = 0; i < COUNT; i++)
        mi_free(ptrs[i]);
}


/* ============================================================
 * Test 9: patron de alloc/free
 * ============================================================ */

static void test_fragmentation_pattern(void)
{
    test_header("9. Patron de fragmentacion");

    int *a = mi_malloc(sizeof(int));
    int *b = mi_malloc(sizeof(int));
    int *c = mi_malloc(sizeof(int));
    int *d = mi_malloc(sizeof(int));

    ASSERT(a && b && c && d,
           "se pudieron crear cuatro bloques");

    mi_free(b);
    mi_free(d);

    int *x = mi_malloc(sizeof(int));
    int *y = mi_malloc(sizeof(int));

    ASSERT(x != NULL, "allocation despues de liberar bloques");
    ASSERT(y != NULL, "segunda allocation despues de liberar bloques");

    /*
     * Deberian reutilizar los bloques libres.
     */
    ASSERT(
        (x == b || x == d) &&
        (y == b || y == d) &&
        x != y,
        "no se devuelve dos veces el mismo bloque"
    );

    mi_free(a);
    mi_free(c);
    mi_free(x);
    mi_free(y);
}


/* ============================================================
 * Main
 * ============================================================ */


int main(void)
{
    printf("\n");
    printf("========================================\n");
    printf("       TEST SUITE - MI MALLOC\n");
    printf("========================================\n");

    test_basic_malloc();
    test_different_sizes();
    test_independent_allocations();
    test_reuse();
    test_multiple_free();
    test_size_selection();
    test_structs();
    test_many_allocations();
    test_fragmentation_pattern();

    printf("\n========================================\n");
    printf("RESULTADO\n");
    printf("========================================\n");

    printf("Tests ejecutados: %d\n", tests_run);
    printf("Tests fallidos:   %d\n", tests_failed);

    if (tests_failed == 0) {
        printf("\nTODOS LOS TESTS PASARON\n");
        return 0;
    }

    printf("\nHAY TESTS FALLIDOS\n");
    return 1;
}
