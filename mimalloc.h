#ifndef MIMALLOC
#define MIMALLOC

void* mi_malloc(int size);

void mi_free(void* pointer);

#endif