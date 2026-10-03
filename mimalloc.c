#include <unistd.h>
#include <stdio.h> 
#include <string.h>
#include "./mimalloc.h"
#define DEBUGGIN 0
#define BLOCK_SIZE sizeof(block)

#define DEBUGGING_MESSAGE(...)                                  \
    do {                                                        \
        if (DEBUGGIN) {                                         \
            printf(__VA_ARGS__);                                \
        }                                                       \
    } while (0)


block* first = NULL;
block* last = NULL;

size_t align_size(size_t size) {
    return (size + ALIGNMENT - 1) & ~(ALIGNMENT - 1);
}

void showBlock(block* data){
    if(data != NULL){
        DEBUGGING_MESSAGE("size: %li \n",data->size);
        DEBUGGING_MESSAGE("free: %i \n",data->free);
        DEBUGGING_MESSAGE("nextNull: %i \n",data->next == NULL);
        DEBUGGING_MESSAGE("path %p \n",(void*)data);
    } else {
        DEBUGGING_MESSAGE("NULL \n");
    }
}

void try_collapse(block* blockData){
    if(blockData == NULL){
        return;
    }
    block* next = blockData->next;
    DEBUGGING_MESSAGE("CHECK COLLAPSE\n");
    if(((blockData->free && next != NULL && next->free))){
        DEBUGGING_MESSAGE("COLLAPSE\n");
        blockData->size += BLOCK_SIZE + next->size;
        blockData->next = next->next;
        if(next->next != NULL){
            next->next->prev = blockData;
        }
        if(next == last){
            last = blockData;
        }
    } 
    
    if(blockData->prev != NULL){
        DEBUGGING_MESSAGE("LET'S COLLAPSE PREV\n");
        try_collapse(blockData->prev);
    }
    DEBUGGING_MESSAGE("AFTER TRY COLLAPSE\n");
    showBlock(blockData);
}

void trySplit(block* blockData, size_t sizeMin){
    DEBUGGING_MESSAGE("CHECK SPLIT\n");
    if(blockData->size >= sizeMin + BLOCK_SIZE + MIN_SIZE){
        DEBUGGING_MESSAGE("LET'S SPLIT\n");
        block* aux =  (block*)((char*)blockData + BLOCK_SIZE + sizeMin);
        aux->size = blockData->size - BLOCK_SIZE - sizeMin;
        aux->free = true;
        aux->next = blockData->next;
        aux->prev = blockData;
        aux->data = (void*)(aux + 1);
        blockData->next = aux;
        if(aux->next != NULL){
            aux->next->prev = aux;
        }

        if(blockData == last){
            last = aux;
        }
        blockData->size = sizeMin;
        blockData->next = aux;
        DEBUGGING_MESSAGE("AFTER SPLIT BLOCKDATA\n");
        showBlock(blockData);
        DEBUGGING_MESSAGE("AFTER SPLIT AUX\n");
        showBlock(aux);
    }
}

block* lookForFreeBlock(size_t size){
    DEBUGGING_MESSAGE("Comienza la busqueda de un bloque libre\n");
    block* aux = first;
    DEBUGGING_MESSAGE("bloque candidato\n");
    showBlock(aux);
    while( aux != NULL && !(aux->free == true && aux->size >= size)){
        aux = aux->next;
        DEBUGGING_MESSAGE("bloque candidato\n");
        showBlock(aux);
    }

    return aux;
}

bolck* createNewBlock(size_t size){
    block* toRet = (block*)sbrk(BLOCK_SIZE + size);
    DEBUGGING_MESSAGE("No se encontró bloque libre, se creó un bloque en la dirección: %p \n",(void*)toRet);

    if(first == NULL){
        first = toRet;
        last = toRet;
    }
    toRet->size = size;
    toRet->free = false;
    toRet->data = toRet + 1;
    toRet->next = NULL;
    toRet->prev = NULL;
    if(last != toRet){
        last->next = toRet;
        toRet->prev = last;
    } 
    last = toRet;
    return toRet;
}

void* mi_malloc(size_t s){
    size_t size = align_size(s);
    block* toRet = NULL;
    DEBUGGING_MESSAGE("Solicitado %li \n",size);

    if(first != NULL){

        block* aux = lookForFreeBlock(size);
        DEBUGGING_MESSAGE("LOOK FOR BLOCK DEVOLVIO: %p\n",aux);
        if(aux != NULL){

            DEBUGGING_MESSAGE("Se encontró bloque libre, dirección: %p \n",(void*)aux);
            trySplit(aux,size);
            aux->free = false;
            return aux->data;
        }

    }

    toRet = createNewBlock(size);
    
    if(toRet==(block*)-1){
        return NULL;
    }
    return toRet->data;

}

void mi_free(void* dataPointer){
    block* blockData = (block*)dataPointer - 1;
    blockData->free = true;
    DEBUGGING_MESSAGE("after free\n");
    DEBUGGING_MESSAGE("\n");
    showBlock(blockData);
    DEBUGGING_MESSAGE("\n");
    try_collapse(blockData);
}