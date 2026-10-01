#include <stdio.h>
#include <stdbool.h>
#include <string.h>

#include "./mimalloc.h"


#define ASSERT(condition, message)                         \
    do {                                                   \
        tests_run++;                                       \
        if (!(condition)) {                                \
            printf("[FAIL] %s\n", message);                \
            tests_failed++;                                \
        } else {                                           \
            printf("[ OK ] %s\n", message);               \
        }                                                  \
    } while (0)


int tests_run = 0;
int tests_failed = 0;


/*
 * ============================================================
 * COALESCING
 * ============================================================
 */


/*
 * A -> B
 *
 * Liberamos A y B.
 *
 * Resultado:
 *
 * A
 * |
 * v
 * NULL
 *
 * B deja de ser un bloque independiente.
 */
void test_collapse_two_blocks(void)
{
    printf("\n--- test_collapse_two_blocks ---\n");

    void *a = mi_malloc(100);
    void *b = mi_malloc(100);

    block *blockA = (block *)a - 1;

    mi_free(a);
    mi_free(b);

    ASSERT(blockA->free,
           "El bloque fusionado queda libre");

    ASSERT(blockA->next == NULL,
           "El bloque fusionado no tiene next");

    ASSERT(blockA->prev == NULL,
           "El bloque fusionado no tiene prev");

    ASSERT(blockA->size ==
           100 + sizeof(block) + 100,
           "El tamaño del bloque fusionado es correcto");
}


/*
 * A -> B -> C
 *
 * Liberamos B y C.
 *
 * Resultado:
 *
 * A -> [B + C]
 */
void test_collapse_next(void)
{
    printf("\n--- test_collapse_next ---\n");

    void *a = mi_malloc(100);
    void *b = mi_malloc(200);
    void *c = mi_malloc(300);

    block *blockA = (block *)a - 1;
    block *blockB = (block *)b - 1;

    mi_free(b);
    mi_free(c);

    ASSERT(blockB->free,
           "B+C queda libre");

    ASSERT(blockB->next == NULL,
           "B+C es el último bloque");

    ASSERT(blockB->prev == blockA,
           "B+C conserva a A como prev");

    ASSERT(blockA->next == blockB,
           "A apunta al bloque B+C");

    ASSERT(blockB->size ==
           200 + sizeof(block) + 300,
           "B+C tiene el tamaño correcto");
}


/*
 * A -> B -> C
 *
 * Liberamos A y B.
 *
 * Resultado:
 *
 * [A + B] -> C
 */
void test_collapse_previous(void)
{
    printf("\n--- test_collapse_previous ---\n");

    void *a = mi_malloc(100);
    void *b = mi_malloc(200);
    void *c = mi_malloc(300);

    block *blockA = (block *)a - 1;
    block *blockC = (block *)c - 1;

    mi_free(a);
    mi_free(b);

    ASSERT(blockA->free,
           "A+B queda libre");

    ASSERT(blockA->next == blockC,
           "A+B apunta a C");

    ASSERT(blockA->prev == NULL,
           "A+B no tiene prev");

    ASSERT(blockC->prev == blockA,
           "C apunta a A+B mediante prev");

    ASSERT(blockA->size ==
           100 + sizeof(block) + 200,
           "A+B tiene el tamaño correcto");
}


/*
 * A -> B -> C
 *
 * Liberamos los tres.
 *
 * Resultado:
 *
 * [A + B + C]
 */
void test_collapse_three_blocks(void)
{
    printf("\n--- test_collapse_three_blocks ---\n");

    void *a = mi_malloc(100);
    void *b = mi_malloc(200);
    void *c = mi_malloc(300);

    block *blockA = (block *)a - 1;

    mi_free(a);
    mi_free(b);
    mi_free(c);

    ASSERT(blockA->free,
           "El bloque final queda libre");

    ASSERT(blockA->next == NULL,
           "El bloque final no tiene next");

    ASSERT(blockA->prev == NULL,
           "El bloque final no tiene prev");

    ASSERT(blockA->size ==
           100 +
           sizeof(block) + 200 +
           sizeof(block) + 300,
           "El tamaño final es correcto");
}


/*
 * A -> B -> C
 *
 * Liberamos A y C.
 *
 * B sigue ocupado.
 *
 * Resultado:
 *
 * A(free) -> B(used) -> C(free)
 *
 * A y C NO deben fusionarse.
 */
void test_no_collapse_through_allocated_block(void)
{
    printf("\n--- test_no_collapse_through_allocated_block ---\n");

    void *a = mi_malloc(100);
    void *b = mi_malloc(200);
    void *c = mi_malloc(300);

    block *blockA = (block *)a - 1;
    block *blockB = (block *)b - 1;
    block *blockC = (block *)c - 1;

    mi_free(a);
    mi_free(c);

    ASSERT(blockA->free,
           "A está libre");

    ASSERT(!blockB->free,
           "B sigue ocupado");

    ASSERT(blockC->free,
           "C está libre");

    ASSERT(blockA->next == blockB,
           "A sigue conectado con B");

    ASSERT(blockB->next == blockC,
           "B sigue conectado con C");

    ASSERT(blockA->size == 100,
           "A no fue fusionado incorrectamente");

    ASSERT(blockC->size == 300,
           "C no fue fusionado incorrectamente");
}


/*
 * ============================================================
 * SPLITTING
 * ============================================================
 */


/*
 * Crear un bloque grande, liberarlo y pedir una cantidad menor.
 *
 * Antes:
 *
 * [ FREE 1000 ]
 *
 * Después:
 *
 * [ USED 100 ] -> [ FREE restante ]
 */
void test_split_block(void)
{
    printf("\n--- test_split_block ---\n");

    void *original = mi_malloc(1000);

    block *originalBlock = (block *)original - 1;

    mi_free(original);

    void *small = mi_malloc(100);

    block *smallBlock = (block *)small - 1;
    block *remainingBlock = smallBlock->next;

    ASSERT(smallBlock == originalBlock,
           "Se reutiliza el bloque libre original");

    ASSERT(!smallBlock->free,
           "El bloque reutilizado queda ocupado");

    ASSERT(smallBlock->size == 100,
           "El bloque reutilizado tiene el tamaño solicitado");

    ASSERT(remainingBlock != NULL,
           "Se crea un bloque para el espacio sobrante");

    ASSERT(remainingBlock->free,
           "El bloque sobrante queda libre");

    ASSERT(remainingBlock->prev == smallBlock,
           "El prev del bloque sobrante apunta al bloque usado");

    ASSERT(smallBlock->next == remainingBlock,
           "El bloque usado apunta al bloque sobrante");
}


/*
 * Comprobar que el bloque sobrante realmente puede reutilizarse.
 *
 * Después del primer malloc:
 *
 * [ USED 100 ] -> [ FREE ]
 *
 * El segundo malloc debería reutilizar el bloque libre.
 */
void test_split_and_reuse(void)
{
    printf("\n--- test_split_and_reuse ---\n");

    void *large = mi_malloc(1000);

    block *largeBlock = (block *)large - 1;

    mi_free(large);

    void *small = mi_malloc(100);

    block *smallBlock = (block *)small - 1;
    block *remainingBlock = smallBlock->next;

    void *another = mi_malloc(100);

    block *anotherBlock = (block *)another - 1;

    ASSERT(remainingBlock != NULL,
           "Existe espacio sobrante");

    ASSERT(anotherBlock == remainingBlock,
           "El espacio sobrante fue reutilizado");

    ASSERT(!anotherBlock->free,
           "El bloque reutilizado queda ocupado");
}


/*
 * ============================================================
 * SPLITTING + COALESCING
 * ============================================================
 */


/*
 * Crear un bloque grande.
 *
 * Split:
 *
 * [ A USED ] -> [ B FREE ]
 *
 * Liberar A:
 *
 * [ A FREE + B FREE ]
 *
 * Resultado:
 *
 * [ A+B FREE ]
 */
void test_split_then_collapse(void)
{
    printf("\n--- test_split_then_collapse ---\n");

    void *large = mi_malloc(1000);

    block *largeBlock = (block *)large - 1;

    mi_free(large);

    void *small = mi_malloc(100);

    block *smallBlock = (block *)small - 1;
    block *remainingBlock = smallBlock->next;

    ASSERT(remainingBlock != NULL,
           "El splitting creó un bloque sobrante");

    mi_free(small);

    ASSERT(smallBlock->free,
           "El bloque usado vuelve a quedar libre");

    ASSERT(smallBlock->next == NULL,
           "Los dos bloques fueron fusionados");

    ASSERT(smallBlock->size == 1000,
           "El tamaño vuelve a ser el original");
}


/*
 * ============================================================
 * MAIN
 * ============================================================
 */

int main(void)
{
   
    test_collapse_two_blocks();
    test_collapse_next();
    test_collapse_previous();
    test_collapse_three_blocks();
    test_no_collapse_through_allocated_block();

    /
    test_split_block();
    test_split_and_reuse();

   
    test_split_then_collapse();


    printf("\n=================================\n");
    printf("Tests ejecutados: %d\n", tests_run);
    printf("Tests fallidos:   %d\n", tests_failed);
    printf("=================================\n");

    return tests_failed != 0;
}
