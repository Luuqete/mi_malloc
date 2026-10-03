#ifndef MIMALLOC
#define MIMALLOC
#define MIN_SIZE 16
#include <stdalign.h>
#include <stddef.h>

#define ALIGNMENT alignof(max_align_t)
#include <stdbool.h>

typedef struct blockData{
    size_t size;
    bool free;
    void* data;
    struct blockData* next;
    struct blockData* prev;
} block;

void* mi_malloc(size_t size);

void mi_free(void* pointer);

size_t align_size(size_t size);

extern block* first;
extern block* last;

#endif