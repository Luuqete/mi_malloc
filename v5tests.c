
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>

#include "./mimalloc.h"

#define THREADS 32
#define ITERATIONS 150

#define SMALL_ALLOCATION 32
#define MEDIUM_ALLOCATION 256
#define LARGE_ALLOCATION 4096

#define ALLOCATIONS_PER_THREAD 64
#define LIVE_BLOCKS 16

/* Metadata V7: debe coincidir con mimalloc.c. */
#define T_FREE   0x1
#define T_SMALL  0x2
#define T_FLAGS  0x3

#define blk_size(b)      ((b)->size & ~(size_t)T_FLAGS)
#define blk_is_free(b)   (((b)->size & T_FREE) != 0)
#define blk_is_small(b)  (((b)->size & T_SMALL) != 0)
#define blk_prev_size(b) ((b)->prev_size & ~(size_t)T_FREE)
#define blk_prev_free(b) (((b)->prev_size & T_FREE) != 0)

extern char *sectionBrk;


/* ============================================================
 * HELPERS
 * ============================================================ */

#define TEST_FAIL(msg) do {                    \
    printf("[FAIL] %s\n", msg);                \
    return false;                              \
} while (0)

#define TEST_PASS() do {                       \
    printf("[PASS]\n");                        \
} while (0)

typedef struct {
    int id;
    bool success;
} ThreadData;

typedef void *(*WorkerFunction)(void *);


/*
 * Ejecuta un conjunto de threads y espera a todos los que
 * efectivamente llegaron a crearse, incluso si falla pthread_create.
 *
 * Cada thread modifica exclusivamente su propio ThreadData.
 */
static bool run_workers(WorkerFunction worker)
{
    pthread_t threads[THREADS];
    ThreadData data[THREADS];
    int created = 0;
    bool success = true;

    for (int i = 0; i < THREADS; i++) {
        data[i].id = i;
        data[i].success = true;

        int error = pthread_create(
            &threads[i], NULL, worker, &data[i]
        );

        if (error != 0) {
            fprintf(stderr,
                    "pthread_create: %s\n", strerror(error));
            success = false;
            break;
        }

        created++;
    }

    for (int i = 0; i < created; i++) {
        int error = pthread_join(threads[i], NULL);

        if (error != 0) {
            fprintf(stderr,
                    "pthread_join: %s\n", strerror(error));
            success = false;
            continue;
        }

        if (!data[i].success)
            success = false;
    }

    return success;
}


/* ============================================================
 * TEST 1: CONCURRENT SMALL ALLOCATIONS
 * ============================================================ */

static void *worker_sbrk(void *arg)
{
    ThreadData *data = arg;

    for (int i = 0; i < ITERATIONS; i++) {
        size_t size;

        switch (i % 3) {
            case 0: size = SMALL_ALLOCATION; break;
            case 1: size = MEDIUM_ALLOCATION; break;
            default: size = 128; break;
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


bool test_concurrent_sbrk(void)
{
    printf("test_concurrent_sbrk: ");

    if (!run_workers(worker_sbrk))
        TEST_FAIL("falló un worker o la gestión de threads");

    TEST_PASS();
    return true;
}


/* ============================================================
 * TEST 2: CONCURRENT MMAP ALLOCATIONS
 * ============================================================ */

static void *worker_mmap(void *arg)
{
    ThreadData *data = arg;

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

    if (!run_workers(worker_mmap))
        TEST_FAIL("falló un worker o la gestión de threads");

    TEST_PASS();
    return true;
}


/* ============================================================
 * TEST 3: MIXED WORKLOAD
 * ============================================================ */

static void *worker_mixed(void *arg)
{
    ThreadData *data = arg;

    for (int i = 0; i < ITERATIONS; i++) {
        size_t size;

        if (i % 2 == 0)
            size = 64 + (i % 128);
        else
            size = 4096 + (i % 4096);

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

    if (!run_workers(worker_mixed))
        TEST_FAIL("falló un worker o la gestión de threads");

    TEST_PASS();
    return true;
}


/* ============================================================
 * TEST 4: MANY SIMULTANEOUS ALLOCATIONS
 * ============================================================ */

static void *worker_many_blocks(void *arg)
{
    ThreadData *data = arg;
    void *blocks[ALLOCATIONS_PER_THREAD];
    int allocated = 0;

    for (int i = 0; i < ALLOCATIONS_PER_THREAD; i++) {
        size_t size;

        if (i % 2 == 0)
            size = 64 + (size_t)i;
        else
            size = 2048 + (size_t)i * 16;

        blocks[i] = mi_malloc(size);

        if (blocks[i] == NULL) {
            data->success = false;
            break;
        }

        allocated++;
        memset(blocks[i], data->id, size);
    }

    for (int i = 0; i < allocated; i++)
        mi_free(blocks[i]);

    return NULL;
}


bool test_concurrent_many_blocks(void)
{
    printf("test_concurrent_many_blocks: ");

    if (!run_workers(worker_many_blocks))
        TEST_FAIL("falló un worker o la gestión de threads");

    TEST_PASS();
    return true;
}


/* ============================================================
 * TEST 5: STRESS
 * ============================================================ */

static void *worker_stress(void *arg)
{
    ThreadData *data = arg;

    void *blocks[LIVE_BLOCKS] = {0};
    size_t sizes[LIVE_BLOCKS] = {0};

    unsigned int seed = (unsigned int)(data->id + 1);

    for (int i = 0; i < ITERATIONS; i++) {
        int index = (int)(rand_r(&seed) % LIVE_BLOCKS);

        if (blocks[index] != NULL) {
            mi_free(blocks[index]);
            blocks[index] = NULL;
        }

        size_t size;

        if (rand_r(&seed) % 2 == 0)
            size = 16 + rand_r(&seed) % 480;
        else
            size = 1024 + rand_r(&seed) % 8192;

        blocks[index] = mi_malloc(size);

        if (blocks[index] == NULL) {
            data->success = false;
            break;
        }

        sizes[index] = size;
        memset(blocks[index], data->id, sizes[index]);
    }

    for (int i = 0; i < LIVE_BLOCKS; i++) {
        if (blocks[i] != NULL)
            mi_free(blocks[i]);
    }

    return NULL;
}


bool test_stress(void)
{
    printf("test_stress: ");

    if (!run_workers(worker_stress))
        TEST_FAIL("falló un worker o la gestión de threads");

    TEST_PASS();
    return true;
}


/* ============================================================
 * TEST 6: HEAP INTEGRITY (METADATA V7)
 *
 * Recorre físicamente la reserva chica/mediana.
 * No utiliza next/prev ni listas de bloques grandes.
 * ============================================================ */

bool test_list_integrity(void)
{
    printf("test_list_integrity: ");

    if (smallMediumFirst == NULL) {
        if (smallMediumLast != NULL)
            TEST_FAIL("heap vacío con smallMediumLast no NULL");

        if (sectionBrk != NULL)
            TEST_FAIL("sectionBrk no coincide con heap vacío");

        TEST_PASS();
        return true;
    }

    Block *previous = NULL;
    Block *current = smallMediumFirst;

    while ((char *)current < sectionBrk) {
        if ((uintptr_t)(current + 1) % ALIGNMENT != 0)
            TEST_FAIL("payload desalineado");

        if (blk_size(current) % ALIGNMENT != 0)
            TEST_FAIL("tamaño de bloque desalineado");

        if (!blk_is_small(current))
            TEST_FAIL("bloque sin flag chico/mediano");

        if (previous == NULL) {
            if (current->prev_size != 0)
                TEST_FAIL("prev_size inválido en primer bloque");
        } else {
            if (blk_prev_size(current) != blk_size(previous))
                TEST_FAIL("prev_size no coincide con bloque anterior");

            if (blk_prev_free(current) != blk_is_free(previous))
                TEST_FAIL("flag de bloque anterior libre incorrecto");

            if (blk_is_free(current) && blk_is_free(previous))
                TEST_FAIL("dos bloques libres consecutivos");
        }

        previous = current;
        current = (Block *)((char *)(current + 1)
                            + blk_size(current));
    }

    if ((char *)current != sectionBrk)
        TEST_FAIL("recorrido no termina en sectionBrk");

    if (previous != smallMediumLast)
        TEST_FAIL("smallMediumLast incorrecto");

    TEST_PASS();
    return true;
}


/* ============================================================
 * PROCESS-ISOLATED TEST RUNNER
 * ============================================================ */

typedef bool (*TestFunction)(void);


static void run_test(
    const char *name,
    TestFunction test,
    int *passed,
    int *total
)
{
    (*total)++;

    /*
     * Importante: no heredar salida pendiente al hacer fork.
     */
    fflush(NULL);

    pid_t pid = fork();

    if (pid == -1) {
        perror("fork");
        printf("[ERROR] %s: no se pudo crear el proceso\n", name);
        return;
    }

    if (pid == 0) {
        /*
         * Los threads del test se crean dentro de este hijo.
         * Todos comparten el mismo allocator y heap.
         */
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
        printf("[ERROR] %s: no se pudo recoger el proceso\n", name);
        return;
    }

    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);

        if (code == EXIT_SUCCESS) {
            (*passed)++;
            printf("[PASS] %s\n", name);
        } else {
            printf("[FAIL] %s (exit code %d)\n", name, code);
        }
    } else if (WIFSIGNALED(status)) {
        int sig = WTERMSIG(status);
        const char *description = strsignal(sig);

        printf("[CRASH] %s: señal %d (%s)\n",
               name,
               sig,
               description != NULL ? description : "desconocida");
    } else {
        printf("[ERROR] %s: estado de proceso inesperado\n", name);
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
    int total = 0;
    int passed = 0;

    printf("========================================\n");
    printf("       MIMALLOC V5 THREAD TESTS\n");
    printf("========================================\n");
    fflush(stdout);

    RUN_TEST(test_concurrent_sbrk);
    RUN_TEST(test_concurrent_mmap);
    RUN_TEST(test_concurrent_mixed);
    RUN_TEST(test_concurrent_many_blocks);
    RUN_TEST(test_stress);
    RUN_TEST(test_list_integrity);

    printf("\n========================================\n");
    printf("RESULT: %d/%d tests passed\n", passed, total);
    printf("========================================\n");

    return passed == total ? EXIT_SUCCESS : EXIT_FAILURE;
}
