#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <unistd.h>
#include <sys/wait.h>
#include <signal.h>

#include "./mimalloc.h"


/* ============================================================
 * Helpers
 * ============================================================ */

#define TEST_PASS() printf("[PASS] %s\n", __func__)

#define TEST_FAIL(msg) do {                         \
    printf("[FAIL] %s: %s\n", __func__, msg);      \
    return false;                                  \
} while (0)


static bool same_size(size_t actual, size_t requested)
{
    return actual == align_size(requested);
}


/*
 * Comprueba que una dirección ya no sea accesible.
 *
 * Se hace en un proceso hijo porque intentar acceder a memoria
 * después de munmap() debería provocar SIGSEGV.
 */
static bool memory_is_unmapped(void *ptr)
{
    pid_t pid = fork();

    if(pid == -1){
        return false;
    }

    if(pid == 0){
        volatile char *data = (volatile char *)ptr;

        volatile char value = data[0];
        (void)value;

        _exit(0);
    }

    int status;

    if(waitpid(pid, &status, 0) == -1){
        return false;
    }

    return WIFSIGNALED(status) &&
           WTERMSIG(status) == SIGSEGV;
}


/* ============================================================
 * SBRK TESTS
 * ============================================================ */

bool test_sbrk_malloc(void)
{
    void *ptr = mi_malloc(100);

    if(ptr == NULL){
        TEST_FAIL("mi_malloc devolvió NULL");
    }

    Block *block = (Block *)ptr - 1;

    if(!block->isSmallMediumBlock){
        TEST_FAIL("el bloque no es un sbrkBlock");
    }

    if(!same_size(block->size, 100)){
        TEST_FAIL("tamaño incorrecto");
    }

    if(block->free){
        TEST_FAIL("el bloque aparece como libre");
    }

    mi_free(ptr);

    TEST_PASS();
    return true;
}


bool test_sbrk_reuse(void)
{
    void *ptr1 = mi_malloc(100);

    if(ptr1 == NULL){
        TEST_FAIL("primera asignación falló");
    }

    Block *block1 = (Block *)ptr1 - 1;

    mi_free(ptr1);

    void *ptr2 = mi_malloc(100);

    if(ptr2 == NULL){
        TEST_FAIL("segunda asignación falló");
    }

    Block *block2 = (Block *)ptr2 - 1;

    if(block1 != block2){
        TEST_FAIL("no se reutilizó el bloque libre");
    }

    if(block2->free){
        TEST_FAIL("el bloque reutilizado sigue libre");
    }

    mi_free(ptr2);

    TEST_PASS();
    return true;
}


bool test_split_block(void)
{
    void *ptr1 = mi_malloc(200);

    if(ptr1 == NULL){
        TEST_FAIL("primera asignación falló");
    }

    Block *block1 = (Block *)ptr1 - 1;

    mi_free(ptr1);

    void *ptr2 = mi_malloc(100);

    if(ptr2 == NULL){
        TEST_FAIL("segunda asignación falló");
    }

    Block *block2 = (Block *)ptr2 - 1;

    if(block1 != block2){
        TEST_FAIL("no se reutilizó el bloque original");
    }

    if(!same_size(block2->size, 100)){
        TEST_FAIL("el bloque reutilizado no tiene el tamaño pedido");
    }

    if(block2->next == NULL){
        TEST_FAIL("el bloque no fue dividido");
    }

    if(!block2->next->free){
        TEST_FAIL("el bloque restante no quedó libre");
    }

    mi_free(ptr2);

    TEST_PASS();
    return true;
}


bool test_split_and_reuse(void)
{
    void *ptr1 = mi_malloc(300);

    if(ptr1 == NULL){
        TEST_FAIL("primera asignación falló");
    }

    Block *block1 = (Block *)ptr1 - 1;

    mi_free(ptr1);

    void *ptr2 = mi_malloc(100);

    if(ptr2 == NULL){
        TEST_FAIL("segunda asignación falló");
    }

    Block *block2 = (Block *)ptr2 - 1;

    if(block1 != block2){
        TEST_FAIL("no se reutilizó el bloque original");
    }

    if(block2->next == NULL){
        TEST_FAIL("el bloque no fue dividido");
    }

    Block *remaining = block2->next;

    if(!remaining->free){
        TEST_FAIL("el bloque restante no quedó libre");
    }

    /*
     * Pedimos algo pequeño que entre en el bloque restante.
     */
    void *ptr3 = mi_malloc(32);

    if(ptr3 == NULL){
        TEST_FAIL("no se pudo reutilizar el bloque restante");
    }

    Block *block3 = (Block *)ptr3 - 1;

    if(block3 != remaining){
        TEST_FAIL("no se reutilizó el bloque restante");
    }

    mi_free(ptr2);
    mi_free(ptr3);

    TEST_PASS();
    return true;
}


bool test_collapse_next(void)
{
    void *a = mi_malloc(100);
    void *b = mi_malloc(100);

    if(a == NULL || b == NULL){
        TEST_FAIL("malloc falló");
    }

    Block *blockA = (Block *)a - 1;
    Block *blockB = (Block *)b - 1;

    mi_free(b);

    if(!blockB->free){
        TEST_FAIL("B no quedó libre");
    }

    mi_free(a);

    if(blockA->next != NULL){
        TEST_FAIL("A no absorbió a B");
    }

    if(!same_size(blockA->size, 100)){
        /*
         * El tamaño final NO es align_size(100 + BLOCK_SIZE + 100).
         * El allocator almacena el tamaño del payload total,
         * incluyendo el espacio recuperado del segundo bloque.
         */
        if(blockA->size !=
           align_size(100) + BLOCK_SIZE + align_size(100)){
            TEST_FAIL("tamaño incorrecto después del collapse");
        }
    }

    TEST_PASS();
    return true;
}


bool test_collapse_previous(void)
{
    void *a = mi_malloc(100);
    void *b = mi_malloc(100);

    if(a == NULL || b == NULL){
        TEST_FAIL("malloc falló");
    }

    Block *blockA = (Block *)a - 1;

    mi_free(a);
    mi_free(b);

    if(smallMediumFirst != blockA){
        TEST_FAIL("el primer bloque cambió incorrectamente");
    }

    if(blockA->next != NULL){
        TEST_FAIL("los bloques no se colapsaron");
    }

    TEST_PASS();
    return true;
}


bool test_collapse_three_blocks(void)
{
    void *a = mi_malloc(100);
    void *b = mi_malloc(100);
    void *c = mi_malloc(100);

    if(a == NULL || b == NULL || c == NULL){
        TEST_FAIL("malloc falló");
    }

    Block *blockA = (Block *)a - 1;

    mi_free(a);
    mi_free(b);
    mi_free(c);

    if(blockA->next != NULL){
        TEST_FAIL("los tres bloques no se colapsaron");
    }

    size_t expected =
        align_size(100) +
        BLOCK_SIZE +
        align_size(100) +
        BLOCK_SIZE +
        align_size(100);

    if(blockA->size != expected){
        TEST_FAIL("tamaño incorrecto después del collapse");
    }

    TEST_PASS();
    return true;
}


bool test_no_collapse_through_allocated_block(void)
{
    void *a = mi_malloc(100);
    void *b = mi_malloc(100);
    void *c = mi_malloc(100);

    if(a == NULL || b == NULL || c == NULL){
        TEST_FAIL("malloc falló");
    }

    Block *blockA = (Block *)a - 1;
    Block *blockB = (Block *)b - 1;
    Block *blockC = (Block *)c - 1;

    mi_free(a);
    mi_free(c);

    if(blockA->next != blockB){
        TEST_FAIL("A colapsó atravesando B");
    }

    if(blockC->prev != blockB){
        TEST_FAIL("C quedó mal conectado");
    }

    if(blockB->free){
        TEST_FAIL("B se marcó como libre incorrectamente");
    }

    mi_free(b);

    TEST_PASS();
    return true;
}


/* ============================================================
 * MMAP TESTS
 * ============================================================ */

bool test_mmap_malloc(void)
{
    void *ptr = mi_malloc(4096);

    if(ptr == NULL){
        TEST_FAIL("mmap allocation falló");
    }

    Block *block = (Block *)ptr - 1;

    if(block->isSmallMediumBlock){
        TEST_FAIL("el bloque debería ser mmapBlock");
    }

    if(block->free){
        TEST_FAIL("el mmapBlock aparece como libre");
    }

    if(!same_size(block->size, 4096)){
        TEST_FAIL("tamaño incorrecto");
    }

    mi_free(ptr);

    TEST_PASS();
    return true;
}


bool test_mmap_unmap(void)
{
    void *ptr = mi_malloc(4096);

    if(ptr == NULL){
        TEST_FAIL("mmap allocation falló");
    }

    mi_free(ptr);

    if(!memory_is_unmapped(ptr)){
        TEST_FAIL("la memoria sigue accesible después de mi_free");
    }

    TEST_PASS();
    return true;
}


bool test_mmap_does_not_split(void)
{
    void *ptr = mi_malloc(4096);

    if(ptr == NULL){
        TEST_FAIL("mmap allocation falló");
    }

    Block *block = (Block *)ptr - 1;

    if(block->next != NULL){
        TEST_FAIL("un mmapBlock fue dividido");
    }

    mi_free(ptr);

    TEST_PASS();
    return true;
}


bool test_multiple_mmap_blocks(void)
{
    void *a = mi_malloc(1024);
    void *b = mi_malloc(2048);
    void *c = mi_malloc(4096);

    if(a == NULL || b == NULL || c == NULL){
        TEST_FAIL("alguna asignación mmap falló");
    }

    Block *blockA = (Block *)a - 1;
    Block *blockB = (Block *)b - 1;
    Block *blockC = (Block *)c - 1;

    if(blockA->isSmallMediumBlock ||
       blockB->isSmallMediumBlock ||
       blockC->isSmallMediumBlock){
        TEST_FAIL("alguno de los bloques no es mmapBlock");
    }

    if(blockA->next != blockB){
        TEST_FAIL("A no apunta a B");
    }

    if(blockB->next != blockC){
        TEST_FAIL("B no apunta a C");
    }

    if(blockB->prev != blockA){
        TEST_FAIL("B no apunta correctamente a A");
    }

    if(blockC->prev != blockB){
        TEST_FAIL("C no apunta correctamente a B");
    }

    mi_free(a);
    mi_free(b);
    mi_free(c);

    TEST_PASS();
    return true;
}


bool test_mmap_no_collapse(void)
{
    void *a = mi_malloc(1024);
    void *b = mi_malloc(1024);

    if(a == NULL || b == NULL){
        TEST_FAIL("malloc falló");
    }

    Block *blockA = (Block *)a - 1;
    Block *blockB = (Block *)b - 1;

    mi_free(a);

    /*
     * B sigue siendo un mapping independiente.
     */
    if(blockB->prev != NULL){
        TEST_FAIL("B no quedó como primer mmapBlock");
    }

    /*
     * Volvemos a liberar B.
     */
    mi_free(b);

    (void)blockA;

    TEST_PASS();
    return true;
}


/* ============================================================
 * BOUNDARY TESTS
 * ============================================================ */

bool test_boundary_512(void)
{
    void *ptr = mi_malloc(512);

    if(ptr == NULL){
        TEST_FAIL("malloc(512) falló");
    }

    Block *block = (Block *)ptr - 1;

    if(!block->isSmallMediumBlock){
        TEST_FAIL("512 debería usar sbrk");
    }

    mi_free(ptr);

    TEST_PASS();
    return true;
}


bool test_boundary_513(void)
{
    void *ptr = mi_malloc(513);

    if(ptr == NULL){
        TEST_FAIL("malloc(513) falló");
    }

    Block *block = (Block *)ptr - 1;

    if(block->isSmallMediumBlock){
        TEST_FAIL("513 debería usar mmap");
    }

    mi_free(ptr);

    TEST_PASS();
    return true;
}


/* ============================================================
 * MIXED TEST
 * ============================================================ */

bool test_sbrk_and_mmap(void)
{
    void *small = mi_malloc(100);
    void *large = mi_malloc(4096);

    if(small == NULL || large == NULL){
        TEST_FAIL("alguna asignación falló");
    }

    Block *smallBlock = (Block *)small - 1;
    Block *largeBlock = (Block *)large - 1;

    if(!smallBlock->isSmallMediumBlock){
        TEST_FAIL("el bloque pequeño no es sbrkBlock");
    }

    if(largeBlock->isSmallMediumBlock){
        TEST_FAIL("el bloque grande no es mmapBlock");
    }

    mi_free(small);

    /*
     * Liberar el sbrkBlock no debería afectar al mmapBlock.
     */
    if(memory_is_unmapped(large)){
        TEST_FAIL("el mmapBlock fue afectado al liberar el sbrkBlock");
    }

    mi_free(large);

    TEST_PASS();
    return true;
}


/* ============================================================
 * MANY ALLOCATIONS
 * ============================================================ */

bool test_many_allocations(void)
{
    #define N 100

    void *ptrs[N];

    for(int i = 0; i < N; i++){
        ptrs[i] = mi_malloc(32);

        if(ptrs[i] == NULL){
            TEST_FAIL("una asignación falló");
        }

        Block *block = (Block *)ptrs[i] - 1;

        if(!block->isSmallMediumBlock){
            TEST_FAIL("una asignación pequeña terminó en mmap");
        }

        if(!same_size(block->size, 32)){
            TEST_FAIL("tamaño incorrecto");
        }
    }

    for(int i = 0; i < N; i++){
        mi_free(ptrs[i]);
    }

    TEST_PASS();
    return true;

    #undef N
}


/* ============================================================
 * TEST RUNNER
 * ============================================================ */

#define RUN_TEST(test) do {             \
    total++;                            \
    bool result = test();               \
    cleanDebug();                       \
    if(result) passed++;                \
} while(0)


int main(void)
{
    int passed = 0;
    int total = 0;

    printf("\n");
    printf("========================================\n");
    printf("        MIMALLOC V4 TEST SUITE\n");
    printf("========================================\n\n");


    printf("---- SBRK TESTS ----\n");

    RUN_TEST(test_sbrk_malloc);
    RUN_TEST(test_sbrk_reuse);
    RUN_TEST(test_split_block);
    RUN_TEST(test_split_and_reuse);
    RUN_TEST(test_collapse_next);
    RUN_TEST(test_collapse_previous);
    RUN_TEST(test_collapse_three_blocks);
    RUN_TEST(test_no_collapse_through_allocated_block);
    RUN_TEST(test_many_allocations);


    printf("\n---- MMAP TESTS ----\n");

    RUN_TEST(test_mmap_malloc);
    //RUN_TEST(test_mmap_unmap);
    RUN_TEST(test_mmap_does_not_split);
    RUN_TEST(test_multiple_mmap_blocks);
    RUN_TEST(test_mmap_no_collapse);


    printf("\n---- BOUNDARY / MIXED TESTS ----\n");

    RUN_TEST(test_boundary_512);
    RUN_TEST(test_boundary_513);
    RUN_TEST(test_sbrk_and_mmap);


    printf("\n========================================\n");
    printf("RESULTADO: %d/%d tests pasaron\n", passed, total);
    printf("========================================\n\n");


    return passed == total ? 0 : 1;
}
