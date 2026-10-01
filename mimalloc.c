#include <unistd.h>
#include <stdio.h> 
#include <string.h>
#include "./mimalloc.h"
#define DEBUGGIN 0

#define DEBUGGING_MESSAGE(...)                                  \
    do {                                                        \
        if (DEBUGGIN) {                                         \
            printf(__VA_ARGS__);                                \
        }                                                       \
    } while (0)


block* first = NULL;
block* last = NULL;

void showBlock(block* data){
    if(data != NULL){
        DEBUGGING_MESSAGE("size: %i \n",data->size);
        DEBUGGING_MESSAGE("free: %i \n",data->free);
        DEBUGGING_MESSAGE("nextNull: %i \n",data->next == NULL);
        DEBUGGING_MESSAGE("path %i \n",data);
    } else {
        DEBUGGING_MESSAGE("NULL \n");
    }
}


void* mi_malloc(int size){
    block* toRet = NULL;

    DEBUGGING_MESSAGE("Solicitado %i \n",size);

    if(first != NULL){

        DEBUGGING_MESSAGE("Comienza la busqueda de un bloque libre\n");
        block* aux = first;
        DEBUGGING_MESSAGE("bloque candidato\n");
        showBlock(aux);
        while( aux != NULL && !(aux->free == true && aux->size >= size)){
            aux = aux->next;
            DEBUGGING_MESSAGE("bloque candidato\n");
            showBlock(aux);
        }
        if(aux != NULL){

            DEBUGGING_MESSAGE("Se encontró bloque libre, dirección: %i \n",aux);
            aux->free = false;
            return aux->data;
        }

    }

    toRet = (block*)sbrk(sizeof(block) + size);
    DEBUGGING_MESSAGE("No se encontró bloque libre, se creó un bloque en la dirección: %i \n",toRet);

    if(toRet==(block*)-1){
        return NULL;
    }
    if(first == NULL){
        first = toRet;
        last = toRet;
    }
    toRet->size = size;
    toRet->free = false;
    toRet->data = toRet + 1;
    toRet->next = NULL;
    if(last != toRet){
        last->next = toRet;
    }
    last = toRet;
    
    
    return toRet->data;

}

void mi_free(void* dataPointer){
    block* blockData = (block*)dataPointer - 1;
    blockData->free = true;
    DEBUGGING_MESSAGE("after free\n");
    DEBUGGING_MESSAGE("\n");
    showBlock(blockData);
    DEBUGGING_MESSAGE("\n");
}