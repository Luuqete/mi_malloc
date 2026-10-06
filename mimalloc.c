#include <unistd.h>
#include <stdio.h> 
#include <stdlib.h>
#include <string.h>
#include "./mimalloc.h"
#define DEBUGGIN 1


#define DEBUGGING_MESSAGE(...)                                  \
    do {                                                        \
        if (DEBUGGIN) {                                         \
            printf(__VA_ARGS__);                                \
        }                                                       \
    } while (0)


Block* sbrkFirst = NULL;
Block* sbrkLast = NULL;
Block* mmapFirst = NULL;
Block* mmapLast = NULL;
pthread_mutex_t sbrkMutex = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t mmapMutex = PTHREAD_MUTEX_INITIALIZER;
size_t align_size(size_t size) {
    return (size + ALIGNMENT - 1) & ~(ALIGNMENT - 1);
}

void showBlock(Block* data){
    if(data != NULL){
        DEBUGGING_MESSAGE("size: %li \n",data->size);
        DEBUGGING_MESSAGE("free: %i \n",data->free);
        DEBUGGING_MESSAGE("isSbrkBlock %i\n",data->isSbrkBlock);
        DEBUGGING_MESSAGE("nextNull: %i \n",data->next == NULL);
        DEBUGGING_MESSAGE("prevNull: %i \n",data->prev == NULL);
        DEBUGGING_MESSAGE("path %p \n",(void*)data);
    } else {
        DEBUGGING_MESSAGE("NULL \n");
    }
}

void collapse(Block* blockData, Block* next){
	DEBUGGING_MESSAGE("COLLAPSE\n");
	blockData->size += BLOCK_SIZE + next->size;
	blockData->next = next->next;
	if(next->next != NULL){
		next->next->prev = blockData;
	}
	if(next == sbrkLast){
		sbrkLast = blockData;
	}
}

void try_collapse(Block* blockData){
    if(blockData == NULL){
        return;
    }
    Block* next = blockData->next;
    DEBUGGING_MESSAGE("CHECK COLLAPSE\n");
    if(((blockData->free && next != NULL && next->free))){
        collapse(blockData,next);
    } 
    
    if(blockData->prev != NULL && blockData->prev->free){
        DEBUGGING_MESSAGE("LET'S COLLAPSE PREV\n");
        collapse(blockData->prev,blockData);
    }
    DEBUGGING_MESSAGE("AFTER TRY COLLAPSE\n");
    showBlock(blockData);
}

void trySplit(Block* BlockData, size_t sizeMin){
    DEBUGGING_MESSAGE("CHECK SPLIT\n");
    if(BlockData->size >= sizeMin + BLOCK_SIZE + MIN_SIZE){
        DEBUGGING_MESSAGE("LET'S SPLIT\n");
        Block* aux =  (Block*)((char*)BlockData + BLOCK_SIZE + sizeMin);
        aux->size = BlockData->size - BLOCK_SIZE - sizeMin;
        aux->free = true;
        aux->next = BlockData->next;
        aux->prev = BlockData;
        BlockData->next = aux;
        if(aux->next != NULL){
            aux->next->prev = aux;
        }

        if(BlockData == sbrkLast){
            sbrkLast = aux;
        }
        BlockData->size = sizeMin;
        BlockData->next = aux;
        DEBUGGING_MESSAGE("AFTER SPLIT BlockDATA\n");
        showBlock(BlockData);
        DEBUGGING_MESSAGE("AFTER SPLIT AUX\n");
        showBlock(aux);
    }
}

Block* lookForFreeBlock(size_t size){
    DEBUGGING_MESSAGE("Comienza la busqueda de un bloque libre\n");
    Block* aux = sbrkFirst;
    DEBUGGING_MESSAGE("bloque candidato\n");
    showBlock(aux);
    while( aux != NULL && !(aux->free == true && aux->size >= size)){
        aux = aux->next;
        DEBUGGING_MESSAGE("bloque candidato\n");
        showBlock(aux);
    }

    return aux;
}

void setUpBlock(Block* block, size_t size){
    block->size = size;
    block->free = false;
    block->next = NULL;
    block->prev = NULL;
}

Block* createNewSbrkBlock(size_t size){
    Block* toRet = (Block*)(sbrk(BLOCK_SIZE + size));
    DEBUGGING_MESSAGE("No se encontró bloque libre, se creó un bloque en la dirección: %p \n",(void*)toRet);

    if(toRet == (Block*)-1){
        return (Block*)-1;
    }

    if(sbrkFirst == NULL){
        sbrkFirst = toRet;
        sbrkLast = toRet;
    }

    setUpBlock(toRet,size);

    if(sbrkLast != toRet){
        sbrkLast->next = toRet;
        toRet->prev = sbrkLast;
    } 
    toRet->isSbrkBlock = true;
    sbrkLast = toRet;
    return toRet;
}

void* sbrkMalloc(size_t size){
	DEBUGGING_MESSAGE("SBRK MUTEX LOCKED\n");
	pthread_mutex_lock(&sbrkMutex);
    Block* toRet = NULL;

    if(sbrkFirst != NULL){

        Block* aux = lookForFreeBlock(size);
        DEBUGGING_MESSAGE("LOOK FOR Block DEVOLVIO: %p\n",aux);
        if(aux != NULL){

            DEBUGGING_MESSAGE("Se encontró bloque libre, dirección: %p \n",(void*)aux);
            trySplit(aux,size);
            aux->free = false;
            DEBUGGING_MESSAGE("SBRK MUTEX UNLOCKED\n");
			pthread_mutex_unlock(&sbrkMutex);
            return (void*)(aux + 1);
        }

    }

    toRet = createNewSbrkBlock(size);
    
    if(toRet==(Block*)-1){
        return NULL;
    }
    DEBUGGING_MESSAGE("SBRK MUTEX UNLOCKED\n");
    pthread_mutex_unlock(&sbrkMutex);
    return (void*)(toRet + 1);
}

void* mmapMalloc(size_t size){
	DEBUGGING_MESSAGE("MMAP MUTEX LOCKED\n");
	pthread_mutex_lock(&mmapMutex);
    Block* toRet = (Block*)mmap(
    NULL, BLOCK_SIZE + size, 
    PROT_READ | PROT_WRITE, 
    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    
    if(toRet == MAP_FAILED){
        return NULL;
    }

    setUpBlock(toRet,size);
    toRet->isSbrkBlock = false;

    if(mmapFirst == NULL){
        mmapFirst = toRet;
        mmapLast = toRet;
    }

    if(mmapLast != toRet){
        mmapLast->next = toRet;
        toRet->prev = mmapLast;
    } 
    
    mmapLast = toRet;
    DEBUGGING_MESSAGE("MMAP BLOCK CREATED AT %p\n",toRet);
    DEBUGGING_MESSAGE("MMAP MUTEX UNLOCKED\n");
    pthread_mutex_unlock(&mmapMutex);
    return (void*)(toRet + 1);

}

void* mi_malloc(size_t s){
	DEBUGGING_MESSAGE("MALLOC CALLED\n");
    size_t size = align_size(s);
    DEBUGGING_MESSAGE("SOLICITADO %li \n",size);
    if(size <= MAX_SBRK_SIZE){
        DEBUGGING_MESSAGE("WE'LL USE A SBRK BLOCK\n");
        return sbrkMalloc(size);
    }
    DEBUGGING_MESSAGE("WE'LL USE A MMAP BLOCK");
    return mmapMalloc(size);
    

}

void mmapFree(Block* block){
	DEBUGGING_MESSAGE("MMAP MUTEX LOCKED\n");
	pthread_mutex_lock(&mmapMutex);
    if (block->prev != NULL) {
        block->prev->next = block->next;
    } else {
        mmapFirst = block->next;
    }

    if (block->next != NULL) {
        block->next->prev = block->prev;
    } else {
        mmapLast = block->prev;
    }

    munmap(block, BLOCK_SIZE +  block->size);
    DEBUGGING_MESSAGE("MMAP BLOCK FREE\n");
    DEBUGGING_MESSAGE("MMAP MUTEX UNLOCKED\n");
    pthread_mutex_unlock(&mmapMutex);
}

void sbrkFree(Block* block){
	DEBUGGING_MESSAGE("SBRK MUTEX LOCKED\n");
	pthread_mutex_lock(&sbrkMutex);
	if(block->free){
		abort(); //Double free
	}
	block->free = true;
	DEBUGGING_MESSAGE("after free\n");
	DEBUGGING_MESSAGE("\n");
	showBlock(block);
	DEBUGGING_MESSAGE("\n");
	try_collapse(block);
	DEBUGGING_MESSAGE("SBRK MUTEX UNLOCKED\n");
	pthread_mutex_unlock(&sbrkMutex);
}

void mi_free(void* dataPointer){
	DEBUGGING_MESSAGE("FREE CALLED\n");
    Block* block = (Block*)dataPointer - 1;
    if(block->isSbrkBlock){
         sbrkFree(block);
    }else{ 
        mmapFree(block);
    }
    
}

//DEBUG METHODS

void cleanDebug(){
    mmapFirst = NULL;
    mmapLast = NULL;
    sbrkFirst = NULL;
    sbrkLast = NULL;
}
