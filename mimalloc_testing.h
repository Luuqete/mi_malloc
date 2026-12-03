#ifndef MIMALLOC
#define MIMALLOC
#define MIN_SIZE 16
#define MIN_MEDIUM_SIZE 32
#include <stdalign.h> //Align
#include <stddef.h>
#include <stdbool.h>
#include <sys/mman.h>
#include <pthread.h> //Mutexes
#include <stdint.h> //SIZE_MAX
#define ALIGNMENT alignof(max_align_t)
#define BLOCK_SIZE sizeof(Block)
#define MIN_LARGE_SIZE 512
//#define PAGE_SIZE sysconf(_SC_PAGESIZE)
#define PAGE_SIZE 4096
#define RELEASE_THRESHOLD (2 * (size_t)PAGE_SIZE)
#define BITMAP_SIZE ((PAGE_SIZE / MIN_SIZE) / 8)
#ifndef REGION_SIZE
#define REGION_SIZE (64UL << 30)
#endif



typedef struct BlockData{
    size_t size;
    size_t prev_size; //Only valid if 0x1 bit is 1
    //struct BlockData* next_free;
} Block;

typedef struct FreeMetadata{
	Block* next_free;
	Block* prev_free;
} FreeBlock;

void* mi_malloc(size_t size);

void mi_free(void* pointer);

void cleanDebug(void);

size_t align_size(size_t size);

extern Block* mediumFirst;
extern Block* mediumLast;
extern pthread_mutex_t mediumMutex;
extern pthread_mutex_t smallMutex;
extern uintptr_t smallSectionStart;
extern uintptr_t smallSectionEnd;
extern uintptr_t sectionBrk;
extern uintptr_t sectionFinal;
#endif
