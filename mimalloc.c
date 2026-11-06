#include <unistd.h>
#include <stdio.h> 
#include <stdlib.h>
#include <string.h>
#include "./mimalloc.h"
#include <stdint.h>   // uintptr_t
//metadata macros
#define FREE (0x1)
#define BLOCK_TYPE (0x2)
#define real_size(b) ((b->size) & ~(FREE | BLOCK_TYPE))
#define real_prev_size(b) ((b->prev_size) & ~(FREE))
#define is_free(b) ((b->size) & FREE)
#define is_prev_free(b) ((b->prev_size) & FREE)
#define block_type(b) ((b-> size) & BLOCK_TYPE)
//debugign macros
#ifndef DEBUGGIN
#define DEBUGGIN 0
#endif

#define DEBUGGING_MESSAGE(...)                                  \
    do {                                                        \
        if (DEBUGGIN) {                                         \
            printf(__VA_ARGS__);                                \
        }                                                       \
    } while (0)


Block* smallMediumFirst = NULL;
Block* smallMediumLast = NULL;
Block* freeTail = NULL;
char* sectionBrk = NULL;
char* sectionFinal = NULL;
pthread_mutex_t smallMediumMutex = PTHREAD_MUTEX_INITIALIZER;
size_t align_size(size_t size) {
    return (size + ALIGNMENT - 1) & ~(ALIGNMENT - 1);
}

void showBlock(Block* data){
    if(data != NULL){
        DEBUGGING_MESSAGE("size: %li \n",real_size(data));
        DEBUGGING_MESSAGE("free: %li \n",is_free(data));
        DEBUGGING_MESSAGE("isSmallMediumBlock %li\n",block_type(data));
       // DEBUGGING_MESSAGE("nextNull: %i \n",data->next == NULL);
       // DEBUGGING_MESSAGE("prevNull: %i \n",data->prev == NULL);
        DEBUGGING_MESSAGE("path %p \n",(void*)data);
    } else {
        DEBUGGING_MESSAGE("NULL \n");
    }
}

static inline Block* next_block(Block* blockData){
	return (Block*)((char*)(blockData + 1) + real_size(blockData));
}

static inline Block* prev_block(Block* blockData){
	return (Block*)((char*)(blockData) - real_prev_size(blockData)) - 1;
}

static inline Block* next_free_block(Block* blk){
	FreeBlock* fblk = (FreeBlock*)(blk + 1);
	return fblk->next_free;
}

static inline Block* prev_free_block(Block* blk){
	FreeBlock* fblk = (FreeBlock*)(blk + 1);
	return fblk->prev_free;
}

void addToFreeList(Block* blk){
	if(freeTail == NULL){
		freeTail = blk;
		FreeBlock* fb = (FreeBlock*)(blk + 1);
		fb->next_free = NULL;
		fb->prev_free = NULL;
		return;
	}
	FreeBlock* fb = (FreeBlock*)(blk + 1);
	fb->next_free = freeTail;
	fb->prev_free = NULL;
	FreeBlock* ffb = (FreeBlock*)(freeTail + 1);
	ffb->prev_free = blk;
	freeTail = blk;
}

void removeOfFreeList(Block* blk){
	FreeBlock* fblk = (FreeBlock*)(blk + 1);
	if(blk != freeTail && fblk->prev_free == NULL ){
		DEBUGGING_MESSAGE("Este bloque rompe la invariante \n");
		showBlock(blk);
	}
	if(fblk->next_free != NULL){
		Block* nxt= next_free_block(blk);
		FreeBlock* fnxt = (FreeBlock*)(nxt+1);
		//((FreeBlock*)(fblk->next_free + 1))->prev_free = fblk->prev_free;
		fnxt->prev_free = fblk->prev_free;
	} 
	if(blk != freeTail  ){
		//((FreeBlock*)(fblk->prev_free + 1))->next_free = fblk->next_free;
		Block* prev = prev_free_block(blk);
		FreeBlock* fprev = (FreeBlock*)(prev+1);
		fprev->next_free = fblk->next_free;
	}else{
		freeTail = fblk->next_free;
	}
}

void collapse(Block* blockData, Block* fuse_block){
	DEBUGGING_MESSAGE("COLLAPSE\n");
	blockData->size += BLOCK_SIZE + real_size(fuse_block);
	//blockData->next_free = fuse_block->next_free;
	Block* next = next_block(fuse_block);
	if((char*)next < sectionBrk){
		next->prev_size = real_size(blockData) + 1; //+1 because is free
	}
	if(fuse_block == smallMediumLast){
		smallMediumLast = blockData;
	}
	removeOfFreeList(fuse_block);
}

Block* try_collapse(Block* blockData){
    if(blockData == NULL){
        return NULL;
    }
    
    if(!is_free(blockData)){
		return blockData;
	}
    
    Block* toRet = blockData; 
    Block* next = next_block(blockData);
    DEBUGGING_MESSAGE("CHECK COLLAPSE\n");
    if(((next != NULL && (char*)next < sectionBrk && is_free(next)))){
        collapse(blockData,next);
    } 
    
    if(blockData->prev_size != 0 && is_prev_free(blockData)){
        DEBUGGING_MESSAGE("LET'S COLLAPSE PREV\n");
        toRet = prev_block(blockData);
        collapse(toRet,blockData);
    }
    DEBUGGING_MESSAGE("AFTER TRY COLLAPSE\n");
    showBlock(blockData);
    return toRet;
}

void trySplit(Block* BlockData, size_t sizeMin){
    DEBUGGING_MESSAGE("CHECK SPLIT\n");
	
    if(real_size(BlockData) >= sizeMin + BLOCK_SIZE + MIN_SIZE){
        DEBUGGING_MESSAGE("LET'S SPLIT\n");
        Block* aux =  (Block*)((char*)(BlockData + 1) + sizeMin);
        aux->size = real_size(BlockData) - BLOCK_SIZE - sizeMin + 2 + 1; //+2 because is a contine block, +1 becuaise is free
        //TOD ADD TO FREE BLOCKS LIST aux->next = BlockData->next;
        
        
        if((char*)next_block(aux) < sectionBrk){
            (next_block(aux))->prev_size = real_size(aux) + 1;
        }

        if(BlockData == smallMediumLast){
            smallMediumLast = aux;
        }
        BlockData->size = sizeMin + 2 + 1;
        aux->prev_size = real_size(BlockData) + 1;
        DEBUGGING_MESSAGE("AFTER SPLIT BlockDATA\n");
        showBlock(BlockData);
        DEBUGGING_MESSAGE("AFTER SPLIT AUX\n");
        showBlock(aux);
        addToFreeList(aux);
    }
}
//TOD use free list blocks when created
Block* lookForFreeBlock(size_t size){
    DEBUGGING_MESSAGE("Comienza la busqueda de un bloque libre\n");
    Block* aux = freeTail;
    DEBUGGING_MESSAGE("bloque candidato\n");
    showBlock(aux);
   
    while( aux != NULL && !(real_size(aux) >= size)){
        aux = next_free_block(aux);
        DEBUGGING_MESSAGE("bloque candidato\n");
        showBlock(aux);
    }

    return aux;
}

Block* createNewsmallMediumBlock(size_t size){
    if(sectionBrk + size < sectionFinal){
		mprotect(sectionBrk,PAGE_SIZE, PROT_READ | PROT_WRITE);
		if(is_free(smallMediumLast)){
			smallMediumLast->size += PAGE_SIZE;
		} else{
			Block* aux = (Block*)sectionBrk;
			aux->prev_size = real_size(smallMediumLast);
			aux->size = PAGE_SIZE - BLOCK_SIZE + 2 + 1;//+2 cause is a continue block +1 'cause is free 
			smallMediumLast = aux;
			addToFreeList(smallMediumLast);
		}
		sectionBrk += PAGE_SIZE;
		
		trySplit(smallMediumLast,size);
		DEBUGGING_MESSAGE("\n POSITION BRK %p \n",sectionBrk);
	} else{
	//Acá pediría otra región supongo. TODO pensar al respecto. 
	//Por ahora retornemos NULL cuando no tengamos más espacio
	return NULL;
	}
    return prev_block(smallMediumLast);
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
		smallMediumFirst->size = PAGE_SIZE - BLOCK_SIZE + 2 + 1;//+2 cause is a continue block, +1 cause is free
		smallMediumFirst->prev_size = 0;
		smallMediumLast = smallMediumFirst;
		addToFreeList(smallMediumFirst);
	}
    Block* toRet = NULL;

	Block* aux = lookForFreeBlock(size);
	DEBUGGING_MESSAGE("LOOK FOR Block DEVOLVIO: %p\n",aux);
	if(aux != NULL){

		DEBUGGING_MESSAGE("Se encontró bloque libre, dirección: %p \n",(void*)aux);
		trySplit(aux,size);

		aux->size--;//Last bit from 1 to 0
		Block* next = next_block(aux);
		if((char*)next < sectionBrk){
			next->prev_size--;
		}
		DEBUGGING_MESSAGE("smallMedium MUTEX UNLOCKED\n");
		removeOfFreeList(aux);
		pthread_mutex_unlock(&smallMediumMutex);
		return (void*)(aux+1);
	}

    toRet = createNewsmallMediumBlock(size);
    if(toRet == NULL){
		pthread_mutex_unlock(&smallMediumMutex);
		return NULL;
	}
    toRet->size--;
    Block* next = next_block(toRet);
    if((char*)next < sectionBrk){
			next->prev_size--;
	}
    
    DEBUGGING_MESSAGE("toRet devuelto\n");
    DEBUGGING_MESSAGE("Es first %i, last %i tail %i \n",toRet==smallMediumFirst,toRet==smallMediumLast,toRet==freeTail);
    showBlock(toRet);
    removeOfFreeList(toRet);
    DEBUGGING_MESSAGE("smallMedium MUTEX UNLOCKED\n");
    pthread_mutex_unlock(&smallMediumMutex);
    return (void*)(toRet+1);
}

void* largeMalloc(size_t size){
    Block* toRet = (Block*)mmap(
    NULL, BLOCK_SIZE + size, 
    PROT_READ | PROT_WRITE, 
    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    
    if(toRet == MAP_FAILED){
        return NULL;
    }

    toRet->size = size;//Is not free and is not a continue block
    
    DEBUGGING_MESSAGE("large BLOCK CREATED AT %p\n",toRet);
    return (void*)((toRet + 1));

}

void* mi_malloc(size_t s){
	if(s > SIZE_MAX - BLOCK_SIZE - ALIGNMENT){
		return NULL;
	}
	DEBUGGING_MESSAGE("MALLOC CALLED\n");
    size_t size = align_size(s);
    if(size == 0){
		size = MIN_SIZE;
	}
    DEBUGGING_MESSAGE("SOLICITADO %li \n",size);
    if(size <= MIN_LARGE_SIZE){
        DEBUGGING_MESSAGE("WE'LL USE A smallMedium BLOCK\n");
        return smallMediumMalloc(size);
    }
    DEBUGGING_MESSAGE("WE'LL USE A large BLOCK");
    return largeMalloc(size);
    
}

void largeFree(Block* block){
    munmap(block, BLOCK_SIZE +  real_size(block));
    DEBUGGING_MESSAGE("large BLOCK FREE\n");
}

void releasePages(Block* b){
    uintptr_t pg    = (uintptr_t)PAGE_SIZE;
    uintptr_t start = ((uintptr_t)(b + 1) + sizeof(FreeBlock) + pg - 1) & ~(pg - 1);   // sube: no toca la pagina del header propio
    uintptr_t end   = ((uintptr_t)(b + 1) + real_size(b)) & ~(pg - 1);  // baja: no toca el header del siguiente
    if(end > start && end - start >= RELEASE_THRESHOLD){
        if(madvise((void*)start, end - start, MADV_DONTNEED) == -1){
			DEBUGGING_MESSAGE("[SEE HERE] Error en madvise");
		}
    }
}

void smallMediumFree(Block* block){
	DEBUGGING_MESSAGE("smallMedium MUTEX LOCKED\n");
	pthread_mutex_lock(&smallMediumMutex);
	if(is_free(block)){
		abort();
	}
	block->size++;
	Block* next = next_block(block);
	if((char*)next < sectionBrk){
		next->prev_size++;
	}
	//Acá comprobaría si se liberarían páginas.
	DEBUGGING_MESSAGE("after free\n");
	DEBUGGING_MESSAGE("\n");
	showBlock(block);
	DEBUGGING_MESSAGE("\n");
	addToFreeList(block);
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
    if(block_type(block) ){
         smallMediumFree(block);
    }else{ 
        largeFree(block);
    }
    
}

//DEBUG METHODS

void cleanDebug(){
    smallMediumFirst = NULL;
    smallMediumLast = NULL;
    freeTail = NULL;
}
