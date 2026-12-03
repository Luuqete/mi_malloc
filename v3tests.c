#include <unistd.h>
#include <stdio.h>
#include <stdbool.h>
#include <string.h>
#include <stdint.h>

#include "./mimalloc_testing.h"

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
 * ACCESO A LA METADATA
 * ============================================================
 * Tiene que coincidir con mimalloc.c. Lo ideal es mover estas
 * definiciones a mimalloc.h para que haya UNA sola fuente de verdad.
 *
 *   size       : bit 0 = este bloque esta libre
 *                bit 1 = bloque chico/mediano (0 = grande, mmap directo)
 *                resto = tamaño del payload (multiplo de 16)
 *   prev_size  : bit 0 = el bloque anterior esta libre
 *                resto = tamaño del payload del anterior (0 = no hay anterior)
 *
 * Ya no existen free / next / prev: los vecinos se calculan por aritmetica
 * y el fin del heap es sectionBrk.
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

/* Definida en mimalloc.c pero no declarada en el header. */
extern uintptr_t sectionBrk;

/* Siguiente bloque fisico, o NULL si este es el ultimo. */
static Block *blk_next(Block *b)
{
    char *n = (char *)(b + 1) + blk_size(b);
    return n < sectionBrk ? (Block *)n : NULL;
}

/* Bloque fisico anterior, o NULL si este es el primero. */
static Block *blk_prev(Block *b)
{
    size_t ps = blk_prev_size(b);
    return ps == 0 ? NULL : (Block *)((char *)b - ps) - 1;
}

/*
 * ============================================================
 * VERIFICACION DEL HEAP
 * ============================================================
 */

/* Recorre el heap por aritmetica y verifica los invariantes. */
static bool check_heap(void)
{
    if (mediumFirst == NULL)
        return mediumLast == NULL;

    Block *prev = NULL;
    Block *b = mediumFirst;

    while ((uintptr_t)b < sectionBrk) {
        if (((uintptr_t)(b + 1)) % ALIGNMENT != 0) {
            printf("       heap: payload de %p desalineado\n", (void *)b);
            return false;
        }
        if (blk_size(b) % ALIGNMENT != 0) {
            printf("       heap: size=%zu de %p no es multiplo de %zu\n",
                   blk_size(b), (void *)b, (size_t)ALIGNMENT);
            return false;
        }
        if (!blk_is_small(b)) {
            printf("       heap: bloque %p sin flag de chico/mediano\n", (void *)b);
            return false;
        }
        if (prev == NULL) {
            if (b->prev_size != 0) {
                printf("       heap: el primer bloque tiene prev_size != 0\n");
                return false;
            }
        } else {
            if (blk_prev_size(b) != blk_size(prev)) {
                printf("       heap: prev_size=%zu pero el anterior mide %zu\n",
                       blk_prev_size(b), blk_size(prev));
                return false;
            }
            if (blk_prev_free(b) != blk_is_free(prev)) {
                printf("       heap: el bit 'anterior libre' de %p no coincide con el anterior\n",
                       (void *)b);
                return false;
            }
            if (blk_is_free(prev) && blk_is_free(b)) {
                printf("       heap: dos bloques libres consecutivos (falto coalescer)\n");
                return false;
            }
        }
        prev = b;
        b = (Block *)((char *)(b + 1) + blk_size(b));
    }

    if ((uintptr_t)b != sectionBrk) {
        printf("       heap: el recorrido termina en %p y sectionBrk es %p\n",
               (void *)b, (void *)sectionBrk);
        return false;
    }
    if (prev != mediumLast) {
        printf("       heap: smallMediumLast=%p pero el ultimo real es %p\n",
               (void *)mediumLast, (void *)prev);
        return false;
    }
    return true;
}

/* Heap sin inicializar, o formado por un unico bloque libre. */
static bool heap_is_clean(void)
{
    if (mediumFirst == NULL)
        return true;
    return mediumFirst == mediumLast && blk_is_free(mediumFirst);
}

#define PRECONDITION() \
    ASSERT(heap_is_clean(), "Precondicion: el heap arranca limpio (un unico bloque libre)")

/*
 * ============================================================
 * COALESCING
 * ============================================================
 * Cada test aloca un bloque "guard" despues de los que se liberan.
 * Sin el, el bloque fusionado se tragaria tambien el espacio libre
 * del final del heap y el tamaño no seria el que se quiere verificar.
 */

void test_collapse_two_Blocks(void)
{
    printf("\n--- test_collapse_two_Blocks ---\n");
    PRECONDITION();

    size_t sz_a = align_size(100);
    size_t sz_b = align_size(100);

    void *a = mi_malloc(100);
    void *b = mi_malloc(100);
    void *guard = mi_malloc(32);

    Block *BlockA = BLOCK_OF(a);
    Block *BlockB = BLOCK_OF(b);
    Block *BlockG = BLOCK_OF(guard);

    mi_free(a);
    mi_free(b);

    ASSERT(blk_is_free(BlockA),
           "El bloque fusionado queda libre");

    ASSERT(blk_next(BlockA) == BlockG,
           "El bloque fusionado termina justo donde empieza el guard");

    ASSERT(blk_size(BlockA) == sz_a + sizeof(Block) + sz_b,
           "El tamaño del bloque fusionado es correcto");

    ASSERT(blk_prev_free(BlockG) && blk_prev_size(BlockG) == blk_size(BlockA),
           "El guard registra al fusionado como anterior libre y con su tamaño");

    ASSERT(check_heap(),
           "El heap es consistente");

    mi_free(guard);

    ASSERT(heap_is_clean(),
           "Al liberar todo el heap vuelve a ser un unico bloque libre");
}

void test_collapse_next(void)
{
    printf("\n--- test_collapse_next ---\n");
    PRECONDITION();

    size_t sz_a = align_size(100);
    size_t sz_b = align_size(200);
    size_t sz_c = align_size(300);

    void *a = mi_malloc(100);
    void *b = mi_malloc(200);
    void *c = mi_malloc(300);
    void *guard = mi_malloc(32);

    Block *BlockA = BLOCK_OF(a);
    Block *BlockB = BLOCK_OF(b);
    Block *BlockG = BLOCK_OF(guard);

    mi_free(b);
    mi_free(c);

    ASSERT(blk_is_free(BlockB),
           "B+C queda libre");

    ASSERT(blk_next(BlockB) == BlockG,
           "B+C termina justo donde empieza el guard");

    ASSERT(blk_prev(BlockB) == BlockA,
           "B+C conserva a A como anterior");

    ASSERT(blk_next(BlockA) == BlockB,
           "A se encuentra con el bloque B+C a continuacion");

    ASSERT(!blk_prev_free(BlockB),
           "B+C sabe que su anterior (A) esta ocupado");

    ASSERT(blk_size(BlockB) == sz_b + sizeof(Block) + sz_c,
           "B+C tiene el tamaño correcto");

    ASSERT(blk_prev_free(BlockG) && blk_prev_size(BlockG) == blk_size(BlockB),
           "El guard registra a B+C como anterior libre y con su tamaño");

    ASSERT(check_heap(),
           "El heap es consistente");

    // Liberar A lo fusiona con B+C (su siguiente libre)
    mi_free(a);

    ASSERT(blk_size(BlockA) == sz_a + sizeof(Block) + sz_b + sizeof(Block) + sz_c,
           "Al liberar A se fusiona con B+C");

    mi_free(guard);

    ASSERT(heap_is_clean(),
           "Al liberar todo el heap vuelve a ser un unico bloque libre");
}

void test_collapse_previous(void)
{
    printf("\n--- test_collapse_previous ---\n");
    PRECONDITION();

    size_t sz_a = align_size(100);
    size_t sz_b = align_size(200);

    void *a = mi_malloc(100);
    void *b = mi_malloc(200);
    void *c = mi_malloc(300);

    Block *BlockA = BLOCK_OF(a);
    Block *BlockC = BLOCK_OF(c);

    mi_free(a);
    mi_free(b);

    ASSERT(blk_is_free(BlockA),
           "A+B queda libre");

    ASSERT(blk_next(BlockA) == BlockC,
           "A+B termina justo donde empieza C");

    ASSERT(blk_prev(BlockC) == BlockA,
           "C encuentra a A+B como bloque anterior");

    ASSERT(blk_prev_free(BlockC) && blk_prev_size(BlockC) == blk_size(BlockA),
           "C registra a A+B como anterior libre y con su tamaño");

    ASSERT(blk_size(BlockA) == sz_a + sizeof(Block) + sz_b,
           "A+B tiene el tamaño correcto");

    ASSERT(check_heap(),
           "El heap es consistente");

    mi_free(c);

    ASSERT(heap_is_clean(),
           "Al liberar todo el heap vuelve a ser un unico bloque libre");
}

void test_collapse_three_Blocks(void)
{
    printf("\n--- test_collapse_three_Blocks ---\n");
    PRECONDITION();

    size_t sz_a = align_size(100);
    size_t sz_b = align_size(200);
    size_t sz_c = align_size(300);

    void *a = mi_malloc(100);
    void *b = mi_malloc(200);
    void *c = mi_malloc(300);
    void *guard = mi_malloc(32);

    Block *BlockA = BLOCK_OF(a);
    Block *BlockG = BLOCK_OF(guard);

    mi_free(a);
    mi_free(b);
    mi_free(c);

    ASSERT(blk_is_free(BlockA),
           "El bloque final queda libre");

    ASSERT(blk_next(BlockA) == BlockG,
           "El bloque final termina justo donde empieza el guard");

    ASSERT(blk_size(BlockA) == sz_a + sizeof(Block) + sz_b + sizeof(Block) + sz_c,
           "El tamaño final es correcto con struct Block y alineación");

    ASSERT(blk_prev_free(BlockG) && blk_prev_size(BlockG) == blk_size(BlockA),
           "El guard registra al bloque final como anterior libre y con su tamaño");

    ASSERT(check_heap(),
           "El heap es consistente");

    mi_free(guard);

    ASSERT(heap_is_clean(),
           "Al liberar todo el heap vuelve a ser un unico bloque libre");
}

void test_no_collapse_through_allocated_Block(void)
{
    printf("\n--- test_no_collapse_through_allocated_Block ---\n");
    PRECONDITION();

    size_t sz_a = align_size(100);
    size_t sz_c = align_size(300);

    void *a = mi_malloc(100);
    void *b = mi_malloc(200);
    void *c = mi_malloc(300);
    void *guard = mi_malloc(32);

    Block *BlockA = BLOCK_OF(a);
    Block *BlockB = BLOCK_OF(b);
    Block *BlockC = BLOCK_OF(c);
    Block *BlockG = BLOCK_OF(guard);

    mi_free(a);
    mi_free(c);

    ASSERT(blk_is_free(BlockA),
           "A está libre");

    ASSERT(!blk_is_free(BlockB),
           "B sigue ocupado");

    ASSERT(blk_is_free(BlockC),
           "C está libre");

    ASSERT(blk_next(BlockA) == BlockB,
           "A sigue conectado con B");

    ASSERT(blk_next(BlockB) == BlockC,
           "B sigue conectado con C");

    ASSERT(blk_size(BlockA) == sz_a,
           "A no fue fusionado incorrectamente");

    ASSERT(blk_size(BlockC) == sz_c,
           "C no fue fusionado incorrectamente");

    // Los bits "anterior libre" se actualizan aunque no haya fusion
    ASSERT(blk_prev_free(BlockB),
           "B sabe que su anterior (A) está libre");

    ASSERT(!blk_prev_free(BlockC),
           "C sabe que su anterior (B) está ocupado");

    ASSERT(blk_prev_free(BlockG),
           "El guard sabe que su anterior (C) está libre");

    ASSERT(check_heap(),
           "El heap es consistente");

    mi_free(b);   // fusiona A+B+C
    mi_free(guard);

    ASSERT(heap_is_clean(),
           "Al liberar todo el heap vuelve a ser un unico bloque libre");
}

/*
 * ============================================================
 * SPLITTING
 * ============================================================
 * 2000 bytes ya es un bloque GRANDE (> MIN_LARGE_SIZE): va por mmap y no
 * se reutiliza para chicos. Para tener un hueco libre que se pueda partir
 * se usa un bloque de 512 (el maximo de la zona chica) rodeado por un guard.
 */

void test_split_Block(void)
{
    printf("\n--- test_split_Block ---\n");
    PRECONDITION();

    size_t sz_small = align_size(100);

    void *original = mi_malloc(512);
    void *guard = mi_malloc(32);
    Block *originalBlock = BLOCK_OF(original);
    Block *guardBlock = BLOCK_OF(guard);

    mi_free(original);                    // hueco libre de 512 bytes

    void *small = mi_malloc(100);         // lo parte
    Block *smallBlock = BLOCK_OF(small);
    Block *remainingBlock = blk_next(smallBlock);

    ASSERT(smallBlock == originalBlock,
           "Se reutiliza el bloque libre original");

    ASSERT(!blk_is_free(smallBlock),
           "El bloque reutilizado queda ocupado");

    ASSERT(blk_size(smallBlock) == sz_small,
           "El bloque reutilizado tiene el tamaño alineado (112)");

    ASSERT(remainingBlock != NULL && remainingBlock != guardBlock,
           "Se crea un bloque para el espacio sobrante");

    if (remainingBlock != NULL && remainingBlock != guardBlock) {
        ASSERT(blk_is_free(remainingBlock),
               "El bloque sobrante queda libre");

        ASSERT(blk_prev(remainingBlock) == smallBlock,
               "El bloque sobrante encuentra al bloque usado como anterior");

        ASSERT(!blk_prev_free(remainingBlock) &&
               blk_prev_size(remainingBlock) == sz_small,
               "El sobrante registra al usado como anterior ocupado y con su tamaño");

        ASSERT(blk_size(remainingBlock) == align_size(512) - sizeof(Block) - sz_small,
               "El bloque sobrante tiene el tamaño que corresponde");

        ASSERT(blk_next(remainingBlock) == guardBlock &&
               blk_prev_free(guardBlock) &&
               blk_prev_size(guardBlock) == blk_size(remainingBlock),
               "El guard registra al sobrante como anterior libre y con su tamaño");
    }

    ASSERT(check_heap(),
           "El heap es consistente");

    mi_free(small);
    mi_free(guard);

    ASSERT(heap_is_clean(),
           "Al liberar todo el heap vuelve a ser un unico bloque libre");
}

void test_split_and_reuse(void)
{
    printf("\n--- test_split_and_reuse ---\n");
    PRECONDITION();

    void *large = mi_malloc(512);
    void *guard = mi_malloc(32);
    mi_free(large);

    void *small = mi_malloc(100);
    Block *smallBlock = BLOCK_OF(small);
    Block *remainingBlock = blk_next(smallBlock);

    void *another = mi_malloc(100);
    Block *anotherBlock = BLOCK_OF(another);

    ASSERT(remainingBlock != NULL && remainingBlock != BLOCK_OF(guard),
           "Existe espacio sobrante");

    ASSERT(anotherBlock == remainingBlock,
           "El espacio sobrante fue reutilizado");

    ASSERT(!blk_is_free(anotherBlock),
           "El bloque reutilizado queda ocupado");

    ASSERT(check_heap(),
           "El heap es consistente");

    mi_free(small);
    mi_free(another);
    mi_free(guard);

    ASSERT(heap_is_clean(),
           "Al liberar todo el heap vuelve a ser un unico bloque libre");
}

/*
 * ============================================================
 * SPLITTING + COALESCING
 * ============================================================
 */

void test_split_then_collapse(void)
{
    printf("\n--- test_split_then_collapse ---\n");
    PRECONDITION();

    void *large = mi_malloc(512);
    void *guard = mi_malloc(32);
    Block *largeBlock = BLOCK_OF(large);
    size_t size_before_split = blk_size(largeBlock);

    mi_free(large);

    void *small = mi_malloc(100);
    Block *smallBlock = BLOCK_OF(small);

    mi_free(small);

    ASSERT(blk_is_free(smallBlock),
           "El bloque usado vuelve a quedar libre");

    ASSERT(blk_size(smallBlock) == size_before_split,
           "Al re-fusionarse recupera el tamaño exacto antes del split");

    ASSERT(check_heap(),
           "El heap es consistente");

    mi_free(guard);

    ASSERT(heap_is_clean(),
           "Al liberar todo el heap vuelve a ser un unico bloque libre");
}

/*
 * ============================================================
 * NUEVOS: INVARIANTES DE LA METADATA
 * ============================================================
 */

/* Liberar un bloque sin fusion tiene que encender el bit "anterior libre"
 * del siguiente, y volver a alocarlo tiene que apagarlo SIN tocar el tamaño. */
void test_free_and_realloc_keep_prev_bit_in_sync(void)
{
    printf("\n--- test_free_and_realloc_keep_prev_bit_in_sync ---\n");
    PRECONDITION();

    void *a = mi_malloc(100);
    void *b = mi_malloc(200);
    void *c = mi_malloc(300);

    Block *BlockB = BLOCK_OF(b);
    Block *BlockC = BLOCK_OF(c);
    size_t sz_b = blk_size(BlockB);

    mi_free(b);                           // no hay fusion: A y C estan ocupados

    ASSERT(blk_prev_free(BlockC),
           "Al liberar B (sin fusion) C marca a su anterior como libre");

    ASSERT(blk_prev_size(BlockC) == sz_b,
           "El tamaño anterior de C sigue siendo el de B");

    void *b2 = mi_malloc(200);            // reutiliza el hueco de B

    ASSERT(b2 == b,
           "Se reutiliza el hueco de B");

    ASSERT(!blk_prev_free(BlockC),
           "Al volver a ocupar B, C marca a su anterior como ocupado");

    ASSERT(blk_prev_size(BlockC) == sz_b,
           "El tamaño anterior de C NO se corrompe al cambiar el bit");

    ASSERT(check_heap(),
           "El heap es consistente");

    mi_free(a);
    mi_free(b2);
    mi_free(c);

    ASSERT(heap_is_clean(),
           "Al liberar todo el heap vuelve a ser un unico bloque libre");
}

/* Un bloque entregado SIN partir (el sobrante seria menor que header + MIN_SIZE)
 * es mas grande que lo pedido. Aun asi tiene que seguir clasificado como chico:
 * clasificar por tamaño haria que mi_free lo mande a munmap. */
void test_unsplit_block_stays_small_after_free(void)
{
    printf("\n--- test_unsplit_block_stays_small_after_free ---\n");
    PRECONDITION();

    void *a = mi_malloc(64);
    void *guard = mi_malloc(32);
    mi_free(a);                           // hueco libre de 64 bytes

    void *p = mi_malloc(48);              // 64 < 48 + header + MIN_SIZE: no se parte
    Block *BlockP = BLOCK_OF(p);

    ASSERT(p == a,
           "Se reutiliza el hueco de 64 bytes");

    ASSERT(blk_size(BlockP) == 64,
           "El bloque se entrega entero (sin partir): mide 64 aunque se pidieron 48");

    ASSERT(blk_is_small(BlockP),
           "El bloque sigue marcado como chico/mediano");

    mi_free(p);

    ASSERT(blk_is_free(BlockP) && blk_is_small(BlockP),
           "Tras mi_free queda libre y sigue marcado como chico/mediano");

    ASSERT(check_heap(),
           "El heap es consistente");

    mi_free(guard);

    ASSERT(heap_is_clean(),
           "Al liberar todo el heap vuelve a ser un unico bloque libre");
}

void test_pointers_are_aligned(void)
{
    printf("\n--- test_pointers_are_aligned ---\n");
    PRECONDITION();

    void *p[64];
    bool all_aligned = true;
    bool all_big_enough = true;

	//Testeamos desde i=16 para bloques medianos
    for (size_t i = 16; i < 64; i++) {
        p[i] = mi_malloc(i + 1);
        if (p[i] == NULL || ((uintptr_t)p[i]) % ALIGNMENT != 0)
            all_aligned = false;
        else if (blk_size(BLOCK_OF(p[i])) < i + 1)
            all_big_enough = false;
    }

    ASSERT(all_aligned,
           "Todos los punteros devueltos estan alineados a ALIGNMENT");

    ASSERT(all_big_enough,
           "Cada bloque tiene al menos el tamaño pedido");

    ASSERT(check_heap(),
           "El heap es consistente");

    for (size_t i = 16; i < 64; i++)
        mi_free(p[i]);

    ASSERT(heap_is_clean(),
           "Al liberar todo el heap vuelve a ser un unico bloque libre");
}

void test_malloc_zero(void)
{
    printf("\n--- test_malloc_zero ---\n");
    PRECONDITION();

    void *p = mi_malloc(0);
    void *q = mi_malloc(32);

    ASSERT(p != NULL,
           "mi_malloc(0) devuelve un puntero (no NULL)");

    if (p != NULL) {
        ASSERT(((uintptr_t)p) % ALIGNMENT == 0,
               "El puntero de mi_malloc(0) esta alineado");

        ASSERT(((char*)p >= smallSectionStart && (char*)p < smallSectionEnd),
               "mi_malloc(0) devuelve un smallblock");

        ASSERT(p != q,
               "mi_malloc(0) y otra alocacion devuelven punteros distintos");
    }

    ASSERT(check_heap(),
           "El heap es consistente");

    mi_free(p);
    mi_free(q);

    ASSERT(heap_is_clean(),
           "Al liberar todo el heap vuelve a ser un unico bloque libre");
}

void test_large_block_is_not_in_small_heap(void)
{
    printf("\n--- test_large_block_is_not_in_small_heap ---\n");
    PRECONDITION();

    void *big = mi_malloc(MIN_LARGE_SIZE + 1);
    void *small = mi_malloc(MIN_LARGE_SIZE);

    ASSERT(big != NULL && small != NULL,
           "Se pudieron alocar un bloque grande y uno chico");

    ASSERT(((uintptr_t)big) % ALIGNMENT == 0,
           "El puntero del bloque grande esta alineado");

    ASSERT(!blk_is_small(BLOCK_OF(big)),
           "MIN_LARGE_SIZE + 1 va a un bloque grande (mmap directo)");

    ASSERT(blk_is_small(BLOCK_OF(small)),
           "MIN_LARGE_SIZE va a la zona chica/mediana");

    ASSERT(check_heap(),
           "El heap chico/mediano no se ve afectado por el bloque grande");

    mi_free(big);
    mi_free(small);

    ASSERT(heap_is_clean(),
           "Al liberar todo el heap vuelve a ser un unico bloque libre");
}

/*
 * ============================================================
 * MAIN
 * ============================================================
 */

int main(void)
{
    test_collapse_two_Blocks();
    test_collapse_next();
    test_collapse_previous();
    test_collapse_three_Blocks();
    test_no_collapse_through_allocated_Block();

    test_split_Block();
    test_split_and_reuse();

    test_split_then_collapse();

    test_free_and_realloc_keep_prev_bit_in_sync();
    test_unsplit_block_stays_small_after_free();
    test_pointers_are_aligned();
    test_malloc_zero();
    test_large_block_is_not_in_small_heap();

    printf("\n=================================\n");
    printf("Tests ejecutados: %d\n", tests_run);
    printf("Tests fallidos:   %d\n", tests_failed);
    printf("=================================\n");

    return tests_failed != 0;
}
