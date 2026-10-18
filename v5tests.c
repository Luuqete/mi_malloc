#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>

#include "./mimalloc.h"

#define THREADS 32
#define ITERATIONS 150

#define SMALL_ALLOCATION 32
#define MEDIUM_ALLOCATION 256
#define LARGE_ALLOCATION 4096

/* ============================================================
 * Test helpers
 * ============================================================ */

#define TEST_FAIL(msg) do { \
    printf("[FAIL] %s\n", msg); \
    return false; \
} while (0)

#define TEST_PASS() do { \
    printf("[PASS]\n"); \
} while (0)


/*
 * Cada thread guarda si encontró un error.
 * No usamos printf desde los workers para evitar que la salida
 * se convierta en otra fuente de ruido.
 */
typedef struct {
    int id;
    bool success;
} ThreadData;


/* ============================================================
 * Test 1: concurrent small allocations
 *
 * Todos los threads hacen allocations pequeñas que deberían
 * terminar usando la lista de sbrk.
 * ============================================================ */

void *worker_sbrk(void *arg)
{
    ThreadData *data = (ThreadData *)arg;

    for (int i = 0; i < ITERATIONS; i++) {

        size_t size;

        switch (i % 3) {
            case 0:
                size = SMALL_ALLOCATION;
                break;

            case 1:
                size = MEDIUM_ALLOCATION;
                break;

            default:
                size = 128;
                break;
        }

        void *ptr = mi_malloc(size);

        if (ptr == NULL) {
            data->success = false;
            return NULL;
        }

        /*
         * Escribimos sobre el bloque para comprobar que el
         * puntero realmente apunta a memoria válida.
         */

        memset(ptr, data->id, size);


        mi_free(ptr);
    }

    return NULL;
}


bool test_concurrent_sbrk(void)
{
    printf("test_concurrent_sbrk: ");

    pthread_t threads[THREADS];
    ThreadData data[THREADS];

    for (int i = 0; i < THREADS; i++) {
        data[i].id = i;
        data[i].success = true;

        if (pthread_create(
                &threads[i],
                NULL,
                worker_sbrk,
                &data[i]) != 0) {

            TEST_FAIL("pthread_create failed");
        }
    }

    for (int i = 0; i < THREADS; i++) {
        if (pthread_join(threads[i], NULL) != 0) {
            TEST_FAIL("pthread_join failed");
        }

        if (!data[i].success) {
            TEST_FAIL("worker failed");
        }
    }

    TEST_PASS();
    return true;
}


/* ============================================================
 * Test 2: concurrent mmap allocations
 *
 * Las allocations son > MAX_SBRK_SIZE, por lo que deberían
 * utilizar mmap.
 * ============================================================ */

void *worker_mmap(void *arg)
{
    ThreadData *data = (ThreadData *)arg;

    for (int i = 0; i < ITERATIONS; i++) {

        size_t size = LARGE_ALLOCATION + (i % 4) * 1024;

        void *ptr = mi_malloc(size);

        if (ptr == NULL) {
            data->success = false;
            return NULL;
        }

        memset(ptr, data->id, size);

        mi_free(ptr);
    }

    return NULL;
}


bool test_concurrent_mmap(void)
{
    printf("test_concurrent_mmap: ");

    pthread_t threads[THREADS];
    ThreadData data[THREADS];

    for (int i = 0; i < THREADS; i++) {
        data[i].id = i;
        data[i].success = true;

        if (pthread_create(
                &threads[i],
                NULL,
                worker_mmap,
                &data[i]) != 0) {

            TEST_FAIL("pthread_create failed");
        }
    }

    for (int i = 0; i < THREADS; i++) {
        if (pthread_join(threads[i], NULL) != 0) {
            TEST_FAIL("pthread_join failed");
        }

        if (!data[i].success) {
            TEST_FAIL("worker failed");
        }
    }

    TEST_PASS();
    return true;
}


/* ============================================================
 * Test 3: mixed workload
 *
 * Algunos threads utilizan sbrk mientras otros utilizan mmap.
 * Esto permite comprobar que ambas listas pueden utilizarse
 * concurrentemente.
 * ============================================================ */

void *worker_mixed(void *arg)
{
    ThreadData *data = (ThreadData *)arg;

    for (int i = 0; i < ITERATIONS; i++) {

        /*
         * Alternamos entre sbrk y mmap.
         */
        size_t size;

        if (i % 2 == 0) {
            size = 64 + (i % 128);
        } else {
            size = 4096 + (i % 4096);
        }

        void *ptr = mi_malloc(size);

        if (ptr == NULL) {
            data->success = false;
            return NULL;
        }

        memset(ptr, data->id, size);

        mi_free(ptr);
    }

    return NULL;
}


bool test_concurrent_mixed(void)
{
    printf("test_concurrent_mixed: ");

    pthread_t threads[THREADS];
    ThreadData data[THREADS];

    for (int i = 0; i < THREADS; i++) {
        data[i].id = i;
        data[i].success = true;

        if (pthread_create(
                &threads[i],
                NULL,
                worker_mixed,
                &data[i]) != 0) {

            TEST_FAIL("pthread_create failed");
        }
    }

    for (int i = 0; i < THREADS; i++) {
        if (pthread_join(threads[i], NULL) != 0) {
            TEST_FAIL("pthread_join failed");
        }

        if (!data[i].success) {
            TEST_FAIL("worker failed");
        }
    }

    TEST_PASS();
    return true;
}


/* ============================================================
 * Test 4: simultaneous allocations
 *
 * Todos los threads hacen varias allocations ANTES de liberar.
 *
 * Esto es importante porque los tests anteriores hacen:
 *
 *     malloc
 *     free
 *     malloc
 *     free
 *
 * y por lo tanto puede haber poca contención real.
 *
 * Acá cada thread mantiene varios bloques vivos.
 * ============================================================ */

#define ALLOCATIONS_PER_THREAD 64

void *worker_many_blocks(void *arg)
{
    ThreadData *data = (ThreadData *)arg;

    void *blocks[ALLOCATIONS_PER_THREAD];

    for (int i = 0; i < ALLOCATIONS_PER_THREAD; i++) {

        size_t size;

        if (i % 2 == 0) {
            size = 64 + i;
        } else {
            size = 2048 + i * 16;
        }

        blocks[i] = mi_malloc(size);

        if (blocks[i] == NULL) {
            data->success = false;

            /*
             * Liberamos los bloques que sí pudimos obtener.
             */
            for (int j = 0; j < i; j++) {
                mi_free(blocks[j]);
            }

            return NULL;
        }

        memset(blocks[i], data->id, size);
    }

    /*
     * Ahora liberamos todo después de haber tenido muchos
     * bloques simultáneamente.
     */
    for (int i = 0; i < ALLOCATIONS_PER_THREAD; i++) {
        mi_free(blocks[i]);
    }

    return NULL;
}


bool test_concurrent_many_blocks(void)
{
    printf("test_concurrent_many_blocks: ");

    pthread_t threads[THREADS];
    ThreadData data[THREADS];

    for (int i = 0; i < THREADS; i++) {
        data[i].id = i;
        data[i].success = true;

        if (pthread_create(
                &threads[i],
                NULL,
                worker_many_blocks,
                &data[i]) != 0) {

            TEST_FAIL("pthread_create failed");
        }
    }

    for (int i = 0; i < THREADS; i++) {
        if (pthread_join(threads[i], NULL) != 0) {
            TEST_FAIL("pthread_join failed");
        }

        if (!data[i].success) {
            TEST_FAIL("worker failed");
        }
    }

    TEST_PASS();
    return true;
}


/* ============================================================
 * Test 5: stress
 *
 * Muchos threads haciendo operaciones aleatorias.
 *
 * La idea no es comprobar una propiedad concreta, sino
 * aumentar la probabilidad de encontrar una race condition.
 * ============================================================ */

void *worker_stress(void *arg)
{
    ThreadData *data = (ThreadData *)arg;

    /*
     * Cada thread mantiene algunos bloques vivos.
     */
    #define LIVE_BLOCKS 16

    void *blocks[LIVE_BLOCKS];
    size_t sizes[LIVE_BLOCKS];

    for (int i = 0; i < LIVE_BLOCKS; i++) {
        blocks[i] = NULL;
        sizes[i] = 0;
    }

    /*
     * Generador simple independiente por thread.
     */
    unsigned int seed = (unsigned int)(data->id + 1);

    for (int i = 0; i < ITERATIONS; i++) {

        int index = rand_r(&seed) % LIVE_BLOCKS;

        /*
         * Si ya hay un bloque en esa posición, lo liberamos.
         */
        if (blocks[index] != NULL) {
            mi_free(blocks[index]);
            blocks[index] = NULL;
        }

        /*
         * Algunas allocations son sbrk y otras mmap.
         */
        size_t size;

        if (rand_r(&seed) % 2 == 0) {
            size = 16 + rand_r(&seed) % 480;
        } else {
            size = 1024 + rand_r(&seed) % 8192;
        }

        blocks[index] = mi_malloc(size);

        if (blocks[index] == NULL) {
            data->success = false;

            for (int j = 0; j < LIVE_BLOCKS; j++) {
                if (blocks[j] != NULL) {
                    mi_free(blocks[j]);
                }
            }

            return NULL;
        }

        sizes[index] = size;

        /*
         * Tocamos la memoria para detectar errores de memoria
         * además de errores en las listas.
         */
        memset(blocks[index], data->id, size);
    }

    /*
     * Limpieza final.
     */
    for (int i = 0; i < LIVE_BLOCKS; i++) {
        if (blocks[i] != NULL) {
            mi_free(blocks[i]);
        }
    }

    return NULL;
}


bool test_stress(void)
{
    printf("test_stress: ");

    pthread_t threads[THREADS];
    ThreadData data[THREADS];

    for (int i = 0; i < THREADS; i++) {
        data[i].id = i;
        data[i].success = true;

        if (pthread_create(
                &threads[i],
                NULL,
                worker_stress,
                &data[i]) != 0) {

            TEST_FAIL("pthread_create failed");
        }
    }

    for (int i = 0; i < THREADS; i++) {
        if (pthread_join(threads[i], NULL) != 0) {
            TEST_FAIL("pthread_join failed");
        }

        if (!data[i].success) {
            TEST_FAIL("worker failed");
        }
    }

    TEST_PASS();
    return true;
}


/* ============================================================
 * Test 6: final list integrity
 *
 * Después de toda la concurrencia, comprobamos que las listas
 * siguen siendo navegables.
 * ============================================================ */

bool test_list_integrity(void)
{
    printf("test_list_integrity: ");

    /*
     * sbrk list
     */
    Block *current = smallMediumFirst;
    Block *previous = NULL;

    while (current != NULL) {

        if (current->prev != previous) {
            TEST_FAIL("invalid prev pointer in sbrk list");
        }

        if (!current->isSmallMediumBlock) {
            TEST_FAIL("non-sbrk block in sbrk list");
        }

        previous = current;
        current = current->next;
    }

    if (previous != smallMediumLast) {
        TEST_FAIL("invalid sbrkLast");
    }


    /*
     * mmap list
     */
    current = largeFirst;
    previous = NULL;

    while (current != NULL) {

        if (current->prev != previous) {
            TEST_FAIL("invalid prev pointer in mmap list");
        }

        if (current->isSmallMediumBlock) {
            TEST_FAIL("sbrk block in mmap list");
        }

        previous = current;
        current = current->next;
    }

    if (previous != largeLast) {
        TEST_FAIL("invalid mmapLast");
    }

    TEST_PASS();
    return true;
}


/* ============================================================
 * Test runner
 * ============================================================ */

#define RUN_TEST(test) do {                 \
    total++;                                \
    bool result = test();                   \
    if (result) passed++;                   \
} while (0)


int main(void)
{
    int total = 0;
    int passed = 0;

    printf("========================================\n");
    printf("       MIMALLOC V5 THREAD TESTS\n");
    printf("========================================\n");

    RUN_TEST(test_concurrent_sbrk);
    RUN_TEST(test_concurrent_mmap);
    RUN_TEST(test_concurrent_mixed);
    RUN_TEST(test_concurrent_many_blocks);
    RUN_TEST(test_stress);
    RUN_TEST(test_list_integrity);

    printf("\n========================================\n");
    printf("RESULT: %d/%d tests passed\n", passed, total);
    printf("========================================\n");

    /*
     * No usamos cleanDebug() acá.
     *
     * Si las pruebas terminaron correctamente, las estructuras
     * pueden contener memoria sbrk todavía reservada por el
     * proceso, y eso no se puede "desreservar" simplemente
     * poniendo los punteros en NULL.
     */

    return passed == total ? EXIT_SUCCESS : EXIT_FAILURE;
}
