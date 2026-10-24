#include <stdio.h>
#include <stdlib.h>
#include <string.h>
//#include "mimalloc.h"
#define FREE (0x1)
#define BLOCK_TYPE (0x2)
#define real_size(b) ((b->size) & ~(FREE | BLOCK_TYPE))
#define is_free(b) ((b->size) & FREE)
#define is_prev_free(b) ((b->size_prev) & FREE)
#define block_type(b) ((b-> size) & BLOCK_TYPE)
typedef struct {
    int v1;
    int v2;
} testeo;

typedef struct BlockDataTEST{
    size_t size;
    size_t size_prev;
    //bool free;
    //struct BlockDataTEST* prev;
} BlockT;

/*void showBlock2(Block* data){
    if(data != NULL){
        printf("size: %li \n",data->size);
        printf("free: %i \n",data->free);
        printf("isSbrkBlock %i\n",data->isSbrkBlock);
        printf("nextNull: %i \n",data->next == NULL);
        printf("prevNull: %i \n",data->prev == NULL);
        printf("path %p \n",(void*)data);
    } else {
        printf("NULL \n");
    }
}*/

int main(){
	BlockT* pruebas = malloc(sizeof(BlockT));
	pruebas->size = 16 + 2 ;
	pruebas->size_prev = 2;
	size_t r_size = real_size(pruebas);
	int isFree = is_free(pruebas);
	int isPrevFree = is_prev_free(pruebas);
	int blockType = block_type(pruebas);
	printf("PRUEBAS\n");
	printf("REALSIZE %li\n",r_size);
	printf("IS_FREE %i\n",isFree);
	printf("IS__PREV_FREE %i\n",isPrevFree);
	printf("BLOCK_TYPE %i¸\n",blockType);
    printf(" BLOCK_SIZE %li \n",sizeof(BlockT));
    return 0;
}

