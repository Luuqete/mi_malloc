#include <unistd.h>
#include <stdio.h> 
#include <stdlib.h>
#include <string.h>
#include "./mimalloc.h"
#include <stdint.h>   // uintptr_t

#define DEBUGGIN 0


#define DEBUGGING_MESSAGE(...)                                  \
    do {                                                        \
        if (DEBUGGIN) {                                         \
            printf(__VA_ARGS__);                                \
        }                                                       \
    } while (0)


Block* smallMediumFirst = NULL;
Block* smallMediumLast = NULL;
Block* largeFirst = NULL;
Block* largeLast = NULL;
char* sectionBrk = NULL;
char* sectionFinal = NULL;
pthread_mutex_t smallMediumMutex = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t largeMutex = PTHREAD_MUTEX_INITIALIZER;
size_t align_size(size_t size) {
    return (size + ALIGNMENT - 1) & ~(ALIGNMENT - 1);
}

int freeBLocks = 0;

void showBlock(Block* data){
    if(data != NULL){
        DEBUGGING_MESSAGE("size: %li \n",data->size);
        DEBUGGING_MESSAGE("free: %i \n",data->free);
        DEBUGGING_MESSAGE("isSmallMediumBlock %i\n",data->isSmallMediumBlock);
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
	if(next == smallMediumLast){
		smallMediumLast = blockData;
	}
}

Block* try_collapse(Block* blockData){
    if(blockData == NULL){
        return NULL;
    }
    Block* toRet = blockData; 
    Block* next = blockData->next;
    DEBUGGING_MESSAGE("CHECK COLLAPSE\n");
    if(((blockData->free && next != NULL && next->free))){
        collapse(blockData,next);
    } 
    
    if(blockData->prev != NULL && blockData->prev->free){
        DEBUGGING_MESSAGE("LET'S COLLAPSE PREV\n");
        toRet = blockData->prev;
        collapse(blockData->prev,blockData);
    }
    DEBUGGING_MESSAGE("AFTER TRY COLLAPSE\n");
    showBlock(blockData);
    return toRet;
}

void trySplit(Block* BlockData, size_t sizeMin){
    DEBUGGING_MESSAGE("CHECK SPLIT\n");
    if(BlockData->size >= sizeMin + BLOCK_SIZE + MIN_SIZE){
        DEBUGGING_MESSAGE("LET'S SPLIT\n");
        Block* aux =  (Block*)((char*)BlockData + BLOCK_SIZE + sizeMin);
        aux->size = BlockData->size - BLOCK_SIZE - sizeMin;
        aux->free = true;
        aux->isSmallMediumBlock = true;
        aux->next = BlockData->next;
        aux->prev = BlockData;
        BlockData->next = aux;
        if(aux->next != NULL){
            aux->next->prev = aux;
        }

        if(BlockData == smallMediumLast){
            smallMediumLast = aux;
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
    Block* aux = smallMediumFirst;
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

Block* createNewsmallMediumBlock(size_t size){
    if(sectionBrk + size < sectionFinal){
		mprotect(sectionBrk,PAGE_SIZE, PROT_READ | PROT_WRITE);
		if(smallMediumLast->free){
			smallMediumLast->size += PAGE_SIZE;
		} else{
			Block* aux = (Block*)sectionBrk;
			aux->prev = smallMediumLast;
			aux->next = NULL;
			aux->size = PAGE_SIZE - BLOCK_SIZE;
			aux->free = true;
			aux->isSmallMediumBlock = true;
			
			smallMediumLast->next = aux;
			smallMediumLast = aux;
		}
		sectionBrk += PAGE_SIZE;
		
		trySplit(smallMediumLast,size);
		DEBUGGING_MESSAGE("\n POSITION BRK %p \n",sectionBrk);
	} else{
	//Acá pediría otra región supongo. TODO pensar al respecto. 
	//Por ahora asumamos que siempre tenemos espacio
	return NULL;
	}
    return smallMediumLast->prev;
}

void* smallMediumMalloc(size_t size){
	DEBUGGING_MESSAGE("smallMedium MUTEX LOCKED\n");
	pthread_mutex_lock(&smallMediumMutex);
	if(smallMediumFirst == NULL){
		DEBUGGING_MESSAGE("INICIO BLOQUE DE 1GiB\n");
		smallMediumFirst = (Block*)mmap(NULL, 
		REGION_SIZE, PROT_NONE,
		MAP_PRIVATE | MAP_ANONYMOUS,-1,0);
		
		if(smallMediumFirst == MAP_FAILED){
			smallMediumFirst = NULL;
			pthread_mutex_unlock(&smallMediumMutex);
			return NULL;
		}
		
		if(mprotect(smallMediumFirst,PAGE_SIZE, PROT_READ | PROT_WRITE) != 0){
			munmap(smallMediumFirst,REGION_SIZE);
			smallMediumFirst = NULL;
			pthread_mutex_unlock(&smallMediumMutex);
			return NULL;
		}
		sectionBrk = (char*)smallMediumFirst + PAGE_SIZE;
		sectionFinal = (char*)smallMediumFirst + REGION_SIZE;
		smallMediumFirst->size = PAGE_SIZE - BLOCK_SIZE;
		smallMediumFirst->next = NULL;
		smallMediumFirst->prev = NULL;
		smallMediumFirst->isSmallMediumBlock = true;
		smallMediumFirst->free = true;
		smallMediumLast = smallMediumFirst;
	}
    Block* toRet = NULL;

	Block* aux = lookForFreeBlock(size);
	DEBUGGING_MESSAGE("LOOK FOR Block DEVOLVIO: %p\n",aux);
	if(aux != NULL){

		DEBUGGING_MESSAGE("Se encontró bloque libre, dirección: %p \n",(void*)aux);
		//if(aux != smallMediumLast){
			trySplit(aux,size);
		//} else {
			//aux = createNewsmallMediumBlock(size);
		//}
		
		aux->free = false;
		DEBUGGING_MESSAGE("smallMedium MUTEX UNLOCKED\n");
		pthread_mutex_unlock(&smallMediumMutex);
		return (void*)(aux + 1);
	}

    toRet = createNewsmallMediumBlock(size);
    if(toRet == NULL){
		pthread_mutex_unlock(&smallMediumMutex);
		return NULL;
	}
    toRet->free = false;
    
    DEBUGGING_MESSAGE("smallMedium MUTEX UNLOCKED\n");
    pthread_mutex_unlock(&smallMediumMutex);
    return (void*)(toRet + 1);
}

void* largeMalloc(size_t size){
	DEBUGGING_MESSAGE("large MUTEX LOCKED\n");
	pthread_mutex_lock(&largeMutex);
    Block* toRet = (Block*)mmap(
    NULL, BLOCK_SIZE + size, 
    PROT_READ | PROT_WRITE, 
    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    
    if(toRet == MAP_FAILED){
		pthread_mutex_unlock(&largeMutex);
        return NULL;
    }

    setUpBlock(toRet,size);
    toRet->isSmallMediumBlock = false;

    if(largeFirst == NULL){
        largeFirst = toRet;
        largeLast = toRet;
    }

    if(largeLast != toRet){
        largeLast->next = toRet;
        toRet->prev = largeLast;
    } 
    
    largeLast = toRet;
    DEBUGGING_MESSAGE("large BLOCK CREATED AT %p\n",toRet);
    DEBUGGING_MESSAGE("large MUTEX UNLOCKED\n");
    pthread_mutex_unlock(&largeMutex);
    return (void*)(toRet + 1);

}

void* mi_malloc(size_t s){
	if(s > SIZE_MAX - BLOCK_SIZE - ALIGNMENT){
		return NULL;
	}
	DEBUGGING_MESSAGE("MALLOC CALLED\n");
    size_t size = align_size(s);
    DEBUGGING_MESSAGE("SOLICITADO %li \n",size);
    if(size <= MIN_LARGE_SIZE){
        DEBUGGING_MESSAGE("WE'LL USE A smallMedium BLOCK\n");
        return smallMediumMalloc(size);
    }
    DEBUGGING_MESSAGE("WE'LL USE A large BLOCK");
    return largeMalloc(size);
    
}

void largeFree(Block* block){
	DEBUGGING_MESSAGE("large MUTEX LOCKED\n");
	pthread_mutex_lock(&largeMutex);
    if (block->prev != NULL) {
        block->prev->next = block->next;
    } else {
        largeFirst = block->next;
    }

    if (block->next != NULL) {
        block->next->prev = block->prev;
    } else {
        largeLast = block->prev;
    }

    munmap(block, BLOCK_SIZE +  block->size);
    DEBUGGING_MESSAGE("large BLOCK FREE\n");
    DEBUGGING_MESSAGE("large MUTEX UNLOCKED\n");
    pthread_mutex_unlock(&largeMutex);
}

void releasePages(Block* b){
    uintptr_t pg    = (uintptr_t)PAGE_SIZE;
    uintptr_t start = ((uintptr_t)(b + 1) + pg - 1) & ~(pg - 1);   // sube: no toca la pagina del header propio
    uintptr_t end   = ((uintptr_t)(b + 1) + b->size) & ~(pg - 1);  // baja: no toca el header del siguiente
    if(end > start && end - start >= RELEASE_THRESHOLD){
        madvise((void*)start, end - start, MADV_DONTNEED);
    }
}

void smallMediumFree(Block* block){
	DEBUGGING_MESSAGE("smallMedium MUTEX LOCKED\n");
	pthread_mutex_lock(&smallMediumMutex);
	if(block->free){
		abort(); //Double free
	}
	block->free = true;
	//Acá comprobaría si se liberarían páginas.
	DEBUGGING_MESSAGE("after free\n");
	DEBUGGING_MESSAGE("\n");
	showBlock(block);
	DEBUGGING_MESSAGE("\n");
	Block* collapsed = try_collapse(block);

    releasePages(collapsed);

	DEBUGGING_MESSAGE("smallMedium MUTEX UNLOCKED\n");
	pthread_mutex_unlock(&smallMediumMutex);
}

void mi_free(void* dataPointer){
	if(dataPointer == NULL){
		return;
	}
	DEBUGGING_MESSAGE("FREE CALLED\n");
    Block* block = (Block*)dataPointer - 1;
    if(block->isSmallMediumBlock){
         smallMediumFree(block);
    }else{ 
        largeFree(block);
    }
    
}

//DEBUG METHODS

void cleanDebug(){
    largeFirst = NULL;
    largeLast = NULL;
    smallMediumFirst = NULL;
    smallMediumLast = NULL;
}
