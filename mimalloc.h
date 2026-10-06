#ifndef MIMALLOC
#define MIMALLOC
#define MIN_SIZE 16
#include <stdalign.h>
#include <stddef.h>
#include <stdbool.h>
#include <sys/mman.h>
#include <pthread.h>
#define ALIGNMENT alignof(max_align_t)
#define BLOCK_SIZE sizeof(Block)
#define MAX_SBRK_SIZE 512

typedef struct BlockData{
    size_t size;
    bool free;
    bool isSbrkBlock;
    struct BlockData* next;
    struct BlockData* prev;
} Block;

void* mi_malloc(size_t size);

void mi_free(void* pointer);

void cleanDebug();

size_t align_size(size_t size);

extern Block* sbrkFirst;
extern Block* sbrkLast;
extern Block* mmapFirst;
extern Block* mmapLast;
extern pthread_mutex_t sbrkMutex;
extern pthread_mutex_t mmapMutex;

#endif
