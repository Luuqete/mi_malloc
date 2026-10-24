
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <signal.h>
#include <errno.h>

#include "./mimalloc.h"


/* ============================================================
 * ACCESO A LA METADATA
 * ============================================================
 * size:
 *   bit 0 = bloque libre
 *   bit 1 = bloque chico/mediano
 *   resto = tamaño del payload
 *
 * prev_size:
 *   bit 0 = bloque anterior libre
 *   resto = tamaño del payload anterior
 *
 * Los bloques grandes son mappings independientes.
 */

#define T_FREE   0x1
#define T_SMALL  0x2
#define T_FLAGS  0x3

#define blk_size(b)       ((b)->size & ~(size_t)T_FLAGS)
#define blk_is_free(b)    (((b)->size & T_FREE) != 0)
#define blk_is_small(b)   (((b)->size & T_SMALL) != 0)
#define blk_prev_size(b)  ((b)->prev_size & ~(size_t)T_FREE)
#define blk_prev_free(b)  (((b)->prev_size & T_FREE) != 0)

#define BLOCK_OF(p)       ((Block *)(p) - 1)

extern char *sectionBrk;


/* Siguiente bloque físico, o NULL si es el último. */
static Block *blk_next(Block *b)
{
    char *n = (char *)(b + 1) + blk_size(b);
    return n < sectionBrk ? (Block *)n : NULL;
}


/* Bloque físico anterior, o NULL si es el primero. */
static Block *blk_prev(Block *b)
{
    size_t ps = blk_prev_size(b);
    return ps == 0 ? NULL : (Block *)((char *)b - ps) - 1;
}


/* ============================================================
 * HELPERS
 * ============================================================ */

#define TEST_PASS() printf("[PASS] %s\n", __func__)

#define TEST_FAIL(msg) do {                         \
    printf("[FAIL] %s: %s\n", __func__, msg);       \
    return false;                                   \
} while (0)


static bool same_size(size_t actual, size_t requested)
{
    return actual == align_size(requested);
}


static bool fits_size(size_t actual, size_t requested)
{
    size_t want = align_size(requested);
    return actual >= want &&
           actual - want < BLOCK_SIZE + MIN_SIZE;
}


/*
 * Verifica los invariantes del heap chico/mediano.
 */
static bool check_heap(void)
{
    if (smallMediumFirst == NULL)
        return smallMediumLast == NULL;

    Block *prev = NULL;
    Block *b = smallMediumFirst;

    while ((char *)b < sectionBrk) {
        if (((uintptr_t)(b + 1)) % ALIGNMENT != 0) {
            printf("       heap: payload de %p desalineado\n",
                   (void *)b);
            return false;
        }

        if (blk_size(b) % ALIGNMENT != 0) {
            printf("       heap: size=%zu de %p no es multiplo de %zu\n",
                   blk_size(b), (void *)b, (size_t)ALIGNMENT);
            return false;
        }

        if (!blk_is_small(b)) {
            printf("       heap: bloque %p sin flag chico/mediano\n",
                   (void *)b);
            return false;
        }

        if (prev == NULL) {
            if (b->prev_size != 0) {
                printf("       heap: primer bloque con prev_size != 0\n");
                return false;
            }
        } else {
            if (blk_prev_size(b) != blk_size(prev)) {
                printf("       heap: prev_size=%zu, anterior=%zu\n",
                       blk_prev_size(b), blk_size(prev));
                return false;
            }

            if (blk_prev_free(b) != blk_is_free(prev)) {
                printf("       heap: bit anterior libre inconsistente en %p\n",
                       (void *)b);
                return false;
            }

            if (blk_is_free(prev) && blk_is_free(b)) {
                printf("       heap: dos bloques libres consecutivos\n");
                return false;
            }
        }

        prev = b;
        b = (Block *)((char *)(b + 1) + blk_size(b));
    }

    if ((char *)b != sectionBrk) {
        printf("       heap: recorrido termina en %p; sectionBrk=%p\n",
               (void *)b, (void *)sectionBrk);
        return false;
    }

    if (prev != smallMediumLast) {
        printf("       heap: smallMediumLast=%p, último real=%p\n",
               (void *)smallMediumLast, (void *)prev);
        return false;
    }

    return true;
}


/*
 * Comprueba si una dirección dejó de estar mapeada.
 *
 * Se ejecuta en un proceso hijo adicional porque acceder a memoria
 * desmapeada debería provocar SIGSEGV.
 */
static bool memory_is_unmapped(void *ptr)
{
    pid_t pid = fork();

    if (pid == -1)
        return false;

    if (pid == 0) {
        volatile char *data = (volatile char *)ptr;
        volatile char value = data[0];
        (void)value;
        _exit(EXIT_SUCCESS);
    }

    int status;
    pid_t result;

    do {
        result = waitpid(pid, &status, 0);
    } while (result == -1 && errno == EINTR);

    if (result == -1)
        return false;

    return WIFSIGNALED(status) &&
           WTERMSIG(status) == SIGSEGV;
}


/* ============================================================
 * SMALL / MEDIUM TESTS
 * ============================================================ */

bool test_small_malloc(void)
{
    void *ptr = mi_malloc(100);

    if (ptr == NULL)
        TEST_FAIL("mi_malloc devolvió NULL");

    Block *block = BLOCK_OF(ptr);

    if (!blk_is_small(block))
        TEST_FAIL("el bloque no es chico/mediano");

    if (!same_size(blk_size(block), 100))
        TEST_FAIL("tamaño incorrecto");

    if (blk_is_free(block))
        TEST_FAIL("el bloque aparece como libre");

    if ((uintptr_t)ptr % ALIGNMENT != 0)
        TEST_FAIL("puntero desalineado");

    if (!check_heap())
        TEST_FAIL("heap inconsistente");

    mi_free(ptr);

    if (!check_heap())
        TEST_FAIL("heap inconsistente tras liberar");

    TEST_PASS();
    return true;
}


bool test_small_reuse(void)
{
    void *ptr1 = mi_malloc(100);

    if (ptr1 == NULL)
        TEST_FAIL("primera asignación falló");

    Block *block1 = BLOCK_OF(ptr1);

    mi_free(ptr1);

    void *ptr2 = mi_malloc(100);

    if (ptr2 == NULL)
        TEST_FAIL("segunda asignación falló");

    Block *block2 = BLOCK_OF(ptr2);

    if (block1 != block2)
        TEST_FAIL("no se reutilizó el bloque libre");

    if (blk_is_free(block2))
        TEST_FAIL("bloque reutilizado sigue libre");

    if (!check_heap())
        TEST_FAIL("heap inconsistente");

    mi_free(ptr2);

    TEST_PASS();
    return true;
}


bool test_split_block(void)
{
    void *ptr1 = mi_malloc(200);
    void *guard = mi_malloc(16);

    if (ptr1 == NULL || guard == NULL)
        TEST_FAIL("asignación inicial falló");

    Block *block1 = BLOCK_OF(ptr1);
    Block *guardBlock = BLOCK_OF(guard);

    mi_free(ptr1);

    void *ptr2 = mi_malloc(100);

    if (ptr2 == NULL)
        TEST_FAIL("segunda asignación falló");

    Block *block2 = BLOCK_OF(ptr2);

    if (block1 != block2)
        TEST_FAIL("no se reutilizó el bloque original");

    if (!same_size(blk_size(block2), 100))
        TEST_FAIL("tamaño incorrecto tras dividir");

    Block *remaining = blk_next(block2);

    if (remaining == NULL || remaining == guardBlock)
        TEST_FAIL("el bloque no fue dividido");

    if (!blk_is_free(remaining))
        TEST_FAIL("el bloque restante no quedó libre");

    if (blk_size(remaining) !=
        align_size(200) - BLOCK_SIZE - align_size(100))
        TEST_FAIL("tamaño incorrecto del bloque restante");

    if (!check_heap())
        TEST_FAIL("heap inconsistente");

    mi_free(ptr2);
    mi_free(guard);

    TEST_PASS();
    return true;
}


bool test_split_and_reuse(void)
{
    void *ptr1 = mi_malloc(300);
    void *guard = mi_malloc(16);

    if (ptr1 == NULL || guard == NULL)
        TEST_FAIL("asignación inicial falló");

    Block *block1 = BLOCK_OF(ptr1);
    Block *guardBlock = BLOCK_OF(guard);

    mi_free(ptr1);

    void *ptr2 = mi_malloc(100);

    if (ptr2 == NULL)
        TEST_FAIL("segunda asignación falló");

    Block *block2 = BLOCK_OF(ptr2);

    if (block1 != block2)
        TEST_FAIL("no se reutilizó el bloque original");

    Block *remaining = blk_next(block2);

    if (remaining == NULL || remaining == guardBlock)
        TEST_FAIL("el bloque no fue dividido");

    if (!blk_is_free(remaining))
        TEST_FAIL("el bloque restante no quedó libre");

    void *ptr3 = mi_malloc(32);

    if (ptr3 == NULL)
        TEST_FAIL("no se pudo reutilizar el bloque restante");

    Block *block3 = BLOCK_OF(ptr3);

    if (block3 != remaining)
        TEST_FAIL("no se reutilizó el bloque restante");

    if (!check_heap())
        TEST_FAIL("heap inconsistente");

    mi_free(ptr2);
    mi_free(ptr3);
    mi_free(guard);

    TEST_PASS();
    return true;
}


bool test_collapse_next(void)
{
    void *a = mi_malloc(100);
    void *b = mi_malloc(100);
    void *guard = mi_malloc(16);

    if (a == NULL || b == NULL || guard == NULL)
        TEST_FAIL("malloc falló");

    Block *blockA = BLOCK_OF(a);
    Block *blockB = BLOCK_OF(b);
    Block *blockG = BLOCK_OF(guard);

    mi_free(b);

    if (!blk_is_free(blockB))
        TEST_FAIL("B no quedó libre");

    mi_free(a);

    if (blk_next(blockA) != blockG)
        TEST_FAIL("A no absorbió a B");

    if (blk_size(blockA) !=
        align_size(100) + BLOCK_SIZE + align_size(100))
        TEST_FAIL("tamaño incorrecto tras collapse");

    if (!check_heap())
        TEST_FAIL("heap inconsistente");

    mi_free(guard);

    TEST_PASS();
    return true;
}


bool test_collapse_previous(void)
{
    void *a = mi_malloc(100);
    void *b = mi_malloc(100);
    void *guard = mi_malloc(16);

    if (a == NULL || b == NULL || guard == NULL)
        TEST_FAIL("malloc falló");

    Block *blockA = BLOCK_OF(a);
    Block *blockG = BLOCK_OF(guard);

    mi_free(a);
    mi_free(b);

    if (smallMediumFirst != blockA)
        TEST_FAIL("el primer bloque cambió incorrectamente");

    if (blk_next(blockA) != blockG)
        TEST_FAIL("los bloques no se fusionaron");

    if (blk_size(blockA) !=
        align_size(100) + BLOCK_SIZE + align_size(100))
        TEST_FAIL("tamaño incorrecto tras collapse");

    if (!check_heap())
        TEST_FAIL("heap inconsistente");

    mi_free(guard);

    TEST_PASS();
    return true;
}


bool test_collapse_three_blocks(void)
{
    void *a = mi_malloc(100);
    void *b = mi_malloc(100);
    void *c = mi_malloc(100);
    void *guard = mi_malloc(16);

    if (a == NULL || b == NULL || c == NULL || guard == NULL)
        TEST_FAIL("malloc falló");

    Block *blockA = BLOCK_OF(a);
    Block *blockG = BLOCK_OF(guard);

    mi_free(a);
    mi_free(b);
    mi_free(c);

    if (blk_next(blockA) != blockG)
        TEST_FAIL("los tres bloques no se fusionaron");

    size_t expected =
        align_size(100) +
        BLOCK_SIZE +
        align_size(100) +
        BLOCK_SIZE +
        align_size(100);

    if (blk_size(blockA) != expected)
        TEST_FAIL("tamaño incorrecto tras collapse");

    if (!blk_prev_free(blockG) ||
        blk_prev_size(blockG) != blk_size(blockA))
        TEST_FAIL("metadata del guard incorrecta");

    if (!check_heap())
        TEST_FAIL("heap inconsistente");

    mi_free(guard);

    TEST_PASS();
    return true;
}


bool test_no_collapse_through_allocated_block(void)
{
    void *a = mi_malloc(100);
    void *b = mi_malloc(100);
    void *c = mi_malloc(100);
    void *guard = mi_malloc(16);

    if (a == NULL || b == NULL || c == NULL || guard == NULL)
        TEST_FAIL("malloc falló");

    Block *blockA = BLOCK_OF(a);
    Block *blockB = BLOCK_OF(b);
    Block *blockC = BLOCK_OF(c);
    Block *blockG = BLOCK_OF(guard);

    mi_free(a);
    mi_free(c);

    if (blk_next(blockA) != blockB)
        TEST_FAIL("A se fusionó atravesando B");

    if (blk_prev(blockC) != blockB)
        TEST_FAIL("C quedó mal conectado");

    if (blk_is_free(blockB))
        TEST_FAIL("B se marcó libre incorrectamente");

    if (!same_size(blk_size(blockA), 100) ||
        !same_size(blk_size(blockC), 100))
        TEST_FAIL("A o C fueron fusionados incorrectamente");

    if (!blk_prev_free(blockB))
        TEST_FAIL("B no registra que A está libre");

    if (blk_prev_free(blockC))
        TEST_FAIL("C cree que B está libre");

    if (!blk_prev_free(blockG))
        TEST_FAIL("el guard no registra que C está libre");

    if (!check_heap())
        TEST_FAIL("heap inconsistente");

    mi_free(b);
    mi_free(guard);

    TEST_PASS();
    return true;
}


/* ============================================================
 * MMAP TESTS
 * ============================================================ */

bool test_mmap_malloc(void)
{
    void *ptr = mi_malloc(4096);

    if (ptr == NULL)
        TEST_FAIL("mmap allocation falló");

    Block *block = BLOCK_OF(ptr);

    if (blk_is_small(block))
        TEST_FAIL("el bloque debería ser grande");

    if (blk_is_free(block))
        TEST_FAIL("el bloque aparece como libre");

    if (!same_size(blk_size(block), 4096))
        TEST_FAIL("tamaño incorrecto");

    if ((uintptr_t)ptr % ALIGNMENT != 0)
        TEST_FAIL("puntero desalineado");

    mi_free(ptr);

    TEST_PASS();
    return true;
}


bool test_mmap_unmap(void)
{
    void *ptr = mi_malloc(4096);

    if (ptr == NULL)
        TEST_FAIL("mmap allocation falló");

    mi_free(ptr);

    if (!memory_is_unmapped(ptr))
        TEST_FAIL("la memoria sigue accesible tras mi_free");

    TEST_PASS();
    return true;
}


bool test_mmap_does_not_split(void)
{
    void *ptr = mi_malloc(4096);

    if (ptr == NULL)
        TEST_FAIL("mmap allocation falló");

    Block *block = BLOCK_OF(ptr);

    if (blk_size(block) != align_size(4096))
        TEST_FAIL("tamaño incorrecto del bloque grande");

    if (smallMediumFirst != NULL)
        TEST_FAIL("se inicializó la reserva chica/mediana");

    mi_free(ptr);

    TEST_PASS();
    return true;
}


bool test_multiple_mmap_blocks(void)
{
    size_t sizes[3] = {1024, 2048, 4096};
    void *p[3];

    for (int i = 0; i < 3; i++) {
        p[i] = mi_malloc(sizes[i]);

        if (p[i] == NULL)
            TEST_FAIL("alguna asignación mmap falló");

        Block *block = BLOCK_OF(p[i]);

        if (blk_is_small(block))
            TEST_FAIL("un bloque grande tiene flag incorrecto");

        if (!same_size(blk_size(block), sizes[i]))
            TEST_FAIL("tamaño incorrecto");

        if ((uintptr_t)p[i] % ALIGNMENT != 0)
            TEST_FAIL("puntero desalineado");

        memset(p[i], 0x10 + i, sizes[i]);
    }

    for (int i = 0; i < 3; i++) {
        for (int j = i + 1; j < 3; j++) {
            uintptr_t a0 = (uintptr_t)p[i];
            uintptr_t a1 = a0 + sizes[i];
            uintptr_t b0 = (uintptr_t)p[j];
            uintptr_t b1 = b0 + sizes[j];

            if (!(a1 <= b0 || b1 <= a0))
                TEST_FAIL("dos bloques grandes se solapan");
        }
    }

    for (int i = 0; i < 3; i++) {
        unsigned char *c = p[i];

        for (size_t k = 0; k < sizes[i]; k++) {
            if (c[k] != (unsigned char)(0x10 + i))
                TEST_FAIL("un bloque grande perdió su contenido");
        }
    }

    mi_free(p[0]);
    mi_free(p[1]);
    mi_free(p[2]);

    TEST_PASS();
    return true;
}


bool test_mmap_no_collapse(void)
{
    void *a = mi_malloc(1024);
    void *b = mi_malloc(1024);

    if (a == NULL || b == NULL)
        TEST_FAIL("malloc falló");

    memset(b, 0x5A, 1024);

    mi_free(a);

    if (!memory_is_unmapped(a))
        TEST_FAIL("A sigue mapeado tras mi_free");

    unsigned char *c = b;

    for (size_t k = 0; k < 1024; k++) {
        if (c[k] != 0x5A)
            TEST_FAIL("liberar A afectó a B");
    }

    if (memory_is_unmapped(b))
        TEST_FAIL("B quedó desmapeado al liberar A");

    mi_free(b);

    TEST_PASS();
    return true;
}


/* ============================================================
 * BOUNDARY TESTS
 * ============================================================ */

bool test_boundary_512(void)
{
    void *ptr = mi_malloc(512);

    if (ptr == NULL)
        TEST_FAIL("malloc(512) falló");

    Block *block = BLOCK_OF(ptr);

    if (!blk_is_small(block))
        TEST_FAIL("512 debería usar la reserva chica/mediana");

    mi_free(ptr);

    TEST_PASS();
    return true;
}


bool test_boundary_513(void)
{
    void *ptr = mi_malloc(513);

    if (ptr == NULL)
        TEST_FAIL("malloc(513) falló");

    Block *block = BLOCK_OF(ptr);

    if (blk_is_small(block))
        TEST_FAIL("513 debería usar mmap");

    mi_free(ptr);

    TEST_PASS();
    return true;
}


/* ============================================================
 * MIXED TEST
 * ============================================================ */

bool test_small_and_mmap(void)
{
    void *small = mi_malloc(100);
    void *large = mi_malloc(4096);

    if (small == NULL || large == NULL)
        TEST_FAIL("alguna asignación falló");

    Block *smallBlock = BLOCK_OF(small);
    Block *largeBlock = BLOCK_OF(large);

    if (!blk_is_small(smallBlock))
        TEST_FAIL("el bloque pequeño no es chico/mediano");

    if (blk_is_small(largeBlock))
        TEST_FAIL("el bloque grande no usa mmap");

    mi_free(small);

    if (memory_is_unmapped(large))
        TEST_FAIL("liberar el bloque pequeño afectó al grande");

    if (!check_heap())
        TEST_FAIL("heap chico/mediano inconsistente");

    mi_free(large);

    TEST_PASS();
    return true;
}


/* ============================================================
 * MANY ALLOCATIONS
 * ============================================================ */

bool test_many_allocations(void)
{
    enum { N = 100 };

    void *ptrs[N];

    for (int i = 0; i < N; i++) {
        ptrs[i] = mi_malloc(32);

        if (ptrs[i] == NULL)
            TEST_FAIL("una asignación falló");

        Block *block = BLOCK_OF(ptrs[i]);

        if (!blk_is_small(block))
            TEST_FAIL("una asignación pequeña terminó en mmap");

        if (!fits_size(blk_size(block), 32))
            TEST_FAIL("tamaño incorrecto");

        if ((uintptr_t)ptrs[i] % ALIGNMENT != 0)
            TEST_FAIL("puntero desalineado");
    }

    if (!check_heap())
        TEST_FAIL("heap inconsistente");

    for (int i = 0; i < N; i++)
        mi_free(ptrs[i]);

    if (!check_heap())
        TEST_FAIL("heap inconsistente tras liberar");

    if (smallMediumFirst != smallMediumLast ||
        !blk_is_free(smallMediumFirst))
        TEST_FAIL("debería quedar un único bloque libre");

    TEST_PASS();
    return true;
}


/* ============================================================
 * TEST RUNNER: UN PROCESO POR TEST
 * ============================================================ */

typedef bool (*TestFunction)(void);


static void run_test(
    const char *name,
    TestFunction test,
    int *passed,
    int *total
) {
    (*total)++;

    /*
     * Evita duplicar en el hijo la salida pendiente del padre.
     */
    fflush(NULL);

    pid_t pid = fork();

    if (pid == -1) {
        perror("fork");
        printf("[ERROR] No se pudo ejecutar %s\n", name);
        return;
    }

    if (pid == 0) {
        bool success = test();

        fflush(NULL);
        _exit(success ? EXIT_SUCCESS : EXIT_FAILURE);
    }

    int status;
    pid_t result;

    do {
        result = waitpid(pid, &status, 0);
    } while (result == -1 && errno == EINTR);

    if (result == -1) {
        perror("waitpid");
        printf("[ERROR] No se pudo recoger %s\n", name);
        return;
    }

    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);

        if (code == EXIT_SUCCESS) {
            (*passed)++;
            printf("[PASS] %s\n", name);
        } else {
            printf("[FAIL] %s (exit code: %d)\n", name, code);
        }
    } else if (WIFSIGNALED(status)) {
        int sig = WTERMSIG(status);

        const char *description = strsignal(sig);

        printf("[CRASH] %s: señal %d (%s)\n",
               name,
               sig,
               description != NULL ? description : "desconocida");
    } else {
        printf("[ERROR] %s terminó en un estado inesperado\n", name);
    }

    fflush(stdout);
}


#define RUN_TEST(test) \
    run_test(#test, test, &passed, &total)


/* ============================================================
 * MAIN
 * ============================================================ */

int main(void)
{
    int passed = 0;
    int total = 0;

    printf("\n");
    printf("========================================\n");
    printf("        MIMALLOC V4 TEST SUITE\n");
    printf("========================================\n\n");

    printf("---- SMALL / MEDIUM TESTS ----\n");
    fflush(stdout);

    RUN_TEST(test_small_malloc);
    RUN_TEST(test_small_reuse);
    RUN_TEST(test_split_block);
    RUN_TEST(test_split_and_reuse);
    RUN_TEST(test_collapse_next);
    RUN_TEST(test_collapse_previous);
    RUN_TEST(test_collapse_three_blocks);
    RUN_TEST(test_no_collapse_through_allocated_block);
    RUN_TEST(test_many_allocations);

    printf("\n---- MMAP TESTS ----\n");
    fflush(stdout);

    RUN_TEST(test_mmap_malloc);
    RUN_TEST(test_mmap_unmap);
    RUN_TEST(test_mmap_does_not_split);
    RUN_TEST(test_multiple_mmap_blocks);
    RUN_TEST(test_mmap_no_collapse);

    printf("\n---- BOUNDARY / MIXED TESTS ----\n");
    fflush(stdout);

    RUN_TEST(test_boundary_512);
    RUN_TEST(test_boundary_513);
    RUN_TEST(test_small_and_mmap);

    printf("\n========================================\n");
    printf("RESULTADO: %d/%d tests pasaron\n", passed, total);
    printf("========================================\n\n");

    return passed == total ? EXIT_SUCCESS : EXIT_FAILURE;
}
