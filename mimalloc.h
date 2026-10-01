#ifndef MIMALLOC
#define MIMALLOC

#include <stdbool.h>

typedef struct blockData{
    int size;
    bool free;
    void* data;
    struct blockData* next;
} block;

void* mi_malloc(int size);

void mi_free(void* pointer);

extern block* first;
extern block* last;

#endif