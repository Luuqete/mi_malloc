#include <unistd.h>
#include <stdio.h> 
#include <stdlib.h>
#include <string.h>
#include <stdint.h>   

#ifndef RELEASE
#include "mimalloc_testing.h"
#else
#include "mimalloc.h"
#endif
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


//-----------------Small global

uintptr_t smallSectionStart = 0;
uintptr_t smallSectionEnd = 0;

uint8_t bitmap[BITMAP_SIZE];

pthread_mutex_t smallMutex = PTHREAD_MUTEX_INITIALIZER;

//---------------Medium global
Block* mediumFirst = NULL;
Block* mediumLast = NULL;
Block* freeHead = NULL;
uintptr_t sectionBrk = 0;
uintptr_t sectionFinal = 0;
pthread_mutex_t mediumMutex = PTHREAD_MUTEX_INITIALIZER;

size_t align_size(size_t size) {
    return (size + ALIGNMENT - 1) & ~(ALIGNMENT - 1);
}

//-------------SMALL BLOCKS

static inline bool isSmallBlockFree(int pos){
	int byte = (pos/8);
	int offset = (pos%8);
	return ((bitmap[byte]) & 1 << offset) == 0;
}

static inline void makeSmallBlockNotFree(int pos){
	int byte = (pos/8);
	int offset = (pos%8);
	if(isSmallBlockFree(pos))
		bitmap[byte] +=  (1 << offset);
}

static inline void makeSmallBlockFree(int pos){
	int byte = (pos/8);
	int offset = (pos%8);
	bitmap[byte] -=  (1 << offset);
}

static int lookForFreeSmallBlock(void){
	int freeI = -1; //Free index
	DEBUGGING_MESSAGE("BUSCANDO BLOQUE LIBRE ...\n");
	for(int i = BITMAP_SIZE-1;((i>=0)&&(freeI==-1));i--){
		if(bitmap[i] == 0xFF){  //0xFF = 255
			DEBUGGING_MESSAGE("SALTA3\n");
			continue;
		}
		for(int j = 7; ((j>=0)&&(freeI==-1)); j--){
			if(isSmallBlockFree((i * 8) + j)){
			freeI = (i * 8) + j;
			DEBUGGING_MESSAGE("FOUND %i\n",freeI);
		}
		}
	}
	return freeI;
}

static void* smallMalloc(void){
	pthread_mutex_lock(&smallMutex); 
	DEBUGGING_MESSAGE("SMALL MALLOC HERE!\n");
	if(smallSectionStart == 0){
		DEBUGGING_MESSAGE("SE INTENTA CREAR LA REGIÓN EN LA QUE ESTARÁN LOS BLOQUES\n");
		smallSectionStart = (uintptr_t) mmap(
		NULL, PAGE_SIZE, 
		PROT_READ | PROT_WRITE, 
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		
		if((void*)smallSectionStart == MAP_FAILED){
			smallSectionStart = 0;
			DEBUGGING_MESSAGE("[LOOK HERE] ERROR CREANDO LA SECCIÓN\n");
			pthread_mutex_unlock(&smallMutex); 
			return NULL;
		}
		DEBUGGING_MESSAGE("REGIÓN CREADA\n");
		smallSectionEnd = smallSectionStart + PAGE_SIZE;
	}
	
	int freeI = lookForFreeSmallBlock();
	
	if(freeI == -1){
		DEBUGGING_MESSAGE("DIDNT FOUND XDn't\n");
		pthread_mutex_unlock(&smallMutex); 
		return NULL; //There is not a free block
	}
	makeSmallBlockNotFree(freeI);
	pthread_mutex_unlock(&smallMutex); 
	return (void*)smallSectionStart + MIN_SIZE*freeI;
}

static void smallFree(void* dta){
	pthread_mutex_lock(&smallMutex);
	size_t iBlock = (((uintptr_t)dta) - smallSectionStart)/MIN_SIZE;
	DEBUGGING_MESSAGE("iBLock value %li\n",iBlock);
	if(isSmallBlockFree(iBlock)){
		abort();//Doble free
	}
	makeSmallBlockFree(iBlock);
	pthread_mutex_unlock(&smallMutex);
}

//--------------MEDIUM BLOCKS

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

static void showBlock(Block* data){
    if(data != NULL){
        DEBUGGING_MESSAGE("size: %li \n",real_size(data));
        DEBUGGING_MESSAGE("free: %li \n",is_free(data));
        DEBUGGING_MESSAGE("isMediumBlock %li\n",block_type(data));
        DEBUGGING_MESSAGE("path %p \n",(void*)data);
    } else {
        DEBUGGING_MESSAGE("NULL \n");
    }
}

static void addToFreeList(Block* blk){
	if(freeHead == NULL){
		freeHead = blk;
		FreeBlock* fb = (FreeBlock*)(blk + 1);
		fb->next_free = NULL;
		fb->prev_free = NULL;
		return;
	}
	FreeBlock* fb = (FreeBlock*)(blk + 1);
	fb->next_free = freeHead;
	fb->prev_free = NULL;
	FreeBlock* ffb = (FreeBlock*)(freeHead + 1);
	ffb->prev_free = blk;
	freeHead = blk;
}

static void removeOfFreeList(Block* blk){
	FreeBlock* fblk = (FreeBlock*)(blk + 1);
	if(blk != freeHead && fblk->prev_free == NULL ){
		DEBUGGING_MESSAGE("Este bloque rompe la invariante \n");
		showBlock(blk);
	}
	if(fblk->next_free != NULL){
		Block* nxt= next_free_block(blk);
		FreeBlock* fnxt = (FreeBlock*)(nxt+1);
		fnxt->prev_free = fblk->prev_free;
	} 
	if(blk != freeHead){
		Block* prev = prev_free_block(blk);
		FreeBlock* fprev = (FreeBlock*)(prev+1);
		fprev->next_free = fblk->next_free;
	}else{
		freeHead = fblk->next_free;
	}
}

static void collapse(Block* blockData, Block* fuse_block){
	DEBUGGING_MESSAGE("COLLAPSE\n");
	blockData->size += BLOCK_SIZE + real_size(fuse_block);
	Block* next = next_block(fuse_block);
	if((uintptr_t)next < sectionBrk){
		next->prev_size = real_size(blockData) + 1; //+1 because is free
	}
	if(fuse_block == mediumLast){
		mediumLast = blockData;
	}
	removeOfFreeList(fuse_block);
}

static Block* try_collapse(Block* blockData){
    if(blockData == NULL){
        return NULL;
    }
    
    if(!is_free(blockData)){
		return blockData;
	}
    
    Block* toRet = blockData; 
    Block* next = next_block(blockData);
    DEBUGGING_MESSAGE("CHECK COLLAPSE\n");
    if(((next != NULL && (uintptr_t)next < sectionBrk && is_free(next)))){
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

static void trySplit(Block* BlockData, size_t sizeMin){
    DEBUGGING_MESSAGE("CHECK SPLIT\n");
	
    if(real_size(BlockData) >= sizeMin + BLOCK_SIZE + MIN_MEDIUM_SIZE){
        DEBUGGING_MESSAGE("LET'S SPLIT\n");
        Block* aux =  (Block*)((char*)(BlockData + 1) + sizeMin);
        aux->size = real_size(BlockData) - BLOCK_SIZE - sizeMin + 2 + 1; //+2 because is a contine block, +1 becuaise is free
  
        if((uintptr_t)next_block(aux) < sectionBrk){
            (next_block(aux))->prev_size = real_size(aux) + 1;
        }

        if(BlockData == mediumLast){
            mediumLast = aux;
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

static Block* lookForFreeBlock(size_t size){
    DEBUGGING_MESSAGE("Comienza la busqueda de un bloque libre\n");
    Block* aux = freeHead;
    DEBUGGING_MESSAGE("bloque candidato\n");
    showBlock(aux);
   
    while( aux != NULL && !(real_size(aux) >= size)){
        aux = next_free_block(aux);
        DEBUGGING_MESSAGE("bloque candidato\n");
        showBlock(aux);
    }

    return aux;
}

static Block* createNewMediumBlock(size_t size){
    if(sectionBrk + size < sectionFinal){
		if(mprotect((void*)sectionBrk,PAGE_SIZE, PROT_READ | PROT_WRITE) < 0){
			return NULL;
		}
		if(is_free(mediumLast)){
			mediumLast->size += PAGE_SIZE;
		} else{
			Block* aux = (Block*)sectionBrk;
			aux->prev_size = real_size(mediumLast);
			aux->size = PAGE_SIZE - BLOCK_SIZE + 2 + 1;//+2 cause is a continue block +1 'cause is free 
			mediumLast = aux;
			addToFreeList(mediumLast);
		}
		sectionBrk += PAGE_SIZE;
		
		trySplit(mediumLast,size);
		DEBUGGING_MESSAGE("\n POSITION BRK %p \n",(void*)sectionBrk);
	} else{
		return NULL;
	}
    return prev_block(mediumLast);
}

static bool initMediumSection(void){
	DEBUGGING_MESSAGE("INICIO BLOQUE DE 1GiB\n");
	mediumFirst = (Block*)mmap(NULL, 
	REGION_SIZE, PROT_NONE,
	MAP_PRIVATE | MAP_ANONYMOUS,-1,0);
	
	if(mediumFirst == MAP_FAILED){
		mediumFirst = NULL;
		return false;
	}
	
	if(mprotect(mediumFirst,PAGE_SIZE, PROT_READ | PROT_WRITE) != 0){
		munmap(mediumFirst,REGION_SIZE);
		mediumFirst = NULL;
		return false;
	}
	sectionBrk = (uintptr_t)mediumFirst + PAGE_SIZE;
	sectionFinal = (uintptr_t)mediumFirst + REGION_SIZE;
	mediumFirst->size = PAGE_SIZE - BLOCK_SIZE + 2 + 1;//+2 cause is a continue block, +1 cause is free
	mediumFirst->prev_size = 0;
	mediumLast = mediumFirst;
	addToFreeList(mediumFirst);
	return true;
}

static void* prepareBlock(Block* toRet){
	toRet->size--;
    Block* next = next_block(toRet);
    if((uintptr_t)next < sectionBrk){
		next->prev_size--;
	}
    
    DEBUGGING_MESSAGE("toRet devuelto\n");
    DEBUGGING_MESSAGE("Es first %i, last %i tail %i \n",toRet==mediumFirst,toRet==mediumLast,toRet==freeHead);
    showBlock(toRet);
    removeOfFreeList(toRet);
    DEBUGGING_MESSAGE("smallMedium MUTEX UNLOCKED\n");
    return (void*)(toRet+1);
}


static void* prepareFreeBlock(Block* toRet,size_t size){
	DEBUGGING_MESSAGE("Se encontró bloque libre, dirección: %p \n",(void*)toRet);
	trySplit(toRet,size);

	return prepareBlock(toRet);
}

static void* mediumMalloc(size_t size){
	DEBUGGING_MESSAGE("Medium MUTEX LOCKED\n");
	pthread_mutex_lock(&mediumMutex);
	if(mediumFirst == NULL){
		if(!initMediumSection()){
			pthread_mutex_unlock(&mediumMutex);
			return NULL;
		}
	}
    Block* toRet = lookForFreeBlock(size);

	DEBUGGING_MESSAGE("LOOK FOR Block DEVOLVIO: %p\n",toRet);
	if(toRet != NULL){
		toRet = prepareFreeBlock(toRet,size);
		pthread_mutex_unlock(&mediumMutex);
		return toRet;
	}

    toRet = createNewMediumBlock(size);
    if(toRet == NULL){
		pthread_mutex_unlock(&mediumMutex);
		return NULL;
	}
	toRet = prepareBlock(toRet);
    pthread_mutex_unlock(&mediumMutex);
    return toRet;
}

static void releasePages(Block* b){
    uintptr_t pg    = (uintptr_t)PAGE_SIZE;
    uintptr_t start = ((uintptr_t)(b + 1) + sizeof(FreeBlock) + pg - 1) & ~(pg - 1);   // sube: no toca la pagina del header propio
    uintptr_t end   = ((uintptr_t)(b + 1) + real_size(b)) & ~(pg - 1);  // baja: no toca el header del siguiente
    if(end > start && end - start >= RELEASE_THRESHOLD){
        if(madvise((void*)start, end - start, MADV_DONTNEED) == -1){
			DEBUGGING_MESSAGE("[SEE HERE] Error en madvise");
		}
    }
}


static void mediumFree(Block* block){
	DEBUGGING_MESSAGE("smallMedium MUTEX LOCKED\n");
	pthread_mutex_lock(&mediumMutex);
	if(is_free(block)){
		abort();
	}
	block->size++;
	Block* next = next_block(block);
	if((uintptr_t)next < sectionBrk){
		next->prev_size++;
	}
	DEBUGGING_MESSAGE("after free\n");
	DEBUGGING_MESSAGE("\n");
	showBlock(block);
	DEBUGGING_MESSAGE("\n");
	addToFreeList(block);
	Block* collapsed = try_collapse(block);

    releasePages(collapsed);

	DEBUGGING_MESSAGE("Medium MUTEX UNLOCKED\n");
	pthread_mutex_unlock(&mediumMutex);
}

//-------------LARGE BLOCKS


static void* largeMalloc(size_t size){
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

static void largeFree(Block* block){
	if(is_free(block)){
		abort();//Doble free
	}
    munmap(block, BLOCK_SIZE +  real_size(block));
    DEBUGGING_MESSAGE("large BLOCK FREE\n");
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
    if(size == MIN_SIZE){
		DEBUGGING_MESSAGE("SE VA A USAR UN SMALL BLOCK\n");
		void* aux = smallMalloc();
		if(aux != NULL){
			return aux; //Si no hay espacio en los bloques chicos, se le da uno mediano y leeeeeeesto
		}
	}
    if(size <= MIN_LARGE_SIZE){
        DEBUGGING_MESSAGE("WE'LL USE A Medium BLOCK\n");
        void* aux = mediumMalloc(size);
        if(aux != NULL){
			return aux; //Si no hay espacio en los bloques medianos, se le da uno grande y leeeeeeesto
		}
    }
    DEBUGGING_MESSAGE("WE'LL USE A large BLOCK");
    return largeMalloc(size);
    
}

void mi_free(void* dataPointer){
	if(dataPointer == NULL){
		return;
	}
	DEBUGGING_MESSAGE("FREE CALLED\n");
	if((uintptr_t)(dataPointer) >= smallSectionStart && (uintptr_t)(dataPointer) < smallSectionEnd){
		DEBUGGING_MESSAGE("SMALL FREE\n");
		smallFree(dataPointer);
		return;
	}
    Block* block = (Block*)dataPointer - 1;
    if(block_type(block) ){
         mediumFree(block);
    }else{ 
        largeFree(block);
    }
    
}

//DEBUG METHODS

void cleanDebug(void){
	munmap(mediumFirst,REGION_SIZE);
	munmap((void*)smallSectionStart,PAGE_SIZE);
	mediumFirst = NULL;
    mediumLast = NULL;
    freeHead = NULL;
	smallSectionEnd = 0;
	smallSectionStart = 0;
	sectionBrk = 0;
	sectionFinal = 0;
}
