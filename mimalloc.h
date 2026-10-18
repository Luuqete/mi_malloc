#ifndef MIMALLOC
#define MIMALLOC
#define MIN_SIZE 16
#include <stdalign.h> //Align
#include <stddef.h>
#include <stdbool.h>
#include <sys/mman.h>
#include <pthread.h> //Mutexes
#include <stdint.h> //SIZE_MAX
#define ALIGNMENT alignof(max_align_t)
#define BLOCK_SIZE sizeof(Block)
#define MIN_LARGE_SIZE 512
#define PAGE_SIZE sysconf(_SC_PAGESIZE)
#define RELEASE_THRESHOLD (2 * (size_t)PAGE_SIZE)

#ifndef REGION_SIZE
#define REGION_SIZE (1UL << 30)
#endif


typedef struct BlockData{
    size_t size;
    bool free;
    bool isSmallMediumBlock;
    struct BlockData* next;
    struct BlockData* prev;
} Block;

void* mi_malloc(size_t size);

void mi_free(void* pointer);

void cleanDebug();

size_t align_size(size_t size);

extern Block* smallMediumFirst;
extern Block* smallMediumLast;
extern Block* largeFirst;
extern Block* largeLast;
extern pthread_mutex_t smallMediumMutex;
extern pthread_mutex_t largeMutex;

#endif
