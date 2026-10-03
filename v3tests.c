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
            printf("[ OK ] %s\n", message);                \
        }                                                  \
    } while (0)

unsigned short tests_run = 0;
unsigned short tests_failed = 0;

/*
 * ============================================================
 * COALESCING
 * ============================================================
 */

void test_collapse_two_blocks(void)
{
    printf("\n--- test_collapse_two_blocks ---\n");

    size_t sz_a = align_size(100);
    size_t sz_b = align_size(100);

    void *a = mi_malloc(100);
    void *b = mi_malloc(100);

    block *blockA = (block *)a - 1;

    mi_free(a);
    mi_free(b);

    ASSERT(blockA->free,
           "El bloque fusionado queda libre");

    // NOTA: Si este es el primer test de la suite, prev/next pueden ser NULL.
    // Si vino de otro test, conservará su vecino anterior en la lista.
    ASSERT(blockA->next == NULL,
           "El bloque fusionado no tiene next");

    ASSERT(blockA->size == sz_a + sizeof(block) + sz_b,
           "El tamaño del bloque fusionado es correcto");
}

void test_collapse_next(void)
{
    printf("\n--- test_collapse_next ---\n");

    size_t sz_b = align_size(200);
    size_t sz_c = align_size(300);

    // Ojo: Si el test anterior dejó un bloque libre de ~232 bytes, 
    // malloc(100) lo dividirá.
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

    ASSERT(blockB->size == sz_b + sizeof(block) + sz_c,
           "B+C tiene el tamaño correcto");

    // Limpiamos 'a' para dejar la lista en un único bloque contiguo
    mi_free(a);
}

void test_collapse_previous(void)
{
    printf("\n--- test_collapse_previous ---\n");

    size_t sz_a = align_size(100);
    size_t sz_b = align_size(200);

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

    ASSERT(blockC->prev == blockA,
           "C apunta a A+B mediante prev");

    ASSERT(blockA->size == sz_a + sizeof(block) + sz_b,
           "A+B tiene el tamaño correcto");

    mi_free(c);
}

void test_collapse_three_blocks(void)
{
    printf("\n--- test_collapse_three_blocks ---\n");

    size_t sz_a = align_size(100);
    size_t sz_b = align_size(200);
    size_t sz_c = align_size(300);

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

    ASSERT(blockA->size == sz_a + sizeof(block) + sz_b + sizeof(block) + sz_c,
           "El tamaño final es correcto con struct block y alineación");
}

void test_no_collapse_through_allocated_block(void)
{
    printf("\n--- test_no_collapse_through_allocated_block ---\n");

    size_t sz_a = align_size(100);
    size_t sz_c = align_size(300);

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

    ASSERT(blockA->size == sz_a,
           "A no fue fusionado incorrectamente");

    ASSERT(blockC->size == sz_c,
           "C no fue fusionado incorrectamente");

    mi_free(b);
}

/*
 * ============================================================
 * SPLITTING
 * ============================================================
 */

void test_split_block(void)
{
    printf("\n--- test_split_block ---\n");

    // Para forzar un split limpio sin colisionar con bloques viejos, 
    // pedimos un bloque grande
    void *original = mi_malloc(2000);
    block *originalBlock = (block *)original - 1;

    mi_free(original);

    // Reutiliza e infecta el bloque de 2000 dividiéndolo
    void *small = mi_malloc(100);

    block *smallBlock = (block *)small - 1;
    block *remainingBlock = smallBlock->next;

    ASSERT(smallBlock == originalBlock,
           "Se reutiliza el bloque libre original");

    ASSERT(!smallBlock->free,
           "El bloque reutilizado queda ocupado");

    ASSERT(smallBlock->size == align_size(100),
           "El bloque reutilizado tiene el tamaño alineado (112 o 100 con align)");

    ASSERT(remainingBlock != NULL,
           "Se crea un bloque para el espacio sobrante");

    ASSERT(remainingBlock->free,
           "El bloque sobrante queda libre");

    ASSERT(remainingBlock->prev == smallBlock,
           "El prev del bloque sobrante apunta al bloque usado");

    ASSERT(smallBlock->next == remainingBlock,
           "El bloque usado apunta al bloque sobrante");

    mi_free(small);
}

void test_split_and_reuse(void)
{
    printf("\n--- test_split_and_reuse ---\n");

    void *large = mi_malloc(2000);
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

    mi_free(small);
    mi_free(another);
}

/*
 * ============================================================
 * SPLITTING + COALESCING
 * ============================================================
 */

void test_split_then_collapse(void)
{
    printf("\n--- test_split_then_collapse ---\n");

    void *large = mi_malloc(2000);
    block *largeBlock = (block *)large - 1;
    size_t size_before_split = largeBlock->size;

    mi_free(large);

    void *small = mi_malloc(100);
    block *smallBlock = (block *)small - 1;

    mi_free(small);

    ASSERT(smallBlock->free,
           "El bloque usado vuelve a quedar libre");

    ASSERT(smallBlock->size == size_before_split,
           "Al re-fusionarse recupera el tamaño exacto antes del split");
}

/*
 * ============================================================
 * MAIN
 * ============================================================
 */

/*int main(void)
{
    test_collapse_two_blocks();
    test_collapse_next();
    test_collapse_previous();
    test_collapse_three_blocks();
    test_no_collapse_through_allocated_block();

    test_split_block();
    test_split_and_reuse();

    test_split_then_collapse();

    printf("\n=================================\n");
    printf("Tests ejecutados: %d\n", tests_run);
    printf("Tests fallidos:   %d\n", tests_failed);
    printf("=================================\n");

    return tests_failed != 0;
}*/